#include "store.h"
#include "shared/app_data.h"
#include "shared/aside.h"
#include "shared/personal_data.h"
#include "xkit/media_file.h"
#include "xserver/unique_fd.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <sys/capsicum.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mail::store {
namespace {

using fbx::shared::personal::Fields;
using fbx::shared::personal::readRecords;
using fbx::shared::personal::writeRecords;
using fbx::xkit::readAllFd;
using fbx::xserver::UniqueFd;

int g_root = -1;
std::string g_path;

bool read(const std::string& rel, std::string& out) {
    UniqueFd fd(::openat(g_root, rel.c_str(), O_RDONLY | O_CLOEXEC));
    return fd && readAllFd(fd.get(), out);
}

// All of it or none of it: written beside the file, then moved over it.
bool write(const std::string& rel, const std::string& data, bool sync = true) {
    const std::string tmp = rel + ".tmp";
    UniqueFd fd(::openat(g_root, tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
    if (!fd) return false;
    for (size_t done = 0; done < data.size();) {
        const ssize_t n = ::write(fd.get(), data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { (void)::unlinkat(g_root, tmp.c_str(), 0); return false; }
        done += static_cast<size_t>(n);
    }
    if (sync && ::fsync(fd.get()) != 0) return false;
    fd = {};
    return ::renameat(g_root, tmp.c_str(), g_root, rel.c_str()) == 0;
}

std::vector<std::string> list(const std::string& rel) {
    std::vector<std::string> names;
    const int fd = ::openat(g_root, rel.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return names;
    DIR* dir = ::fdopendir(fd);
    if (!dir) { ::close(fd); return names; }
    while (const dirent* e = ::readdir(dir))
        if (e->d_name[0] != '.') names.emplace_back(e->d_name);
    ::closedir(dir);
    return names;
}

void folders(const std::string& rel) {
    for (size_t at = 0; at != std::string::npos;) {
        at = rel.find('/', at + 1);
        (void)::mkdirat(g_root, rel.substr(0, at).c_str(), 0700);
    }
}

// "x/kept", with a folder in it for each of the server's, and the messages in those.
void sweep(const std::string& kept) {
    for (const std::string& folder : list(kept)) {
        for (const std::string& name : list(kept + "/" + folder)) (void)::unlinkat(g_root, (kept + "/" + folder + "/" + name).c_str(), 0);
        (void)::unlinkat(g_root, (kept + "/" + folder).c_str(), AT_REMOVEDIR);
    }
    (void)::unlinkat(g_root, kept.c_str(), AT_REMOVEDIR);
}

// A folder of the server's as one of ours: whatever it's called, and never another's.
std::string place(const Account& a, const std::string& folder) {
    uint64_t h = 1469598103934665603u;
    std::string plain;
    for (const char c : folder) {
        h = (h ^ static_cast<unsigned char>(c)) * 1099511628211u;
        if (plain.size() < 40) plain += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
    }
    char b[24];
    std::snprintf(b, sizeof(b), "-%016llx", static_cast<unsigned long long>(h));
    return a.id + "/kept/" + plain + b;
}

std::string get(const Fields& f, const char* key) {
    for (const auto& [k, v] : f) if (k == key) return v;
    return {};
}
long long number(const Fields& f, const char* key) { return fbx::shared::personal::intOr(get(f, key), 0, INT64_MAX, 0); }

}  // namespace

void open() {
    g_path = fbx::shared::appdata::data("com.freebsdx.mail", "mail");   // (was ~/.freebsdx-mail)
    (void)::mkdir(g_path.c_str(), 0700);
    (void)::chmod(g_path.c_str(), 0700);
    g_root = ::open(g_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (g_root < 0) {
        std::cerr << "[Mail] can't open " << g_path << ": " << std::strerror(errno) << "\n";
        return;
    }
    cap_rights_t rights;
    cap_rights_init(&rights, CAP_LOOKUP, CAP_CREATE, CAP_READ, CAP_WRITE, CAP_SEEK, CAP_FTRUNCATE, CAP_FSTAT, CAP_FSTATAT, CAP_FCNTL, CAP_FSYNC,
                    CAP_MKDIRAT, CAP_RENAMEAT_SOURCE, CAP_RENAMEAT_TARGET, CAP_UNLINKAT);
    (void)cap_rights_limit(g_root, &rights);
    for (const std::string& n : list("opened")) (void)::unlinkat(g_root, ("opened/" + n).c_str(), 0);
    // The mail of accounts that were removed (it was left here once), and what forgetKept didn't
    // get to the end of. With no list of the accounts to go by, nothing.
    if (const std::vector<Account> all = accounts(); !all.empty())
        for (const std::string& id : list(".")) {
            if (id == "opened" || id == "accounts") continue;
            sweep(id + "/gone");
            if (std::any_of(all.begin(), all.end(), [&id](const Account& a) { return a.id == id; })) continue;
            sweep(id + "/kept");
            (void)::unlinkat(g_root, (id + "/drafts").c_str(), AT_REMOVEDIR);      // (only if there are none)
            (void)::unlinkat(g_root, id.c_str(), AT_REMOVEDIR);
        }
}

// One to a line: id, name, address, IMAP host, port, "1" for TLS, SMTP host, port, TLS,
// user name, password, between tabs.
std::vector<Account> accounts() {
    std::vector<Account> out;
    std::string text;
    if (!read("accounts", text)) return out;
    std::istringstream in(text);
    const auto port = [](const std::string& s, int otherwise) { return static_cast<uint16_t>(fbx::shared::personal::intOr(s, 1, 65535, otherwise)); };
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> c(1);
        for (const char ch : line) if (ch == '\t') c.emplace_back(); else c.back() += ch;
        if (c.size() < 11 || c[0].empty() || c[0].find('/') != std::string::npos || c[0][0] == '.') continue;
        out.push_back({c[0], c[1], c[2], c[3], port(c[4], 993), c[5] == "1", c[6], port(c[7], 587), c[8] == "1", c[9], c[10]});
    }
    return out;
}

bool save(const std::vector<Account>& all) {
    std::string out;
    const auto clean = [](std::string s) { std::erase_if(s, [](char c) { return c == '\t' || c == '\n' || c == '\r'; }); return s; };
    for (const Account& a : all)
        for (const auto& [value, end] : std::initializer_list<std::pair<std::string, char>>{{a.id, '\t'}, {a.display_name, '\t'}, {a.email, '\t'}, {a.imap_host, '\t'},
                 {std::to_string(a.imap_port), '\t'}, {a.imap_ssl ? "1" : "0", '\t'}, {a.smtp_host, '\t'}, {std::to_string(a.smtp_port), '\t'},
                 {a.smtp_ssl ? "1" : "0", '\t'}, {a.username, '\t'}, {a.password, '\n'}})
            out += clean(value) + end;
    return write("accounts", out);
}

Kept folder(const Account& a, const std::string& name) {
    Kept k;
    std::string text;
    if (!read(place(a, name) + "/list", text)) return k;
    for (const Fields& f : readRecords(text)) {
        if (const auto v = number(f, "validity")) { k.validity = static_cast<uint32_t>(v); continue; }
        Mail m;
        m.uid = static_cast<uint32_t>(number(f, "uid"));
        if (!m.uid) continue;
        m.from = get(f, "from"); m.to = get(f, "to"); m.cc = get(f, "cc"); m.reply_to = get(f, "reply-to");
        m.subject = get(f, "subject"); m.id = get(f, "id"); m.references = get(f, "references");
        m.date = static_cast<std::time_t>(number(f, "date"));
        const std::string is = get(f, "is");
        m.seen = is.find('s') != std::string::npos; m.answered = is.find('a') != std::string::npos; m.files = is.find('f') != std::string::npos;
        k.mails.push_back(std::move(m));
    }
    return k;
}

void keep(const Account& a, const std::string& name, const Kept& k) {
    std::vector<Fields> out{{{"validity", std::to_string(k.validity)}}};
    for (size_t i = 0; i < k.mails.size() && i < 500; ++i) {
        const Mail& m = k.mails[i];
        Fields f{{"uid", std::to_string(m.uid)}, {"date", std::to_string(m.date)}, {"is", std::string(m.seen ? "s" : "") + (m.answered ? "a" : "") + (m.files ? "f" : "")}};
        for (const auto& [key, v] : std::initializer_list<std::pair<const char*, const std::string*>>{{"from", &m.from}, {"to", &m.to}, {"cc", &m.cc}, {"reply-to", &m.reply_to},
                 {"subject", &m.subject}, {"id", &m.id}, {"references", &m.references}})
            if (!v->empty()) f.emplace_back(key, *v);
        out.push_back(std::move(f));
    }
    folders(place(a, name));
    (void)write(place(a, name) + "/list", writeRecords(out), false);       // (the server has it all)
}

static std::string fileOf(const Account& a, const std::string& folder, uint32_t uid) { return place(a, folder) + "/" + std::to_string(uid) + ".eml"; }

bool message(const Account& a, const std::string& folder, uint32_t uid, std::string& raw) { return read(fileOf(a, folder, uid), raw); }
void keepMessage(const Account& a, const std::string& folder, uint32_t uid, const std::string& raw) {
    folders(place(a, folder));
    (void)write(fileOf(a, folder, uid), raw, false);
}
void forget(const Account& a, const std::string& folder, uint32_t uid) { (void)::unlinkat(g_root, fileOf(a, folder, uid).c_str(), 0); }

void forgetAll(const Account& a, const std::string& folder) {
    for (const std::string& name : list(place(a, folder)))
        if (name.ends_with(".eml")) (void)::unlinkat(g_root, (place(a, folder) + "/" + name).c_str(), 0);
}

void forgetKept(const Account& a) {
    if (a.id.empty()) return;
    // Out of the way at once; thousands of files take longer to delete.
    const std::string kept = a.id + "/kept", gone = a.id + "/gone";
    if (::renameat(g_root, kept.c_str(), g_root, gone.c_str()) != 0) sweep(kept);
    fbx::aside([gone] { sweep(gone); });
}

// ── Drafts: "<id>.draft", and "<id>.<n>.file" for each file ──────────────────

static std::string draftAt(const Account& a, uint64_t id) { return a.id + "/drafts/" + std::to_string(id); }

std::vector<Draft> drafts(const Account& a) {
    std::vector<Draft> out;
    for (const std::string& name : list(a.id + "/drafts")) {
        std::string text;
        if (!name.ends_with(".draft") || !read(a.id + "/drafts/" + name, text)) continue;
        const auto records = readRecords(text);
        if (records.empty()) continue;
        const Fields& f = records[0];
        Draft d;
        d.id = std::strtoull(name.c_str(), nullptr, 10);
        d.changed = static_cast<std::time_t>(number(f, "changed"));
        d.to = get(f, "to"); d.cc = get(f, "cc"); d.subject = get(f, "subject"); d.body = get(f, "body");
        d.in_reply_to = get(f, "in-reply-to"); d.references = get(f, "references"); d.answers = get(f, "answers");
        d.server_uid = static_cast<uint32_t>(number(f, "server-uid"));
        for (const auto& [k, v] : f) if (k == "file") d.files.push_back({v, typeOf(v), ""});
        if (d.id) out.push_back(std::move(d));
    }
    std::sort(out.begin(), out.end(), [](const Draft& x, const Draft& y) { return x.changed > y.changed; });
    return out;
}

bool loadFiles(const Account& a, Draft& d) {
    for (size_t i = 0; i < d.files.size(); ++i)
        if (!read(draftAt(a, d.id) + "." + std::to_string(i) + ".file", d.files[i].data)) return false;
    return true;
}

bool save(const Account& a, const Draft& d, bool files_changed) {
    folders(a.id + "/drafts");
    if (files_changed)
        for (size_t i = 0; i < d.files.size(); ++i)
            if (!write(draftAt(a, d.id) + "." + std::to_string(i) + ".file", d.files[i].data)) return false;
    Fields f{{"changed", std::to_string(d.changed)}, {"to", d.to}, {"cc", d.cc}, {"subject", d.subject}, {"body", d.body}, {"in-reply-to", d.in_reply_to},
             {"references", d.references}, {"answers", d.answers}, {"server-uid", std::to_string(d.server_uid)}};
    for (const File& x : d.files) f.emplace_back("file", x.name);
    return write(draftAt(a, d.id) + ".draft", writeRecords({f}));
}

void remove(const Account& a, uint64_t draft) {
    const std::string start = std::to_string(draft) + ".";
    for (const std::string& name : list(a.id + "/drafts"))
        if (name.starts_with(start)) (void)::unlinkat(g_root, (a.id + "/drafts/" + name).c_str(), 0);
}

std::string putOut(const File& f) {
    (void)::mkdirat(g_root, "opened", 0700);
    std::string name = f.name;
    for (int n = 2; ::faccessat(g_root, ("opened/" + name).c_str(), F_OK, 0) == 0 && n < 100; ++n) {
        const auto dot = f.name.rfind('.');
        name = f.name.substr(0, dot) + " " + std::to_string(n) + (dot == std::string::npos ? "" : f.name.substr(dot));
    }
    return write("opened/" + name, f.data, false) ? g_path + "/opened/" + name : "";
}

}  // namespace mail::store
