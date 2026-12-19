// velocity-recovery: Velocity OS Recovery, the window of Recovery's session (os/debian/recovery). As macOS
// Recovery's: a list of what can be done, one chosen, Continue.
//   Reinstall Velocity OS        the copy kept in Recovery written over the System that starts; Data stays
//   Go Back to the Previous Version   the other System (the one before the last update) from now on
//   Disk Utility, Terminal       the apps, as the administrator
//   Logs                         the installed system's journal: what its last start said (velocity-logs journal DIR)
//   Reset Password               a new password for one of its accounts
//   Startup Disk                 which System starts, and debug mode (every start shows its messages)
//   Erase Velocity OS            everything on Data deleted, then set up again with a new account (encrypted
//                                again when it was); the Setup Assistant opens at its first login
// An encrypted Data asks for its passphrase before Logs and Reset Password.
// The work is velocity-recovery-helper's (session/), run as root (Recovery's session is root's).
//   velocity-recovery            the window (velocityos-recovery-start opens it again when it closes)
//   velocity-recovery startup    Startup Disk alone (the Velocity menu's Startup Disk…)
//   velocity-recovery logs       Logs of the installed system (the menu bar's Utilities)
// Tests: VELOCITY_FAKE_RECOVERY=1 (or =locked, =none, =failed) makes up the computer; nothing runs.
#include "apps/installer/common.h"
#include "sphere/app.h"
#include "sphere/system.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

using namespace sphere;
using namespace text;
namespace fs = std::filesystem;

namespace {

constexpr int kW = 700, kH = 620;
constexpr float kTop = 44, kPad = 24;
const Color kGreen = Color::rgb(52, 199, 89), kRed = Color::rgb(255, 59, 48), kOrange = Color::rgb(255, 149, 0);

const char* fakeMode() { return getenv("VELOCITY_FAKE_RECOVERY"); }

std::string exeDir() {
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec).parent_path().string();
}
// velocity-recovery-helper: installed beside the apps (libexec), else this checkout's (build/../session)
std::string helperPath() {
    for (const char* rel : {"/../libexec/velocityos/velocity-recovery-helper", "/../session/velocity-recovery-helper",
                            "/../../session/velocity-recovery-helper"}) {
        std::string p = exeDir() + rel;
        if (fs::exists(p)) return fs::weakly_canonical(p).string();
    }
    return "velocity-recovery-helper";
}

std::string sizeStr(uint64_t b) {
    const char* u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = (double)b;
    int i = 0;
    while (v >= 1000 && i < 4) v /= 1000, i++;
    char buf[32];
    snprintf(buf, sizeof buf, i == 0 || v >= 100 ? "%.0f %s" : "%.1f %s", v, u[i]);
    return buf;
}

// an account name from a full name: the first word, lowercase (as the installer's)
std::string accountFrom(const std::string& full) {
    std::string out;
    for (char c : full.substr(0, full.find(' '))) {
        c = (char)tolower((unsigned char)c);
        if (isalnum((unsigned char)c) || c == '-' || c == '_') out += c;
    }
    while (!out.empty() && (isdigit((unsigned char)out[0]) || out[0] == '-')) out.erase(0, 1);
    return out.substr(0, 32);
}

std::string sentence(const std::string& e);   // (below)

// the list's rows
enum Opt { OReinstall, OPrevious, ODiskUtil, OTerminal, OLogs, OPassword, OStartup, OErase, OCount };
enum Page { PList, PReinstall, PWorking, PDone, PStartup, PUnlock, PPassword, PErase };
enum Alert { ANone, APrevious, AErase };

class Recovery : public App {
public:
    Recovery() : App(*findApp("recovery"), kW, kH) {}

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return kTop; }
    bool resizable() const override { return false; }

    void started(const std::vector<std::string>& args) override {
        signal(SIGPIPE, SIG_IGN);
        for (auto& a : args) {
            if (a == "startup") mode_ = "startup";
            else if (a == "logs") mode_ = "logs";
        }
        setTitle(title());
        refresh();
    }
    void languageChanged() override { setTitle(title()); }
    bool mayClose(Closing) override { return !busy_; }

    void tick() override;
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    std::vector<Menu> menus() override {
        return {{tr("Utilities"),
                 {{tr("Disk Utility"), "", 1}, {tr("Terminal"), "", 2}, {tr("Logs"), "", 3}, separator(),
                  {tr("Startup Disk…"), "", 4}}}};
    }
    void action(int id) override {
        if (busy_) return;
        if (id == 1) choose(ODiskUtil);
        else if (id == 2) choose(OTerminal);
        else if (id == 3) choose(OLogs);
        else if (id == 4) choose(OStartup);
        redraw();
    }

