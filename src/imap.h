#pragma once
// A conversation with an IMAP server (RFC 3501, with MOVE, UIDPLUS and SPECIAL-USE where
// it has them), on a connection that is already open, encrypted and logged in.
//
// Our own rather than libcurl's: that one keeps only a command's "* " lines, and loses
// what comes as a literal, which is how many servers send subjects.

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace mail {

// The bytes to and from the server.
struct Wire {
    virtual ~Wire() = default;
    virtual bool send(std::string_view bytes) = 0;
    // Some more, waiting for it; "" when there won't be any.
    virtual std::string receive() = 0;
};

struct Folder {
    enum class Is : uint8_t { Other, Inbox, Sent, Drafts, Trash, Junk, Archive, All };
    std::string name;        // as the server writes it
    std::string shown;       // as we do
    Is   is = Is::Other;
    bool opens = true;       // false: it only holds others
    int  unseen = 0;
};

// One message of a folder: what its list shows.
struct Summary {
    uint32_t uid = 0;
    std::string header;      // the fields asked for, as they are in it
    bool seen = false, answered = false, files = false;
};

class Imap {
public:
    explicit Imap(Wire& wire) : wire_(wire) {}

    // After false: what went wrong, for the user. `broken`: the connection is gone.
    [[nodiscard]] const std::string& error() const { return error_; }
    [[nodiscard]] bool broken() const { return broken_; }

    bool begin();                                    // what can it do?
    bool noop() { return run("NOOP"); }
    bool folders(std::vector<Folder>& out);
    bool unseen(const std::string& folder, int& n);

    // Opens it. `validity`: when this changes, the uids kept from before mean nothing.
    bool select(const std::string& folder, uint32_t& validity);
    // The folder's messages, oldest first; `words`: only those with all of it somewhere.
    bool search(const std::string& words, std::vector<uint32_t>& uids);
    bool summaries(const std::vector<uint32_t>& uids, std::vector<Summary>& out);
    bool flags(const std::vector<uint32_t>& uids, std::vector<Summary>& out);
    // The whole message, without marking it read.
    bool message(uint32_t uid, std::string& out);

    bool mark(const std::vector<uint32_t>& uids, const char* flag, bool on);
    bool move(const std::vector<uint32_t>& uids, const std::string& to);
    bool append(const std::string& folder, const std::string& message, const char* flags);
    bool create(const std::string& folder);
    // Everything in the folder that's open is gone for good.
    bool empty();

    static std::string sequence(const std::vector<uint32_t>& uids);   // "3:7,9"
    // What a folder is by its name, where the server doesn't say.
    static Folder::Is byName(const std::string& shown);

private:
    struct Value {
        std::string text;
        std::vector<Value> list;
        bool is_list = false;
    };
    using Line = std::vector<Value>;

    static std::string quoted(const std::string& s);
    // Sends a command (a literal goes after "{n}" at the end of a piece) and reads up to
    // its answer; `each` gets the lines before that.
    bool run(const std::vector<std::string>& pieces, const std::function<void(const Line&, const std::string& raw)>& each = {});
    bool run(const std::string& command, const std::function<void(const Line&, const std::string& raw)>& each = {}) { return run(std::vector<std::string>{command}, each); }
    bool readLine(std::string& out);                 // with the literals in it
    bool more();
    bool lost();
    static Value value(const std::string& s, size_t& at, int depth);
    static Line parse(const std::string& raw);
    bool fetch(const std::vector<uint32_t>& uids, const char* what, std::vector<Summary>& out);

    Wire& wire_;
    std::string in_, error_;
    size_t at_ = 0;
    uint32_t tag_ = 0;
    bool broken_ = false;
    std::set<std::string> can_;
};

}  // namespace mail
