#include "shared/aside.h"
#include "shared/idn.h"
#include "session.h"
#include "xkit/fetch.h"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <curl/curl.h>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <thread>

namespace mail {
namespace {

using fbx::xkit::connectBlocking;
using fbx::xkit::ConnectResult;

std::string g_certificates;

// The sandbox can't resolve names or open sockets, so the compositor connects, and curl is
// given the socket: it thinks it's connecting to the address below.
struct Connection {
    std::string host, error;         // (the compositor's reason, which curl doesn't know)
    uint16_t    port = 0;
    curl_slist* resolve = nullptr;
    CURL*       curl = nullptr;
    Connection() = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    ~Connection() {
        if (curl) curl_easy_cleanup(curl);
        curl_slist_free_all(resolve);
    }

    static curl_socket_t open(void* data, curlsocktype, curl_sockaddr*) {
        auto* c = static_cast<Connection*>(data);
        ConnectResult r = connectBlocking(c->host, c->port);
        if (!r.ok()) {
            c->error = r.error.empty() ? "couldn't connect" : r.error;
            return CURL_SOCKET_BAD;
        }
        return r.socket.release();    // curl closes it
    }
    static int already(void*, curl_socket_t, curlsocktype) { return CURL_SOCKOPT_ALREADY_CONNECTED; }

    bool begin(const std::string& scheme, const std::string& to, uint16_t at, const Account& a) {
        host = fbx::shared::idn::toAscii(to).value_or(to);   // (a server name in Korean, as its certificate has it)
        port = at;
        curl = curl_easy_init();
        if (!curl) return false;
        const std::string local_port = host + ":" + std::to_string(port);
        resolve = curl_slist_append(nullptr, (local_port + ":127.0.0.1").c_str());
        curl_easy_setopt(curl, CURLOPT_URL, (scheme + "://" + local_port).c_str());
        curl_easy_setopt(curl, CURLOPT_USERNAME, a.username.c_str());
        curl_easy_setopt(curl, CURLOPT_PASSWORD, a.password.c_str());
        curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve);
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, open);
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, this);
        curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, already);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        curl_blob certs{g_certificates.data(), g_certificates.size(), CURL_BLOB_NOCOPY};
        curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &certs);
        curl_easy_setopt(curl, CURLOPT_CAPATH, nullptr);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        // Without TLS from the first byte a password still doesn't cross the network in the
        // clear; a server on this machine may do without.
        const bool local = host == "localhost" || host == "127.0.0.1" || host == "::1";
        curl_easy_setopt(curl, CURLOPT_USE_SSL, local ? CURLUSESSL_TRY : CURLUSESSL_ALL);
        return true;
    }
    [[nodiscard]] std::string why(CURLcode rc) const {
        if (!error.empty()) return error;
        if (rc == CURLE_LOGIN_DENIED)
            return "the server refused the user name or password. Some services (Gmail, Naver, iCloud) want an \"app password\" made on their website";
        return curl_easy_strerror(rc);
    }
};

struct CurlWire : Wire {
    Connection c;

    bool wait(short what) {
        curl_socket_t s = CURL_SOCKET_BAD;
        if (curl_easy_getinfo(c.curl, CURLINFO_ACTIVESOCKET, &s) != CURLE_OK || s == CURL_SOCKET_BAD) return false;
        pollfd p{s, what, 0};
        return ::poll(&p, 1, 60000) > 0;
    }
    bool send(std::string_view bytes) override {
        while (!bytes.empty()) {
            size_t n = 0;
            const CURLcode rc = curl_easy_send(c.curl, bytes.data(), bytes.size(), &n);
            if (rc == CURLE_AGAIN) { if (!wait(POLLOUT)) return false; continue; }
            if (rc != CURLE_OK) return false;
            bytes.remove_prefix(n);
        }
        return true;
    }
    std::string receive() override {
        char buf[16384];
        for (;;) {
            size_t n = 0;
            const CURLcode rc = curl_easy_recv(c.curl, buf, sizeof(buf), &n);
            if (rc == CURLE_AGAIN) { if (!wait(POLLIN)) return {}; continue; }
            return rc == CURLE_OK ? std::string(buf, n) : std::string{};
        }
    }
};

}  // namespace

