#include "imap.h"
#include "mime.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

namespace mail {
namespace {

constexpr size_t kMostAnswer = 100u << 20;       // no message is that long

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
uint32_t number(const std::string& s) { return static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 10)); }

}  // namespace

bool Imap::lost() {
    broken_ = true;
    if (error_.empty()) error_ = "the connection was lost";
    return false;
}

bool Imap::more() {
    if (at_ > (1u << 20) || at_ == in_.size()) { in_.erase(0, at_); at_ = 0; }
    const std::string got = wire_.receive();
    if (got.empty() || in_.size() + got.size() > kMostAnswer) return lost();
    in_ += got;
    return true;
}

// "{12}" at the end of a line: that many bytes follow, and then the line goes on.
bool Imap::readLine(std::string& out) {
    out.clear();
    for (;;) {
        size_t from = at_, nl;
        while ((nl = in_.find("\r\n", from)) == std::string::npos) {
            const size_t have = in_.size() - at_;
            if (!more()) return false;
            from = at_ + (have ? have - 1 : 0);
        }
        const size_t piece = out.size();                     // (what a literal holds isn't a marker)
        out.append(in_, at_, nl + 2 - at_);
        at_ = nl + 2;
        size_t literal = std::string::npos;
        if (out.size() > piece + 4 && out[out.size() - 3] == '}')
            if (const size_t open = out.rfind('{'); open != std::string::npos && open >= piece) {
                const std::string n = out.substr(open + 1, out.size() - open - 4);
                if (!n.empty() && n.size() < 10 && n.find_first_not_of("0123456789") == std::string::npos) literal = std::strtoul(n.c_str(), nullptr, 10);
            }
        if (literal == std::string::npos) { out.resize(out.size() - 2); return true; }
        if (literal > kMostAnswer) { error_ = "a message too big to read"; return lost(); }
        while (in_.size() - at_ < literal) if (!more()) return false;
        out.append(in_, at_, literal);
        at_ += literal;
    }
}

Imap::Value Imap::value(const std::string& s, size_t& at, int depth) {
    Value v;
    if (at >= s.size()) return v;
    if (s[at] == '(') {
        v.is_list = true;
        ++at;
        while (at < s.size() && s[at] != ')') {
            if (s[at] == ' ' || depth > 60) { ++at; continue; }
            const size_t before = at;
            v.list.push_back(value(s, at, depth + 1));
            if (at == before) ++at;
        }
        if (at < s.size()) ++at;
    } else if (s[at] == '"') {
        for (++at; at < s.size() && s[at] != '"'; ++at) {
            if (s[at] == '\\' && at + 1 < s.size()) ++at;
            v.text += s[at];
        }
        if (at < s.size()) ++at;
    } else if (s[at] == '{') {
        const size_t end = s.find("}\r\n", at);
        if (end == std::string::npos) { at = s.size(); return v; }
        const size_t n = std::strtoul(s.c_str() + at + 1, nullptr, 10), from = end + 3;
        v.text = s.substr(std::min(from, s.size()), n);
        at = std::min(from + std::min(n, s.size()), s.size());
    } else {                                                 // BODY[HEADER.FIELDS (DATE FROM)] is one word
        int inside = 0;
        while (at < s.size() && (inside || (s[at] != ' ' && s[at] != ')' && s[at] != '('))) {
            inside += s[at] == '[' ? 1 : s[at] == ']' ? -1 : 0;
            v.text += s[at++];
        }
        if (v.text == "NIL") v.text.clear();
    }
    return v;
}

Imap::Line Imap::parse(const std::string& raw) {
    Line out;
    for (size_t at = 0; at < raw.size();) {
        if (raw[at] == ' ') { ++at; continue; }
        const size_t before = at;
        out.push_back(value(raw, at, 0));
        if (at == before) ++at;
    }
    return out;
}

std::string Imap::quoted(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '\r' || c == '\n' || c == '\0') continue;
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

bool Imap::run(const std::vector<std::string>& pieces, const std::function<void(const Line&, const std::string&)>& each) {
    if (broken_) return false;
    error_.clear();
    const std::string tag = "f" + std::to_string(++tag_);
    std::string line;
    for (size_t i = 0; i < pieces.size(); ++i) {
        if (!wire_.send((i ? "" : tag + " ") + pieces[i] + "\r\n")) return lost();
        while (i + 1 < pieces.size() || line.empty()) {      // (a literal goes once it's asked for)
            if (!readLine(line)) return false;
            if (i + 1 < pieces.size() && line[0] == '+') { line.clear(); break; }
            if (line.starts_with(tag + " ")) { i = pieces.size(); break; }
            if (line.starts_with("* BYE")) { error_ = "the server closed the connection: " + line.substr(5); }
            else if (line.starts_with("* ") && each) each(parse(line.substr(2)), line);
            line.clear();
        }
    }
    const std::string answer = line.size() > tag.size() ? line.substr(tag.size() + 1) : "";
    if (upper(answer.substr(0, 2)) == "OK") { error_.clear(); return true; }
    std::string why = answer.find(' ') == std::string::npos ? answer : answer.substr(answer.find(' ') + 1);
    if (why.starts_with('[')) if (const auto end = why.find("] "); end != std::string::npos) why = why.substr(end + 2);
    error_ = "the server said: " + validUtf8(why);
    return false;
}

