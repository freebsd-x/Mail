#pragma once
// An account's server: one connection, kept open, and a thread that does what's asked of
// it in turn. And sending.

#include "imap.h"
#include "store.h"
#include <functional>
#include <memory>

namespace mail {

// Before the sandbox begins: the certificates that are trusted.
void loadCertificates();

class Session {
public:
    // On the session's thread. Without a connection `imap` is null, and `error` says why.
    using Job = std::function<void(Imap* imap, const std::string& error)>;

    explicit Session(Account account);
    ~Session();                               // what hasn't begun isn't done
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    void run(Job job);
    void runFirst(Job job);                   // before what's waiting: the user is, too

private:
    struct Shared;
    std::shared_ptr<Shared> shared_;
};

// Waits for it (call it on a thread). "" when it's sent.
std::string send(const Account& account, const std::vector<Address>& to, const std::string& message);

}  // namespace mail
