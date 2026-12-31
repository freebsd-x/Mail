#include "../src/mime.h"
#include <gtest/gtest.h>
#include <chrono>
using namespace mail;

static std::string html(const char* h) { std::vector<Link> l; return textOfHtml(h, l); }

TEST(Mime, Headers) {
    EXPECT_EQ(decodeHeader("=?utf-8?B?7JWI64WV?= Hello"), "안녕 Hello");
    EXPECT_EQ(decodeHeader("=?EUC-KR?B?vsiz5w==?= =?euc-kr?Q?=BE=C8?="), "안녕안");
    EXPECT_EQ(decodeHeader("=?utf-8?B?7JU=?=\r\n =?utf-8?B?iOuFlQ==?="), "안녕");      // a letter cut in two
    EXPECT_EQ(decodeHeader("\xbe\xc8\xb3\xe7"), "안녕");                                   // raw, as old senders did
    EXPECT_EQ(decodeHeader("a =? b"), "a =? b");
    EXPECT_EQ(decodeHeader("=?utf-8?Q?a=0D=0AB?="), "aB");
}

TEST(Mime, Addresses) {
    const auto a = addresses("\"Kim, Ann\" <ann@x.org>, bob@x.org (Bob); =?utf-8?B?7JWI64WV?= <c@x.org>, nobody");
    ASSERT_EQ(a.size(), 3u);
    EXPECT_EQ(a[0], (Address{"Kim, Ann", "ann@x.org"}));
    EXPECT_EQ(a[0].text(), "\"Kim, Ann\" <ann@x.org>");
    EXPECT_EQ(a[1], (Address{"", "bob@x.org"}));
    EXPECT_EQ(a[2].name, "안녕");
    EXPECT_EQ(addresses(text(a)), a);
    EXPECT_EQ(addresses("Friends: a@x, b@x;").size(), 2u);
    EXPECT_FALSE(plausible({"", "a b@x"}));
    EXPECT_FALSE(plausible({"", "@x"}));
    EXPECT_FALSE(plausible({"", "a@x>\r\nRCPT TO:<b@x"}));
}

TEST(Mime, Dates) {
    EXPECT_EQ(dateOf("Thu, 5 Nov 2026 01:00:00 +0900"), 1793808000);
    EXPECT_EQ(dateOf("Wed, 4 Nov 2026 08:00:00 -0800 (PST)"), 1793808000);
    EXPECT_EQ(dateOf("Wed, 4 Nov 2026 08:00:00 -0800 (GMT-08:00)"), 1793808000);
    EXPECT_EQ(dateOf("Thu, 5 Nov 2026 01:00:00 +0900 (not GMT-9)"), 1793808000);
    EXPECT_EQ(dateOf("4 Nov 2026 16:00 GMT"), 1793808000);
    EXPECT_EQ(dateOf("Wed, 04 Nov 26 16:00:00 UT"), 1793808000);
    EXPECT_EQ(dateOf("yesterday"), 0);
    EXPECT_EQ(dateOf(""), 0);
}

TEST(Mime, PartsAndFiles) {
    const auto m = read("From: a@x\r\nContent-Type: multipart/mixed; boundary=\"b1\"\r\n\r\nignored\r\n--b1\r\n"
        "Content-Type: multipart/alternative; boundary=b2\r\n\r\n--b2\r\nContent-Type: text/plain; charset=euc-kr\r\nContent-Transfer-Encoding: base64\r\n\r\nvsiz5w==\r\n"
        "--b2\r\nContent-Type: text/html\r\n\r\n<b>x</b>\r\n--b2--\r\n"
        "--b1\r\nContent-Type: application/pdf; name=\"old.pdf\"\r\nContent-Disposition: attachment;\r\n filename*0*=utf-8''%EC%95%88;\r\n filename*1*=%EB%85%95.pdf\r\nContent-Transfer-Encoding: base64\r\n\r\nJVBERg==\r\n"
        "--b1\r\nContent-Type: application/x-thing; name=\"../../.profile\"\r\n\r\nhi\r\n--b1--\r\nafter");
    EXPECT_EQ(m.text, "안녕");
    ASSERT_EQ(m.files.size(), 2u);
    EXPECT_EQ(m.files[0].name, "안녕.pdf");
    EXPECT_EQ(m.files[0].data, "%PDF");
    EXPECT_EQ(m.files[1].name, "profile");
    EXPECT_EQ(m.files[1].data, "hi");
}

