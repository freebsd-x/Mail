#include "../src/imap.h"
#include "../src/mime.h"
#include <deque>
#include <gtest/gtest.h>
using namespace mail;

// A server that says what it was told to, in pieces of a few bytes; %T is the tag.
struct Script : Wire {
    std::deque<std::pair<std::string, std::string>> steps;      // what must come; what's answered
    std::string pending, tag, sent;
    size_t piece = 7;
    bool send(std::string_view bytes) override {
        sent += bytes;
        if (steps.empty()) return false;
        std::string want = steps.front().first, got(bytes);
        if (want.starts_with("%T ")) { tag = got.substr(0, got.find(' ')); want = tag + want.substr(2); }
        EXPECT_EQ(got, want + "\r\n");
        std::string answer = steps.front().second;
        for (size_t at; (at = answer.find("%T")) != std::string::npos;) answer.replace(at, 2, tag);
        pending += answer;
        steps.pop_front();
        return true;
    }
    std::string receive() override {
        std::string out = pending.substr(0, piece);
        pending.erase(0, out.size());
        return out;
    }
};

TEST(Imap, FoldersWithTheirUses) {
    Script s;
    Imap i(s);
    s.steps = {{"%T CAPABILITY", "* CAPABILITY IMAP4rev1 MOVE\r\n%T OK\r\n"},
               {"%T LIST \"\" \"*\"", "* LIST (\\HasChildren \\Noselect) \"/\" \"[Gmail]\"\r\n* LIST (\\Trash) \"/\" \"[Gmail]/&1zTJwNG1-\"\r\n* LIST () \"/\" Trash\r\n"
                "* LIST () \"/\" {4}\r\nA \"b\r\n* LIST () \"/\" {3}\r\n{5}\r\n* LIST () \"/\" INBOX\r\n* LIST () \"/\" \"Sent Messages\"\r\n%T OK done\r\n"}};
    ASSERT_TRUE(i.begin());
    std::vector<Folder> f;
    ASSERT_TRUE(i.folders(f));
    std::string got;
    for (const auto& x : f) got += x.shown + ":" + std::to_string(static_cast<int>(x.is)) + (x.opens ? "" : "!") + " ";
    EXPECT_EQ(got, "INBOX:1 Sent Messages:2 [Gmail]/휴지통:4 A \"b:0 Trash:0 [Gmail]:0! {5}:0 ");
}

TEST(Imap, MessagesWithLiterals) {
    for (const size_t piece : {1u, 7u, 4096u}) {
        Script s;
        s.piece = piece;
        Imap i(s);
        s.steps = {{"%T SELECT \"INBOX\"", "* 3 EXISTS\r\n* OK [UIDVALIDITY 77] (x\r\n%T OK [READ-WRITE] ok\r\n"},
                   {"%T UID SEARCH UNDELETED", "* SEARCH 9 4\r\n* SEARCH 5\r\n%T OK\r\n"},
                   {"%T UID FETCH 4:5,9 (UID FLAGS BODYSTRUCTURE BODY.PEEK[HEADER.FIELDS (DATE FROM TO CC REPLY-TO SUBJECT MESSAGE-ID REFERENCES)])",
                    "* 1 FETCH (UID 4 FLAGS (\\Seen \\Answered) BODYSTRUCTURE ((\"TEXT\" \"PLAIN\" NIL)(\"IMAGE\" \"PNG\" (\"ATTACHMENT\" (\"FILENAME\" \"a)\"))) \"MIXED\") BODY[HEADER.FIELDS (DATE FROM)] {20}\r\nSubject: a)\r\n{9}\r\n\r\n)\r\n"
                    "* 2 FETCH (FLAGS (\\Recent) UID 5)\r\n* 3 FETCH (UID 900 FLAGS ())\r\n%T OK\r\n"},
                   {"%T UID FETCH 5 (UID BODY.PEEK[])", "* 2 FETCH (UID 5 BODY[] {11}\r\nA: b\r\n\r\n\"x\")\r\n%T OK\r\n"},
                   {"%T UID FETCH 6 (UID BODY.PEEK[])", "%T OK\r\n"}};
        uint32_t v = 0;
        ASSERT_TRUE(i.select("INBOX", v));
        EXPECT_EQ(v, 77u);
        std::vector<uint32_t> u;
        ASSERT_TRUE(i.search("", u));
        EXPECT_EQ(u, (std::vector<uint32_t>{4, 5, 9}));
        std::vector<Summary> m;
        ASSERT_TRUE(i.summaries(u, m));
        ASSERT_EQ(m.size(), 2u);
        EXPECT_EQ(m[0].header, "Subject: a)\r\n{9}\r\n\r\n");
        EXPECT_TRUE(m[0].seen && m[0].answered && m[0].files);
        EXPECT_FALSE(m[1].seen || m[1].files);
        std::string raw;
        ASSERT_TRUE(i.message(5, raw));
        EXPECT_EQ(raw, "A: b\r\n\r\n\"x\"" + std::string());
        EXPECT_FALSE(i.message(6, raw));
        EXPECT_FALSE(i.broken());
    }
}

