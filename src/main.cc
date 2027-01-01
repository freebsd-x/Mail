// Mail.xapp — email.
//
// Left: the accounts and the server's folders. Middle: the messages, newest first, with a
// search over the whole folder; more come as it's scrolled. Right: the message, or the one
// being written.
//
// Messages are shown as text, whatever they were made of (mime.h): links work, after saying
// where they really go, and nothing in a message is ever fetched, so its sender can't tell
// that it was opened. Deleting moves to the Trash. What's being written is kept as a draft
// on this computer while it's typed. New mail is looked for every few minutes while open.
//
// The app is sandboxed: the compositor connects it to the mail servers (session.cc) and its
// own folder is the one it can reach (store.cc). Everything here is on the UI thread; the
// servers are talked to on each account's own.

#include "shared/aside.h"
#include "mime.h"
#include "session.h"
#include "store.h"
#include "shared/icons.h"

#include "shared/personal_data.h"
#include "shared/protocol.h"
#include "xkit/application.h"
#include "xkit/clock_text.h"
#include "xkit/translator.h"
#include "xkit/dialog.h"
#include "xkit/local_time.h"
#include "xkit/file_dialog.h"
#include "xkit/media_file.h"
#include "xkit/menu.h"
#include "xkit/text_call.h"
#include "xkit/toast.h"
#include "xkit/widget.h"
#include "xkit/xbus_client.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <strings.h>
#include <curl/curl.h>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace fbx::xkit;
using namespace fbx::shared;
using namespace mail;
namespace per = fbx::shared::personal;