TEST(Mime, PlainText) {
    auto m = read("Content-Type: text/plain; format=flowed\n\none \ntwo\n> q\nsee https://x.org/a(b). (http://y.org/)\n");
    EXPECT_EQ(m.text, "one two\n> q\nsee https://x.org/a(b). (http://y.org/)");
    ASSERT_EQ(m.links.size(), 2u);
    EXPECT_EQ(m.links[0].url, "https://x.org/a(b)");
    EXPECT_EQ(m.links[1].url, "http://y.org/");
    EXPECT_EQ(read("Content-Transfer-Encoding: quoted-printable\n\na=3Db =\nc =C3=A9").text, "a=b c é");
    EXPECT_EQ(read("").text, "");
    EXPECT_EQ(read("no headers here").text, "no headers here");
}

TEST(Mime, WebPages) {
    EXPECT_EQ(html("<html><head><title>t</title><style>p{}</style></head><body><p>One  two</p><p>Three&nbsp;&amp; four&#8217;s</p>"), "One two\n\nThree & four’s");
    EXPECT_EQ(html("<ul><li>a<li>b</ul>c<br>d<br><br><br><br>e"), "• a\n• b\n\nc\nd\n\ne");
    EXPECT_EQ(html("<div style='display: none'>secret<div>x</div></div>seen"), "seen");
    EXPECT_EQ(html("<script>if (a</b>c) {}</script>1 < 2 <blockquote>q<br>r</blockquote>s"), "1 < 2\n> q\n> r\ns");
    EXPECT_EQ(html("<table><tr><td>a</td><td>b</td></tr><tr><td>c</table>"), "a b\nc");
    EXPECT_EQ(html("<img src='https://t/x.gif' width=1 height=1 alt=track><img alt='Our shop'>"), "Our shop");
    EXPECT_EQ(html("<!-- <p>no</p> --><"), "<");
    EXPECT_EQ(html("<style>"), "");
    std::vector<Link> l;
    const std::string t = textOfHtml("Go <a href=\"https://evil.example/?a=1&amp;b=2\"> https://bank.example </a> or <a href='javascript:x()'>this</a> <a href='mailto:a@x'><b>mail</b></a>", l);
    EXPECT_EQ(t, "Go https://bank.example or this mail");
    ASSERT_EQ(l.size(), 2u);
    EXPECT_EQ(l[0].url, "https://evil.example/?a=1&b=2");
    EXPECT_EQ(t.substr(l[0].begin, l[0].end - l[0].begin), "https://bank.example");
    EXPECT_EQ(t.substr(l[1].begin, l[1].end - l[1].begin), "mail");
}

TEST(Mime, TheOneThatSaysMore) {
    const std::string body = "Content-Type: multipart/alternative; boundary=b\n\n--b\n\nSee the web version.\n--b\nContent-Type: text/html\n\n<p>" + std::string(500, 'x') + "</p>\n--b--\n";
    EXPECT_EQ(read(body).text, std::string(500, 'x'));
}