bool Imap::begin() {
    return run("CAPABILITY", [this](const Line& l, const std::string&) {
        if (l.empty() || upper(l[0].text) != "CAPABILITY") return;
        for (const Value& v : l) can_.insert(upper(v.text));
    });
}

Folder::Is Imap::byName(const std::string& shown) {
    std::string n = shown;
    if (const auto slash = n.find_last_of("/."); slash != std::string::npos && slash + 1 < n.size()) n = n.substr(slash + 1);
    n = upper(n);
    const auto is = [&](std::initializer_list<const char*> names) { return std::any_of(names.begin(), names.end(), [&](const char* x) { return n == x; }); };
    if (upper(shown) == "INBOX") return Folder::Is::Inbox;
    if (is({"SENT", "SENT MESSAGES", "SENT ITEMS", "SENT MAIL", "보낸메일함", "보낸편지함", "보낸 편지함", "보낸메일"})) return Folder::Is::Sent;
    if (is({"DRAFTS", "DRAFT", "임시보관함", "임시 보관함"})) return Folder::Is::Drafts;
    if (is({"TRASH", "DELETED MESSAGES", "DELETED ITEMS", "BIN", "휴지통", "지운편지함"})) return Folder::Is::Trash;
    if (is({"JUNK", "SPAM", "JUNK E-MAIL", "JUNK EMAIL", "BULK MAIL", "스팸메일함", "스팸함", "스팸편지함"})) return Folder::Is::Junk;
    if (is({"ARCHIVE", "보관함"})) return Folder::Is::Archive;
    return Folder::Is::Other;
}

bool Imap::folders(std::vector<Folder>& out) {
    out.clear();
    std::vector<bool> said;
    if (!run("LIST \"\" \"*\"", [&](const Line& l, const std::string&) {
            if (l.size() < 4 || upper(l[0].text) != "LIST") return;
            Folder f;
            f.name = l[3].text;
            f.shown = fromModifiedUtf7(f.name);
            static constexpr std::pair<const char*, Folder::Is> kUses[] = {{"\\SENT", Folder::Is::Sent}, {"\\DRAFTS", Folder::Is::Drafts},
                {"\\TRASH", Folder::Is::Trash}, {"\\JUNK", Folder::Is::Junk}, {"\\ARCHIVE", Folder::Is::Archive}, {"\\ALL", Folder::Is::All}};
            for (const Value& v : l[1].list) {
                const std::string a = upper(v.text);
                if (a == "\\NOSELECT" || a == "\\NONEXISTENT") f.opens = false;
                for (const auto& [name, is] : kUses) if (a == name) f.is = is;
            }
            if (f.name.empty()) return;
            said.push_back(f.is != Folder::Is::Other);
            if (f.is == Folder::Is::Other && f.opens) f.is = byName(f.shown);
            out.push_back(std::move(f));
        })) return false;
    // One of each: the one the server says is it, else the first with such a name.
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i].is == Folder::Is::Other) continue;
        for (size_t k = 0; k < out.size(); ++k)
            if (k != i && out[k].is == out[i].is && (said[i] || (!said[k] && i < k))) out[k].is = Folder::Is::Other;
    }
    std::stable_sort(out.begin(), out.end(), [](const Folder& a, const Folder& b) {
        const auto rank = [](const Folder& f) { return f.is == Folder::Is::Other ? 99 : static_cast<int>(f.is); };
        return rank(a) != rank(b) ? rank(a) < rank(b) : a.shown < b.shown;
    });
    return true;
}

bool Imap::unseen(const std::string& folder, int& n) {
    return run("STATUS " + quoted(folder) + " (UNSEEN)", [&n](const Line& l, const std::string&) {
        if (l.size() < 3 || upper(l[0].text) != "STATUS") return;
        for (size_t i = 0; i + 1 < l[2].list.size(); i += 2)
            if (upper(l[2].list[i].text) == "UNSEEN") n = static_cast<int>(std::min<uint32_t>(number(l[2].list[i + 1].text), 1000000));
    });
}

bool Imap::select(const std::string& folder, uint32_t& validity) {
    validity = 0;
    return run("SELECT " + quoted(folder), [&validity](const Line&, const std::string& raw) {
        if (const auto at = raw.find("[UIDVALIDITY "); at != std::string::npos) validity = number(raw.substr(at + 13, 12));
    });
}

bool Imap::search(const std::string& words, std::vector<uint32_t>& uids) {
    uids.clear();
    std::vector<std::string> pieces{"UID SEARCH UNDELETED"};
    const bool plain = std::none_of(words.begin(), words.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; });
    if (!words.empty() && plain) pieces[0] += " TEXT " + quoted(words);
    else if (!words.empty()) pieces = {"UID SEARCH CHARSET UTF-8 UNDELETED TEXT {" + std::to_string(words.size()) + "}", words};
    const bool ok = run(pieces, [&uids](const Line& l, const std::string&) {
        if (l.empty() || upper(l[0].text) != "SEARCH") return;
        for (size_t i = 1; i < l.size(); ++i) if (const uint32_t n = number(l[i].text)) uids.push_back(n);
    });
    std::sort(uids.begin(), uids.end());
    uids.erase(std::unique(uids.begin(), uids.end()), uids.end());
    return ok;
}