namespace {

using Widgets = std::vector<std::shared_ptr<Widget>>;
using Clock = std::chrono::steady_clock;

constexpr size_t kPage = 50;                              // messages at a time
constexpr size_t kMostFiles = 25u << 20;                  // what mail servers commonly accept
constexpr auto   kLook = std::chrono::minutes(5);
// Colours are the theme's roles (docs/DESIGN.md), so light mode is light: the main button the
// accent's fill, a plain one raised, deleting the danger fill; quiet words secondary text.
constexpr ThemeRole kBlue = ThemeRole::AccentFill, kGrey = ThemeRole::SurfaceRaised, kRed = ThemeRole::DangerFill,
                    kDim = ThemeRole::TextSecondary, kWrong = ThemeRole::Danger;
constexpr Color kClear = kTransparent;

std::shared_ptr<TextWidget> label(const std::string& text, float size, ThemeRole role) {
    auto t = std::make_shared<TextWidget>(text, size);
    t->setColor(role);
    return t;
}
std::shared_ptr<ButtonWidget> button(const std::string& text, ThemeRole fill, std::function<void()> done) {
    auto words = std::make_shared<TextWidget>(text, textSize(TextRole::Body));
    words->setColor(fill == ThemeRole::AccentFill ? ThemeRole::OnAccent : fill == ThemeRole::DangerFill ? ThemeRole::OnDanger : ThemeRole::Text);
    auto b = std::make_shared<ButtonWidget>(words, std::move(done));
    b->setBackgroundColor(fill);
    b->setBorderRadius(radius::control);
    b->setPadding(7.0f);
    return b;
}
std::shared_ptr<FlexRow> row(Widgets w, float gap = 8.0f) {
    auto r = std::make_shared<FlexRow>(std::move(w));
    r->setGap(gap);
    r->setCrossAxisAlignment(CrossAxisAlignment::Center);
    return r;
}
std::shared_ptr<FlexColumn> column(Widgets w, float gap = 0.0f) {
    auto c = std::make_shared<FlexColumn>(std::move(w));
    c->setGap(gap);
    c->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    return c;
}
template <typename W>
std::shared_ptr<W> wide(std::shared_ptr<W> w) {
    w->setFlexGrow(1.0f);
    return w;
}

std::tm local(std::time_t t) {
    std::tm tm{};
    ::localtime_r(&t, &tm);
    return tm;
}
constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
std::string clockText(std::time_t t) {
    const std::tm tm = local(t);
    return fbx::xkit::clockText(tm.tm_hour * 60 + tm.tm_min, XApplication::hour12());
}
std::string longDate(std::time_t t) {
    const std::tm tm = local(t);
    if (t && fbx::xkit::korean()) return fbx::xkit::localTime(tm, "", fbx::xkit::kYear | fbx::xkit::kMonthDay | fbx::xkit::kShortDay | fbx::xkit::kClock, XApplication::hour12());
    return t ? std::string(kMonths[tm.tm_mon]) + " " + std::to_string(tm.tm_mday) + ", " + std::to_string(tm.tm_year + 1900) + "  " + clockText(t) : "";
}
// "14:05" (or "2:05 PM") today, "Nov 5" this year, "2024-11-05" before.
std::string shortDate(std::time_t t) {
    if (!t) return "";
    const std::tm tm = local(t), now = local(std::time(nullptr));
    if (tm.tm_year == now.tm_year && tm.tm_yday == now.tm_yday) return clockText(t);
    if (tm.tm_year == now.tm_year) return fbx::xkit::korean() ? fbx::xkit::localTime(tm, "", fbx::xkit::kMonthDay, true) : std::string(kMonths[tm.tm_mon]) + " " + std::to_string(tm.tm_mday);
    char b[32];
    std::snprintf(b, sizeof(b), "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return b;
}
std::string sizeText(size_t n) {
    char b[32];
    if (n < 1024) return fbx::xkit::trf(n == 1 ? "{0} byte" : "{0} bytes", {std::to_string(n)});
    std::snprintf(b, sizeof(b), n < 1024 * 1024 ? "%.0f KB" : "%.1f MB", static_cast<double>(n) / (n < 1024 * 1024 ? 1024.0 : 1048576.0));
    return b;
}
// "3 messages", in the desktop's language: the catalog has "{0} message" and "{0} messages".
std::string count(size_t n, const char* what) { return fbx::xkit::trf("{0} " + std::string(what) + (n == 1 ? "" : "s"), {std::to_string(n)}); }

// Words the catalog has in another sense (the Archive app, a date's To, the Browser's Forward).
std::string mailWord(const std::string& w) {
    if (fbx::xkit::korean()) {
        static const std::map<std::string, std::string> kHere{{"Archive", "보관함"}, {"To", "받는 사람"}, {"Forward", "전달"}};
        if (const auto it = kHere.find(w); it != kHere.end()) return it->second;
    }
    return fbx::xkit::tr(w);
}

std::string lowered(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

Mail mailOf(const Summary& s) {
    size_t ignored = 0;
    const Headers h = headersOf(s.header, ignored);
    Mail m;
    m.uid = s.uid;
    m.from = text(addresses(h.get("From")));
    m.to = text(addresses(h.get("To")));
    m.cc = text(addresses(h.get("Cc")));
    m.reply_to = text(addresses(h.get("Reply-To")));
    m.subject = decodeHeader(h.get("Subject"));
    m.id = h.get("Message-ID");
    m.references = h.get("References");
    m.date = dateOf(h.get("Date"));
    m.seen = s.seen;
    m.answered = s.answered;
    m.files = s.files;
    return m;
}

// The servers of those who have many users, so that only the password is left to type.
struct Provider { const char* domain; const char* imap; const char* smtp; uint16_t smtp_port; };
constexpr Provider kProviders[] = {
    {"gmail.com", "imap.gmail.com", "smtp.gmail.com", 465}, {"naver.com", "imap.naver.com", "smtp.naver.com", 465}, {"daum.net", "imap.daum.net", "smtp.daum.net", 465},
    {"hanmail.net", "imap.daum.net", "smtp.daum.net", 465}, {"icloud.com", "imap.mail.me.com", "smtp.mail.me.com", 587}, {"me.com", "imap.mail.me.com", "smtp.mail.me.com", 587},
    {"yahoo.com", "imap.mail.yahoo.com", "smtp.mail.yahoo.com", 465}, {"fastmail.com", "imap.fastmail.com", "smtp.fastmail.com", 465},
};

class App {
public:
    std::shared_ptr<Widget> build() {
        accounts_ = store::accounts();
        for (const Account& a : accounts_) sessions_.push_back(std::make_unique<Session>(a));

        // ── Left ──
        auto compose = button(ICON_PENCIL "  " + fbx::xkit::tr("Compose"), kBlue, [this] { write(fresh()); });
        accounts_col_ = column({});
        folders_col_ = column({}, 2.0f);
        folders_col_->setArrowKeys(true);
        folders_col_->setPadding(8.0f);
        auto folders = wide(std::make_shared<ScrollViewWidget>(folders_col_));
        auto top = column({compose});
        top->setPadding(10.0f);
        auto bottom = column({button(ICON_ROTATE_RIGHT "  " + fbx::xkit::tr("Sync"), kGrey, [this] { look(); sync(); }), button(fbx::xkit::tr("Account settings"), kGrey, [this] { editAccount(account_); }),
                              button(fbx::xkit::tr("+ Add Account"), kGrey, [this] { editAccount(-1); })}, 4.0f);
        bottom->setPadding(10.0f);
        auto left = column({accounts_col_, top, folders, bottom});
        left->setFixedSize(200.0f, 0.0f);
        left->setBackgroundColor(ThemeRole::Surface);

        // ── Middle ──
        title_ = label("", textSize(TextRole::Subtitle), ThemeRole::Text);
        title_->setFontWeight(600);
        title_row_ = row({});
        title_row_->setPadding(10.0f);
        search_ = std::make_shared<TextInputWidget>();
        search_->setPlaceholder(fbx::xkit::tr("Search this folder…"));
        search_->setFontSize(textSize(TextRole::Body));
        search_->setFixedSize(0.0f, 28.0f);
        search_->setBackgroundColor(ThemeRole::Background);
        search_->setBorderRadius(radius::control);
        search_->setPadding(6.0f);
        search_->setAccessibilityLabel(fbx::xkit::tr("Search this folder"));
        search_->setOnSubmit([this](const std::string& q) { find(q); });
        search_->setOnChanged([this](const std::string& q) { if (q.empty() && !query_.empty()) find(""); });
        auto search = column({search_});
        search->setPadding(8.0f);
        list_col_ = column({}, 1.0f);
        list_col_->setArrowKeys(true);
        list_ = wide(std::make_shared<ScrollViewWidget>(list_col_));
        status_ = label("", textSize(TextRole::Caption), kDim);
        status_->setPadding(6.0f);
        auto middle = column({title_row_, search, list_, status_});
        middle->setFixedSize(310.0f, 0.0f);
        middle->setBackgroundColor(ThemeRole::Surface);

        // ── Right ──
        right_ = wide(column({}));
        right_->setBackgroundColor(ThemeRole::Background);

        auto root = std::make_shared<FlexRow>(Widgets{left, middle, right_});
        root->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        root->setBackgroundColor(ThemeRole::Background);
        XApplication::setOnFrame([this] { frame(); });
        // Ended from outside (switching off, made to quit): what was typed since the draft was last saved goes into it.
        XApplication::setOnEnding([this] { (void)saveDraft(); });
        XApplication::setOnCloseRequest([this] {
            if (keepDraft(false)) {
                // Sent or deleted a moment ago: it's over once the server has heard. (Closed
                // once more, it's closed.)
                if (!undone_ || std::exchange(closing_, true)) return XApplication::closeWindow();
                Toast::show("The mail server is being told. Mail closes then; close it again to close it now.", 60000);
                return;
            }
            Dialog::show("Close without saving?", any() ? "What you wrote last couldn't be saved. The disk may be full." : "What you've written will be gone.",
                         {{"Keep open", nullptr, true}, {"Close anyway", [] { XApplication::closeWindow(); }, false}});
        });
        useAccount(accounts_.empty() ? -1 : 0);
        return root;
    }

    void start(XBusClient& bus, const std::string& open) {
        XApplication::setTitle(fbx::xkit::tr("Mail"));
        XApplication::setOnShortcut([this](const InputMessage& e) { return key(e); });
        XApplication::setOnEscape([this] { return back(); });
        // A mailto: link opened while this window runs.
        bus.OnBroadcast([this](const XBusMessage& m) {
            if (std::strcmp(m.service_name_, "com.freebsdx.Shell") != 0 || m.opcode_ != static_cast<uint32_t>(ShellOpcode::LaunchWithFile)) return;
            ShellLaunchRequest req{};
            std::memcpy(&req, m.payload_, sizeof(req));
            req.app_id_[sizeof(req.app_id_) - 1] = '\0';
            req.file_path_[sizeof(req.file_path_) - 1] = '\0';
            if (std::strcmp(req.app_id_, "com.freebsdx.mail") == 0 && std::strncmp(req.file_path_, "mailto:", 7) == 0) writeTo(req.file_path_);
        });
        // A message dragged out of Files comes open. From elsewhere it's a path this sandbox
        // can't open: ask through the picker. A mailto: link needs no file.
        XApplication::setOnDrop("text/uri-list", [this, &bus](float, float, const std::string& uri) {
            std::string path = uri.substr(0, uri.find_first_of("\r\n"));
            if (path.starts_with("file://")) path = path.substr(7);
            if (path.starts_with("mailto:")) return writeTo(path);
            const auto fd = XApplication::takeDroppedFile();
            std::string data;
            if (draft_) {                                     // while writing, a file goes along
                if (!fd) return pickToAttach(path.substr(0, path.find_last_of('/')));
                if (!readAllFd(fd.get(), data, kMostFiles)) return Toast::show("That file couldn't be attached: it may be over 25 MB"), void();
                attach(path.substr(path.find_last_of('/') + 1), std::move(data));
                return;
            }
            if (path.size() < 4 || ::strcasecmp(path.c_str() + path.size() - 4, ".eml") != 0) return;
            if (fd) {
                if (readAllFd(fd.get(), data)) showFile(std::move(data));
                return;
            }
            XFileDialog::pickToOpen(bus, "Open Message", path.substr(0, path.find_last_of('/')), [this](XFileDialog::Picked p) {
                std::string text;
                if (p.fd && readAllFd(p.fd.get(), text)) showFile(std::move(text));
            });
        });
        // From the command line (read before the sandbox began).
        XApplication::setOnOpen([this](const std::string& what) { openMail(what); });
        if (open.starts_with("mailto:")) writeTo(open);
        else if (open.starts_with("mail:")) openMail(open);
        else if (!open.empty()) showFile(open);
        look();
        sync();
    }

private:
    // ── Accounts ────────────────────────────────────────────────────────────

    [[nodiscard]] bool any() const { return account_ >= 0 && account_ < static_cast<int>(accounts_.size()); }
    [[nodiscard]] const Account& account() const { return accounts_[static_cast<size_t>(account_)]; }
    [[nodiscard]] Session& session() { return *sessions_[static_cast<size_t>(account_)]; }

    // Esc: out of what's on the right, and the keyboard goes back to the list. What was being
    // written stays in the drafts; an account's form asks first if something was typed in it.
    bool back() {
        const auto to_list = [this] { XApplication::setTabNext(list_col_); };
        if (account_typed_) {
            const auto away = [this, to_list] { showRight(); to_list(); };
            if (account_typed_()) Dialog::confirm("Discard your changes?", "What you've written will be gone.", "Discard", away);
            else away();
            return true;
        }
        if (draft_) {
            if (sending_) return false;
            const bool something = !draft_->empty();
            if (!keepDraft()) return true;                   // (said why; the form stays)
            if (something) Toast::show("Kept in Drafts");
            to_list();
            return true;
        }
        if (open_uid_ || message_) { close(); showList(); to_list(); return true; }
        if (query_.empty()) return false;
        search_->setText("");
        find("");
        return true;
    }

    // "mail:<account>|<number>": that message in its inbox (no number: just the inbox).
    // Ctrl+N: a new message; Ctrl+Enter sends the one being written; Delete: the message the
    // keyboard is on in the list, or else the open one, to the Trash. (Not from a field, where
    // it's a letter's, nor over a question.)
    bool key(const InputMessage& e) {
        constexpr int kN = 49, kEnter = 28, kPadEnter = 96, kDelete = 111;
        if (e.type_ != InputEventType::KeyPress || e.value_b_ != 1 || Dialog::isOpen()) return false;
        const uint32_t mods = e.modifiers_ & (1u | 2u | 4u | 8u);
        if (mods == 2u && e.value_a_ == kN) { write(fresh()); return true; }
        if (mods == 2u && (e.value_a_ == kEnter || e.value_a_ == kPadEnter) && draft_) { send(); return true; }
        if (mods || e.value_a_ != kDelete || draft_ || folder_.is == Folder::Is::Trash || folder_.is == Folder::Is::Drafts) return false;
        const auto at = XApplication::getFocusedElement();
        const auto on = at ? at->sourceWidget() : nullptr;
        if (std::dynamic_pointer_cast<TextInputWidget>(on)) return false;
        uint32_t uid = open_uid_;
        if (on && on->key().starts_with("mail:")) uid = static_cast<uint32_t>(std::strtoul(on->key().c_str() + 5, nullptr, 10));
        if (!uid || !find(uid)) return false;
        remove(uid);
        return true;
    }

    void openMail(const std::string& what) {
        const size_t bar = what.find('|');
        if (!what.starts_with("mail:") || bar == std::string::npos) return;
        const std::string id = what.substr(5, bar - 5);
        for (size_t i = 0; i < accounts_.size(); ++i) {
            if (accounts_[i].id != id) continue;
            if (!keepDraft()) return;
            useAccount(static_cast<int>(i));
            wanted_ = static_cast<uint32_t>(per::intOr(std::string_view(what).substr(bar + 1), 0, UINT32_MAX, 0));
            openWanted();
            sync();
        }
    }
    void openWanted() {
        if (wanted_ && find(wanted_)) open(std::exchange(wanted_, 0));
    }

    void useAccount(int i) {
        account_ = i;
        folders_.clear();
        folder_ = {"INBOX", "Inbox", Folder::Is::Inbox};
        accounts_col_->clearChildren();
        if (!any()) accounts_col_->addChild(label(fbx::xkit::tr("No account"), textSize(TextRole::Body), kDim));
        else if (accounts_.size() == 1) accounts_col_->addChild(label(account().email, textSize(TextRole::Body), kDim));
        else {
            std::vector<std::string> names;
            for (const Account& a : accounts_) names.push_back(a.email);
            auto choose = std::make_shared<DropdownWidget>(names, i, [this](int to) { useAccount(keepDraft() ? to : account_); sync(); });
            choose->setAccessibilityLabel(fbx::xkit::tr("Account"));
            accounts_col_->addChild(choose);
        }
        accounts_col_->setPadding(10.0f);
        showFolders();
        openFolder(folder_);
    }

    void editAccount(int which) {
        if (which >= static_cast<int>(accounts_.size())) return;
        // (Without an account there's nowhere to keep it yet: it stays, and is the new one's.)
        if (any() && !keepDraft()) return;
        close();
        const bool is_new = which < 0;
        const Account old = is_new ? Account{} : accounts_[static_cast<size_t>(which)];
        auto form = column({}, 6.0f);
        form->setPadding(28.0f);
        form->addChild(label(fbx::xkit::tr(is_new ? "Add Email Account" : "Account Settings"), textSize(TextRole::Subtitle), ThemeRole::Text));
        form->addChild(std::make_shared<Spacer>(0, 6));
        const auto field = [this, &form](const char* name, const std::string& value, const char* hint, bool secret = false) {
            auto in = std::make_shared<TextInputWidget>(value);
            in->setPlaceholder(fbx::xkit::tr(hint));
            in->setFontSize(textSize(TextRole::Body));
            in->setFixedSize(0.0f, 28.0f);
            in->setPadding(6.0f);
            in->setBorderRadius(radius::control);   // (its colour the toolkit's: it shows on the panel)
            in->setPasswordMode(secret);
            in->setAccessibilityLabel(fbx::xkit::tr(name));
            in->setOnSubmit([this](const std::string&) { if (const auto save = account_save_) save(); });   // (a copy: saving closes the form)
            form->addChild(label(fbx::xkit::tr(name), textSize(TextRole::Caption), kDim));
            form->addChild(in);
            return in;
        };
        auto name = field("Your name", old.display_name, "As others see it");
        auto email = field("Email address", old.email, "you@example.com");
        auto password = field("Password", old.password, "Some services want an \"app password\"", true);
        auto imap = field("Incoming server (IMAP)", old.imap_host, "imap.example.com");
        auto imap_port = field("Incoming port", std::to_string(old.imap_port), "993");
        auto smtp = field("Outgoing server (SMTP)", old.smtp_host, "smtp.example.com");
        auto smtp_port = field("Outgoing port", std::to_string(old.smtp_port), "465");
        auto user = field("User name", old.username, "Usually the email address");
        name->setAutofocus(true);
        email->setOnChanged([=](const std::string& v) {       // (of a service we know)
            const auto at = v.rfind('@');
            for (const Provider& p : kProviders)
                if (at != std::string::npos && lowered(v.substr(at + 1)) == p.domain) {
                    imap->setText(p.imap); imap_port->setText("993");
                    smtp->setText(p.smtp); smtp_port->setText(std::to_string(p.smtp_port));
                    user->setText(v);
                }
        });
        auto wrong = label("", textSize(TextRole::Body), kWrong);
        const auto save = [=, this] {
            Account a = old;
            a.display_name = name->text();
            a.email = trimmed(email->text());
            a.password = password->text();
            a.imap_host = trimmed(imap->text());
            a.smtp_host = trimmed(smtp->text());
            a.username = trimmed(user->text()).empty() ? a.email : trimmed(user->text());
            const long long in = per::intOr(trimmed(imap_port->text()), 1, 65535, 0), out = per::intOr(trimmed(smtp_port->text()), 1, 65535, 0);
            if (!plausible({"", a.email})) return wrong->setText(fbx::xkit::tr("Enter the email address."));
            if (a.imap_host.empty() || a.smtp_host.empty()) return wrong->setText(fbx::xkit::tr("Enter both servers: your mail service says which they are."));
            if (!in || !out) return wrong->setText(fbx::xkit::tr("A port is a number, such as 993."));
            if (in != old.imap_port || is_new) a.imap_ssl = in == 993;
            if (out != old.smtp_port || is_new) a.smtp_ssl = out == 465;
            a.imap_port = static_cast<uint16_t>(in);
            a.smtp_port = static_cast<uint16_t>(out);
            if (is_new) {
                a.id.clear();
                for (const char c : a.email) a.id += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
                while (std::any_of(accounts_.begin(), accounts_.end(), [&](const Account& x) { return x.id == a.id; })) a.id += "_";
            }
            std::vector<Account> all = accounts_;
            if (is_new) all.push_back(a); else all[static_cast<size_t>(which)] = a;
            if (!store::save(all)) return wrong->setText(fbx::xkit::tr("The account couldn't be saved. Is the disk full?"));
            accounts_ = std::move(all);
            const size_t i = is_new ? accounts_.size() - 1 : static_cast<size_t>(which);
            if (is_new) sessions_.emplace_back();
            // (Another mailbox: what's kept of the one before isn't in it.)
            if (!is_new && (a.imap_host != old.imap_host || a.username != old.username)) {
                store::forgetKept(old);
                looked_.erase(old.id);
            }
            sessions_[i] = std::make_unique<Session>(a);
            sessionsChanged();
            useAccount(static_cast<int>(i));
            look();
            sync();
        };
        account_save_ = save;
        account_typed_ = [fields = std::vector<std::shared_ptr<TextInputWidget>>{name, email, password, imap, imap_port, smtp, smtp_port, user},
                          was = std::vector<std::string>{name->text(), email->text(), password->text(), imap->text(), imap_port->text(),
                                                         smtp->text(), smtp_port->text(), user->text()}] {
            for (size_t i = 0; i < fields.size(); ++i) if (fields[i]->text() != was[i]) return true;
            return false;
        };
        auto buttons = row({button(fbx::xkit::tr(is_new ? "Add Account" : "Save"), kBlue, save), button(fbx::xkit::tr("Cancel"), kGrey, [this] { showRight(); })});
        if (!is_new)
            buttons->addChild(button(fbx::xkit::tr("Remove"), kRed, [=, this] {
                Dialog::confirm("Remove this account?", fbx::xkit::trf("{0} and its drafts are taken off this computer. Its mail stays on the server.", {old.email}), "Remove", [=, this] {
                    for (const Draft& d : store::drafts(old)) store::remove(old, d.id);
                    store::forgetKept(old);
                    accounts_.erase(accounts_.begin() + which);
                    sessions_.erase(sessions_.begin() + which);
                    sessionsChanged();
                    looked_.erase(old.id);
                    (void)store::save(accounts_);
                    useAccount(accounts_.empty() ? -1 : 0);
                    sync();
                });
            }));
        form->addChild(std::make_shared<Spacer>(0, 6));
        form->addChild(buttons);
        form->addChild(wrong);
        right_->clearChildren();
        right_->addChild(wide(std::make_shared<ScrollViewWidget>(form)));
    }

    static std::string trimmed(const std::string& s) {
        const auto a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }

    // ── Folders ─────────────────────────────────────────────────────────────

    static std::string nameOf(const Folder& f) {
        switch (f.is) {
            case Folder::Is::Inbox: return fbx::xkit::tr("Inbox");
            case Folder::Is::Sent: return fbx::xkit::tr("Sent");
            case Folder::Is::Drafts: return fbx::xkit::tr("Drafts");
            case Folder::Is::Trash: return fbx::xkit::tr("Trash");
            case Folder::Is::Junk: return fbx::xkit::tr("Junk");
            case Folder::Is::Archive: return mailWord("Archive");
            case Folder::Is::All: return fbx::xkit::tr("All mail");
            default: return f.shown;
        }
    }
    [[nodiscard]] const Folder* folderFor(Folder::Is is) const {
        for (const Folder& f : folders_) if (f.is == is) return &f;
        return nullptr;
    }

    void showFolders() {
        folders_col_->clearChildren();
        if (!any()) return;
        // Until the server has said: its inbox, and the drafts kept here.
        const std::vector<Folder> some = folders_.empty() ? std::vector<Folder>{{"INBOX", "Inbox", Folder::Is::Inbox}, {"", "Drafts", Folder::Is::Drafts}} : folders_;
        bool drafts = false;
        for (const Folder& f : some) drafts |= f.is == Folder::Is::Drafts;
        for (const Folder& f : some) folderRow(f);
        if (!drafts) folderRow({"", "Drafts", Folder::Is::Drafts});
    }
    void folderRow(const Folder& f) {
        if (!f.opens) return;
        static constexpr const char* kIcons[] = {ICON_FOLDER_PLAIN, ICON_INBOX, ICON_OUTBOX, ICON_PENCIL, ICON_TRASH, ICON_WARNING, ICON_ARCHIVE, ICON_BOOKS};
        const bool here = f.name == folder_.name && f.is == folder_.is;
        auto name = label(per::cut(nameOf(f), 26), 13.0f, here ? ThemeRole::Text : ThemeRole::TextSecondary);
        auto r = row({label(kIcons[static_cast<size_t>(f.is)], textSize(TextRole::Body), ThemeRole::Text), wide(name)});
        if (f.unseen > 0 && f.is != Folder::Is::Drafts && f.is != Folder::Is::Trash) r->addChild(label(std::to_string(f.unseen), textSize(TextRole::Caption), ThemeRole::AccentText));
        r->setFixedSize(0.0f, 30.0f);
        r->setPadding(6.0f);
        auto b = std::make_shared<ButtonWidget>(r, [this, f] { if (!keepDraft()) return; openFolder(f); sync(); });
        b->setFixedSize(0.0f, 30.0f);
        b->setBorderRadius(radius::control);
        b->setKey("folder:" + f.name);
        b->setChosen(here);
        if (here) b->setBackgroundColor(ThemeRole::AccentSubtle); else b->setBackgroundColor(kClear);
        b->setAccessibilityLabel(f.unseen > 0 ? fbx::xkit::trf("{0}, {1} unread", {nameOf(f), std::to_string(f.unseen)}) : nameOf(f));
        folders_col_->addChild(b);
    }

    void openFolder(const Folder& f) {
        folder_ = f;
        query_.clear();
        search_->setText("");
        ++view_;
        uids_.clear();
        uids_known_ = false;
        read_.clear();                     // (their numbers are another folder's)
        gone_.clear();
        error_.clear();
        kept_ = any() && !f.name.empty() ? store::folder(account(), f.name) : Kept{};
        close();
        list_->scrollToTop();
        showFolders();
        showList();
    }

    void find(const std::string& q) {
        if (!any() || folder_.name.empty()) return;
        query_ = trimmed(q);
        ++view_;
        uids_.clear();
        uids_known_ = false;
        kept_.mails = query_.empty() ? store::folder(account(), folder_.name).mails : std::vector<Mail>{};
        close();
        list_->scrollToTop();
        showList();
        sync();
    }

    // ── Asking the server ───────────────────────────────────────────────────

    // The folder shown: what's in it now, and the newest of that (as many as are shown).
    void sync() {
        if (!any()) return;
        const uint64_t view = view_;
        const Account a = account();
        const bool want_folders = folders_.empty();
        const std::string name = folder_.name, query = query_;
        Kept have = kept_;
        const size_t most = std::max(kPage, have.mails.size());
        const uint64_t of = begin();
        session().run([=, this, have = std::move(have)](Imap* imap, const std::string& why) mutable {
            std::string error = why;
            std::vector<Folder> folders;
            std::vector<uint32_t> uids;
            if (imap && want_folders && !imap->folders(folders)) error = imap->error();
            if (imap && !name.empty() && error.empty()) {
                uint32_t validity = 0;
                if (!imap->select(name, validity) || !imap->search(query, uids)) error = imap->error();
                else {
                    if (validity != have.validity) {                             // (its numbers start again)
                        store::forgetAll(a, name);
                        have = {validity, {}};
                    }
                    if (!newest(*imap, uids, most, have.mails)) error = imap->error();
                    else if (query.empty()) store::keep(a, name, have);
                }
            }
            XApplication::post([=, this, folders = std::move(folders), uids = std::move(uids), have = std::move(have)]() mutable {
                end(of);
                const bool same = of == sessions_of_ && any() && account().id == a.id;
                if (same && !folders.empty()) {
                    folders_ = std::move(folders);
                    for (const Folder& f : folders_) if (f.is == folder_.is && f.is != Folder::Is::Other && folder_.name != f.name) { folder_ = f; sync(); }
                    showFolders();
                    countUnseen();
                }
                if (view != view_) return;
                error_ = error;
                if (error.empty() && !name.empty()) {
                    uids_ = std::move(uids);
                    uids_known_ = true;
                    // (What was read or deleted here meanwhile is so, whatever it said.)
                    for (Mail& m : have.mails) if (read_.contains(m.uid)) m.seen = true;
                    std::erase_if(have.mails, [this](const Mail& m) { return gone_.contains(m.uid); });
                    kept_ = std::move(have);
                }
                showList();
                openWanted();
                wanted_ = 0;                       // (not there any more)
            });
        });
    }

    // On the session's thread: `mails` becomes the newest `most` of `uids`, fetching only
    // what isn't there yet, and whether the others are read.
    static bool newest(Imap& imap, const std::vector<uint32_t>& uids, size_t most, std::vector<Mail>& mails) {
        std::map<uint32_t, Mail> known;
        for (Mail& m : mails) known.emplace(m.uid, std::move(m));
        mails.clear();
        const std::vector<uint32_t> want(uids.end() - static_cast<std::ptrdiff_t>(std::min(most, uids.size())), uids.end());
        std::vector<uint32_t> fresh, old;
        for (const uint32_t u : want) (known.contains(u) ? old : fresh).push_back(u);
        std::vector<Summary> got;
        if (!old.empty()) {
            if (!imap.flags(old, got)) return false;
            for (const Summary& s : got) { known[s.uid].seen = s.seen; known[s.uid].answered = s.answered; }
        }
        if (!fresh.empty()) {
            if (!imap.summaries(fresh, got)) return false;
            for (const Summary& s : got) known[s.uid] = mailOf(s);
        }
        for (auto it = want.rbegin(); it != want.rend(); ++it)
            if (const auto k = known.find(*it); k != known.end() && k->second.uid) mails.push_back(std::move(k->second));
        return true;
    }

    // The list is near its end: the next ones.
    void more() {
        if (!any() || more_busy_ || !uids_known_ || kept_.mails.empty() || folder_.name.empty()) return;
        const uint32_t last = kept_.mails.back().uid;
        std::vector<uint32_t> next(uids_.begin(), std::lower_bound(uids_.begin(), uids_.end(), last));
        if (next.empty()) return;
        if (next.size() > kPage) next.erase(next.begin(), next.end() - static_cast<std::ptrdiff_t>(kPage));
        more_busy_ = true;
        const uint64_t of = begin();
        session().run([this, of, view = view_, name = folder_.name, next](Imap* imap, const std::string& why) {
            std::string error = why;
            std::vector<Summary> got;
            uint32_t validity = 0;
            if (imap && (!imap->select(name, validity) || !imap->summaries(next, got))) error = imap->error();
            XApplication::post([=, this] {
                end(of);
                if (of == sessions_of_) more_busy_ = false;
                if (view != view_) return;
                error_ = error;
                std::vector<Mail> older;
                for (const Summary& s : got) older.push_back(mailOf(s));
                std::sort(older.begin(), older.end(), [](const Mail& x, const Mail& y) { return x.uid > y.uid; });
                for (Mail& m : older) if (m.uid < kept_.mails.back().uid && !gone_.contains(m.uid)) kept_.mails.push_back(std::move(m));
                if (got.empty()) uids_known_ = false;             // (don't ask again and again)
                showList();
            });
        });
    }

    void countUnseen() {
        if (!any()) return;
        std::vector<std::string> names;
        for (const Folder& f : folders_)
            if (f.opens && f.is != Folder::Is::Drafts && f.is != Folder::Is::Trash && f.is != Folder::Is::Sent && f.is != Folder::Is::All && names.size() < 40) names.push_back(f.name);
        session().run([this, names, id = account().id](Imap* imap, const std::string&) {
            std::map<std::string, int> found;
            for (const std::string& n : names) {
                int c = 0;
                if (!imap || imap->broken()) return;
                if (imap->unseen(n, c)) found[n] = c;
            }
            XApplication::post([this, found, id] {
                if (!any() || account().id != id) return;
                bool changed = false;
                for (Folder& f : folders_)
                    if (const auto it = found.find(f.name); it != found.end() && f.unseen != it->second) { f.unseen = it->second; changed = true; }
                if (changed) showFolders();
            });
        });
    }

    // New mail in any account's inbox since the last look. The first only notes what's there.
    void look() {
        look_at_ = Clock::now() + kLook;
        for (size_t i = 0; i < accounts_.size(); ++i) {
            const bool shown = static_cast<int>(i) == account_ && folder_.is == Folder::Is::Inbox;
            const auto before = looked_.find(accounts_[i].id);
            const uint32_t last = before == looked_.end() ? 0 : before->second.top, valid = before == looked_.end() ? 0 : before->second.validity;
            const bool never = before == looked_.end();
            sessions_[i]->run([this, id = accounts_[i].id, last, valid, never, shown](Imap* imap, const std::string&) {
                uint32_t validity = 0;
                std::vector<uint32_t> uids;
                std::vector<Summary> got;
                if (!imap || !imap->select("INBOX", validity) || !imap->search("", uids)) return;
                // (Its numbers start again: as if it were looked at for the first time, or nothing
                // would be new until there are as many as there were.)
                const bool first = never || validity != valid;
                uint32_t top = first ? 0 : last;
                if (!uids.empty()) top = std::max(top, uids.back());
                std::erase_if(uids, [last](uint32_t u) { return u <= last; });
                if (!first && !uids.empty() && uids.size() <= 200 && !imap->summaries(uids, got)) return;
                std::vector<Mail> fresh;
                for (const Summary& s : got) if (!s.seen) fresh.push_back(mailOf(s));
                XApplication::post([this, id, top, validity, first, shown, fresh]() mutable {
                    // (With a slow server the look before this one may have told of them by now.)
                    if (const auto now = looked_.find(id); now != looked_.end() && now->second.validity == validity) {
                        std::erase_if(fresh, [&](const Mail& m) { return m.uid <= now->second.top; });
                        top = std::max(top, now->second.top);
                    }
                    looked_[id] = {validity, top};
                    if (first || fresh.empty()) return;
                    notify(id, fresh);
                    if (shown && any() && account().id == id && query_.empty()) sync();
                    countUnseen();
                });
            });
        }
    }

    static void notify(const std::string& account, const std::vector<Mail>& fresh) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        for (size_t i = 0; i < (fresh.size() > 3 ? 1 : fresh.size()); ++i) {
            NotificationPayload p{};
            per::put(p.app_name_, fbx::xkit::tr("Mail"));
            per::put(p.title_, fresh.size() > 3 ? count(fresh.size(), "new message") : senderOf(fresh[i]));
            per::put(p.message_, fresh.size() > 3 ? fbx::xkit::trf("From {0} and others", {senderOf(fresh[0])}) : subjectOf(fresh[i]));
            const std::string opens = "mail:" + account + "|" + (fresh.size() > 3 ? "" : std::to_string(fresh[i].uid));
            bus->Call("com.freebsdx.Notification", static_cast<uint32_t>(NotificationOpcode::Post), {reinterpret_cast<const uint8_t*>(&p), sizeof(p)},
                      [bus, opens](const XBusMessage& m) {
                NotificationOpens o{};
                std::memcpy(&o.id_, m.payload_, sizeof(o.id_));
                per::put(o.what_, opens);
                if (o.id_) bus->Call("com.freebsdx.Notification", static_cast<uint32_t>(NotificationOpcode::SetOpens), {reinterpret_cast<const uint8_t*>(&o), sizeof(o)}, nullptr);
            });
        }
    }

    // Something's asked of the server; and that's over. (With an account changed or removed,
    // what waited for its old connection is dropped unasked, and counts no more.)
    uint64_t begin() {
        ++busy_;
        showStatus();
        return sessions_of_;
    }
    void end(uint64_t of) {
        if (of == sessions_of_) --busy_;
        showStatus();
    }
    void sessionsChanged() {
        ++sessions_of_;
        busy_ = 0;
        more_busy_ = false;
        undone_ = 0;
    }

    // ── The list ────────────────────────────────────────────────────────────

    static std::string subjectOf(const Mail& m) { return m.subject.empty() ? fbx::xkit::tr("(no subject)") : m.subject; }
    static std::string senderOf(const Mail& m) {
        const auto a = addresses(m.from);
        return a.empty() ? fbx::xkit::tr("(unknown)") : a[0].shown();
    }

    void showStatus() {
        std::string s;
        if (!any()) s = "";
        else if (!error_.empty()) s = fbx::xkit::trf("Sync failed: {0}", {fbx::xkit::tr(error_)});
        else {
            s = uids_known_ ? count(uids_.size() + drafts_.size(), "message") : kept_.mails.empty() ? "" : count(kept_.mails.size(), "message");
            if (!query_.empty() && uids_known_) s = fbx::xkit::trf("Found: {0}", {count(uids_.size(), "message")});
            if (busy_) s += s.empty() ? fbx::xkit::tr("Syncing…") : "  " ICON_ROTATE_RIGHT;
        }
        status_->setColor(error_.empty() ? kDim : kWrong);
        if (status_->getText() != s) status_->setText(s);
    }

    void showList() {
        title_row_->clearChildren();
        title_->setText(any() ? nameOf(folder_) : fbx::xkit::tr("Mail"));
        title_row_->addChild(wide(title_));
        if (folder_.is == Folder::Is::Trash && !kept_.mails.empty() && query_.empty()) title_row_->addChild(button(fbx::xkit::tr("Empty Trash"), kRed, [this] { emptyTrash(); }));
        list_col_->clearChildren();
        drafts_ = any() && folder_.is == Folder::Is::Drafts && query_.empty() ? store::drafts(account()) : std::vector<Draft>{};
        for (const Draft& d : drafts_) {
            Mail m;
            m.to = d.to;
            m.subject = d.subject.empty() ? d.body.substr(0, d.body.find('\n')) : d.subject;
            m.date = d.changed;
            m.files = !d.files.empty();
            m.seen = true;
            listRow("draft:" + std::to_string(d.id), m, draft_ && draft_->id == d.id, d.to.empty() ? fbx::xkit::tr("Draft") : fbx::xkit::trf("Draft to {0}", {shownList(d.to)}), [this, d] {
                Draft whole = d;
                if (!store::loadFiles(account(), whole)) return Toast::show("This draft's files couldn't be read"), void();
                write(std::move(whole));
            });
        }
        showStatus();
        const bool outgoing = folder_.is == Folder::Is::Sent || folder_.is == Folder::Is::Drafts;
        for (const Mail& m : kept_.mails)
            listRow("mail:" + std::to_string(m.uid), m, open_uid_ == m.uid, outgoing ? fbx::xkit::trf("To: {0}", {shownList(m.to)}) : senderOf(m), [this, uid = m.uid] { open(uid); });
        if (kept_.mails.empty() && drafts_.empty() && any()) {
            auto none = label(fbx::xkit::tr(busy_ && !uids_known_ ? "Syncing…" : !query_.empty() ? "Nothing found" : "No messages"), 12.0f, kDim);
            none->setPadding(14.0f);
            list_col_->addChild(none);
        }
    }
    static std::string shownList(const std::string& list) {
        std::string out;
        for (const Address& a : addresses(list)) out += (out.empty() ? "" : ", ") + a.shown();
        return out.empty() ? list : out;
    }
    void listRow(const std::string& key, const Mail& m, bool here, const std::string& who, std::function<void()> then) {
        auto dot = column({});
        dot->setFixedSize(6.0f, 6.0f);
        dot->setBorderRadius(radius::pill(6.0f));
        if (m.seen) dot->setBackgroundColor(kClear); else dot->setBackgroundColor(ThemeRole::Accent);
        auto from = label(per::cut(who, 28), textSize(TextRole::Body), m.seen ? ThemeRole::TextSecondary : ThemeRole::Text);
        from->setFontWeight(m.seen ? 400 : 600);
        auto text = wide(column({from, label(per::cut(subjectOf(m), 36), 11.0f, kDim)}, 3.0f));
        auto side = std::make_shared<FlexColumn>(Widgets{label(shortDate(m.date), textSize(TextRole::Caption), kDim)});
        side->setCrossAxisAlignment(CrossAxisAlignment::End);
        if (m.files || m.answered) side->addChild(label(std::string(m.answered ? ICON_REPLY " " : "") + (m.files ? fbx::xkit::tr("file") : ""), textSize(TextRole::Caption), kDim));
        auto r = row({dot, text, side});
        r->setFixedSize(0.0f, 56.0f);
        r->setPadding(10.0f);
        auto b = std::make_shared<ButtonWidget>(r, std::move(then));
        b->setKey(key);                                // (still it when it's read now, or synced)
        b->setChosen(here);
        b->setBackgroundColor(here ? ThemeRole::AccentSubtle : !m.seen ? ThemeRole::SurfaceRaised : ThemeRole::Surface);
        b->setAccessibilityLabel(fbx::xkit::trf(m.seen ? "{0}, {1}, {2}" : "Unread, {0}, {1}, {2}", {who, subjectOf(m), shortDate(m.date)}));
        list_col_->addChild(b);
    }

    // ── Reading ─────────────────────────────────────────────────────────────

    void close() {
        open_uid_ = 0;
        message_.reset();
        showRight();
    }

    Mail* find(uint32_t uid) {
        for (Mail& m : kept_.mails) if (m.uid == uid) return &m;
        return nullptr;
    }

    void open(uint32_t uid) {
        Mail* m = find(uid);
        if (!m || !any()) return;
        if (!keepDraft()) return;
        open_uid_ = uid;
        message_.reset();
        reading_ = *m;
        load_error_.clear();
        if (!m->seen) mark(uid, true);
        std::string raw;
        if (store::message(account(), folder_.name, uid, raw)) message_ = std::make_shared<Message>(mail::read(raw));
        else {
            session().runFirst([this, uid, a = account(), name = folder_.name, view = view_](Imap* imap, const std::string& why) {
                std::string error = why, whole;
                uint32_t validity = 0;
                if (imap && (!imap->select(name, validity) || !imap->message(uid, whole))) error = imap->error();
                std::shared_ptr<Message> read;
                if (error.empty()) {
                    store::keepMessage(a, name, uid, whole);
                    read = std::make_shared<Message>(mail::read(whole));
                }
                XApplication::post([this, uid, view, error, read] {
                    if (view != view_ || uid != open_uid_) return;
                    message_ = read;
                    load_error_ = error;
                    if (!draft_) showRight();                // (not under the hands of who's writing by now)
                });
            });
        }
        showRight();
        showList();
    }

    // A message from a file: shown, and in no folder.
    void showFile(std::string raw) {
        if (!keepDraft()) return;
        open_uid_ = 0;
        message_ = std::make_shared<Message>(mail::read(raw));
        Summary s;
        for (const auto& [k, v] : message_->headers.list) s.header += k + ": " + v + "\r\n";
        reading_ = mailOf(s);
        load_error_.clear();
        showRight();
        showList();
    }

    void mark(uint32_t uid, bool seen) {
        if (Mail* m = find(uid)) m->seen = seen;
        if (reading_.uid == uid) reading_.seen = seen;
        if (seen) read_.insert(uid); else read_.erase(uid);
        act([uid, seen](Imap& imap) { return imap.mark({uid}, "\\Seen", seen); }, [this, uid] {
            read_.erase(uid);                    // it knows: what it says next counts
            countUnseen();
        });
    }

    // Something done to the folder that's open; a failure is said, and the list read again.
    void act(std::function<bool(Imap&)> what, std::function<void()> then = {}) {
        const uint64_t of = begin();
        ++undone_;
        session().runFirst([this, of, what = std::move(what), then = std::move(then), name = folder_.name](Imap* imap, const std::string& why) {
            std::string error = why;
            uint32_t validity = 0;
            if (imap && (!imap->select(name, validity) || !what(*imap))) error = imap->error();
            XApplication::post([this, of, error, then] {
                end(of);
                done(error.empty());
                if (error.empty()) { if (then) then(); return; }
                read_.clear();
                gone_.clear();
                Toast::show(fbx::xkit::trf("That didn't work: {0}", {fbx::xkit::tr(error)}), 6000);
                sync();
            });
        });
    }

    // One thing less that would be lost with the window. If it went wrong, the window that was
    // to close stays, and says so.
    void done(bool well) {
        undone_ = std::max(0, undone_ - 1);
        if (!well) closing_ = false;
        else if (closing_ && !undone_) XApplication::closeWindow();
    }

    void moveTo(uint32_t uid, const std::string& to, bool create, const std::string& said) {
        gone_.insert(uid);
        std::erase_if(kept_.mails, [uid](const Mail& m) { return m.uid == uid; });
        std::erase(uids_, uid);
        store::forget(account(), folder_.name, uid);
        act([uid, to, create](Imap& imap) {
            if (create) (void)imap.create(to);
            return imap.move({uid}, to);
        }, [this, said, create] {
            Toast::show(said);
            if (create) { folders_.clear(); sync(); }
            countUnseen();
        });
        close();
        showList();
    }
    void remove(uint32_t uid) {
        if (folders_.empty()) return Toast::show("Not connected to the server: nothing can be deleted now"), void();
        const Folder* trash = folderFor(Folder::Is::Trash);
        moveTo(uid, trash ? trash->name : "Trash", !trash, "Moved to Trash");
    }
    void emptyTrash() {
        Dialog::confirm("Empty the Trash?", fbx::xkit::trf("{0} will be gone for good, from the server too.", {count(uids_known_ ? uids_.size() : kept_.mails.size(), "message")}), "Empty Trash", [this] {
            if (folder_.is != Folder::Is::Trash) return;
            for (const Mail& m : kept_.mails) store::forget(account(), folder_.name, m.uid);
            kept_.mails.clear();
            uids_.clear();
            close();
            showList();
            act([](Imap& imap) { return imap.empty(); }, [this] { Toast::show("The Trash is empty"); sync(); });
        });
    }

    void showRight() {
        right_->clearChildren();
        account_save_ = nullptr;
        account_typed_ = nullptr;
        link_ = nullptr;
        if (draft_) return showForm();
        if (!message_ && !open_uid_) {
            auto none = label(fbx::xkit::tr(accounts_.empty() ? "Add an account to get started" : "Select a message"), 14.0f, kDim);
            none->setPadding(40.0f);
            none->setWrap(true);
            right_->addChild(none);
            return;
        }
        const Mail& m = reading_;
        auto subject = label(subjectOf(m), textSize(TextRole::Subtitle), ThemeRole::Text);
        subject->setFontWeight(600);
        auto head = column({subject, label(fbx::xkit::trf("From: {0}", {m.from}), textSize(TextRole::Body), kDim)}, 4.0f);
        if (!m.to.empty()) head->addChild(label(fbx::xkit::trf("To: {0}", {m.to}), textSize(TextRole::Body), kDim));
        if (!m.cc.empty()) head->addChild(label(fbx::xkit::trf("Cc: {0}", {m.cc}), textSize(TextRole::Body), kDim));
        if (m.date) head->addChild(label(longDate(m.date), textSize(TextRole::Caption), kDim));
        head->setPadding(16.0f);
        head->setBackgroundColor(ThemeRole::Surface);
        right_->addChild(head);

        auto buttons = row({});
        buttons->setPadding(8.0f);
        if (folder_.is == Folder::Is::Drafts && open_uid_) buttons->addChild(button(ICON_PENCIL " " + fbx::xkit::tr("Edit"), kBlue, [this] { editServerDraft(); }));
        else {
            buttons->addChild(button(ICON_REPLY " " + fbx::xkit::tr("Reply"), kGrey, [this] { reply(false); }));
            buttons->addChild(button(fbx::xkit::tr("Reply all"), kGrey, [this] { reply(true); }));
            buttons->addChild(button(ICON_ARROW_RIGHT " " + mailWord("Forward"), kGrey, [this] { forward(); }));
        }
        if (open_uid_) {
            buttons->addChild(button(fbx::xkit::tr(m.seen ? "Mark unread" : "Mark read"), kGrey, [this] {
                mark(open_uid_, !reading_.seen);
                showRight();
                showList();
            }));
            std::vector<MenuItem> places;
            for (const Folder& f : folders_)
                if (f.opens && f.name != folder_.name && f.is != Folder::Is::All && f.is != Folder::Is::Drafts)
                    places.push_back({nameOf(f), [this, f, uid = open_uid_] { if (uid == open_uid_) moveTo(uid, f.name, false, fbx::xkit::trf("Moved to {0}", {nameOf(f)})); }});
            if (!places.empty()) {
                auto move = button(fbx::xkit::tr("Move to…"), kGrey, nullptr);
                move->setOnPressed([places, here = std::weak_ptr(move)] { Menu::showBelow(here.lock(), places); });
                buttons->addChild(move);
            }
            if (folder_.is != Folder::Is::Trash) buttons->addChild(button(fbx::xkit::tr("Delete"), kRed, [this] { remove(open_uid_); }));
        }
        right_->addChild(buttons);

        if (message_ && !message_->files.empty()) {
            auto files = column({}, 4.0f);
            files->setPadding(8.0f);
            for (size_t i = 0; i < message_->files.size(); ++i) {
                const File& f = message_->files[i];
                auto open = button(fbx::xkit::tr("Open"), kGrey, [this, i] { openFile(i); });
                auto save = button(fbx::xkit::tr("Save…"), kGrey, [this, i] { saveFile(i); });
                open->setAccessibilityLabel(fbx::xkit::trf("Open {0}", {f.name}));
                save->setAccessibilityLabel(fbx::xkit::trf("Save {0}", {f.name}));
                files->addChild(row({wide(label(per::cut(f.name, 60) + "  (" + sizeText(f.data.size()) + ")", 12.0f, ThemeRole::Text)), open, save}));
            }
            if (message_->files.size() > 4) {
                auto some = std::make_shared<ScrollViewWidget>(files);
                some->setFixedSize(0.0f, 140.0f);
                right_->addChild(some);
            } else right_->addChild(files);
        }
        const std::string text = message_ ? (message_->text.empty() ? fbx::xkit::tr("(This message has no text.)") : message_->text)
                                          : load_error_.empty() ? fbx::xkit::tr("Loading…") : fbx::xkit::trf("This message couldn't be loaded: {0}", {fbx::xkit::tr(load_error_)});
        right_->addChild(body(text, message_ ? message_->links : std::vector<Link>{}));
    }

    // In a text area, which wraps it and lets it be selected and copied, not changed. Where the caret is on a link, a line below says where that goes.
    std::shared_ptr<Widget> body(const std::string& text, const std::vector<Link>& links) {
        auto area = std::make_shared<MultilineTextInputWidget>(text);
        area->setFontSize(textSize(TextRole::Body));
        area->setPadding(12.0f);
        area->setBackgroundColor(ThemeRole::Background);
        area->setAccessibilityLabel(fbx::xkit::tr("Message"));
        area->setReadOnly(true);
        if (!links.empty()) {
            // The links' pieces of each line, in the colour of a link. (The state is the line.)
            auto lines = std::make_shared<std::map<uint32_t, std::vector<TextSpan>>>();
            uint32_t line = 0;
            size_t start = 0, l = 0;
            for (size_t at = 0; at <= text.size() && l < links.size(); ++at) {
                if (at < text.size() && text[at] != '\n') continue;
                for (size_t k = l; k < links.size() && links[k].begin < at; ++k) {
                    const size_t b = std::max(links[k].begin, start), e = std::min(links[k].end, at);
                    if (b < e) (*lines)[line].push_back({static_cast<uint32_t>(b - start), static_cast<uint32_t>(e - start), TextStyle::Keyword});
                }
                while (l < links.size() && links[l].end <= at) ++l;
                start = at + 1;
                ++line;
            }
            area->setHighlighter([lines](uint32_t state, std::string_view, std::vector<TextSpan>& out) {
                if (const auto it = lines->find(state); it != lines->end()) out = it->second;
                return state + 1;
            });
        }
        link_ = row({});
        link_->setPadding(8.0f);
        link_->setFixedSize(0.0f, 40.0f);
        area->setOnCaret([this, links](MultilineTextInputWidget::Caret c) {
            std::string url;
            for (const Link& k : links) if (c.cursor >= k.begin && c.cursor <= k.end) url = k.url;
            if (url == link_shown_ || !link_) return;
            link_shown_ = url;
            link_->clearChildren();
            if (url.empty()) link_->setBackgroundColor(kClear); else link_->setBackgroundColor(ThemeRole::Surface);
            if (!url.empty()) {
                const bool to_write = url.starts_with("mailto:");
                link_->addChild(button(fbx::xkit::tr(to_write ? "Write" : "Open"), kBlue, [this, url] { follow(url); }));
                link_->addChild(wide(label(url.size() > 110 ? url.substr(0, 109) + "…" : url, textSize(TextRole::Body), ThemeRole::AccentText)));
            }
            XApplication::requestFrame();
        });
        link_shown_.clear();
        auto all = wide(column({wide(std::make_shared<ScrollViewWidget>(area))}));
        if (!links.empty()) all->addChild(link_);
        return all;
    }

    void follow(const std::string& url) {
        if (url.starts_with("mailto:")) return writeTo(url);
        launch("com.freebsdx.browser", url);
    }
    static void launch(const std::string& app, const std::string& what) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        ShellLaunchRequest req{};
        per::put(req.app_id_, app);
        std::optional<fbx::xserver::UniqueFd> beside;         // too long for the message: in memory
        if (what.size() < sizeof(req.file_path_)) std::memcpy(req.file_path_, what.data(), what.size());
        else beside = fbx::xserver::toShared(what);
        bus->Call("com.freebsdx.Shell", static_cast<uint32_t>(ShellOpcode::LaunchWithFile), {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, nullptr, std::move(beside));
    }

    void openFile(size_t i) {
        auto* bus = XApplication::getBus();
        if (!bus || !message_ || i >= message_->files.size()) return;
        const File& f = message_->files[i];
        const std::string path = store::putOut(f);
        if (path.empty()) { Toast::show("The file couldn't be written. Is the disk full?"); return; }
        MimeQueryRequest q{};
        q.is_path_ = 1;
        const std::string end = f.name.size() < sizeof(q.path_) ? f.name : f.name.substr(f.name.size() - (sizeof(q.path_) - 1));
        std::memcpy(q.path_, end.data(), end.size());
        bus->Call("com.freebsdx.MIME", static_cast<uint32_t>(MimeOpcode::QueryHandler), {reinterpret_cast<const uint8_t*>(&q), sizeof(q)}, [path](const XBusMessage& m) {
            MimeHandlerList h{};
            std::memcpy(&h, m.payload_, sizeof(h));
            h.handler_.app_id_[sizeof(h.handler_.app_id_) - 1] = '\0';
            h.handler_.app_name_[sizeof(h.handler_.app_name_) - 1] = '\0';
            // (Nor the Terminal: what came by mail isn't run.)
            if (!h.count_ || std::strcmp(h.handler_.app_id_, "com.freebsdx.terminal") == 0) { Toast::show("No app can open this kind of file. Save it instead."); return; }
            Toast::show(fbx::xkit::trf("Opening with {0}…", {fbx::xkit::tr(h.handler_.app_name_)}));
            launch(h.handler_.app_id_, path);
        });
    }
    void saveFile(size_t i) {
        auto* bus = XApplication::getBus();
        if (!bus || !message_ || i >= message_->files.size()) return;
        XFileDialog::pickToSave(*bus, fbx::xkit::tr("Save attachment"), message_->files[i].name, [message = message_, i](XFileDialog::Picked p) {
            if (p.cancelled) return;
            Toast::show(writeWhole(p.fd.get(), message->files[i].data) ? fbx::xkit::trf("Saved {0}", {message->files[i].name}) : fbx::xkit::tr("The file couldn't be written"));
        });
    }

    // ── Writing ─────────────────────────────────────────────────────────────

    static Draft fresh() {
        Draft d;
        d.id = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        return d;
    }

    // mailto:someone@example.com?subject=Hello&body=Text
    void writeTo(const std::string& uri) {
        const auto plain = [](const std::string& s) {
            std::string out;
            for (size_t i = 0; i < s.size(); ++i) {
                char* end = nullptr;
                const std::string hex = s.substr(i + 1, 2);
                const long v = s[i] == '%' && hex.size() == 2 ? std::strtol(hex.c_str(), &end, 16) : 0;
                if (end && *end == 0) { out += static_cast<char>(v); i += 2; }
                else out += s[i];
            }
            return validUtf8(out);
        };
        Draft d = fresh();
        const std::string rest = uri.substr(7);
        const auto q = rest.find('?');
        d.to = plain(rest.substr(0, q));
        for (size_t at = q; at != std::string::npos;) {
            const size_t next = rest.find('&', at + 1);
            const std::string one = rest.substr(at + 1, next == std::string::npos ? next : next - at - 1);
            at = next;
            const auto eq = one.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = lowered(one.substr(0, eq)), v = plain(one.substr(eq + 1));
            if (key == "subject") d.subject = v;              // (and nothing else: no files, no hidden copies)
            else if (key == "body") d.body = v;
            else if (key == "cc") d.cc = v;
            else if (key == "to") d.to += (d.to.empty() ? "" : ", ") + v;
        }
        write(std::move(d));
    }

    void answering(Draft& d) const {
        d.in_reply_to = reading_.id;
        d.references = reading_.references + (reading_.references.empty() ? "" : " ") + reading_.id;
        if (open_uid_) d.answers = folder_.name + "/" + std::to_string(open_uid_);
    }
    void reply(bool all) {
        if (!message_) return;
        Draft d = fresh();
        const std::string me = any() ? lowered(account().email) : "";
        auto to = addresses(reading_.reply_to.empty() ? reading_.from : reading_.reply_to);
        // One's own message again: to those it went to.
        if (!to.empty() && lowered(to[0].email) == me) to = addresses(reading_.to);
        d.to = text(to);
        if (all) {
            std::set<std::string> had{me};
            for (const Address& a : to) had.insert(lowered(a.email));
            std::vector<Address> cc;
            for (const std::string& list : {reading_.to, reading_.cc})
                for (const Address& a : addresses(list)) if (had.insert(lowered(a.email)).second) cc.push_back(a);
            d.cc = text(cc);
        }
        d.subject = replySubject(reading_.subject);
        d.body = "\n\n" + (reading_.date ? fbx::xkit::trf("On {0}, {1} wrote:", {longDate(reading_.date), senderOf(reading_)}) : fbx::xkit::trf("{0} wrote:", {senderOf(reading_)})) + "\n";
        for (size_t at = 0; at <= message_->text.size();) {
            size_t nl = std::min(message_->text.find('\n', at), message_->text.size());
            d.body += (message_->text[at] == '>' ? ">" : "> ") + message_->text.substr(at, nl - at) + "\n";
            at = nl + 1;
        }
        answering(d);
        write(std::move(d));
    }
    void forward() {
        if (!message_) return;
        Draft d = fresh();
        d.subject = forwardSubject(reading_.subject);
        d.body = "\n\n--- " + fbx::xkit::tr("Forwarded message") + " ---\n" + fbx::xkit::trf("From: {0}", {reading_.from}) + (reading_.date ? "\n" + fbx::xkit::trf("Date: {0}", {longDate(reading_.date)}) : "") + "\n" + fbx::xkit::trf("Subject: {0}", {reading_.subject}) + "\n" + fbx::xkit::trf("To: {0}", {reading_.to}) +
                 (reading_.cc.empty() ? "" : "\n" + fbx::xkit::trf("Cc: {0}", {reading_.cc})) + "\n\n" + message_->text + "\n";
        d.files = message_->files;
        write(std::move(d));
    }
    void editServerDraft() {
        if (!message_) return;
        Draft d = fresh();
        d.to = reading_.to;
        d.cc = reading_.cc;
        d.subject = reading_.subject;
        d.body = message_->text;
        d.files = message_->files;
        d.in_reply_to = message_->headers.get("In-Reply-To");
        d.references = reading_.references;
        d.server_uid = open_uid_;
        write(std::move(d));
    }

    void write(Draft d) {
        if (!keepDraft()) return;
        draft_ = std::make_unique<Draft>(std::move(d));
        draft_changed_ = !draft_->files.empty();
        files_changed_ = draft_changed_;
        sending_ = false;
        showRight();
        if (folder_.is == Folder::Is::Drafts) showList();
    }

    // What's written goes to the drafts and the form closes; nothing to do if none is open.
    // False if it couldn't: it's nowhere else, so the form stays.
    bool keepDraft(bool say = true) {
        if (!draft_) return true;
        if (!saveDraft()) {
            if (say) Toast::show(any() ? "The draft couldn't be saved. Is the disk full?" : "Add an account first.", 5000);
            return false;
        }
        draft_.reset();
        showRight();
        if (folder_.is == Folder::Is::Drafts) showList();
        return true;
    }
    bool saveDraft() {
        if (!draft_ || !draft_changed_) return true;
        if (!any()) return draft_->empty();
        draft_changed_ = false;
        if (draft_->empty()) { store::remove(account(), draft_->id); return true; }
        draft_->changed = std::time(nullptr);
        const bool ok = store::save(account(), *draft_, files_changed_);
        if (ok) files_changed_ = false;
        else { draft_changed_ = true; save_at_ = Clock::now() + std::chrono::seconds(5); }     // (and again)
        if (draft_said_) {
            draft_said_->setColor(ok ? kDim : kWrong);
            draft_said_->setText(ok ? fbx::xkit::trf("Draft saved  {0}", {clockText(draft_->changed)}) : fbx::xkit::tr("The draft couldn't be saved. Is the disk full?"));
        }
        return ok;
    }
    void changed() {
        draft_changed_ = true;
        save_at_ = Clock::now() + std::chrono::milliseconds(800);
    }

    void attach(const std::string& name, std::string data) {
        if (!draft_ || sending_) return;
        size_t all = data.size();
        for (const File& f : draft_->files) all += f.data.size();
        if (all > kMostFiles) { Toast::show("Mail servers take no more than 25 MB in a message", 5000); return; }
        draft_->files.push_back({name, typeOf(name), std::move(data)});
        files_changed_ = true;
        changed();
        showFiles();
    }

    void pickToAttach(const std::string& dir) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        // The sandbox opens no paths: the user picks, and it's read at once.
        XFileDialog::pickSeveral(*bus, fbx::xkit::tr("Attach Files"), dir, "", [this](std::vector<XFileDialog::Picked> picked) {
            for (XFileDialog::Picked& p : picked) {
                if (p.cancelled || !draft_) return;
                std::string data;
                if (!p.fd || !readAllFd(p.fd.get(), data, kMostFiles)) { Toast::show(p.error.empty() ? fbx::xkit::tr("That file couldn't be attached: it may be over 25 MB") : fbx::xkit::trf("That file couldn't be attached: {0}", {p.error}), 5000); return; }
                attach(p.path.substr(p.path.find_last_of('/') + 1), std::move(data));
            }
        });
    }

    void showFiles() {
        files_col_->clearChildren();
        for (size_t i = 0; i < draft_->files.size(); ++i) {
            auto away = button(" " ICON_CLOSE " ", kGrey, [this, i] {
                if (sending_ || !draft_ || i >= draft_->files.size()) return;
                draft_->files.erase(draft_->files.begin() + static_cast<std::ptrdiff_t>(i));
                files_changed_ = true;
                changed();
                showFiles();
            });
            away->setAccessibilityLabel(fbx::xkit::trf("Remove {0}", {draft_->files[i].name}));
            files_col_->addChild(row({away, label(per::cut(draft_->files[i].name, 60) + "  (" + sizeText(draft_->files[i].data.size()) + ")", 12.0f, ThemeRole::Text)}));
        }
    }

    void showForm() {
        auto form = wide(column({}, 8.0f));
        form->setPadding(20.0f);
        auto heading = label(fbx::xkit::tr("New Message"), textSize(TextRole::Subtitle), ThemeRole::Text);
        heading->setFontWeight(600);
        draft_said_ = label("", textSize(TextRole::Caption), kDim);
        form->addChild(row({heading, button(fbx::xkit::tr("Send") + " " ICON_SEND, kBlue, [this] { send(); }), button(fbx::xkit::tr("Discard"), kRed, [this] { discard(); }), wide(draft_said_)}, 10.0f));

        const auto field = [&](const char* name, std::string Draft::*which, bool people) {
            auto in = std::make_shared<TextInputWidget>((*draft_).*which);
            in->setFontSize(textSize(TextRole::Body));
            in->setFixedSize(0.0f, 28.0f);
            in->setPadding(6.0f);
            in->setBorderRadius(radius::control);
            in->setBackgroundColor(ThemeRole::Background);
            in->setAccessibilityLabel(mailWord(name));
            auto l = label(mailWord(name), textSize(TextRole::Body), kDim);
            l->setFixedSize(56.0f, 20.0f);
            form->addChild(row({l, wide(in)}));
            auto hints = row({}, 6.0f);
            if (people) form->addChild(hints);
            in->setOnChanged([this, which, people, hints, weak = std::weak_ptr(in)](const std::string& v) {
                if (!draft_) return;
                (*draft_).*which = v;
                changed();
                if (people) suggest(v, hints, weak.lock());
            });
            return in;
        };
        auto to = field("To", &Draft::to, true);
        auto cc = field("Cc", &Draft::cc, true);
        auto subject = field("Subject", &Draft::subject, false);

        form->addChild(row({button(fbx::xkit::tr("Attach…"), kGrey, [this] { pickToAttach(""); })}));
        files_col_ = column({}, 4.0f);
        form->addChild(files_col_);
        showFiles();

        auto text = std::make_shared<MultilineTextInputWidget>(draft_->body);
        text->setPlaceholder(fbx::xkit::tr("Write your message…"));
        text->setFontSize(textSize(TextRole::Body));
        text->setPadding(12.0f);
        text->setBackgroundColor(ThemeRole::Background);
        text->setAccessibilityLabel(fbx::xkit::tr("Message"));
        text->setOnChanged([this](const std::string& v) {
            if (!draft_) return;
            start_.reset();
            draft_->body = v;
            changed();
        });
        (draft_->to.empty() ? to->setAutofocus(true) : text->setAutofocus(true));
        // Enter goes on to the next field, past the names offered, and then to the message.
        const auto on_to = [](const std::shared_ptr<Widget>& next) {
            return [weak = std::weak_ptr(next)](const std::string&) { if (const auto w = weak.lock()) XApplication::focusWidget(w); };
        };
        to->setOnSubmit(on_to(cc));
        cc->setOnSubmit(on_to(subject));
        subject->setOnSubmit(on_to(text));
        // An answer goes above what it answers.
        start_.reset();
        if (draft_->body.starts_with("\n\n")) {
            start_ = text;
            text->setOnCaret([this](MultilineTextInputWidget::Caret c) { if (c.cursor == 0) start_.reset(); });
        }
        auto scroll = wide(std::make_shared<ScrollViewWidget>(text));
        form->addChild(scroll);
        right_->addChild(form);
    }

    // People in Contacts whose name or address has what's being typed after the last comma.
    void suggest(const std::string& typed, const std::shared_ptr<FlexRow>& hints, const std::shared_ptr<TextInputWidget>& in) {
        const auto comma = typed.rfind(',');
        const std::string last = trimmed(comma == std::string::npos ? typed : typed.substr(comma + 1));
        hints->clearChildren();
        const uint64_t asked = ++suggest_;
        auto* bus = XApplication::getBus();
        if (!bus || !in || last.size() < 2 || last.ends_with('>')) return;
        const std::string before = comma == std::string::npos ? "" : typed.substr(0, comma + 1) + " ";
        for (uint32_t page = 0; page < 4; ++page) {
            ContactsSearchRequest q{};
            q.page_ = page;
            per::put(q.query_, last);
            bus->Call("com.freebsdx.Contacts", static_cast<uint32_t>(ContactsOpcode::Search), {reinterpret_cast<const uint8_t*>(&q), sizeof(q)},
                      [this, asked, hints, in, before](const XBusMessage& m) {
                ContactsListPage p{};
                std::memcpy(&p, m.payload_, sizeof(p));
                const ContactEntry& e = p.entry_;
                const auto str = [](const auto& field) { return std::string(field, ::strnlen(field, sizeof(field))); };
                if (asked != suggest_ || !p.valid_ || !e.email_[0]) return;
                const Address a{trimmed(fbx::shared::personal::fullName(str(e.first_name_), str(e.last_name_))), str(e.email_)};
                hints->addChild(button(per::cut(a.shown(), 24), kGrey, [hints, in, whole = before + a.text() + ", "] {
                    in->setText(whole);
                    if (in->onChange()) in->onChange()(whole);
                    hints->clearChildren();
                    XApplication::focusWidget(in);
                }));
            });
        }
    }

    void discard() {
        if (!draft_ || sending_) return;
        const auto away = [this] {
            if (!draft_) return;
            store::remove(account(), draft_->id);
            draft_.reset();
            showRight();
            showList();
        };
        if (draft_->empty() || !any()) { draft_.reset(); showRight(); return; }
        Dialog::confirm("Discard this message?", "What you've written will be gone.", "Discard", away);
    }

    void send() {
        if (!draft_ || sending_) return;
        const auto wrong = [this](const std::string& s) {
            draft_said_->setColor(kWrong);
            draft_said_->setText(fbx::xkit::tr(s));
        };
        if (!any()) return wrong("Add an account first.");
        Outgoing m;
        for (const auto& [typed, list] : std::initializer_list<std::pair<const std::string*, std::vector<Address>*>>{{&draft_->to, &m.to}, {&draft_->cc, &m.cc}}) {
            *list = addresses(*typed);
            // Whatever isn't an address would silently not get it.
            size_t pieces = 0;
            bool quoted = false, some = false;
            for (const char c : *typed + ",") {
                if (c == '"') quoted = !quoted;
                if (!quoted && (c == ',' || c == ';')) { pieces += some; some = false; }
                else if (c != ' ') some = true;
            }
            for (const Address& a : *list) if (!plausible(a)) return wrong(fbx::xkit::trf("“{0}” isn't an email address.", {a.email}));
            if (pieces != list->size()) return wrong(fbx::xkit::tr(typed == &draft_->to ? "There's something in “To” that isn't an email address." : "There's something in “Cc” that isn't an email address."));
        }
        if (m.to.empty()) return wrong("Who is it for? Fill in “To”.");
        const Account a = account();
        m.from = {a.display_name, a.email};
        m.subject = draft_->subject;
        m.body = draft_->body;
        m.in_reply_to = draft_->in_reply_to;
        m.references = draft_->references;
        m.files = draft_->files;
        saveDraft();
        sending_ = true;
        ++undone_;                                            // (till its copy is in Sent)
        draft_said_->setColor(ThemeRole::Success);
        draft_said_->setText(fbx::xkit::tr("Sending…"));
        std::vector<Address> all = m.to;
        all.insert(all.end(), m.cc.begin(), m.cc.end());
        fbx::aside([this, a, all, m = std::move(m), d = *draft_]() {
            const std::string message = mail::write(m, std::time(nullptr), newId(a.email));
            const std::string error = mail::send(a, all, message);
            XApplication::post([this, a, d, message, error] { sent(a, d, message, error); });
        });
    }

    void sent(const Account& a, const Draft& d, const std::string& message, const std::string& error) {
        const bool here = draft_ && draft_->id == d.id;
        if (!error.empty()) {
            done(false);
            // (Its draft was saved before.)
            if (here) {
                sending_ = false;
                draft_said_->setColor(kWrong);
                draft_said_->setText(fbx::xkit::trf("Not sent: {0}", {fbx::xkit::tr(error)}));
            } else Toast::show(fbx::xkit::trf("“{0}” wasn't sent: {1}. It's in Drafts.", {per::cut(d.subject, 40), fbx::xkit::tr(error)}), 8000);
            return;
        }
        store::remove(a, d.id);
        if (here) {
            draft_.reset();
            sending_ = false;
            showRight();
        }
        if (folder_.is == Folder::Is::Drafts) showList();
        Toast::show("The message was sent");
        size_t i = 0;
        while (i < accounts_.size() && accounts_[i].id != a.id) ++i;
        if (i == accounts_.size()) return done(true);
        // A copy in Sent (Gmail puts one there itself), and a mark on what it answers.
        const bool keeps = lowered(a.smtp_host).ends_with("gmail.com");
        sessions_[i]->run([this, message, d, keeps](Imap* imap, const std::string& why) {
            std::string error = why;
            if (imap) {
                std::vector<Folder> folders;
                std::string to, drafts, trash;
                if (imap->folders(folders))
                    for (const Folder& f : folders) {
                        if (f.is == Folder::Is::Sent) to = f.name;
                        if (f.is == Folder::Is::Drafts) drafts = f.name;
                        if (f.is == Folder::Is::Trash) trash = f.name;
                    }
                if (to.empty()) { to = "Sent"; if (!keeps) (void)imap->create(to); }
                if (!keeps && !imap->append(to, message, "\\Seen")) error = imap->error();
                uint32_t validity = 0;
                if (const auto slash = d.answers.rfind('/'); slash != std::string::npos && imap->select(d.answers.substr(0, slash), validity))
                    (void)imap->mark({static_cast<uint32_t>(std::strtoul(d.answers.c_str() + slash + 1, nullptr, 10))}, "\\Answered", true);
                if (d.server_uid && !drafts.empty() && !trash.empty() && imap->select(drafts, validity)) (void)imap->move({d.server_uid}, trash);
            }
            XApplication::post([this, error] {
                done(error.empty());
                if (!error.empty()) Toast::show(fbx::xkit::trf("It was sent, but no copy could be put in Sent: {0}", {fbx::xkit::tr(error)}), 8000);
                if (!draft_) sync();
            });
        });
    }

    // ── Each frame ──────────────────────────────────────────────────────────

    void frame() {
        if (const auto text = start_.lock()) text->select(0, 0);      // (nothing until it's on screen)
        if (draft_ && draft_changed_ && Clock::now() >= save_at_) saveDraft();
        if (list_->onScreen() && list_->below() < 600.0f) more();
        if (Clock::now() >= look_at_) look();
    }

    std::vector<Account> accounts_;
    std::vector<std::unique_ptr<Session>> sessions_;          // one for each
    int account_ = -1;
    std::vector<Folder> folders_;
    Folder folder_;
    std::string query_;
    uint64_t view_ = 0;                    // another folder or search: late answers are for the one before
    std::vector<uint32_t> uids_;           // all of the folder's (or found), oldest first
    bool uids_known_ = false, more_busy_ = false;
    Kept kept_;                            // those in the list
    std::set<uint32_t> read_, gone_;       // done here, and maybe not yet there
    std::vector<Draft> drafts_;
    int busy_ = 0, undone_ = 0;            // what's asked of the servers; of that, what must not be lost
    uint64_t sessions_of_ = 0;             // one more with each change of the accounts
    bool closing_ = false;                 // the window goes once nothing is undone
    std::string error_, load_error_, link_shown_;
    struct Looked { uint32_t validity = 0, top = 0; };
    std::map<std::string, Looked> looked_;                    // account → the newest there was
    Clock::time_point look_at_ = Clock::time_point::max(), save_at_{};

    uint32_t open_uid_ = 0;
    Mail reading_;
    std::shared_ptr<Message> message_;     // null while it's loading

    std::unique_ptr<Draft> draft_;         // being written
    bool draft_changed_ = false, files_changed_ = false, sending_ = false;
    uint64_t suggest_ = 0;
    std::function<void()> account_save_;   // an account's form is open: Enter in it,
    std::function<bool()> account_typed_;  // and whether something was typed there

    uint32_t wanted_ = 0;                  // a message to open once the list has it
    std::shared_ptr<FlexColumn> accounts_col_, folders_col_, list_col_, right_, files_col_;
    std::shared_ptr<FlexRow> title_row_, link_;
    std::shared_ptr<TextWidget> title_, status_, draft_said_;
    std::shared_ptr<TextInputWidget> search_;
    std::weak_ptr<MultilineTextInputWidget> start_;
    std::shared_ptr<ScrollViewWidget> list_;
};

}  // namespace

int main(int argc, char** argv) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    ::tzset();
    store::open();
    loadCertificates();
    loadEncodings();

    // xshell opens files with "--open <path>"; a bare path works too.
    std::string open;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--open") { if (i + 1 < argc) open = argv[i + 1]; break; }
        if (!a.empty() && a[0] != '-') { open = a; break; }
    }
    if (!open.empty() && !open.starts_with("mailto:") && !open.starts_with("mail:")) {
        std::ifstream f(open, std::ios::binary);
        open.assign(std::istreambuf_iterator<char>(f), {});
        if (open.starts_with("mailto:")) open.clear();
    }
    static App app;
    return XApplication::Run(app.build(), "/tmp/freebsdx.sock", /*sandboxed=*/false, /*is_shell=*/false, [open](XBusClient& bus) { app.start(bus, open); });
}
