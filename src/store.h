#pragma once
// What Mail keeps on this computer, under its data folder (shared/app_data.h): the accounts (with their
// passwords, so it's the user's alone), what it has fetched, and drafts.
//
// The app is sandboxed: past start-up this folder, opened before, is the one place it
// can reach.

#include "mime.h"
#include <cstdint>
#include <string>
#include <vector>

namespace mail {

struct Account {
    std::string id;                  // names its folder
    std::string display_name, email;
    std::string imap_host;
    uint16_t    imap_port = 993;
    bool        imap_ssl = true;     // encrypted from the first byte; else once it's asked for
    std::string smtp_host;
    uint16_t    smtp_port = 465;
    bool        smtp_ssl = true;
    std::string username, password;
};

// One message of a list.
struct Mail {
    uint32_t    uid = 0;
    std::string from, to, cc, reply_to;      // as Address::text has them
    std::string subject, id, references;
    std::time_t date = 0;
    bool seen = false, answered = false, files = false;
    bool operator==(const Mail&) const = default;
};

// A folder as it was when last seen.
struct Kept {
    uint32_t validity = 0;
    std::vector<Mail> mails;                 // newest first
};

struct Draft {
    uint64_t    id = 0;                      // when it was begun
    std::time_t changed = 0;
    std::string to, cc, subject, body, in_reply_to, references;
    std::string answers;                     // folder and uid of what it answers ("INBOX/7"), to mark that
    uint32_t    server_uid = 0;              // the draft on the server it came from
    std::vector<File> files;
    [[nodiscard]] bool empty() const { return to.empty() && cc.empty() && subject.empty() && body.empty() && files.empty(); }
};

namespace store {

void open();
std::vector<Account> accounts();
bool save(const std::vector<Account>& all);

Kept folder(const Account& a, const std::string& name);
void keep(const Account& a, const std::string& name, const Kept& k);
bool message(const Account& a, const std::string& folder, uint32_t uid, std::string& raw);
void keepMessage(const Account& a, const std::string& folder, uint32_t uid, const std::string& raw);
// All that was read in the folder: its numbers start again, and are other messages' now.
void forgetAll(const Account& a, const std::string& folder);
void forget(const Account& a, const std::string& folder, uint32_t uid);
// All that was read of an account's mail, in every folder: it's taken off this computer, or its
// address is another mailbox's now.
void forgetKept(const Account& a);

std::vector<Draft> drafts(const Account& a);         // newest first, without their files' contents
bool loadFiles(const Account& a, Draft& d);
bool save(const Account& a, const Draft& d, bool files_changed);
void remove(const Account& a, uint64_t draft);

// A file put where another app can open it; its path, or "". Gone the next time Mail starts.
std::string putOut(const File& f);

}  // namespace store
}  // namespace mail