TEST(Mime, WrittenAndReadBack) {
    Outgoing o;
    o.from = {"차 정", "me@example.com"};
    o.to = {{"Kim, Ann", "ann@x.org"}, {"", "bob@x.org"}};
    o.cc = {{"안녕", "c@x.org"}};
    o.subject = "아주 긴 제목이 여러 줄에 걸쳐 나누어지는지 봅니다, 글자가 깨지지 않고\r\nBcc: evil@x";
    o.body = "안녕하세요\n.\nFrom here\n";
    o.in_reply_to = "<1@x>";
    o.references = "<0@x> <1@x>";
    o.files = {{"사진.png", "image/png", std::string("\0\1\2\xff", 4)}, {"a\"b.txt", "", ""}};
    const std::string raw = write(o, 1793808000, newId("me@example.com"));
    for (size_t at = 0; at < raw.size();) {
        const size_t nl = raw.find("\r\n", at);
        ASSERT_NE(nl, std::string::npos);
        EXPECT_LT(nl - at, 998u);
        for (size_t i = at; i < nl; ++i) EXPECT_GE(static_cast<signed char>(raw[i]), 0);      // nothing 8-bit on the way
        at = nl + 2;
    }
    const Message m = read(raw);
    EXPECT_EQ(m.headers.get("bcc"), "");
    EXPECT_EQ(decodeHeader(m.headers.get("subject")), "아주 긴 제목이 여러 줄에 걸쳐 나누어지는지 봅니다, 글자가 깨지지 않고  Bcc: evil@x");
    EXPECT_EQ(addresses(m.headers.get("from"))[0], o.from);
    EXPECT_EQ(addresses(m.headers.get("to")), o.to);
    EXPECT_EQ(addresses(m.headers.get("cc")), o.cc);
    EXPECT_EQ(dateOf(m.headers.get("date")), 1793808000);
    EXPECT_EQ(m.text, "안녕하세요\n.\nFrom here");
    ASSERT_EQ(m.files.size(), 2u);
    EXPECT_EQ(m.files[0].name, "사진.png");
    EXPECT_EQ(m.files[0].data, o.files[0].data);
    EXPECT_EQ(m.files[1].name, "a_b.txt");
    EXPECT_NE(newId("a@x"), newId("a@x"));
}

TEST(Mime, AsOtherProgramsSendIt) {
    EXPECT_EQ(dateOf("Wed, 4 Nov 2026 08:00:00 -0800 (GMT-08:00)"), 1793808000);     // (was 16 hours off)
    EXPECT_EQ(dateOf("Thu, 5 Nov 2026 01:00:00 +0900 (GMT+09:00)"), 1793808000);
    EXPECT_EQ(dateOf("4-Nov-2026 16:00:00 +0000"), 1793808000);
    // A head that isn't ended hides nothing after it.
    EXPECT_EQ(html("<html><head><title>x</title><style>p{}</style><body><p>Hello</body></html>"), "Hello");
    EXPECT_EQ(html("<head><meta charset=utf-8><title>x</title></head><body>Hello"), "Hello");
    EXPECT_EQ(html("<div style='display:none'><body>no</div>yes"), "yes");
    // Korean right after an address isn't of it; a page's own name is.
    const auto link = [](const char* text) { const auto m = read(std::string("Content-Type: text/plain; charset=utf-8\r\n\r\n") + text); return m.links.empty() ? "" : m.links[0].url; };
    EXPECT_EQ(link("https://example.com입니다"), "https://example.com");
    EXPECT_EQ(link("https://example.com/a?b=1"), "https://example.com/a?b=1");
    EXPECT_EQ(link("https://example.com/위키"), "https://example.com/위키");
    EXPECT_EQ(link("https://한글.한국/a"), "https://한글.한국/a");
    for (const char* set : {"ksc5601", "MS949", "ks_c_5601"}) EXPECT_EQ(toUtf8("\xbe\xc8\xb3\xe7", set), "안녕") << set;
}

TEST(Mime, FolderNames) {
    EXPECT_EQ(fromModifiedUtf7("[Gmail]/&yATMtLz0rQDVaA-"), "[Gmail]/전체보관함");
    EXPECT_EQ(toModifiedUtf7("[Gmail]/전체보관함"), "[Gmail]/&yATMtLz0rQDVaA-");
    EXPECT_EQ(fromModifiedUtf7(toModifiedUtf7("A&B 😀 x")), "A&B 😀 x");
    EXPECT_EQ(fromModifiedUtf7("&broken"), "&broken");
}