private:
    std::string mode_;                            // "", "startup", "logs"
    std::map<std::string, std::string> st_;       // velocity-recovery-helper status
    bool loaded_ = false;
    bool focused_ = false, recheck_ = false;    // back in front (from Terminal, Disk Utility): read the status again
    int page_ = PList, sel_ = OReinstall, alert_ = ANone;
    Presence alertShown_;

    // the helper at work
    bool busy_ = false;
    pid_t child_ = -1;
    int fd_ = -1;
    std::string buf_, error_, stepText_;
    std::vector<std::string> out_;
    float progress_ = 0;
    std::function<void(bool)> done_;
    // (fake)
    float fakeAt_ = -1;
    std::vector<std::string> fakeArgs_;

    // pages
    std::string workTitle_, doneTitle_, doneBody_;
    bool doneOk_ = true, doneRestart_ = false;
    std::function<void()> afterUnlock_;
    TextEdit pass_, pass2_, unlockPass_;
    TextEdit full_, acct_, epass_, epass2_, cpass_, cpass2_;   // Erase: the new account, the new passphrase
    bool acctEdited_ = false;
    TextEdit* focus_ = nullptr;
    float caretT0_ = 0;
    std::string unlockError_, passError_;
    std::vector<std::pair<std::string, std::string>> users_;   // name, full name
    int user_ = 0;
    std::string startSlot_ = "a";
    bool startDebug_ = false;
    std::string journal_;

    std::string title() const { return mode_ == "startup" ? tr("Startup Disk") : tr("Velocity OS Recovery"); }
    std::string s(const std::string& k) const {
        auto it = st_.find(k);
        return it == st_.end() ? "" : it->second;
    }
    bool found() const { return s("found") == "1"; }
    std::string slotName(const std::string& sl) const { return sl == "b" ? "B" : "A"; }
    std::string other() const { return s("slot") == "b" ? "a" : "b"; }
    bool enabled(int o) const {
        if (!loaded_) return false;
        switch (o) {
        case OReinstall: return found() && !s("copy").empty();
        case OPrevious: return found() && !s("ver_" + other()).empty();
        case OLogs: case OPassword: case OStartup: case OErase: return found();
        default: return true;
        }
    }

    // ---- the helper
    void runHelper(std::vector<std::string> args, const std::string& input, std::function<void(bool)> done);
    void readMore();
    void finish(bool ok);
    void fakeOutput();
    void parseStatus() {
        st_.clear();
        for (auto& l : out_) {
            size_t eq = l.find('=');
            if (eq != std::string::npos && l.rfind("LOG ", 0) != 0) st_[l.substr(0, eq)] = l.substr(eq + 1);
        }
    }
    void refresh() {
        runHelper({"status"}, "", [this](bool) {
            parseStatus();
            loaded_ = true;
            if (!enabled(sel_)) {
                for (int i = 0; i < OCount; i++)
                    if (enabled(i)) { sel_ = i; break; }
            }
            if (mode_ == "startup") openStartup();
            else if (mode_ == "logs") choose(OLogs);
            redraw();
        });
    }

    // ---- what the options do
    void choose(int o);
    void withData(std::function<void()> then);
    void mountThen(std::function<void()> then);
    void openStartup() {
        startSlot_ = s("slot").empty() ? "a" : s("slot");
        startDebug_ = s("debug") == "1";
        page_ = PStartup;
    }
    void done(bool ok, const std::string& title, const std::string& body, bool restart) {
        page_ = PDone;
        doneOk_ = ok;
        doneTitle_ = title;
        doneBody_ = ok ? body : (error_.empty() ? tr("Something went wrong.") : sentence(error_));
        doneRestart_ = ok && restart;
        redraw();
    }
    void restart() {
        if (fakeMode()) { quit(); return; }
        runHelper({"release"}, "", [](bool) {
            pid_t p = fork();
            if (p == 0) {
                execlp("systemctl", "systemctl", "--no-wall", "reboot", (char*)nullptr);
                _exit(127);
            }
        });
    }
    void back() {
        if (mode_ == "startup" || mode_ == "logs") { quit(); return; }
        page_ = PList;
        focus_ = nullptr;
        error_.clear();
        refresh();
    }
    void setFocus(TextEdit* t) {
        focus_ = t;
        caretT0_ = now();
    }

    // ---- painting
    void text(Font f, float size, float x, float y, const std::string& str, Color c) {
        ts().draw(r(), f, size, x, y, str, c);
    }
    float para(Font f, float size, float x, float y, float w, const std::string& str, Color c, float lh = 0) {
        return inst::paragraph(r(), ts(), f, size, x, y, w, str, c, lh);
    }
    void centred(Font f, float size, const Rect& box, float y, const std::string& str, Color c, float lh) {
        auto lines = inst::wrap(ts(), f, size, str, box.w);
        for (size_t i = 0; i < lines.size(); i++)
            text(f, size, box.cx() - ts().measure(f, size, lines[i]) / 2, y + i * lh, lines[i], c);
    }
    ui::Node& node(ui::Node& root, const Rect& f, const std::string& hit = "") {
        ui::Node& n = layout().box().absolute(f.x, f.y).size(f.w, f.h);
        if (!hit.empty()) n.hit(hit);
        root.add(n);
        return n;
    }
    void button(ui::Node& root, const Rect& f, const std::string& label, const std::string& hit, bool primary,
                bool enabled = true, bool destructive = false);
    void field(ui::Node& root, const Rect& f, TextEdit& t, const std::string& hit, const std::string& placeholder);
    float buttonW(const std::string& l) { return std::max(96.f, ts().measure(Medium, 13, l) + 36); }
    // the option's picture: its app's icon, else a symbol on a tile
    void optIcon(const Rect& f, int o);
    void bigIcon(const Rect& f, const char* sym, Color c);

    void buildList(ui::Node& root, const Rect& C, bool focused);
    void buildReinstall(ui::Node& root, const Rect& C);
    void buildWorking(ui::Node& root, const Rect& C);
    void buildDone(ui::Node& root, const Rect& C);
    void buildStartup(ui::Node& root, const Rect& C);
    void buildUnlock(ui::Node& root, const Rect& C);
    void buildPassword(ui::Node& root, const Rect& C);
    void buildErase(ui::Node& root, const Rect& C);
    void buildAlert(ui::Node& root, const Rect& W);
    bool eraseReady() const;
    std::string eraseProblem() const;
    std::vector<TextEdit*> eraseFields() {
        std::vector<TextEdit*> f = {&full_, &acct_, &epass_, &epass2_};
        if (s("encrypted") == "1") f.insert(f.end(), {&cpass_, &cpass2_});
        return f;
    }
};

const char* const kOptTitles[OCount] = {N_("Reinstall Velocity OS"), N_("Go Back to the Previous Version"),
                                        N_("Disk Utility"), N_("Terminal"), N_("Logs"), N_("Reset Password"),
                                        N_("Startup Disk"), N_("Erase Velocity OS")};
const char* const kOptSymbols[OCount] = {"arrow.clockwise", "arrow.uturn.backward", "", "", "", "key",
                                         "internaldrive.fill", "eraser"};
const char* const kOptApps[OCount] = {"", "", "diskutil", "terminal", "logs", "", "", ""};

// what velocity-recovery-helper says (STEP lines, and ERROR's that are always the same), shown through tr()
[[maybe_unused]] const char* const kHelperText[] = {
    N_("Checking the copy of Velocity OS"), N_("Writing Velocity OS"), N_("Checking what was written"),
    N_("Installing the boot loader"), N_("Reading this computer's settings"), N_("Erasing Velocity OS"),
    N_("Encrypting the disk"), N_("Formatting"), N_("Setting up the system"),
    N_("Velocity OS isn't installed on this computer"), N_("the EFI system partition can't be mounted"),
    N_("Data is locked"), N_("Data can't be mounted (Disk Utility's First Aid may repair it)"),
    N_("the System that starts isn't there"), N_("the System can't be read: reinstall Velocity OS"),
    N_("there's no copy of Velocity OS here to reinstall"), N_("not a Velocity OS System file"),
    N_("the System's partition isn't there"), N_("this Velocity OS is bigger than its partition"),
    N_("writing Velocity OS failed"), N_("what was written differs from the copy: a bad disk?"),
    N_("the boot loader couldn't be installed"), N_("there's no other version of Velocity OS"),
    N_("the password couldn't be changed"), N_("Data is in use"), N_("the disk couldn't be encrypted"),
    N_("Data couldn't be formatted"), N_("Velocity OS couldn't be set up again"), N_("wrong passphrase")};

// a helper's ERROR as a sentence: translated, its first letter a capital (English), a full stop
std::string sentence(const std::string& e) {
    std::string t = tr(e);
    if (!t.empty() && t[0] >= 'a' && t[0] <= 'z') t[0] = (char)(t[0] - 'a' + 'A');
    if (!t.empty() && t.back() != '.' && t.back() != '?' && (unsigned char)t.back() < 0x80) t += '.';
    return t;
}

