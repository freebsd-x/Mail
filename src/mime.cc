#include "mime.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define LIBICONV_PLUG      // (the system's, if GNU's header is found first)
#include <iconv.h>
#include <mutex>

namespace mail {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
std::string trim(std::string_view s) {
    const auto a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string_view::npos ? std::string{} : std::string(s.substr(a, b - a + 1));
}
int hexOf(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

void put(std::string& out, uint32_t c) {
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) { out += static_cast<char>(0xC0 | c >> 6); out += static_cast<char>(0x80 | (c & 63)); }
    else if (c < 0x10000) { out += static_cast<char>(0xE0 | c >> 12); out += static_cast<char>(0x80 | (c >> 6 & 63)); out += static_cast<char>(0x80 | (c & 63)); }
    else { out += static_cast<char>(0xF0 | c >> 18); out += static_cast<char>(0x80 | (c >> 12 & 63)); out += static_cast<char>(0x80 | (c >> 6 & 63)); out += static_cast<char>(0x80 | (c & 63)); }
}

// The code point at i, and past it; kBad (and one byte on) for what isn't UTF-8.
constexpr uint32_t kBad = 0xFFFFFFFF;
uint32_t take(std::string_view s, size_t& i) {
    const auto b = [&](size_t k) { return k < s.size() ? static_cast<unsigned char>(s[k]) : 0u; };
    const uint32_t c = b(i);
    const int n = c < 0x80 ? 0 : c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : -1;
    if (n < 0) { ++i; return kBad; }
    uint32_t v = n == 0 ? c : n == 1 ? c & 31 : n == 2 ? c & 15 : c & 7;
    for (int k = 1; k <= n; ++k) {
        if ((b(i + static_cast<size_t>(k)) & 0xC0) != 0x80) { ++i; return kBad; }
        v = v << 6 | (b(i + static_cast<size_t>(k)) & 63);
    }
    if ((n == 2 && v < 0x800) || (n == 3 && v < 0x10000) || (v >= 0xD800 && v < 0xE000) || v > 0x10FFFF) { ++i; return kBad; }
    i += static_cast<size_t>(n) + 1;
    return v;
}

bool isUtf8(std::string_view s) {
    for (size_t i = 0; i < s.size();) if (take(s, i) == kBad) return false;
    return true;
}

// ── Encodings ───────────────────────────────────────────────────────────────

// What mail calls them, and what iconv does. (Mail that says EUC-KR is in practice
// Windows' larger set, and the same goes for Shift_JIS, GB and Latin 1.)
struct Encoding { const char* name; const char* is; iconv_t cd; };
std::mutex g_encodings_mutex;
bool g_loaded = false;
Encoding g_encodings[] = {
    {"euc-kr", "CP949", {}}, {"ks_c_5601-1987", "CP949", {}}, {"cp949", "CP949", {}}, {"uhc", "CP949", {}}, {"windows-949", "CP949", {}},
    {"ksc5601", "CP949", {}}, {"ks_c_5601", "CP949", {}}, {"ksc_5601", "CP949", {}}, {"ms949", "CP949", {}}, {"x-windows-949", "CP949", {}}, {"cseuckr", "CP949", {}},
    {"x-sjis", "CP932", {}}, {"cp932", "CP932", {}}, {"latin1", "WINDOWS-1252", {}}, {"cp1252", "WINDOWS-1252", {}},
    {"iso-2022-kr", "ISO-2022-KR", {}}, {"iso-2022-jp", "ISO-2022-JP", {}}, {"shift_jis", "CP932", {}}, {"windows-31j", "CP932", {}}, {"euc-jp", "EUC-JP", {}},
    {"gb2312", "GB18030", {}}, {"gbk", "GB18030", {}}, {"gb18030", "GB18030", {}}, {"big5", "BIG5", {}}, {"koi8-r", "KOI8-R", {}}, {"tis-620", "TIS-620", {}},
    {"iso-8859-1", "WINDOWS-1252", {}}, {"windows-1252", "WINDOWS-1252", {}}, {"iso-8859-2", "ISO-8859-2", {}}, {"iso-8859-5", "ISO-8859-5", {}},
    {"iso-8859-7", "ISO-8859-7", {}}, {"iso-8859-9", "ISO-8859-9", {}}, {"iso-8859-15", "ISO-8859-15", {}},
    {"windows-1250", "WINDOWS-1250", {}}, {"windows-1251", "WINDOWS-1251", {}}, {"windows-1253", "WINDOWS-1253", {}}, {"windows-1254", "WINDOWS-1254", {}},
    {"windows-1255", "WINDOWS-1255", {}}, {"windows-1256", "WINDOWS-1256", {}}, {"windows-1257", "WINDOWS-1257", {}}, {"windows-1258", "WINDOWS-1258", {}},
    {"utf-16", "UTF-16", {}}, {"utf-16le", "UTF-16LE", {}}, {"utf-16be", "UTF-16BE", {}}, {"utf-7", "UTF-7", {}},
};
const iconv_t kNone = reinterpret_cast<iconv_t>(-1);

}  // namespace

void loadEncodings() {
    std::lock_guard lock(g_encodings_mutex);
    if (std::exchange(g_loaded, true)) return;
    for (Encoding& e : g_encodings) e.cd = ::iconv_open("UTF-8", e.is);
}

std::string validUtf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t at = i;
        const uint32_t c = take(s, i);
        if (c == kBad) out += "\xEF\xBF\xBD";
        else if (c) out.append(s, at, i - at);
    }
    return out;
}