std::string Imap::sequence(const std::vector<uint32_t>& uids) {
    std::vector<uint32_t> u = uids;
    std::sort(u.begin(), u.end());
    std::string out;
    for (size_t i = 0; i < u.size();) {
        size_t k = i;
        while (k + 1 < u.size() && u[k + 1] <= u[k] + 1) ++k;
        out += (out.empty() ? "" : ",") + std::to_string(u[i]) + (u[k] != u[i] ? ":" + std::to_string(u[k]) : "");
        i = k + 1;
    }
    return out;
}

bool Imap::fetch(const std::vector<uint32_t>& uids, const char* what, std::vector<Summary>& out) {
    out.clear();
    const std::set<uint32_t> wanted(uids.begin(), uids.end());
    for (size_t from = 0; from < uids.size(); from += 100) {      // (a line has its limits)
        const std::vector<uint32_t> some(uids.begin() + static_cast<std::ptrdiff_t>(from), uids.begin() + static_cast<std::ptrdiff_t>(std::min(from + 100, uids.size())));
        if (!run("UID FETCH " + sequence(some) + " " + what, [&](const Line& l, const std::string&) {
                if (l.size() < 3 || upper(l[1].text) != "FETCH") return;
                Summary s;
                const auto& items = l[2].list;
                for (size_t i = 0; i + 1 < items.size(); i += 2) {
                    const std::string key = upper(items[i].text);
                    const Value& v = items[i + 1];
                    if (key == "UID") s.uid = number(v.text);
                    else if (key == "FLAGS") for (const Value& f : v.list) {
                        const std::string name = upper(f.text);
                        s.seen |= name == "\\SEEN";
                        s.answered |= name == "\\ANSWERED";
                    }
                    else if (key.starts_with("BODY[")) s.header = v.text;
                    else if (key == "BODYSTRUCTURE") {
                        const std::function<bool(const Value&)> has = [&](const Value& x) {
                            return upper(x.text) == "ATTACHMENT" || std::any_of(x.list.begin(), x.list.end(), has);
                        };
                        s.files = has(v);
                    }
                }
                if (s.uid && wanted.contains(s.uid)) out.push_back(std::move(s));
            })) return false;
    }
    return true;
}

bool Imap::summaries(const std::vector<uint32_t>& uids, std::vector<Summary>& out) {
    return fetch(uids, "(UID FLAGS BODYSTRUCTURE BODY.PEEK[HEADER.FIELDS (DATE FROM TO CC REPLY-TO SUBJECT MESSAGE-ID REFERENCES)])", out);
}

bool Imap::flags(const std::vector<uint32_t>& uids, std::vector<Summary>& out) {
    return fetch(uids, "(UID FLAGS)", out);
}

bool Imap::message(uint32_t uid, std::string& out) {
    out.clear();
    bool got = false;
    if (!run("UID FETCH " + std::to_string(uid) + " (UID BODY.PEEK[])", [&](const Line& l, const std::string&) {
            if (l.size() < 3 || upper(l[1].text) != "FETCH") return;
            for (size_t i = 0; i + 1 < l[2].list.size(); i += 2)
                if (upper(l[2].list[i].text) == "BODY[]") { out = l[2].list[i + 1].text; got = true; }
        })) return false;
    if (!got) error_ = "this message isn't there any more";
    return got;
}

bool Imap::mark(const std::vector<uint32_t>& uids, const char* flag, bool on) {
    return uids.empty() || run("UID STORE " + sequence(uids) + (on ? " +" : " -") + "FLAGS.SILENT (" + flag + ")");
}

bool Imap::move(const std::vector<uint32_t>& uids, const std::string& to) {
    if (uids.empty()) return true;
    const std::string which = sequence(uids);
    if (can_.contains("MOVE")) return run("UID MOVE " + which + " " + quoted(to));
    // Copied first: if that fails, nothing has happened to it.
    if (!run("UID COPY " + which + " " + quoted(to)) || !mark(uids, "\\Deleted", true)) return false;
    // Without UIDPLUS it could only be taken away along with others somebody marked; it's
    // left marked then, which hides it here (search) and in other programs.
    return !can_.contains("UIDPLUS") || run("UID EXPUNGE " + which);
}

bool Imap::append(const std::string& folder, const std::string& message, const char* flags) {
    return run({"APPEND " + quoted(folder) + " (" + flags + ") {" + std::to_string(message.size()) + "}", message});
}

bool Imap::create(const std::string& folder) { return run("CREATE " + quoted(folder)); }

bool Imap::empty() {
    return run("STORE 1:* +FLAGS.SILENT (\\Deleted)") && run("EXPUNGE");
}

}  // namespace mail