// ================================================================ the helper
void Recovery::runHelper(std::vector<std::string> args, const std::string& input, std::function<void(bool)> done) {
    if (busy_) return;
    busy_ = true;
    out_.clear();
    error_.clear();
    stepText_.clear();
    progress_ = 0;
    done_ = std::move(done);
    if (fakeMode()) {
        fakeArgs_ = args;
        fakeAt_ = now();
        animate();
        return;
    }
    args.insert(args.begin(), helperPath());
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) {
        error_ = tr("Recovery's helper couldn't be started.");
        finish(false);
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0) dup2(nul, 2);
        std::vector<char*> av;
        for (auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
        av.push_back(nullptr);
        execv(av[0], av.data());
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    if (pid < 0) {
        close(in[1]);
        close(out[0]);
        error_ = tr("Recovery's helper couldn't be started.");
        finish(false);
        return;
    }
    child_ = pid;
    if (!input.empty()) (void)!write(in[1], input.data(), input.size());
    close(in[1]);
    fd_ = out[0];
    fcntl(fd_, F_SETFL, O_NONBLOCK);
    watchFd(fd_, [this] { readMore(); });
}

void Recovery::readMore() {
    char b[4096];
    for (;;) {
        ssize_t n = read(fd_, b, sizeof b);
        if (n > 0) {
            buf_.append(b, n);
            size_t nl;
            while ((nl = buf_.find('\n')) != std::string::npos) {
                std::string l = buf_.substr(0, nl);
                buf_.erase(0, nl + 1);
                if (l.rfind("STEP ", 0) == 0) {
                    char* end = nullptr;
                    progress_ = std::max(progress_, strtof(l.c_str() + 5, &end));
                    stepText_ = end && *end ? tr(std::string(end + 1)) : "";
                } else if (l.rfind("PROGRESS ", 0) == 0) {
                    progress_ = std::max(progress_, strtof(l.c_str() + 9, nullptr));
                } else if (l.rfind("ERROR ", 0) == 0) {
                    error_ = l.substr(6);
                }
                out_.push_back(l);
            }
            redraw();
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        unwatchFd(fd_);
        close(fd_);
        fd_ = -1;
        int status = 0;
        if (child_ > 0) waitpid(child_, &status, 0);
        child_ = -1;
        finish(WIFEXITED(status) && WEXITSTATUS(status) == 0 && error_.empty());
        break;
    }
}

void Recovery::finish(bool ok) {
    busy_ = false;
    if (!ok && error_.empty()) error_ = tr("Recovery's helper stopped.");
    auto d = std::move(done_);
    done_ = nullptr;
    if (d) d(ok);
    redraw();
}

// VELOCITY_FAKE_RECOVERY: what the helper would say, after a moment (reinstalling: a while)
void Recovery::fakeOutput() {
    std::string what = fakeMode();
    const std::string& cmd = fakeArgs_[0];
    float t = now() - fakeAt_;
    if (cmd == "reinstall" || cmd == "erase") {
        progress_ = std::min(100.f, t * 30);
        stepText_ = cmd == "erase" ? (progress_ < 60 ? tr("Erasing Velocity OS") : tr("Setting up the system"))
                    : progress_ < 85 ? tr("Writing Velocity OS") : tr("Installing the boot loader");
        if (progress_ < 100) { animate(); return; }
    } else if (t < 0.6f) {
        animate();
        return;
    }
    fakeAt_ = -1;
    bool ok = true;
    if (cmd == "status") {
        out_ = {"reason=" + std::string(what == "failed" ? "boot-failed" : ""), "copy=13 (2026.12.19.r64)"};
        if (what == "none") out_.push_back("found=0");
        else
            for (const char* l : {"found=1", "disk=nvme0n1", "model=Samsung SSD 980 PRO 1TB", "size=1000204886016",
                                  "slot=a", "ver_a=13 (2026.12.19.r64)", "ver_b=13 (2026.12.12.r58)", "debug=0",
                                  "mounted=0"})
                out_.push_back(l);
        if (what == "locked") out_.insert(out_.end(), {"encrypted=1", "unlocked=0"});
        else out_.insert(out_.end(), {"encrypted=0", "unlocked=1"});
    } else if (cmd == "unlock") {
        ok = unlockPass_.text == "velocity";
        if (!ok) error_ = "wrong passphrase";
        else st_["unlocked"] = "1";
    } else if (cmd == "mount") {
        out_ = {"root=/run/velocity-recovery/root", "journal=/var/log/journal"};
    } else if (cmd == "users") {
        out_ = {"somchai\tSomchai Jaidee", "guest\tGuest"};
    }
    finish(ok);
}

void Recovery::tick() {
    if (recheck_ && !busy_) {
        recheck_ = false;
        if (page_ == PList && loaded_) refresh();
    }
    if (fakeAt_ >= 0) fakeOutput();
    if (busy_ && page_ == PWorking) animate();
}

// ================================================================ the options
void Recovery::choose(int o) {
    if (!enabled(o)) return;
    switch (o) {
    case OReinstall: page_ = PReinstall; break;
    case OPrevious: alert_ = APrevious; break;
    case ODiskUtil: openApp("diskutil"); break;
    case OTerminal: openApp("terminal"); break;
    case OLogs:
        withData([this] {
            if (!fakeMode())
                withToken([this](std::string token) {
                    launch("logs", {"journal", journal_}, token);
                    if (mode_ == "logs") quit();
                });
            else if (mode_ == "logs") quit();
        });
        break;
    case OPassword:
        withData([this] {
            runHelper({"users"}, "", [this](bool ok) {
                users_.clear();
                for (auto& l : out_) {
                    size_t t = l.find('\t');
                    if (t != std::string::npos && l.rfind("LOG ", 0) != 0 && l.rfind("ERROR ", 0) != 0)
                        users_.push_back({l.substr(0, t), l.substr(t + 1)});
                }
                if (!ok) { done(false, tr("The accounts couldn't be read"), "", false); return; }
                user_ = 0;
                pass_.clear();
                pass2_.clear();
                passError_.clear();
                page_ = PPassword;
                setFocus(&pass_);
            });
        });
        break;
    case OStartup: openStartup(); break;
    case OErase: alert_ = AErase; break;
    }
    redraw();
}

// Data in reach: unlocked first when it is encrypted (the passphrase page), then put together with the System
void Recovery::withData(std::function<void()> then) {
    if (s("encrypted") == "1" && s("unlocked") != "1") {
        afterUnlock_ = [this, then] { mountThen(then); };
        unlockPass_.clear();
        unlockError_.clear();
        page_ = PUnlock;
        setFocus(&unlockPass_);
        return;
    }
    mountThen(then);
}

void Recovery::mountThen(std::function<void()> then) {
    runHelper({"mount"}, "", [this, then](bool ok) {
        if (!ok) {
            done(false, tr("Velocity OS's data couldn't be opened"), "", false);
            return;
        }
        for (auto& l : out_)
            if (l.rfind("journal=", 0) == 0) journal_ = l.substr(8);
        st_["mounted"] = "1";
        page_ = PList;   // (back from the passphrase; what comes next may open a page of its own)
        focus_ = nullptr;
        then();
    });
}

// ================================================================ widgets
void Recovery::button(ui::Node& root, const Rect& f, const std::string& label, const std::string& hit, bool primary,
                      bool enabled, bool destructive) {
    bool hot = enabled && hover() == hit;
    ui::Node& b = node(root, f, enabled ? hit : "");
    b.onPaint([this, label, primary, enabled, hot, destructive](const Rect& r0) {
        auto& R = r();
        if (primary && enabled) {
            Color c = destructive ? kRed : kAccent;
            R.shadow(r0.offset(0, 1), r0.h / 2, 5, c.alpha(0.25f));
            R.rect(r0, r0.h / 2, hot ? Color{c.r * 1.08f, c.g * 1.08f, c.b * 1.08f, 1} : c);
        } else {
            glassControl(R, r0, r0.h / 2, hot);
        }
        Color ink = primary && enabled ? Color::white() : fg(enabled ? 0.88f : 0.35f);
        float tw = ts().measure(Medium, 13, label);
        text(Medium, 13, r0.cx() - tw / 2, r0.cy() - 8.5f, label, ink);
    });
}

void Recovery::field(ui::Node& root, const Rect& f, TextEdit& t, const std::string& hit, const std::string& placeholder) {
    ui::Node& n = node(root, f, hit);
    bool active = focus_ == &t;
    float t0 = caretT0_;
    TextEdit* te = &t;
    n.onPaint([this, te, active, t0, placeholder](const Rect& r0) {
        drawTextField(*te, r0, 13, 0, t0, active, te != &full_ && te != &acct_);
        if (te->text.empty() && !placeholder.empty())
            text(Regular, 13, r0.x + 7, r0.cy() - 8.5f, ts().ellipsize(Regular, 13, placeholder, r0.w - 14), fg(0.32f));
    });
    if (active) animate();
}

void Recovery::optIcon(const Rect& f, int o) {
    if (*kOptApps[o]) {
        const AppDesc* a = findApp(kOptApps[o]);
        if (a) icons().appIcon(r(), f, a->procIcon, a->iconFile);
        return;
    }
    Color c = o == OErase ? kRed : o == OPrevious ? kOrange : o == OPassword ? Color::rgb(142, 142, 147) : kAccent;
    r().rect(f, f.w * 0.225f, c);
    symbol(f.inset(f.w * 0.24f), kOptSymbols[o], Color::white(), 0);
}

void Recovery::bigIcon(const Rect& f, const char* sym, Color c) {
    r().shadow(f.offset(0, 3), f.w / 2, 12, c.alpha(0.25f));
    r().rect(f, f.w / 2, c);
    symbol(f.inset(f.w * 0.25f), sym, Color::white(), 0);
}

// ================================================================ the window
void Recovery::build(ui::Node& root, bool focused) {
    if (focused && !focused_) recheck_ = true;
    focused_ = focused;
    auto& R = r();
    const Rect W = window();
    const bool see = seeThrough();
    root.onPaint([&R, see](const Rect& f) {
        Color bg = isDark() ? Color::rgb(36, 36, 38) : Color::rgb(236, 236, 238);
        if (see) {
            R.erase(f, kWinR);
            R.rect(f, kWinR, bg.alpha(0.92f));
        } else {
            R.rect(f, kWinR, bg);
        }
    });
    ui::Node& bar = node(root, {0, 0, W.w, kTop}, "title");
    std::string t = title();
    bar.onPaint([this, t, focused](const Rect& f) {
        float tw = ts().measure(Semibold, 13, t);
        text(Semibold, 13, f.cx() - tw / 2, f.y + 14, t, fg(focused ? 0.85f : 0.45f));
    });
    const Rect C{kPad, kTop + 4, W.w - 2 * kPad, W.h - kTop - 4 - kPad};
    if (!loaded_) {
        ui::Node& n = node(root, C);
        n.onPaint([this](const Rect& f) { spinner({f.cx() - 12, f.cy() - 12, 24, 24}, fg(0.5f)); });
        return;
    }
    switch (page_) {
    case PList: buildList(root, C, focused); break;
    case PReinstall: buildReinstall(root, C); break;
    case PWorking: buildWorking(root, C); break;
    case PDone: buildDone(root, C); break;
    case PStartup: buildStartup(root, C); break;
    case PUnlock: buildUnlock(root, C); break;
    case PPassword: buildPassword(root, C); break;
    case PErase: buildErase(root, C); break;
    }
    if ((alertShown_ = presence("alert", alert_ != ANone, 0.96f)).visible) buildAlert(root, W);
}

// ---- the list
void Recovery::buildList(ui::Node& root, const Rect& C, bool focused) {
    auto& R = r();
    float y = C.y;
    // why Recovery: a start that failed twice, or no Velocity OS here
    std::string why;
    Color whyC = kOrange;
    if (!found()) why = tr("Velocity OS isn't installed on this computer. Disk Utility and Terminal can still be used.");
    else if (s("reason") == "boot-failed")
        why = tr("Velocity OS couldn't start. Logs shows what went wrong; going back to the previous version or "
                 "reinstalling Velocity OS keeps your files.");
    if (!why.empty()) {
        float h = inst::wrap(ts(), Regular, 12.5f, why, C.w - 52).size() * 17.f + 18;
        ui::Node& b = node(root, {C.x, y, C.w, h});
        b.onPaint([this, &R, why, whyC](const Rect& f) {
            R.rect(f, 10, whyC.alpha(isDark() ? 0.16f : 0.12f));
            symbol({f.x + 12, f.y + 10, 16, 16}, "exclamationmark.triangle.fill", whyC, 0);
            para(Regular, 12.5f, f.x + 38, f.y + 9, f.w - 52, why, fg(0.85f), 17);
        });
        y += h + 12;
    } else {
        ui::Node& h = node(root, {C.x, y, C.w, 44});
        h.onPaint([this](const Rect& f) {
            symbol({f.x + 2, f.y + 6, 30, 30}, "logo.velocity", fg(0.85f), 0);
            text(Semibold, 15, f.x + 44, f.y + 4, tr("Recovery"), fg(0.9f));
            text(Regular, 12, f.x + 44, f.y + 24, tr("Choose what to do, then click Continue."), fg(0.55f));
        });
        y += 54;
    }
    // the options
    const float by = C.bottom() - 30;
    const Rect P{C.x, y, C.w, by - 16 - y};
    ui::Node& pane = node(root, P);
    pane.onPaint([this, &R](const Rect& f) {
        R.rect(f, 10, isDark() ? Color::rgb(30, 30, 32) : Color::white());
        R.rectBorder(f, 10, Color::black(0), 1, fg(0.10f));
    });
    const float rowH = std::min(56.f, (P.h - 8) / (float)OCount);
    for (int o = 0; o < OCount; o++) {
        Rect row{P.x + 4, P.y + 4 + o * rowH, P.w - 8, rowH};
        bool on = o == sel_, en = enabled(o);
        std::string hid = en ? "opt:" + std::to_string(o) : "";
        std::string ti = tr(kOptTitles[o]), sub;
        switch (o) {
        case OReinstall: sub = s("copy").empty() ? tr("There's no copy of Velocity OS here to reinstall.")
                                 : trf("Write a fresh copy of Velocity OS %1. Your files, accounts and settings stay.",
                                       s("copy"));
            break;
        case OPrevious: sub = s("ver_" + other()).empty() ? tr("There's no other version of Velocity OS on this computer.")
                                : trf("Start Velocity OS %1, the version before the last update.", s("ver_" + other()));
            break;
        case ODiskUtil: sub = tr("Repair a disk, or erase it."); break;
        case OTerminal: sub = tr("Type commands, as the administrator."); break;
        case OLogs: sub = tr("Read what Velocity OS said when it last started."); break;
        case OPassword: sub = tr("Choose a new password for an account."); break;
        case OStartup: sub = tr("Choose the version that starts, or start in debug mode."); break;
        case OErase: sub = tr("Delete every account, file and setting, and set Velocity OS up again."); break;
        }
        ui::Node& n = node(root, row, hid);
        bool act = focused;
        n.onPaint([this, &R, o, on, en, ti, sub, act](const Rect& f) {
            if (on) R.rect(f, 7, act ? kAccent : fg(0.12f));
            float ic = std::min(36.f, f.h - 12);
            Rect ib{f.x + 10, f.cy() - ic / 2, ic, ic};
            float op = R.opacity();
            if (!en) R.setOpacity(op * 0.4f);
            optIcon(ib, o);
            if (!en) R.setOpacity(op);
            Color t1 = on && act ? Color::white() : fg(en ? 0.9f : 0.38f);
            Color t2 = on && act ? Color::white(0.8f) : fg(en ? 0.55f : 0.3f);
            float tx = ib.right() + 12, tw = f.right() - tx - 10;
            text(Semibold, 13, tx, f.cy() - 17, ts().ellipsize(Semibold, 13, ti, tw), t1);
            text(Regular, 11.5f, tx, f.cy() + 1, ts().ellipsize(Regular, 11.5f, sub, tw), t2);
        });
    }
    // under it: the disk, Continue
    if (found()) {
        std::string d = trf("On “%1” (%2)", s("model").empty() ? s("disk") : s("model"),
                            sizeStr(strtoull(s("size").c_str(), nullptr, 10)));
        ui::Node& dn = node(root, {C.x, by, C.w - 140, 30});
        dn.onPaint([this, d](const Rect& f) {
            symbol({f.x, f.cy() - 8, 16, 16}, "internaldrive", fg(0.45f), 0);
            text(Regular, 12, f.x + 22, f.cy() - 8, ts().ellipsize(Regular, 12, d, f.w - 22), fg(0.5f));
        });
    }
    std::string c = tr("Continue");
    float w = buttonW(c);
    button(root, {C.right() - w, by, w, 30}, c, "continue", true, enabled(sel_) && !busy_);
}

// ---- Reinstall
void Recovery::buildReinstall(ui::Node& root, const Rect& C) {
    std::string cur = s("ver_" + (s("slot").empty() ? std::string("a") : s("slot")));
    std::string t = tr("Reinstall Velocity OS");
    std::string b = cur.empty() ? trf("Velocity OS %1 is written to this computer's System. Your files, accounts, settings "
                                      "and apps stay as they are.", s("copy"))
                                : trf("Velocity OS %1 is written over Velocity OS %2, the version that starts now. Your "
                                      "files, accounts, settings and apps stay as they are.", s("copy"), cur);
    std::string n = tr("This takes a few minutes. Keep the computer plugged in.");
    ui::Node& p = node(root, {C.x, C.y, C.w, C.h - 50});
    p.onPaint([this, t, b, n](const Rect& f) {
        Rect ic{f.cx() - 40, f.y + 40, 80, 80};
        bigIcon(ic, "arrow.clockwise", kAccent);
        centred(Bold, 20, f, ic.bottom() + 24, t, fg(0.92f), 26);
        Rect tb{f.cx() - 220, 0, 440, 0};
        centred(Regular, 13.5f, tb, ic.bottom() + 64, b, fg(0.65f), 20);
        centred(Regular, 12, tb, ic.bottom() + 150, n, fg(0.45f), 17);
    });
    std::string r1 = tr("Reinstall"), r2 = tr("Go Back");
    float w1 = buttonW(r1), w2 = buttonW(r2);
    button(root, {C.right() - w1, C.bottom() - 30, w1, 30}, r1, "reinstall", true, !busy_);
    button(root, {C.right() - w1 - 10 - w2, C.bottom() - 30, w2, 30}, r2, "back", false, !busy_);
}

// ---- something at work: its step and a bar
void Recovery::buildWorking(ui::Node& root, const Rect& C) {
    auto& R = r();
    std::string t = workTitle_, st = stepText_.empty() ? tr("Starting…") : stepText_;
    float pr = progress_;
    ui::Node& p = node(root, C);
    p.onPaint([this, &R, t, st, pr](const Rect& f) {
        Rect ic{f.cx() - 40, f.y + 60, 80, 80};
        bigIcon(ic, "arrow.clockwise", kAccent);
        centred(Bold, 20, f, ic.bottom() + 24, t, fg(0.92f), 26);
        Rect bar{f.cx() - 200, ic.bottom() + 90, 400, 8};
        text(Regular, 12.5f, bar.x, bar.y - 26, st, fg(0.7f));
        std::string pc = std::to_string((int)std::round(pr)) + "%";
        text(Regular, 12, bar.right() - ts().measure(Regular, 12, pc), bar.y - 26, pc, fg(0.5f));
        R.rect(bar, 4, fg(0.10f));
        R.rect({bar.x, bar.y, std::max(8.f, bar.w * pr / 100), bar.h}, 4, kAccent);
        centred(Regular, 12, f, bar.bottom() + 24, tr("Don't turn the computer off."), fg(0.45f), 17);
    });
}

// ---- finished
void Recovery::buildDone(ui::Node& root, const Rect& C) {
    std::string t = doneTitle_, b = doneBody_;
    bool ok = doneOk_;
    ui::Node& p = node(root, {C.x, C.y, C.w, C.h - 50});
    p.onPaint([this, t, b, ok](const Rect& f) {
        Rect ic{f.cx() - 36, f.y + 60, 72, 72};
        bigIcon(ic, ok ? "checkmark" : "xmark", ok ? kGreen : kRed);
        centred(Bold, 20, f, ic.bottom() + 24, t, fg(0.92f), 26);
        Rect tb{f.cx() - 220, 0, 440, 0};
        centred(Regular, 13.5f, tb, ic.bottom() + 64, b, fg(0.62f), 20);
    });
    if (doneRestart_) {
        std::string a = tr("Restart"), c = tr("Go Back");
        float w1 = buttonW(a), w2 = buttonW(c);
        button(root, {C.right() - w1, C.bottom() - 30, w1, 30}, a, "restart", true);
        button(root, {C.right() - w1 - 10 - w2, C.bottom() - 30, w2, 30}, c, "back", false);
    } else {
        std::string c = ok ? tr("Done") : tr("Go Back");
        float w = buttonW(c);
        button(root, {C.right() - w, C.bottom() - 30, w, 30}, c, "back", ok);
    }
}

// ---- Startup Disk
void Recovery::buildStartup(ui::Node& root, const Rect& C) {
    auto& R = r();
    ui::Node& h = node(root, {C.x, C.y, C.w, 60});
    h.onPaint([this](const Rect& f) {
        text(Bold, 17, f.x + 2, f.y + 4, tr("Startup Disk"), fg(0.92f));
        para(Regular, 12.5f, f.x + 2, f.y + 30, f.w, tr("Choose the version of Velocity OS this computer starts."),
             fg(0.6f), 17);
    });
    float y = C.y + 72;
    const float tile = 200, gap = 20;
    float x0 = C.cx() - tile - gap / 2;
    for (int i = 0; i < 2; i++) {
        std::string sl = i == 0 ? "a" : "b", ver = s("ver_" + sl);
        bool en = !ver.empty(), on = startSlot_ == sl, now = s("slot") == sl;
        Rect f{x0 + i * (tile + gap), y, tile, 150};
        std::string hid = en ? "slot:" + sl : "";
        bool hot = hover() == hid;
        std::string name = trf("System %1", slotName(sl));
        std::string v = en ? ver : tr("Empty");
        std::string tag = now ? tr("Starts now") : "";
        ui::Node& n = node(root, f, hid);
        n.onPaint([this, &R, en, on, hot, name, v, tag](const Rect& r0) {
            if (on) R.rect(r0, 12, kAccent.alpha(0.18f));
            else if (hot) R.rect(r0, 12, fg(0.06f));
            if (on) R.rectBorder(r0, 12, Color::black(0), 2, kAccent);
            Rect ic{r0.cx() - 30, r0.y + 16, 60, 60};
            symbol(ic, "internaldrive.fill", fg(en ? 0.75f : 0.25f), 0);
            float tw = ts().measure(Semibold, 13, name);
            text(Semibold, 13, r0.cx() - tw / 2, ic.bottom() + 8, name, fg(en ? 0.9f : 0.4f));
            std::string vv = ts().ellipsize(Regular, 11, v, r0.w - 12);
            text(Regular, 11, r0.cx() - ts().measure(Regular, 11, vv) / 2, ic.bottom() + 28, vv, fg(en ? 0.6f : 0.35f));
            if (!tag.empty())
                text(Medium, 10.5f, r0.cx() - ts().measure(Medium, 10.5f, tag) / 2, ic.bottom() + 46, tag, kGreen);
        });
    }
    y += 176;
    std::string dt = tr("Start in debug mode"),
                ds = tr("Every start shows what the kernel and the services say, with no splash, until this is "
                        "turned off.");
    float dh = inst::wrap(ts(), Regular, 11.5f, ds, C.w - 90).size() * 15.f + 24;
    ui::Node& d = node(root, {C.x + 40, y, C.w - 80, dh}, "debug");
    bool dbg = startDebug_;
    d.onPaint([this, dt, ds, dbg](const Rect& f) {
        inst::checkbox(r(), {f.x, f.y + 2, 16, 16}, dbg);
        text(Regular, 13, f.x + 26, f.y + 1.5f, dt, fg(0.9f));
        para(Regular, 11.5f, f.x + 26, f.y + 21, f.w - 30, ds, fg(0.55f), 15);
    });
    std::string a = tr("Restart"), c = mode_ == "startup" ? tr("Cancel") : tr("Go Back");
    float w1 = buttonW(a), w2 = buttonW(c);
    button(root, {C.right() - w1, C.bottom() - 30, w1, 30}, a, "startup:restart", true, !busy_);
    button(root, {C.right() - w1 - 10 - w2, C.bottom() - 30, w2, 30}, c, "back", false, !busy_);
}

// ---- an encrypted Data's passphrase
void Recovery::buildUnlock(ui::Node& root, const Rect& C) {
    std::string t = tr("Unlock Velocity OS's Data"),
                b = tr("Velocity OS's files are encrypted. Enter the passphrase chosen when it was installed.");
    ui::Node& p = node(root, {C.x, C.y, C.w, 260});
    p.onPaint([this, t, b](const Rect& f) {
        Rect ic{f.cx() - 36, f.y + 40, 72, 72};
        bigIcon(ic, "lock.fill", Color::rgb(142, 142, 147));
        centred(Bold, 20, f, ic.bottom() + 24, t, fg(0.92f), 26);
        Rect tb{f.cx() - 200, 0, 400, 0};
        centred(Regular, 13, tb, ic.bottom() + 62, b, fg(0.62f), 19);
    });
    Rect fr{C.cx() - 140, C.y + 270, 280, 28};
    field(root, fr, unlockPass_, "f:unlock", tr("Passphrase"));
    if (!unlockError_.empty()) {
        std::string e = unlockError_;
        ui::Node& en = node(root, {C.x, fr.bottom() + 10, C.w, 18});
        en.onPaint([this, e](const Rect& f) { text(Regular, 12, f.cx() - ts().measure(Regular, 12, e) / 2, f.y, e, kRed); });
    }
    std::string a = tr("Unlock"), c = tr("Go Back");
    float w1 = buttonW(a), w2 = buttonW(c);
    button(root, {C.right() - w1, C.bottom() - 30, w1, 30}, a, "unlock", true, !unlockPass_.text.empty() && !busy_);
    button(root, {C.right() - w1 - 10 - w2, C.bottom() - 30, w2, 30}, c, "back", false, !busy_);
    if (busy_) {
        ui::Node& sp = node(root, {C.right() - w1 - 10 - w2 - 34, C.bottom() - 26, 22, 22});
        sp.onPaint([this](const Rect& f) { spinner(f, fg(0.5f)); });
    }
}

// ---- Reset Password
void Recovery::buildPassword(ui::Node& root, const Rect& C) {
    auto& R = r();
    ui::Node& h = node(root, {C.x, C.y, C.w, 56});
    h.onPaint([this](const Rect& f) {
        text(Bold, 17, f.x + 2, f.y + 4, tr("Reset Password"), fg(0.92f));
        para(Regular, 12.5f, f.x + 2, f.y + 30, f.w,
             tr("Choose the account, then its new password. Its files stay as they are."), fg(0.6f), 17);
    });
    float y = C.y + 68;
    if (users_.empty()) {
        ui::Node& n = node(root, {C.x, y, C.w, 40});
        n.onPaint([this](const Rect& f) { text(Regular, 13, f.x + 2, f.y, tr("Velocity OS has no accounts."), fg(0.55f)); });
    }
    const float rowH = 44;
    float listH = std::min((float)users_.size(), 4.f) * rowH + 8;
    if (!users_.empty()) {
        Rect P{C.x, y, C.w, listH};
        ui::Node& pane = node(root, P);
        pane.onPaint([this, &R](const Rect& f) {
            R.rect(f, 10, isDark() ? Color::rgb(30, 30, 32) : Color::white());
            R.rectBorder(f, 10, Color::black(0), 1, fg(0.10f));
        });
        for (size_t i = 0; i < users_.size() && i < 4; i++) {
            Rect row{P.x + 4, P.y + 4 + i * rowH, P.w - 8, rowH};
            bool on = (int)i == user_;
            std::string full = users_[i].second.empty() ? users_[i].first : users_[i].second, login = users_[i].first;
            ui::Node& n = node(root, row, "user:" + std::to_string(i));
            n.onPaint([this, &R, on, full, login](const Rect& f) {
                if (on) R.rect(f, 7, kAccent);
                Rect av{f.x + 8, f.cy() - 15, 30, 30};
                R.rect(av, 15, on ? Color::white(0.25f) : fg(0.12f));
                symbol(av.inset(7), "person.fill", on ? Color::white() : fg(0.6f), 0);
                text(Semibold, 13, av.right() + 10, f.cy() - 16, full, on ? Color::white() : fg(0.9f));
                text(Regular, 11.5f, av.right() + 10, f.cy() + 1, login, on ? Color::white(0.8f) : fg(0.5f));
            });
        }
        y += listH + 18;
        const float lw = 130, fw = 260;
        auto labelRow = [&](const std::string& l, TextEdit& te, const std::string& hit) {
            ui::Node& ln = node(root, {C.x, y, lw, 28});
            ln.onPaint([this, l](const Rect& f) { text(Regular, 13, f.right() - ts().measure(Regular, 13, l), f.cy() - 8.5f, l, fg(0.8f)); });
            field(root, {C.x + lw + 12, y, fw, 28}, te, hit, "");
            y += 38;
        };
        labelRow(tr("New password:"), pass_, "f:pass");
        labelRow(tr("Verify:"), pass2_, "f:pass2");
        std::string e = passError_;
        if (e.empty() && !pass2_.text.empty() && pass_.text != pass2_.text) e = tr("The passwords don't match.");
        if (!e.empty()) {
            ui::Node& en = node(root, {C.x + lw + 12, y - 4, fw + 100, 18});
            en.onPaint([this, e](const Rect& f) { text(Regular, 12, f.x, f.y, e, kRed); });
        }
    }
    std::string a = tr("Reset Password"), c = tr("Go Back");
    float w1 = buttonW(a), w2 = buttonW(c);
    bool can = !users_.empty() && !pass_.text.empty() && pass_.text == pass2_.text && !busy_;
    button(root, {C.right() - w1, C.bottom() - 30, w1, 30}, a, "password", true, can);
    button(root, {C.right() - w1 - 10 - w2, C.bottom() - 30, w2, 30}, c, "back", false, !busy_);
}

// ---- a question before something that can't be taken back lightly
void Recovery::buildAlert(ui::Node& root, const Rect& W) {
    auto& L = layout();
    auto& R = r();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("alert:dismiss");
    App::pop(dim, alertShown_);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.22f)); });
    std::string t, m, ok;
    bool destructive = false;
    if (alert_ == APrevious) {
        t = trf("Go back to Velocity OS %1?", s("ver_" + other()));
        m = tr("It starts from now on. The version that starts now stays on the disk: Startup Disk can choose it "
               "again.");
        ok = tr("Go Back");
    } else {
        t = tr("Erase Velocity OS?");
        m = tr("Every account, file, app and setting on this computer is deleted, then Velocity OS is set up "
               "again. This can't be undone.");
        ok = tr("Erase");
        destructive = true;
    }
    ui::Node& card = alertCard(t, m, {{tr("Cancel"), "alert:cancel", false, true}, {ok, "alert:ok", true, false, true, destructive}},
                               {}, 300);
    card.hit("alert:card");
    dim.add(card);
    root.add(dim);
}

