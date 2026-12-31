#pragma once
// Mail messages: reading what servers hand over (RFC 5322, MIME), and writing our own.
//
// All of it is somebody else's bytes, so nothing here trusts a length, a depth or a name.

#include <cstdint>
#include <ctime>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace mail {

// The subject of an answer to a message of this one, or of it sent on: "Re: " or "Fwd: " before
// it, unless it has that already as some program or other writes it ("RE :", "FW:", "회신:").
std::string replySubject(const std::string& subject);
std::string forwardSubject(const std::string& subject);

// The encodings old mail comes in. Their tables are files, which the sandbox can't
// open: load them before it begins.
void loadEncodings();
// To UTF-8; what doesn't fit its encoding becomes "�", an unknown one is taken as UTF-8.
std::string toUtf8(std::string_view bytes, std::string charset);
// Any bytes as valid UTF-8.
std::string validUtf8(std::string_view bytes);

// "=?utf-8?B?…?=" and raw 8-bit, as text without line breaks.
std::string decodeHeader(const std::string& raw);

struct Address {
    std::string name, email;
    bool operator==(const Address&) const = default;
    // "Ann Kim <ann@example.com>", as it's typed into a To field.
    [[nodiscard]] std::string text() const;
    [[nodiscard]] const std::string& shown() const { return name.empty() ? email : name; }
};
// "Ann <a@x>, \"Kim, B\" <b@x>; c@x" — names decoded; what has no address is left out.
std::vector<Address> addresses(const std::string& header);
std::string text(const std::vector<Address>& list);
// Each is something@somewhere, without spaces or brackets in it.
bool plausible(const Address& a);

// "Thu, 5 Nov 2026 01:00:00 +0900" (and its obsolete forms); 0 if it isn't one.
std::time_t dateOf(const std::string& header);

struct Headers {
    std::vector<std::pair<std::string, std::string>> list;   // unfolded, undecoded
    // The first one of that name (any case), or "".
    [[nodiscard]] std::string get(std::string_view name) const;
};
// From the start of `raw`; `body` is where what follows them starts.
Headers headersOf(std::string_view raw, size_t& body);

struct File {
    std::string name, type, data;
};
struct Link {
    size_t begin, end;      // bytes of the text
    std::string url;        // http, https or mailto
};
// A message as it's shown: plain text, whatever it was made of.
struct Message {
    Headers headers;
    std::string text;
    std::vector<Link> links;
    std::vector<File> files;
};
Message read(std::string_view raw);

// A web page as text, with its links. Nothing in it is run or fetched.
std::string textOfHtml(std::string_view html, std::vector<Link>& links);

// What's written: the whole message as it's sent. Line breaks in what becomes a header
// can't make another header.
struct Outgoing {
    Address from;
    std::vector<Address> to, cc;
    std::string subject, body;
    std::string in_reply_to, references;   // message ids, with their <>
    std::vector<File> files;
};
std::string write(const Outgoing& m, std::time_t now, const std::string& id);
// "<…@host>", never the same twice.
std::string newId(const std::string& email);

std::string typeOf(const std::string& file_name);

// Folder names on IMAP servers ("&vPSwuA-"), and back.
std::string fromModifiedUtf7(const std::string& s);
std::string toModifiedUtf7(const std::string& s);

std::string base64(std::string_view data, bool lines);
std::string unbase64(std::string_view text);

}  // namespace mail