TEST(Mime, MadeToHurt) {
    std::string deep;
    for (int i = 0; i < 200; ++i) deep += "Content-Type: multipart/mixed; boundary=b\n\n--b\n";
    (void)read(deep);
    std::string many = "Content-Type: multipart/mixed; boundary=b\n\n";
    for (int i = 0; i < 5000; ++i) many += "--b\n\nx\n";
    (void)read(many);
    std::string junk;
    uint32_t r = 1;
    for (int round = 0; round < 3000; ++round) {            // bytes, and bits of markup, in any order
        static const char* kBits[] = {"<a href=", "\"", "'", ">", "</a>", "&#x", "&amp", ";", "=?utf-8?B?", "?=", "=?euc-kr?q?", "\r\n", "\n\n", "--b", "Content-Type: multipart/x; boundary=b", "<!--", "=", "http://", "\xbe", "\xff", "<style", "(", "<", ",", "*0*=", "%e", "Content-Transfer-Encoding: quoted-printable"};
        junk.clear();
        for (int i = 0; i < 40; ++i) { r = r * 1103515245 + 12345; junk += kBits[(r >> 16) % (sizeof(kBits) / sizeof(*kBits))]; }
        const Message m = read(junk);
        EXPECT_EQ(m.text, validUtf8(m.text));
        for (const Link& l : m.links) { EXPECT_LT(l.begin, l.end); EXPECT_LE(l.end, m.text.size()); }
        (void)html(junk.c_str());
        (void)addresses(junk);
        (void)decodeHeader(junk);
        (void)dateOf(junk);
        (void)fromModifiedUtf7(junk);
    }
}

// One written to stop the app: very many addresses, or one with a long row of brackets.
TEST(Mime, ManyLinksTakeNoTime) {
    std::string many;
    for (int i = 0; i < 80000; ++i) many += "https://a.b/ ";
    std::vector<Link> links;
    const auto from = std::chrono::steady_clock::now();
    textOfHtml(many, links);
    EXPECT_EQ(links.size(), 80000u);
    const Message m = read("Subject: x\r\n\r\nhttps://a.b/" + std::string(900000, ')'));
    ASSERT_EQ(m.links.size(), 1u);
    EXPECT_EQ(m.links[0].url, "https://a.b/");
    EXPECT_LT(std::chrono::steady_clock::now() - from, std::chrono::seconds(4));
}

// One inside a marked link isn't a second one; those around it are.
TEST(Mime, AnAddressInALinkIsOne) {
    std::vector<Link> links;
    textOfHtml("https://a.b/1 <a href=\"https://c.d/\">see https://e.f/2 now</a> https://g.h/3", links);
    ASSERT_EQ(links.size(), 3u);
    EXPECT_EQ(links[0].url, "https://a.b/1");
    EXPECT_EQ(links[1].url, "https://c.d/");
    EXPECT_EQ(links[2].url, "https://g.h/3");
}

TEST(Mime, SubjectsOfAnswers) {
    EXPECT_EQ(replySubject("Lunch"), "Re: Lunch");
    for (const char* s : {"Re: Lunch", "RE: Lunch", "re : Lunch", "회신: 점심"}) EXPECT_EQ(replySubject(s), s);
    EXPECT_EQ(replySubject("Fwd: Lunch"), "Re: Fwd: Lunch");
    EXPECT_EQ(replySubject("Report: 3"), "Re: Report: 3");
    for (const char* s : {"Fwd: Lunch", "FW: Lunch", "Fw : Lunch", "전달: 점심"}) EXPECT_EQ(forwardSubject(s), s);
    EXPECT_EQ(forwardSubject("Re: Lunch"), "Fwd: Re: Lunch");
    EXPECT_EQ(forwardSubject(""), "Fwd: ");
}