// ---- Erase Velocity OS: the new account (and the new passphrase, for a Data that was encrypted)
std::string Recovery::eraseProblem() const {
    const std::string& a = acct_.text;
    bool okName = !a.empty() && a.size() <= 32 && a != "root" && (std::islower((unsigned char)a[0]) || a[0] == '_');
    for (char c : a) okName = okName && (std::islower((unsigned char)c) || std::isdigit((unsigned char)c) || c == '-' || c == '_');
    if (!a.empty() && !okName) return tr("The account name can have lowercase letters, digits, - and _.");
    if (full_.text.find(':') != std::string::npos) return tr("The name can't have a colon.");
    if (!epass2_.text.empty() && epass_.text != epass2_.text) return tr("The passwords don't match.");
    if (!cpass2_.text.empty() && cpass_.text != cpass2_.text) return tr("The passphrases don't match.");
    return "";
}

bool Recovery::eraseReady() const {
    if (!eraseProblem().empty() || acct_.text.empty() || epass_.text.empty() || epass_.text != epass2_.text) return false;
    if (s("encrypted") == "1" && (cpass_.text.empty() || cpass_.text != cpass2_.text)) return false;
    return !busy_;
}

void Recovery::buildErase(ui::Node& root, const Rect& C) {
    bool enc = s("encrypted") == "1";
    ui::Node& h = node(root, {C.x, C.y, C.w, 60});
    h.onPaint([this](const Rect& f) {
        text(Bold, 17, f.x + 2, f.y + 4, tr("Erase Velocity OS"), fg(0.92f));
        para(Regular, 12.5f, f.x + 2, f.y + 30, f.w,
             tr("Velocity OS starts again with one account: choose it. The language, keyboard and time zone stay."),
             fg(0.6f), 17);
    });
    float y = C.y + 84;
    const float lw = 190, fw = 280;
    auto f = eraseFields();
    const char* labels[] = {N_("Full name:"), N_("Account name:"), N_("Password:"), N_("Verify:"),
                            N_("Encryption passphrase:"), N_("Verify:")};
    for (size_t i = 0; i < f.size(); i++) {
        if (i == 4) {   // the encryption, under its own words
            std::string note = tr("Your files were encrypted: the erased disk is encrypted again, with a new passphrase.");
            float nh = inst::wrap(ts(), Regular, 11.5f, note, fw + lw).size() * 15.f + 10;
            ui::Node& nn = node(root, {C.x + 20, y + 4, fw + lw, nh});
            nn.onPaint([this, note](const Rect& r0) { para(Regular, 11.5f, r0.x, r0.y, r0.w, note, fg(0.55f), 15); });
            y += nh + 10;
        }
        std::string l = tr(labels[i]);
        ui::Node& ln = node(root, {C.x, y, lw, 28});
        ln.onPaint([this, l](const Rect& r0) {
            text(Regular, 13, r0.right() - ts().measure(Regular, 13, l), r0.cy() - 8.5f, l, fg(0.8f));
        });
        field(root, {C.x + lw + 12, y, fw, 28}, *f[i], "f:e" + std::to_string(i), i == 0 ? tr("Optional") : "");
        y += 38;
    }
    std::string e = eraseProblem();
    if (!e.empty()) {
        ui::Node& en = node(root, {C.x + lw + 12, y - 4, C.w - lw - 12, 18});
        en.onPaint([this, e](const Rect& r0) { text(Regular, 12, r0.x, r0.y, e, kRed); });
    }
    (void)enc;
    std::string a = tr("Erase"), c = tr("Cancel");
    float w1 = buttonW(a), w2 = buttonW(c);
    button(root, {C.right() - w1, C.bottom() - 30, w1, 30}, a, "erase", true, eraseReady(), true);
    button(root, {C.right() - w1 - 10 - w2, C.bottom() - 30, w2, 30}, c, "back", false, !busy_);
}