void loadCertificates() {
    std::vector<std::string> places;
    for (const char* var : {"CURL_CA_BUNDLE", "SSL_CERT_FILE"})
        if (const char* p = std::getenv(var)) places.emplace_back(p);
    places.emplace_back("/etc/ssl/cert.pem");
    places.emplace_back("/usr/local/share/certs/ca-root-nss.crt");
    for (const auto& place : places) {
        std::ifstream f(place, std::ios::binary);
        if (!f) continue;
        g_certificates.assign(std::istreambuf_iterator<char>(f), {});
        if (!g_certificates.empty()) return;
    }
    std::cerr << "[Mail] no trusted certificates found: secure connections will fail\n";
}

struct Session::Shared {
    Account account;
    std::mutex mutex;
    std::condition_variable more;
    std::deque<Job> jobs;
    bool quit = false;

    void work() {
        using Clock = std::chrono::steady_clock;
        std::unique_ptr<CurlWire> wire;
        std::unique_ptr<Imap> imap;
        Clock::time_point used{};
        for (;;) {
            Job job;
            {
                std::unique_lock lock(mutex);
                more.wait(lock, [this] { return quit || !jobs.empty(); });
                if (quit) return;
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            // Servers hang up on who is quiet: ask first, after a while.
            if (imap && Clock::now() - used > std::chrono::seconds(30) && !imap->noop() && imap->broken()) imap.reset();
            std::string error;
            if (!imap || imap->broken()) {
                imap.reset();
                wire = std::make_unique<CurlWire>();
                CURLcode rc = CURLE_FAILED_INIT;
                if (wire->c.begin(account.imap_ssl ? "imaps" : "imap", account.imap_host, account.imap_port, account)) {
                    curl_easy_setopt(wire->c.curl, CURLOPT_CONNECT_ONLY, 1L);     // connected, encrypted and logged in
                    curl_easy_setopt(wire->c.curl, CURLOPT_CONNECTTIMEOUT, 40L);
                    rc = curl_easy_perform(wire->c.curl);
                }
                if (rc != CURLE_OK) error = wire->c.why(rc);
                else {
                    imap = std::make_unique<Imap>(*wire);
                    if (!imap->begin()) { error = imap->error(); imap.reset(); }
                }
            }
            job(imap.get(), error);
            used = Clock::now();
        }
    }
};

Session::Session(Account account) : shared_(std::make_shared<Shared>()) {
    shared_->account = std::move(account);
    fbx::aside([s = shared_] { s->work(); });
}

Session::~Session() {
    std::lock_guard lock(shared_->mutex);
    shared_->quit = true;
    shared_->more.notify_all();
}

void Session::run(Job job) {
    std::lock_guard lock(shared_->mutex);
    shared_->jobs.push_back(std::move(job));
    shared_->more.notify_all();
}

void Session::runFirst(Job job) {
    std::lock_guard lock(shared_->mutex);
    shared_->jobs.push_front(std::move(job));
    shared_->more.notify_all();
}

std::string send(const Account& account, const std::vector<Address>& to, const std::string& message) {
    Connection c;
    if (!c.begin(account.smtp_ssl ? "smtps" : "smtp", account.smtp_host, account.smtp_port, account)) return "out of memory";
    curl_slist* list = nullptr;
    for (const Address& a : to) list = curl_slist_append(list, ("<" + a.email + ">").c_str());
    struct Upload { const std::string* data; size_t at; } up{&message, 0};
    curl_easy_setopt(c.curl, CURLOPT_MAIL_FROM, ("<" + account.email + ">").c_str());
    curl_easy_setopt(c.curl, CURLOPT_MAIL_RCPT, list);
    curl_easy_setopt(c.curl, CURLOPT_READFUNCTION, +[](char* to_buf, size_t size, size_t n, void* data) -> size_t {
        auto* u = static_cast<Upload*>(data);
        const size_t some = std::min(u->data->size() - u->at, size * n);
        std::memcpy(to_buf, u->data->data() + u->at, some);
        u->at += some;
        return some;
    });
    curl_easy_setopt(c.curl, CURLOPT_READDATA, &up);
    curl_easy_setopt(c.curl, CURLOPT_UPLOAD, 1L);
    // Given up on when nothing moves, not by the clock: 25 MB may take its time.
    curl_easy_setopt(c.curl, CURLOPT_CONNECTTIMEOUT, 40L);
    curl_easy_setopt(c.curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c.curl, CURLOPT_LOW_SPEED_TIME, 60L);
    const CURLcode rc = curl_easy_perform(c.curl);
    long code = 0;
    curl_easy_getinfo(c.curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(list);
    if (rc == CURLE_OK) return {};
    if (code >= 400 && rc != CURLE_LOGIN_DENIED) return "the server refused it (" + std::to_string(code) + ")";
    return c.why(rc);
}

}  // namespace mail