std::string toUtf8(std::string_view bytes, std::string charset) {
    charset = lower(trim(charset));
    loadEncodings();
    std::lock_guard lock(g_encodings_mutex);
    Encoding* e = nullptr;
    for (Encoding& x : g_encodings) if (charset == x.name) e = &x;
    // Says nothing, or ASCII, and isn't: what old Korean mail does, if it reads as that.
    if (!e && !isUtf8(bytes))
        for (Encoding& x : g_encodings) if (std::strcmp(x.name, charset.empty() || charset == "us-ascii" ? "euc-kr" : "") == 0) e = &x;
    if (!e || e->cd == kNone) return validUtf8(bytes);
    (void)::iconv(e->cd, nullptr, nullptr, nullptr, nullptr);
    std::string out;
    char buf[4096];
    char* in = const_cast<char*>(bytes.data());
    size_t left = bytes.size();
    while (left) {
        char* to = buf;
        size_t room = sizeof(buf);
        const size_t before = left;
        const size_t r = ::iconv(e->cd, &in, &left, &to, &room);
        out.append(buf, sizeof(buf) - room);
        if (r != static_cast<size_t>(-1)) break;
        if (errno == E2BIG && (room != sizeof(buf) || left != before)) continue;
        out += "\xEF\xBF\xBD";                             // skip what it can't read
        ++in;
        --left;
        (void)::iconv(e->cd, nullptr, nullptr, nullptr, nullptr);
    }
    return validUtf8(out);
}

std::string base64(std::string_view data, bool lines) {
    static constexpr char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(data.size() * 4 / 3 + data.size() / 38 + 8);
    for (size_t i = 0; i < data.size(); i += 3) {
        const auto at = [&](size_t n) { return i + n < data.size() ? static_cast<uint32_t>(static_cast<unsigned char>(data[i + n])) : 0u; };
        const uint32_t b = at(0) << 16 | at(1) << 8 | at(2);
        out += k[b >> 18];
        out += k[b >> 12 & 63];
        out += i + 1 < data.size() ? k[b >> 6 & 63] : '=';
        out += i + 2 < data.size() ? k[b & 63] : '=';
        if (lines && i % 57 == 54) out += "\r\n";          // 76 to a line
    }
    return out;
}

std::string unbase64(std::string_view text) {
    std::string out;
    out.reserve(text.size() * 3 / 4);
    uint32_t bits = 0;
    int have = 0;
    for (const char c : text) {
        const int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
                    : c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : -1;
        if (c == '=') { bits = 0; have = 0; continue; }    // (pieces may be joined, each with its end)
        if (v < 0) continue;
        bits = bits << 6 | static_cast<uint32_t>(v);
        have += 6;
        if (have >= 8) { have -= 8; out += static_cast<char>(bits >> have & 0xFF); }
    }
    return out;
}

static std::string unquoted(std::string_view s, bool header) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (header && s[i] == '_') { out += ' '; continue; }
        if (s[i] != '=') { out += s[i]; continue; }
        if (i + 2 < s.size() && hexOf(s[i + 1]) >= 0 && hexOf(s[i + 2]) >= 0) {
            out += static_cast<char>(hexOf(s[i + 1]) << 4 | hexOf(s[i + 2]));
            i += 2;
            continue;
        }
        // A soft line break, maybe after spaces that were added on the way.
        size_t k = i + 1;
        while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) ++k;
        if (k < s.size() && s[k] == '\r') ++k;
        if (k < s.size() && s[k] == '\n') i = k;
        else if (k < s.size()) out += '=';
    }
    return out;
}