// ================================================================ input
void Recovery::click(const std::string& hit, bool dbl) {
    if (alert_ != ANone) {
        if (hit == "alert:ok") {
            int a = alert_;
            alert_ = ANone;
            if (a == APrevious) {
                std::string v = s("ver_" + other());
                runHelper({"previous"}, "", [this, v](bool ok) {
                    done(ok, ok ? trf("Velocity OS %1 starts from now on", v) : tr("The version couldn't be changed"),
                         tr("Restart the computer to use it."), true);
                });
            } else {
                for (TextEdit* t : {&full_, &acct_, &epass_, &epass2_, &cpass_, &cpass2_}) t->clear();
                acctEdited_ = false;
                page_ = PErase;
                setFocus(&full_);
            }
        } else if (hit == "alert:cancel" || hit == "alert:dismiss") {
            alert_ = ANone;
        }
        redraw();
        return;
    }
    if (busy_ && hit != "title") return;
    TextEdit* old = focus_;
    if (hit.rfind("f:", 0) != 0) focus_ = nullptr;
    if (hit.rfind("opt:", 0) == 0) {
        sel_ = atoi(hit.c_str() + 4);
        if (dbl) choose(sel_);
    } else if (hit == "continue") choose(sel_);
    else if (hit == "back") back();
    else if (hit == "restart") restart();
    else if (hit == "reinstall") {
        workTitle_ = tr("Reinstalling Velocity OS");
        page_ = PWorking;
        std::string v = s("copy");
        runHelper({"reinstall"}, "", [this, v](bool ok) {
            done(ok, ok ? tr("Velocity OS is reinstalled") : tr("Velocity OS couldn't be reinstalled"),
                 trf("Velocity OS %1 starts when the computer restarts. Your files and accounts are there as before.", v),
                 true);
        });
    } else if (hit.rfind("slot:", 0) == 0) startSlot_ = hit.substr(5);
    else if (hit == "debug") startDebug_ = !startDebug_;
    else if (hit == "startup:restart") {
        runHelper({"startup", startSlot_, startDebug_ ? "1" : "0"}, "", [this](bool ok) {
            if (ok) restart();
            else done(false, tr("The startup disk couldn't be changed"), "", false);
        });
    } else if (hit == "unlock") {
        if (!unlockPass_.text.empty())
            runHelper({"unlock"}, unlockPass_.text, [this](bool ok) {
                if (!ok) {
                    unlockError_ = tr("That passphrase isn't right.");
                    unlockPass_.selectAll();
                    setFocus(&unlockPass_);
                    return;
                }
                st_["unlocked"] = "1";
                unlockPass_.clear();
                auto then = std::move(afterUnlock_);
                afterUnlock_ = nullptr;
                if (then) then();
            });
    } else if (hit.rfind("user:", 0) == 0) user_ = atoi(hit.c_str() + 5);
    else if (hit == "password") {
        if (user_ >= 0 && user_ < (int)users_.size() && !pass_.text.empty() && pass_.text == pass2_.text) {
            std::string u = users_[user_].first, full = users_[user_].second.empty() ? u : users_[user_].second;
            runHelper({"password", u}, pass_.text + "\n", [this, full](bool ok) {
                pass_.clear();
                pass2_.clear();
                done(ok, ok ? tr("The password is changed") : tr("The password couldn't be changed"),
                     trf("“%1” logs in with the new password from now on.", full), true);
            });
        }
    } else if (hit == "erase") {
        if (eraseReady()) {
            std::string cfg = "FULL=" + oneLine(full_.text) + "\nUSERN=" + acct_.text + "\nPASS=" + epass_.text + "\n";
            if (s("encrypted") == "1") cfg += "CRYPTPASS=" + cpass_.text + "\n";
            std::string who = full_.text.empty() ? acct_.text : full_.text;
            for (TextEdit* t : {&epass_, &epass2_, &cpass_, &cpass2_}) t->clear();
            workTitle_ = tr("Erasing Velocity OS");
            page_ = PWorking;
            focus_ = nullptr;
            runHelper({"erase"}, cfg, [this, who](bool ok) {
                done(ok, ok ? tr("Velocity OS is erased") : tr("Velocity OS couldn't be erased"),
                     trf("Restart the computer, then log in as “%1”: the Setup Assistant opens.", who), true);
            });
        }
    } else if (hit.rfind("f:e", 0) == 0) {
        size_t i = atoi(hit.c_str() + 3);
        auto f = eraseFields();
        if (i < f.size() && old != f[i]) setFocus(f[i]);
    } else if (hit == "f:unlock") { if (old != &unlockPass_) setFocus(&unlockPass_); }
    else if (hit == "f:pass") { if (old != &pass_) setFocus(&pass_); }
    else if (hit == "f:pass2") { if (old != &pass2_) setFocus(&pass2_); }
    redraw();
}