TEST(Imap, MovingAndKeeping) {
    Script s;
    Imap i(s);
    s.steps = {{"%T CAPABILITY", "* CAPABILITY IMAP4rev1 UIDPLUS\r\n%T OK\r\n"},
               {"%T UID COPY 1:3 \"Tr\\\"ash\"", "%T OK\r\n"}, {"%T UID STORE 1:3 +FLAGS.SILENT (\\Deleted)", "%T OK\r\n"}, {"%T UID EXPUNGE 1:3", "* 1 EXPUNGE\r\n%T OK\r\n"},
               {"%T UID COPY 8 \"Trash\"", "%T NO [TRYCREATE] no such folder\r\n"},
               {"%T APPEND \"Sent\" (\\Seen) {4}", "+ go\r\n"}, {"a\r\nb", "%T OK\r\n"},
               {"%T APPEND \"Sent\" (\\Seen) {4}", "%T NO full\r\n"},
               {"%T UID SEARCH CHARSET UTF-8 UNDELETED TEXT {6}", "+\r\n"}, {"안녕", "* SEARCH\r\n%T OK\r\n"}};
    ASSERT_TRUE(i.begin());
    EXPECT_TRUE(i.move({3, 1, 2}, "Tr\"ash"));
    EXPECT_FALSE(i.move({8}, "Trash"));                       // not copied: not marked either
    EXPECT_EQ(i.error(), "the server said: no such folder");
    EXPECT_TRUE(i.append("Sent", "a\r\nb", "\\Seen"));
    EXPECT_FALSE(i.append("Sent", "a\r\nb", "\\Seen"));       // refused before the message went
    EXPECT_EQ(i.error(), "the server said: full");
    std::vector<uint32_t> u{1};
    EXPECT_TRUE(i.search("안녕", u));
    EXPECT_TRUE(u.empty());
    EXPECT_TRUE(s.steps.empty());
}

TEST(Imap, WhenItGoesAway) {
    Script s;
    Imap i(s);
    s.steps = {{"%T NOOP", "* BYE too long idle\r\n"}};
    EXPECT_FALSE(i.noop());
    EXPECT_TRUE(i.broken());
    EXPECT_EQ(i.error(), "the server closed the connection:  too long idle");
    EXPECT_FALSE(i.noop());
    EXPECT_EQ(Imap::sequence({5, 1, 2, 3, 9, 9}), "1:3,5,9");
    EXPECT_EQ(Imap::sequence({}), "");
}

TEST(Imap, AnswersMadeToHurt) {
    const char* kBits[] = {"(", ")", "\"", "{5}\r\n", "{99999999}\r\n", "* 1 FETCH ", "BODY[", "]", "UID 4", " ", "\r\n", "* SEARCH 1 ", "f1 OK\r\n", "f2 OK\r\n", "NIL", "\\", "* LIST ", "+ \r\n"};
    uint32_t r = 7;
    for (int round = 0; round < 3000; ++round) {
        struct Junk : Wire { std::string all; bool send(std::string_view) override { return true; } std::string receive() override { return std::exchange(all, {}); } } w;
        for (int k = 0; k < 60; ++k) { r = r * 1103515245 + 12345; w.all += kBits[(r >> 16) % 18]; }
        Imap i(w);
        std::vector<Summary> m;
        (void)i.summaries({4}, m);
        std::vector<Folder> f;
        (void)i.folders(f);
    }
}