std::string decodeHeader(const std::string& raw) {
    std::string in;
    for (const char c : raw) if (c != '\r' && c != '\n') in += c == '\t' ? ' ' : c;
    std::string out, run, run_set;                          // words of one encoding may split a letter
    const auto flush = [&] { if (!run.empty()) out += toUtf8(run, run_set); run.clear(); };
    size_t pos = 0;
    bool after_word = false;
    while (pos < in.size()) {
        const size_t start = in.find("=?", pos);
        const size_t q1 = start == std::string::npos ? start : in.find('?', start + 2);
        const size_t q2 = q1 == std::string::npos ? q1 : in.find('?', q1 + 1);
        const size_t end = q2 == std::string::npos ? q2 : in.find("?=", q2 + 1);
        if (end == std::string::npos || q2 != q1 + 2) {
            const size_t upto = start == std::string::npos || end == std::string::npos ? in.size() : start + 2;
            flush();
            out += toUtf8(std::string_view(in).substr(pos, upto - pos), "");
            pos = upto;
            after_word = false;
            continue;
        }
        const std::string_view between = std::string_view(in).substr(pos, start - pos);
        if (!after_word || between.find_first_not_of(' ') != std::string_view::npos) { flush(); out += toUtf8(between, ""); }
        std::string set = in.substr(start + 2, q1 - start - 2);
        set = lower(set.substr(0, set.find('*')));          // ("utf-8*en": a language)
        if (set != run_set) flush();
        run_set = set;
        const std::string_view text = std::string_view(in).substr(q2 + 1, end - q2 - 1);
        run += (in[q1 + 1] | 32) == 'b' ? unbase64(text) : unquoted(text, true);
        pos = end + 2;
        after_word = true;
    }
    flush();
    std::erase_if(out, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
    return trim(out);
}

// ── Addresses ───────────────────────────────────────────────────────────────

std::string Address::text() const {
    if (name.empty()) return email;
    if (name.find_first_of(",;<>@\"()") == std::string::npos) return name + " <" + email + ">";
    std::string q = "\"";
    for (const char c : name) { if (c == '"' || c == '\\') q += '\\'; q += c; }
    return q + "\" <" + email + ">";
}

std::vector<Address> addresses(const std::string& header) {
    std::vector<Address> out;
    std::string words, angle;
    bool quoted = false, in_angle = false, had_angle = false;
    int comment = 0;
    const auto done = [&] {
        Address a;
        const std::string w = trim(words);
        if (had_angle) { a.email = trim(angle); a.name = decodeHeader(w); }
        else a.email = w;
        if (a.name == a.email) a.name.clear();
        if (a.email.find('@') != std::string::npos) out.push_back(std::move(a));
        words.clear();
        angle.clear();
        had_angle = false;
    };
    for (size_t i = 0; i < header.size(); ++i) {
        const char c = header[i];
        if (quoted) {
            if (c == '\\' && i + 1 < header.size()) words += header[++i];
            else if (c == '"') quoted = false;
            else words += c;
        } else if (comment) {
            if (c == '(') ++comment;
            else if (c == ')') --comment;
        } else if (in_angle) {
            if (c == '>') in_angle = false;
            else angle += c;
        } else if (c == '"') quoted = true;
        else if (c == '(') comment = 1;
        else if (c == '<') { in_angle = had_angle = true; angle.clear(); }
        else if (c == ',' || c == ';') done();
        else if (c == ':' && words.find('@') == std::string::npos) words.clear();       // "a group: …;"
        else words += c;
    }
    done();
    return out;
}

std::string text(const std::vector<Address>& list) {
    std::string out;
    for (const Address& a : list) out += (out.empty() ? "" : ", ") + a.text();
    return out;
}

bool plausible(const Address& a) {
    const auto at = a.email.rfind('@');
    return at != std::string::npos && at > 0 && at + 1 < a.email.size() &&
           std::none_of(a.email.begin(), a.email.end(), [](char c) { return static_cast<unsigned char>(c) <= 0x20 || c == 0x7F || std::strchr("<>,;\"()\\", c); });
}

std::time_t dateOf(const std::string& header) {
    std::string s;                                          // (without what's in brackets: "(GMT-08:00)")
    int depth = 0;
    for (const char c : header) {                           // (without "(GMT-08:00)" and the like)
        if (c == '(') ++depth;
        else if (c == ')') depth -= depth > 0;
        else if (!depth) s += c;
    }
    // (a zone of "-0900" is about to lose its sign)
    const bool west = s.rfind('-') != std::string::npos && s.rfind('-') > s.rfind(':');
    for (char& c : s) if (c == ',' || c == '-') c = ' ';
    char mon[4] = {}, zone[8] = {}, weekday[12] = {};
    int d = 0, y = 0, h = 0, m = 0, sec = 0;
    const char* p = s.c_str();
    while (*p == ' ') ++p;
    if (std::isalpha(static_cast<unsigned char>(*p))) { if (std::sscanf(p, "%11[A-Za-z]", weekday) == 1) p += std::strlen(weekday); }
    int n = std::sscanf(p, " %2d %3[A-Za-z]%*[^ ] %4d %2d:%2d:%2d %7[+A-Za-z0-9]", &d, mon, &y, &h, &m, &sec, zone);
    if (n < 3) n = std::sscanf(p, " %2d %3[A-Za-z] %4d %2d:%2d:%2d %7[+A-Za-z0-9]", &d, mon, &y, &h, &m, &sec, zone);
    if (n < 5) return 0;
    if (n == 5 || zone[0] == 0) (void)std::sscanf(p, " %*d %*s %*d %*d:%*d %7[+A-Za-z0-9]", zone);
    static constexpr const char* kMonths = "janfebmaraprmayjunjulaugsepoctnovdec";
    const char* at = std::strstr(kMonths, lower(mon).c_str());
    if (!at || std::strlen(mon) != 3 || (at - kMonths) % 3) return 0;
    if (y < 100) y += y < 50 ? 2000 : 1900;
    std::tm t{};
    t.tm_mday = d; t.tm_mon = static_cast<int>(at - kMonths) / 3; t.tm_year = y - 1900; t.tm_hour = h; t.tm_min = m; t.tm_sec = sec;
    if (d < 1 || d > 31 || y < 1970 || h > 23 || m > 59 || sec > 60) return 0;
    int off = 0;
    const char* z = zone[0] == '+' ? zone + 1 : zone;
    if (std::isdigit(static_cast<unsigned char>(*z))) { const int v = std::atoi(z); off = (v / 100 * 60 + v % 100) * 60 * (west ? -1 : 1); }
    else for (const auto& [name, hours] : std::initializer_list<std::pair<const char*, int>>{{"EST", -5}, {"EDT", -4}, {"CST", -6}, {"CDT", -5}, {"MST", -7}, {"MDT", -6}, {"PST", -8}, {"PDT", -7}, {"KST", 9}, {"JST", 9}})
        if (std::strcmp(zone, name) == 0) off = hours * 3600;
    return ::timegm(&t) - off;
}

// ── Reading ─────────────────────────────────────────────────────────────────

std::string Headers::get(std::string_view name) const {
    const std::string n = lower(name);
    for (const auto& [k, v] : list) if (lower(k) == n) return v;
    return {};
}

Headers headersOf(std::string_view raw, size_t& body) {
    Headers h;
    size_t at = 0;
    while (at < raw.size() && h.list.size() < 2000) {
        size_t nl = raw.find('\n', at);
        if (nl == std::string_view::npos) nl = raw.size();
        std::string_view line = raw.substr(at, nl - at);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const size_t next = std::min(nl + 1, raw.size());
        if (line.empty()) { at = next; break; }
        if ((line[0] == ' ' || line[0] == '\t') && !h.list.empty()) {
            h.list.back().second += std::string(line);
        } else {
            const size_t colon = line.find(':');
            if (colon == std::string_view::npos || line.substr(0, colon).find_first_of(" \t") == 0) {
                if (h.list.empty() && line.starts_with("From ")) { at = next; continue; }      // (an mbox's)
                break;                                       // not a header: the text starts here
            }
            h.list.emplace_back(trim(line.substr(0, colon)), trim(line.substr(colon + 1)));
        }
        at = next;
    }
    body = at;
    return h;
}

namespace {

// "text/html; charset=\"utf-8\"; name*0*=utf-8''a; name*1=b" → the first word, and the rest.
std::string parameters(const std::string& header, std::map<std::string, std::string>& params) {
    std::vector<std::string> pieces(1);
    bool quoted = false;
    for (size_t i = 0; i < header.size(); ++i) {
        const char c = header[i];
        if (quoted && c == '\\' && i + 1 < header.size()) { pieces.back() += header[++i]; continue; }
        if (c == '"') { quoted = !quoted; continue; }
        if (c == ';' && !quoted) { pieces.emplace_back(); continue; }
        pieces.back() += c;
    }
    std::map<std::string, std::map<int, std::pair<std::string, bool>>> parts;     // RFC 2231's
    for (size_t i = 1; i < pieces.size(); ++i) {
        const size_t eq = pieces[i].find('=');
        if (eq == std::string::npos) continue;
        std::string key = lower(trim(std::string_view(pieces[i]).substr(0, eq)));
        const std::string value = trim(std::string_view(pieces[i]).substr(eq + 1));
        const bool coded = key.ends_with('*');
        if (coded) key.pop_back();
        const size_t star = key.find('*');
        if (star == std::string::npos && !coded) { params.try_emplace(key, decodeHeader(value)); continue; }
        parts[key.substr(0, star)][star == std::string::npos ? 0 : std::atoi(key.c_str() + star + 1)] = {value, coded};
    }
    for (const auto& [key, list] : parts) {
        std::string all, set;
        for (const auto& [n, piece] : list) {
            std::string v = piece.first;
            if (!piece.second) { all += v; continue; }
            if (n == 0) if (const size_t a = v.find('\''), b = v.find('\'', a + 1); a != std::string::npos && b != std::string::npos) { set = v.substr(0, a); v = v.substr(b + 1); }
            for (size_t i = 0; i < v.size(); ++i) {
                if (v[i] == '%' && i + 2 < v.size() && hexOf(v[i + 1]) >= 0 && hexOf(v[i + 2]) >= 0) { all += static_cast<char>(hexOf(v[i + 1]) << 4 | hexOf(v[i + 2])); i += 2; }
                else all += v[i];
            }
        }
        params[key] = toUtf8(all, set);
    }
    return lower(trim(pieces[0]));
}

// A name for a file: the last part of it, with nothing in it that a folder would mind.
std::string fileName(std::string name) {
    if (const auto slash = name.find_last_of("/\\"); slash != std::string::npos) name = name.substr(slash + 1);
    std::erase_if(name, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
    while (!name.empty() && (name[0] == '.' || name[0] == ' ')) name.erase(0, 1);
    if (name.size() > 200) {
        const auto dot = name.rfind('.');
        const std::string end = dot != std::string::npos && name.size() - dot < 12 ? name.substr(dot) : "";
        size_t n = 200 - end.size();
        while (n && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80) --n;
        name = name.substr(0, n) + end;
    }
    return name;
}

struct Reader {
    Message out;
    std::string plain, html;
    std::vector<File> text_files;
    bool flowed = false, del_sp = false, have_plain = false, have_html = false;
    int parts = 0;

    void part(std::string_view raw, int depth, const std::string& within) {
        if (++parts > 1000 || depth > 30) return;
        size_t at = 0;
        const Headers h = headersOf(raw, at);
        if (depth == 0) out.headers = h;
        const std::string_view body = raw.substr(at);
        std::map<std::string, std::string> type_params, disp_params;
        std::string type = parameters(h.get("Content-Type"), type_params);
        const std::string disposition = parameters(h.get("Content-Disposition"), disp_params);
        if (type.empty()) type = within == "multipart/digest" ? "message/rfc822" : "text/plain";

        if (type.starts_with("multipart/") && !type_params["boundary"].empty()) {
            const std::string mark = "--" + type_params["boundary"];
            size_t from = std::string_view::npos;
            for (size_t line = 0; line < body.size();) {
                size_t nl = body.find('\n', line);
                if (nl == std::string_view::npos) nl = body.size();
                if (body.compare(line, mark.size(), mark) == 0) {
                    const std::string rest = trim(body.substr(line + mark.size(), nl - line - mark.size()));
                    if (rest.empty() || rest == "--") {
                        if (from != std::string_view::npos) {
                            size_t end = line;               // (the break before the mark is the mark's)
                            if (end > from && body[end - 1] == '\n') --end;
                            if (end > from && body[end - 1] == '\r') --end;
                            part(body.substr(from, end - from), depth + 1, type);
                        }
                        from = rest.empty() ? std::min(nl + 1, body.size()) : std::string_view::npos;
                        if (!rest.empty()) return;
                    }
                }
                line = nl + 1;
            }
            if (from != std::string_view::npos) part(body.substr(from), depth + 1, type);     // (cut short)
            return;
        }

        const std::string coding = lower(trim(h.get("Content-Transfer-Encoding")));
        std::string data = coding == "base64" ? unbase64(body) : coding == "quoted-printable" ? unquoted(body, false) : std::string(body);
        std::string name = fileName(!disp_params["filename"].empty() ? disp_params["filename"] : type_params["name"]);
        const bool is_text = type == "text/plain" || type == "text/html" || type == "text";
        if (is_text && disposition != "attachment" && name.empty()) {
            std::string text = toUtf8(data, type_params["charset"]);
            if (type == "text/html") {
                html += (html.empty() ? "" : "<br>") + text;
                have_html = true;
            } else {
                if (lower(type_params["format"]) == "flowed") { flowed = true; del_sp = lower(type_params["delsp"]) == "yes"; }
                plain += (plain.empty() ? "" : "\n") + text;
                have_plain = true;
            }
            return;
        }
        if (type == "message/rfc822" && name.empty()) {
            size_t ignored = 0;
            name = fileName(decodeHeader(headersOf(data, ignored).get("Subject")));
            name = (name.empty() ? "Message" : name) + ".eml";
        }
        if (name.empty()) {
            static constexpr std::pair<const char*, const char*> kEnds[] = {{"image/png", ".png"}, {"image/jpeg", ".jpg"}, {"image/gif", ".gif"},
                {"application/pdf", ".pdf"}, {"text/calendar", ".ics"}, {"text/vcard", ".vcf"}};
            name = type.starts_with("image/") ? "Picture" : "Attachment";
            if (!out.files.empty()) name += " " + std::to_string(out.files.size() + 1);
            for (const auto& [t, end] : kEnds) if (type == t) name += end;
        }
        out.files.push_back({std::move(name), std::move(type), std::move(data)});
    }
};

// Where an address in plain text ends: not with the full stop after it.
void findLinks(const std::string& text, std::vector<Link>& links) {
    for (size_t at = 0; (at = text.find("http", at)) != std::string::npos;) {
        const std::string_view rest = std::string_view(text).substr(at);
        const size_t lead = rest.starts_with("https://") ? 8 : rest.starts_with("http://") ? 7 : 0;
        if (!lead || (at && std::isalnum(static_cast<unsigned char>(text[at - 1])))) { at += 4; continue; }
        size_t n = lead;
        // (In Korean a word goes on right after the address, "example.com입니다": a server's
        // name in our letters ends there. Later on it may be a page's own name.)
        bool dot = false, server = true;
        while (n < rest.size() && static_cast<unsigned char>(rest[n]) > 0x20 && rest[n] != 0x7F && !std::strchr("<>\"", rest[n])) {
            if (std::strchr("/?#", rest[n])) server = false;
            if (server && dot && static_cast<unsigned char>(rest[n]) >= 0x80 && std::isalnum(static_cast<unsigned char>(rest[n - 1]))) break;
            dot |= rest[n] == '.';
            ++n;
        }
        const size_t opens = rest.substr(0, n).find('(');       // (once: looked for again at every ")", a long row of them stopped the app)
        while (n > lead && (std::strchr(".,;:!?'*", rest[n - 1]) || (rest[n - 1] == ')' && opens >= n) || rest[n - 1] == ']')) --n;
        if (n > lead) links.push_back({at, at + n, std::string(rest.substr(0, n))});
        at += n;
    }
}

std::string unflowed(const std::string& in, bool del_sp) {
    std::string out;
    bool open = false;
    for (size_t at = 0; at < in.size();) {
        size_t nl = in.find('\n', at);
        if (nl == std::string::npos) nl = in.size();
        std::string line = in.substr(at, nl - at);
        at = nl + 1;
        const bool quote = line.starts_with('>');
        if (line.starts_with(' ')) line.erase(0, 1);        // (stuffed)
        if (open && quote) out += '\n';
        open = line.ends_with(' ') && line != "-- " && !quote;
        if (open && del_sp) line.pop_back();
        out += line;
        if (!open) out += '\n';
    }
    return out;
}

}  // namespace

Message read(std::string_view raw) {
    Reader r;
    r.part(raw, 0, "");
    Message& m = r.out;
    std::erase(r.plain, '\r');
    std::vector<Link> links;
    std::string from_html = r.have_html ? textOfHtml(r.html, links) : "";
    // The plain one is what its sender wrote for this; unless it only says to look elsewhere.
    const bool use_html = r.have_html && (trim(r.plain).empty() || trim(r.plain).size() * (trim(r.plain).size() < 200 ? 2 : 4) < from_html.size());
    if (use_html) {
        m.text = std::move(from_html);
        m.links = std::move(links);
    } else {
        m.text = r.flowed ? unflowed(r.plain, r.del_sp) : r.plain;
        while (!m.text.empty() && (m.text.back() == '\n' || m.text.back() == ' ')) m.text.pop_back();
        findLinks(m.text, m.links);
    }
    return m;
}

// ── A web page as text ──────────────────────────────────────────────────────

namespace {

struct Entity { const char* name; uint32_t c; };
constexpr Entity kEntities[] = {
    {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", 0xA0}, {"copy", 0xA9}, {"reg", 0xAE}, {"trade", 0x2122},
    {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"ldquo", 0x201C}, {"rdquo", 0x201D}, {"bull", 0x2022},
    {"middot", 0xB7}, {"laquo", 0xAB}, {"raquo", 0xBB}, {"euro", 0x20AC}, {"pound", 0xA3}, {"yen", 0xA5}, {"cent", 0xA2}, {"sect", 0xA7}, {"deg", 0xB0},
    {"times", 0xD7}, {"divide", 0xF7}, {"plusmn", 0xB1}, {"larr", 0x2190}, {"uarr", 0x2191}, {"rarr", 0x2192}, {"darr", 0x2193}, {"check", 0x2713},
    {"zwnj", 0x200C}, {"zwj", 0x200D}, {"shy", 0xAD}, {"ensp", 0x2002}, {"emsp", 0x2003}, {"thinsp", 0x2009}, {"iexcl", 0xA1}, {"iquest", 0xBF},
    {"agrave", 0xE0}, {"aacute", 0xE1}, {"acirc", 0xE2}, {"atilde", 0xE3}, {"auml", 0xE4}, {"aring", 0xE5}, {"aelig", 0xE6}, {"ccedil", 0xE7},
    {"egrave", 0xE8}, {"eacute", 0xE9}, {"ecirc", 0xEA}, {"euml", 0xEB}, {"iacute", 0xED}, {"icirc", 0xEE}, {"iuml", 0xEF}, {"ntilde", 0xF1},
    {"oacute", 0xF3}, {"ocirc", 0xF4}, {"ouml", 0xF6}, {"oslash", 0xF8}, {"uacute", 0xFA}, {"ucirc", 0xFB}, {"uuml", 0xFC}, {"szlig", 0xDF},
    {"Auml", 0xC4}, {"Aring", 0xC5}, {"Eacute", 0xC9}, {"Ouml", 0xD6}, {"Oslash", 0xD8}, {"Uuml", 0xDC},
};

std::string withEntities(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        size_t k = i + 1;
        uint32_t c = 0;
        if (k < s.size() && s[k] == '#') {
            const bool hex = ++k < s.size() && (s[k] | 32) == 'x';
            k += hex;
            const size_t from = k;
            while (k < s.size() && k - from < 8 && (hex ? hexOf(s[k]) >= 0 : s[k] >= '0' && s[k] <= '9')) c = c * (hex ? 16 : 10) + static_cast<uint32_t>(hexOf(s[k++]));
            if (k == from || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) c = 0;
            if (c >= 0x80 && c < 0xA0) c = 0x2022;           // (Windows' own: mostly dots)
        } else {
            while (k < s.size() && k - i < 10 && std::isalnum(static_cast<unsigned char>(s[k]))) ++k;
            for (const Entity& e : kEntities) if (s.substr(i + 1, k - i - 1) == e.name) c = e.c;
        }
        if (!c) { out += '&'; continue; }
        put(out, c);
        i = k < s.size() && s[k] == ';' ? k : k - 1;
    }
    return out;
}

// The text being made: one space between words, at most one empty line.
struct Text {
    std::string out;
    int  breaks = 0;       // line ends owed before the next word
    bool space = false;
    int  quotes = 0;       // how many blockquotes deep
    bool started = false, pre = false;

    void line(int n) { breaks = std::max(breaks, n); space = false; }
    void begin() {
        if (breaks && started) {
            for (int i = 0; i < breaks; ++i) {
                while (!out.empty() && out.back() == ' ') out.pop_back();
                out += '\n';
            }
            for (int i = 0; i < quotes; ++i) out += "> ";
        } else if (space && started && !out.empty() && out.back() != ' ' && out.back() != '\n') out += ' ';
        else if (!started) for (int i = 0; i < quotes; ++i) out += "> ";
        breaks = 0;
        space = false;
        started = true;
    }
    void words(const std::string& s) {
        for (size_t i = 0; i < s.size();) {
            const size_t at = i;
            const uint32_t c = take(s, i);
            if (c == kBad) continue;
            // Nothing to see: what newsletters fill their previews with.
            if (c == 0x200B || c == 0x200C || c == 0xFEFF || c == 0xAD || c == 0x34F || c == 0x2060 || (c >= 0x200E && c <= 0x200F) || (c >= 0x202A && c <= 0x202E)) continue;
            if (pre && c == '\n') { line(std::min(breaks + 1, 2)); continue; }
            if (pre && (c == ' ' || c == '\t')) { if (breaks || !started) begin(); out += ' '; continue; }
            if (c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == 0xA0 || (c >= 0x2000 && c <= 0x200A)) { space = true; continue; }
            if (c < 0x20) continue;
            begin();
            out.append(s, at, i - at);
        }
    }
};

}  // namespace

std::string textOfHtml(std::string_view html, std::vector<Link>& links) {
    Text t;
    std::string url;                       // of the <a> we're in
    size_t link_at = std::string::npos;
    std::string hidden;                    // the element nothing is shown of, and how deep in others of it
    int hidden_depth = 0;
    const auto endLink = [&] {
        if (link_at != std::string::npos && !url.empty() && t.out.size() > link_at) {
            size_t b = link_at;
            while (b < t.out.size() && (t.out[b] == ' ' || t.out[b] == '\n' || t.out[b] == '>')) ++b;
            if (b < t.out.size()) links.push_back({b, t.out.size(), url});
        }
        link_at = std::string::npos;
        url.clear();
    };
    for (size_t i = 0; i < html.size();) {
        if (html[i] != '<') {
            size_t end = html.find('<', i);
            if (end == std::string_view::npos) end = html.size();
            if (hidden.empty()) t.words(withEntities(html.substr(i, end - i)));
            i = end;
            continue;
        }
        if (html.substr(i).starts_with("<!--")) {
            const size_t end = html.find("-->", i + 4);
            i = end == std::string_view::npos ? html.size() : end + 3;
            continue;
        }
        const bool closes = i + 1 < html.size() && html[i + 1] == '/';
        size_t k = i + 1 + closes;
        if (k >= html.size() || !(std::isalpha(static_cast<unsigned char>(html[k])) || html[k] == '!' || html[k] == '?')) {
            if (hidden.empty()) t.words("<");
            ++i;
            continue;
        }
        const size_t name_at = k;
        while (k < html.size() && !std::isspace(static_cast<unsigned char>(html[k])) && html[k] != '>' && html[k] != '/') ++k;
        const std::string name = lower(html.substr(name_at, std::min<size_t>(k - name_at, 32)));
        std::map<std::string, std::string> attrs;
        while (k < html.size() && html[k] != '>') {
            if (std::isspace(static_cast<unsigned char>(html[k])) || html[k] == '/') { ++k; continue; }
            const size_t a = k;
            while (k < html.size() && !std::isspace(static_cast<unsigned char>(html[k])) && html[k] != '=' && html[k] != '>' && html[k] != '/') ++k;
            if (k == a) { ++k; continue; }
            const std::string key = lower(html.substr(a, k - a));
            while (k < html.size() && std::isspace(static_cast<unsigned char>(html[k]))) ++k;
            if (k >= html.size() || html[k] != '=') { attrs.try_emplace(key); continue; }
            ++k;
            while (k < html.size() && std::isspace(static_cast<unsigned char>(html[k]))) ++k;
            size_t v = k;
            if (k < html.size() && (html[k] == '"' || html[k] == '\'')) {
                const char q = html[k];
                v = k + 1;
                k = std::min(html.find(q, v), html.size());
                attrs.try_emplace(key, withEntities(html.substr(v, k - v)));
                if (k < html.size()) ++k;
            } else {
                while (k < html.size() && !std::isspace(static_cast<unsigned char>(html[k])) && html[k] != '>') ++k;
                attrs.try_emplace(key, withEntities(html.substr(v, k - v)));
            }
        }
        i = std::min(k + 1, html.size());

        if (!hidden.empty()) {
            if (name == hidden) hidden_depth += closes ? -1 : 1;
            if (hidden_depth <= 0) hidden.clear();
            if (hidden != "head" || name != "body") continue;
            hidden.clear();                                  // (the head's end may be left out)
        }
        static constexpr const char* kEmpty[] = {"img", "br", "hr", "input", "meta", "link", "area", "col", "wbr", "source", "base"};
        const bool empty = std::any_of(std::begin(kEmpty), std::end(kEmpty), [&](const char* e) { return name == e; });
        if (!closes && !empty) {
            std::string style = lower(attrs["style"]);
            std::erase_if(style, [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; });
            if (name == "style" || name == "script" || name == "head" || name == "title" || name == "noscript" || name == "template" || name == "select" || name == "svg" ||
                style.find("display:none") != std::string::npos || style.find("visibility:hidden") != std::string::npos || attrs.contains("hidden")) {
                if (name == "script" || name == "style" || name == "title") {     // (only its own end ends it)
                    const std::string end = "</" + name;
                    while (i < html.size() && lower(html.substr(i, end.size())) != end) ++i;
                    continue;
                }
                hidden = name;
                hidden_depth = 1;
                continue;
            }
        }
        if (name == "br") { t.line(t.breaks + 1 > 2 ? 2 : t.breaks + 1); continue; }
        if (name == "hr") { t.line(1); t.begin(); t.out += "———"; t.line(1); continue; }
        if (name == "a") {
            endLink();
            if (closes) continue;
            const std::string to = trim(attrs["href"]), l = lower(to.substr(0, 8));
            if (!l.starts_with("http://") && !l.starts_with("https://") && !l.starts_with("mailto:")) continue;
            url = to;
            std::erase_if(url, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
            link_at = t.out.size();
            continue;
        }
        if (name == "img") {
            const std::string alt = trim(attrs["alt"]);
            if (!alt.empty() && attrs["width"] != "1" && attrs["height"] != "1") { t.space = true; t.words(alt); t.space = true; }
            continue;
        }
        if (name == "blockquote") { t.line(1); t.quotes = std::clamp(t.quotes + (closes ? -1 : 1), 0, 10); continue; }
        if (name == "pre") { t.line(1); t.pre = !closes; continue; }
        if (name == "li") { t.line(1); if (!closes) { t.begin(); t.out += "• "; } continue; }
        if (name == "td" || name == "th") { t.space = true; continue; }
        if (name == "p" || (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6') || name == "ul" || name == "ol" || name == "dl") { t.line(2); continue; }
        static constexpr const char* kLines[] = {"div", "tr", "table", "section", "article", "header", "footer", "center", "address", "dt", "dd", "form", "main", "nav", "fieldset", "figure", "figcaption", "body", "html", "tbody", "thead"};
        if (std::any_of(std::begin(kLines), std::end(kLines), [&](const char* b) { return name == b; })) t.line(1);
    }
    endLink();
    while (!t.out.empty() && (t.out.back() == '\n' || t.out.back() == ' ')) t.out.pop_back();
    std::erase_if(links, [&](Link& l) { l.end = std::min(l.end, t.out.size()); return l.begin >= l.end; });
    const auto first = [](const Link& a, const Link& b) { return a.begin < b.begin; };
    std::sort(links.begin(), links.end(), first);
    // Addresses just written out are links as well, where there's none yet. (Both in order,
    // so each is looked at once: every one with every other took seconds in a long list.)
    std::vector<Link> bare;
    findLinks(t.out, bare);
    const size_t marked = links.size();
    size_t at = 0, taken = 0;                                // the links before `at` end by `taken`
    for (Link& b : bare) {
        for (; at < marked && links[at].begin < b.end; ++at) taken = std::max(taken, links[at].end);
        if (taken <= b.begin) links.push_back(std::move(b));
    }
    std::sort(links.begin(), links.end(), first);
    return t.out;
}

// ── Writing ─────────────────────────────────────────────────────────────────

namespace {

std::string oneLine(std::string s) {
    for (char& c : s) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) c = ' ';
    return s;
}
bool ascii(std::string_view s) {
    return std::none_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; });
}
// Encoded words of at most 75 characters, each of whole letters.
std::string encoded(const std::string& s) {
    std::string out;
    for (size_t at = 0; at < s.size();) {
        size_t n = std::min<size_t>(42, s.size() - at);
        while (n > 1 && at + n < s.size() && (static_cast<unsigned char>(s[at + n]) & 0xC0) == 0x80) --n;
        out += (out.empty() ? "=?UTF-8?B?" : "\r\n =?UTF-8?B?") + base64(std::string_view(s).substr(at, n), false) + "?=";
        at += n;
    }
    return out;
}
std::string header(const std::string& text) {
    const std::string s = oneLine(validUtf8(text));
    return ascii(s) && s.size() < 900 && s.find("=?") == std::string::npos ? s : encoded(s);
}
std::string header(const std::vector<Address>& list) {
    std::string out;
    for (const Address& a : list) {
        if (!out.empty()) out += ",\r\n ";
        Address one{oneLine(validUtf8(a.name)), oneLine(a.email)};
        out += ascii(one.name) ? one.text() : encoded(one.name) + " <" + one.email + ">";
    }
    return out;
}
std::string crlf(const std::string& s) {
    std::string out;
    out.reserve(s.size() + s.size() / 40);
    for (const char c : s) {
        if (c == '\r') continue;
        if (c == '\n') out += '\r';
        out += c;
    }
    return out;
}
std::string random() {
    char b[40];
    std::snprintf(b, sizeof(b), "%08x%08x%08x", ::arc4random(), ::arc4random(), ::arc4random());
    return b;
}

}  // namespace

std::string newId(const std::string& email) {
    const auto at = email.rfind('@');
    std::string host = at == std::string::npos ? "localhost" : email.substr(at + 1);
    std::erase_if(host, [](char c) { return !std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-'; });
    return "<" + random() + "@" + (host.empty() ? "localhost" : host) + ">";
}

std::string typeOf(const std::string& name) {
    const auto dot = name.rfind('.');
    const std::string end = dot == std::string::npos ? "" : lower(name.substr(dot + 1));
    static constexpr std::pair<const char*, const char*> k[] = {
        {"txt", "text/plain"}, {"png", "image/png"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"gif", "image/gif"}, {"webp", "image/webp"}, {"svg", "image/svg+xml"},
        {"pdf", "application/pdf"}, {"zip", "application/zip"}, {"mp3", "audio/mpeg"}, {"mp4", "video/mp4"}, {"html", "text/html"}, {"csv", "text/csv"},
        {"ics", "text/calendar"}, {"vcf", "text/vcard"}, {"eml", "message/rfc822"},
        {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"}, {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"}};
    for (const auto& [e, t] : k) if (end == e) return t;
    return "application/octet-stream";
}

std::string write(const Outgoing& m, std::time_t now, const std::string& id) {
    std::tm t{};
    ::localtime_r(&now, &t);
    static constexpr const char* kDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const long zone = std::labs(t.tm_gmtoff) / 60;
    char date[64];
    std::snprintf(date, sizeof(date), "%s, %d %s %d %02d:%02d:%02d %c%02ld%02ld", kDays[t.tm_wday], t.tm_mday, kMonths[t.tm_mon], t.tm_year + 1900,
                  t.tm_hour, t.tm_min, t.tm_sec, t.tm_gmtoff < 0 ? '-' : '+', zone / 60, zone % 60);
    std::string out = "Date: " + std::string(date) + "\r\nFrom: " + header(std::vector<Address>{m.from}) + "\r\n";
    if (!m.to.empty()) out += "To: " + header(m.to) + "\r\n";
    if (!m.cc.empty()) out += "Cc: " + header(m.cc) + "\r\n";
    out += "Subject: " + header(m.subject) + "\r\nMessage-ID: " + id + "\r\n";
    if (!m.in_reply_to.empty()) out += "In-Reply-To: " + oneLine(m.in_reply_to) + "\r\n";
    if (!m.references.empty()) {
        std::string refs;                                     // one to a line; long talks only their ends
        std::vector<std::string> ids;
        for (size_t at = 0; (at = m.references.find('<', at)) != std::string::npos;) {
            const size_t end = m.references.find('>', at);
            if (end == std::string::npos) break;
            ids.push_back(oneLine(m.references.substr(at, end + 1 - at)));
            at = end + 1;
        }
        if (ids.size() > 20) ids.erase(ids.begin() + 1, ids.end() - 19);
        for (const auto& i : ids) refs += (refs.empty() ? "" : "\r\n ") + i;
        if (!refs.empty()) out += "References: " + refs + "\r\n";
    }
    out += "MIME-Version: 1.0\r\n";

    const std::string body = crlf(validUtf8(m.body)) + "\r\n";
    bool simple = ascii(body);
    for (size_t at = 0; simple && at < body.size();) {
        const size_t nl = body.find('\n', at);
        simple = nl - at < 900 && body.compare(at, 5, "From ") != 0;
        at = nl + 1;
    }
    const std::string text = "Content-Type: text/plain; charset=utf-8\r\nContent-Transfer-Encoding: " + std::string(simple ? "7bit" : "base64") + "\r\n\r\n" +
                             (simple ? body : base64(body, true) + "\r\n");
    if (m.files.empty()) return out + text;

    const std::string mark = "=_" + random();
    out += "Content-Type: multipart/mixed; boundary=\"" + mark + "\"\r\n\r\n--" + mark + "\r\n" + text;
    for (const File& f : m.files) {
        std::string name = oneLine(validUtf8(f.name)), old, coded;
        for (const char c : name) {
            const bool plain = std::isalnum(static_cast<unsigned char>(c)) || std::strchr(".-_", c);
            char b[4];
            std::snprintf(b, sizeof(b), "%%%02X", static_cast<unsigned char>(c));
            coded += plain ? std::string(1, c) : b;
            old += c == '"' || c == '\\' || static_cast<unsigned char>(c) >= 0x80 ? '_' : c;
        }
        out += "--" + mark + "\r\nContent-Type: " + (f.type.empty() || f.type.starts_with("message/") ? "application/octet-stream" : oneLine(f.type)) +
               "\r\nContent-Transfer-Encoding: base64\r\nContent-Disposition: attachment; filename=\"" + old + "\"";
        if (!ascii(name)) out += ";\r\n filename*=UTF-8''" + coded;
        out += "\r\n\r\n" + base64(f.data, true) + "\r\n";
    }
    return out + "--" + mark + "--\r\n";
}

// ── Folder names ────────────────────────────────────────────────────────────

std::string fromModifiedUtf7(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        const size_t end = s.find('-', i);
        if (end == std::string::npos) { out += s.substr(i); break; }
        if (end == i + 1) { out += '&'; i = end; continue; }
        std::string b = s.substr(i + 1, end - i - 1);
        std::replace(b.begin(), b.end(), ',', '/');
        const std::string u = unbase64(b);
        for (size_t k = 0; k + 1 < u.size(); k += 2) {
            uint32_t c = static_cast<uint32_t>(static_cast<unsigned char>(u[k])) << 8 | static_cast<unsigned char>(u[k + 1]);
            if (c >= 0xD800 && c < 0xDC00 && k + 3 < u.size()) {
                const uint32_t low = static_cast<uint32_t>(static_cast<unsigned char>(u[k + 2])) << 8 | static_cast<unsigned char>(u[k + 3]);
                if (low >= 0xDC00 && low < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00); k += 2; }
            }
            if (c >= 0x20 && !(c >= 0xD800 && c < 0xE000)) put(out, c);
        }
        i = end;
    }
    return validUtf8(out);
}

std::string toModifiedUtf7(const std::string& s) {
    std::string out, run;
    const auto flush = [&] {
        if (run.empty()) return;
        std::string b = base64(run, false);
        std::replace(b.begin(), b.end(), '/', ',');
        std::erase(b, '=');
        out += "&" + b + "-";
        run.clear();
    };
    for (size_t i = 0; i < s.size();) {
        const uint32_t c = take(s, i);
        if (c == kBad) continue;
        if (c >= 0x20 && c < 0x7F) { flush(); out += c == '&' ? "&-" : std::string(1, static_cast<char>(c)); continue; }
        const auto unit = [&](uint32_t u) { run += static_cast<char>(u >> 8); run += static_cast<char>(u & 0xFF); };
        if (c >= 0x10000) { unit(0xD800 + ((c - 0x10000) >> 10)); unit(0xDC00 + ((c - 0x10000) & 0x3FF)); }
        else unit(c);
    }
    flush();
    return out;
}

static bool begins(const std::string& subject, std::initializer_list<std::string_view> words) {
    for (const std::string_view w : words) {
        if (subject.size() < w.size() || !std::equal(w.begin(), w.end(), subject.begin(), [](char a, char b) { return a == (b >= 'A' && b <= 'Z' ? b + 32 : b); })) continue;
        const size_t at = subject.find_first_not_of(' ', w.size());
        if (at != std::string::npos && subject[at] == ':') return true;
    }
    return false;
}
std::string replySubject(const std::string& subject) { return begins(subject, {"re", "회신", "답장"}) ? subject : "Re: " + subject; }
std::string forwardSubject(const std::string& subject) { return begins(subject, {"fwd", "fw", "전달"}) ? subject : "Fwd: " + subject; }

}  // namespace mail