bool Recovery::key(const platform::InputEvent& e) {
    if (alert_ != ANone) {
        if (e.keysym == XKB_KEY_Escape) click("alert:cancel", false);
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) click("alert:ok", false);
        else return false;
        return true;
    }
    if (busy_) return false;
    bool enter = e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter;
    if (page_ == PList) {
        if (e.keysym == XKB_KEY_Down || e.keysym == XKB_KEY_Up) {
            int d = e.keysym == XKB_KEY_Down ? 1 : -1;
            for (int i = sel_ + d; i >= 0 && i < OCount; i += d)
                if (enabled(i)) { sel_ = i; break; }
            redraw();
            return true;
        }
        if (enter) { choose(sel_); return true; }
        return false;
    }
    if (e.keysym == XKB_KEY_Escape && page_ != PWorking) {
        back();
        redraw();
        return true;
    }
    if (page_ == PErase && (e.keysym == XKB_KEY_Tab || e.keysym == XKB_KEY_ISO_Left_Tab)) {
        auto f = eraseFields();
        size_t i = std::find(f.begin(), f.end(), focus_) - f.begin();
        bool backTab = e.keysym == XKB_KEY_ISO_Left_Tab;
        i = i >= f.size() ? 0 : (i + (backTab ? f.size() - 1 : 1)) % f.size();
        setFocus(f[i]);
        redraw();
        return true;
    }
    if (page_ == PPassword && (e.keysym == XKB_KEY_Tab || e.keysym == XKB_KEY_ISO_Left_Tab)) {
        setFocus(focus_ == &pass_ ? &pass2_ : &pass_);
        redraw();
        return true;
    }
    if (enter) {
        if (page_ == PUnlock) click("unlock", false);
        else if (page_ == PPassword) click("password", false);
        else if (page_ == PErase) click("erase", false);
        else if (page_ == PDone) click(doneRestart_ ? "restart" : "back", false);
        return true;
    }
    if (focus_) {
        bool took = textKey(*focus_, e, [this] {
            caretT0_ = now();
            if (focus_ == &acct_) acctEdited_ = !acct_.text.empty();
            if (focus_ == &full_ && !acctEdited_) {   // the account name follows the name until it is typed
                acct_.clear();
                acct_.replace(accountFrom(full_.text));
            }
            unlockError_.clear();
            passError_.clear();
            redraw();
        }, focus_ != &full_ && focus_ != &acct_);
        if (took) redraw();
        return took;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    Recovery app;
    return app.run(argc, argv);
}
