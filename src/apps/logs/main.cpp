// velocity-logs: Logs, the system journal's messages (systemd-journald, read through journalctl -o json). The
// latest messages of this boot, or the one before, newest at the bottom, live as they come (paused with the
// toolbar's button: new ones wait and come at once when it goes on again). The sidebar narrows them down:
// errors and warnings, the kernel's, the system's services', Velocity OS's own, those of your own apps. A search
// over the process, the unit and the message. A message selected shows in full below the list, with when, who
// and how serious; Copy copies the selected one, Save Messages As… those shown to a text file.
//
// Without the "adm" or "systemd-journal" group journalctl shows a person only their own messages: a line over
// the list says so.
//   velocity-logs journal DIR    another system's journal, its files in DIR (Recovery: the installed Velocity
//                                 OS's /var/log/journal): its last start (the one that went wrong) or the one
//                                 before, nothing live
#include "sphere/app.h"
#include "sphere/system.h"
#include "sphere/sysinfo.h"

#include <fcntl.h>
#include <glib.h>
#include <grp.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>

using namespace sphere;
using namespace text;

namespace {

enum {
    ActCopy = 1, ActFind, ActClear, ActSave, ActLive, ActThisBoot, ActPrevBoot, ActDebug, ActReload
};
enum Cat { CatAll, CatProblems, CatKernel, CatSystem, CatVelocity, CatMine, CatCount };

constexpr float kToolbarH = 52, kSideW = 220, kRowH = 22, kHeadH = 26, kDetailH = 180, kBannerH = 30, kPadX = 14;
constexpr size_t kLoad = 5000;      // messages read when it starts (journalctl -n)
constexpr size_t kKeep = 50000;     // at most this many kept while live
const Color kRed = Color::rgb(255, 69, 58), kOrange = Color::rgb(255, 159, 10);

struct Entry {
    int64_t usec = 0;          // __REALTIME_TIMESTAMP
    int prio = 6;              // PRIORITY: 0 emergency .. 7 debug
    int pid = 0;
    long uid = -1;
    bool kernel = false;
    std::string proc, unit, msg;
};

// ----------------------------------------------------------------- journalctl's JSON
// a flat object: strings, null, numbers, arrays of bytes (a MESSAGE that isn't text) or of strings (a field
// given more than once: the first)
bool jString(const std::string& s, size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    i++;
    out.clear();
    while (i < s.size() && s[i] != '"') {
        char c = s[i++];
        if (c != '\\') {
            out += c;
            continue;
        }
        if (i >= s.size()) return false;
        char e = s[i++];
        switch (e) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
            if (i + 4 > s.size()) return false;
            uint32_t cp = (uint32_t)strtoul(s.substr(i, 4).c_str(), nullptr, 16);
            i += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                uint32_t lo = (uint32_t)strtoul(s.substr(i + 2, 4).c_str(), nullptr, 16);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 6;
                }
            }
            out += utf8Of(cp);
            break;
        }
        default: out += e;
        }
    }
    if (i >= s.size()) return false;
    i++;
    return true;
}

void jSpace(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
}

bool jValue(const std::string& s, size_t& i, std::string& out, int depth = 0) {
    jSpace(s, i);
    if (i >= s.size() || depth > 4) return false;
    if (s[i] == '"') return jString(s, i, out);
    if (s[i] == '[') {
        i++;
        out.clear();
        bool first = true;
        std::string v;
        for (;;) {
            jSpace(s, i);
            if (i < s.size() && s[i] == ']') {
                i++;
                return true;
            }
            if (!first) {
                if (i >= s.size() || s[i] != ',') return false;
                i++;
                jSpace(s, i);
            }
            bool str = i < s.size() && (s[i] == '"' || s[i] == '[');
            if (!jValue(s, i, v, depth + 1)) return false;
            if (str) {
                if (first) out = v;                 // the first of several values
            } else {
                out += (char)atoi(v.c_str());       // a byte
            }
            first = false;
        }
    }
    size_t j = i;   // null, true, false, a number
    while (j < s.size() && s[j] != ',' && s[j] != '}' && s[j] != ']') j++;
    out = s.substr(i, j - i);
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out == "null") out.clear();
    i = j;
    return true;
}

// systemd's colours (\e[...m) and other escapes out of a message
std::string clean(const std::string& m) {
    std::string out;
    out.reserve(m.size());
    for (size_t i = 0; i < m.size(); i++) {
        if (m[i] == '\x1b' && i + 1 < m.size() && m[i + 1] == '[') {
            size_t j = i + 2;
            while (j < m.size() && !(m[j] >= '@' && m[j] <= '~')) j++;
            i = j;
            continue;
        }
        out += m[i];
    }
    if (!g_utf8_validate(out.data(), (gssize)out.size(), nullptr)) {
        gchar* v = g_utf8_make_valid(out.data(), (gssize)out.size());
        out = v;
        g_free(v);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

bool parseEntry(const std::string& s, Entry& e) {
    size_t i = 0;
    jSpace(s, i);
    if (i >= s.size() || s[i] != '{') return false;
    i++;
    std::string k, v, comm, ident, userUnit;
    for (;;) {
        jSpace(s, i);
        if (i < s.size() && s[i] == '}') break;
        if (!jString(s, i, k)) return false;
        jSpace(s, i);
        if (i >= s.size() || s[i] != ':') return false;
        i++;
        if (!jValue(s, i, v)) return false;
        if (k == "MESSAGE") e.msg = clean(v);
        else if (k == "__REALTIME_TIMESTAMP") e.usec = strtoll(v.c_str(), nullptr, 10);
        else if (k == "PRIORITY") e.prio = std::clamp(atoi(v.c_str()), 0, 7);
        else if (k == "SYSLOG_IDENTIFIER") ident = v;
        else if (k == "_COMM") comm = v;
        else if (k == "_PID" || (k == "SYSLOG_PID" && !e.pid)) e.pid = atoi(v.c_str());
        else if (k == "_SYSTEMD_UNIT") e.unit = v;
        else if (k == "_SYSTEMD_USER_UNIT") userUnit = v;
        else if (k == "_TRANSPORT") e.kernel = v == "kernel";
        else if (k == "_UID") e.uid = strtol(v.c_str(), nullptr, 10);
        jSpace(s, i);
        if (i < s.size() && s[i] == ',') i++;
    }
    e.proc = !ident.empty() ? ident : !comm.empty() ? comm : e.kernel ? "kernel" : "";
    // an app of the session: its own unit, not the user manager's
    if (!userUnit.empty() && (e.unit.empty() || e.unit.rfind("user@", 0) == 0)) e.unit = userUnit;
    return true;
}

std::string timeOf(int64_t usec, bool date) {
    time_t t = (time_t)(usec / 1000000);
    struct tm tm {};
    localtime_r(&t, &tm);
    char b[48];
    strftime(b, sizeof b, date ? "%Y-%m-%d %H:%M:%S" : "%H:%M:%S", &tm);
    char ms[8];
    snprintf(ms, sizeof ms, ".%03d", (int)((usec / 1000) % 1000));
    return std::string(b) + ms;
}

const char* prioName(int p) {
    static const char* names[] = {N_("Emergency"), N_("Alert"), N_("Critical"), N_("Error"),
                                  N_("Warning"),   N_("Notice"), N_("Info"),     N_("Debug")};
    return names[std::clamp(p, 0, 7)];
}

// may this person read the whole journal? (root, or the groups journald lets read it)
bool wholeJournal() {
    if (geteuid() == 0) return true;
    gid_t gs[256];
    int n = getgroups(256, gs);
    for (int i = 0; i < n; i++)
        if (struct group* g = getgrgid(gs[i]))
            if (!strcmp(g->gr_name, "systemd-journal") || !strcmp(g->gr_name, "adm") || !strcmp(g->gr_name, "wheel"))
                return true;
    return false;
}

std::string lowerAscii(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    return s;
}

class Logs : public App {
public:
    Logs() : App(*findApp("logs"), 1000, 640) { setMinSize(680, 400); }
    ~Logs() override { stop(); }

protected:
    void started(const std::vector<std::string>& args) override {
        setTitle(tr("Logs"));
        for (size_t i = 0; i + 1 < args.size(); i++)
            if (args[i] == "journal") dir_ = args[i + 1];   // (a word: App::run takes the -- options)
        whole_ = !dir_.empty() || wholeJournal();
        start();
    }
    void languageChanged() override { setTitle(tr("Logs")); }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void scroll(const std::string& hit, float dy) override;
    bool key(const platform::InputEvent& e) override;
    void tick() override;
    std::vector<Menu> menus() override;
    void action(int id) override;
    void closing(Closing) override { stop(); }

private:
    std::vector<Entry> all_;
    std::vector<size_t> vis_;            // the ones shown (indices into all_)
    std::vector<Entry> waiting_;         // come while paused
    size_t counts_[CatCount] = {};
    int cat_ = CatAll;
    bool prevBoot_ = false, live_ = true, debug_ = false, whole_ = true;
    std::string dir_;                    // journal DIR: another system's journal (no live messages)
    bool loading_ = false, noJournal_ = false;
    pid_t child_ = -1;
    int fd_ = -1;
    std::string buf_;
    long sel_ = -1;                      // in vis_
    float scroll_ = 0, max_ = 0, viewH_ = 0;
    bool stick_ = true;                  // at the bottom: new messages keep it there
    Rect table_;                         // the rows' area (window coordinates)
    TextEdit search_;
    bool searching_ = false;
    std::string query_;                  // search_, lowercased
    float caretT0_ = 0;
    bool caretPhase_ = true;
    uid_t me_ = getuid();

    bool inCat(const Entry& e, int c) const {
        switch (c) {
        case CatProblems: return e.prio <= 4;
        case CatKernel: return e.kernel;
        case CatSystem: return !e.kernel && e.uid == 0;
        case CatVelocity:
            return e.proc.rfind("velocity", 0) == 0 || e.unit.find("velocity") != std::string::npos;
        case CatMine: return !e.kernel && e.uid == (long)me_;
        default: return true;
        }
    }
    bool shows(const Entry& e) const {
        if (!debug_ && e.prio == 7) return false;
        if (!inCat(e, cat_)) return false;
        if (query_.empty()) return true;
        return lowerAscii(e.msg).find(query_) != std::string::npos ||
               lowerAscii(e.proc).find(query_) != std::string::npos ||
               lowerAscii(e.unit).find(query_) != std::string::npos;
    }
    void count(const Entry& e, int d) {
        if (!debug_ && e.prio == 7) return;
        for (int c = 0; c < CatCount; c++)
            if (inCat(e, c)) counts_[c] += d;
    }
    void refilter();
    void add(Entry e);
    void start();
    void stop();
    void readMore();
    void reveal(long i);
    void select(long i);
    std::string lineOf(const Entry& e) const;
    void saveAs();
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);

    void buildSidebar(ui::Node& root, bool focused);
    void buildToolbar(ui::Node& tb);
    void paintTable(const Rect& f, bool focused);
    void buildDetail(ui::Node& n, float w);
};

// ============================================================================================== the journal

void Logs::start() {
    stop();
    all_.clear();
    vis_.clear();
    waiting_.clear();
    std::fill(std::begin(counts_), std::end(counts_), 0);
    sel_ = -1;
    stick_ = true;
    noJournal_ = false;
    std::vector<std::string> argv = {"journalctl", "-o", "json", "--no-pager", "-q", "-n", std::to_string(kLoad),
                                     "--output-fields=MESSAGE,PRIORITY,SYSLOG_IDENTIFIER,_COMM,_PID,SYSLOG_PID,"
                                     "_SYSTEMD_UNIT,_SYSTEMD_USER_UNIT,_TRANSPORT,_UID",
                                     "-b", prevBoot_ ? "-1" : "0"};
    if (!dir_.empty()) argv.insert(argv.begin() + 1, {"-D", dir_});
    else if (!prevBoot_) argv.push_back("-f");   // and then as they come
    int p[2];
    if (pipe2(p, O_CLOEXEC)) return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 1);
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0) dup2(nul, 2);
        std::vector<char*> av;
        for (auto& a : argv) av.push_back(const_cast<char*>(a.c_str()));
        av.push_back(nullptr);
        execvp(av[0], av.data());
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return;
    }
    child_ = pid;
    fd_ = p[0];
    fcntl(fd_, F_SETFL, O_NONBLOCK);
    loading_ = true;
    watchFd(fd_, [this] { readMore(); });
    redraw();
}

void Logs::stop() {
    if (fd_ >= 0) {
        unwatchFd(fd_);
        close(fd_);
        fd_ = -1;
    }
    if (child_ > 0) {
        kill(child_, SIGTERM);
        waitpid(child_, nullptr, 0);
        child_ = -1;
    }
    buf_.clear();
    loading_ = false;
}

void Logs::readMore() {
    char chunk[65536];
    size_t got = 0;
    for (;;) {
        ssize_t n = read(fd_, chunk, sizeof chunk);
        if (n > 0) {
            buf_.append(chunk, (size_t)n);
            got += (size_t)n;
            if (got < (4u << 20)) continue;   // (a lot at once: the window gets a frame between)
            break;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        // journalctl ended (the previous boot's are all here; or it isn't there)
        int status = 0;
        unwatchFd(fd_);
        close(fd_);
        fd_ = -1;
        if (child_ > 0) waitpid(child_, &status, 0);
        child_ = -1;
        noJournal_ = WIFEXITED(status) && WEXITSTATUS(status) == 127;
        loading_ = false;
        break;
    }
    size_t at = 0, nl;
    while ((nl = buf_.find('\n', at)) != std::string::npos) {
        Entry e;
        if (parseEntry(buf_.substr(at, nl - at), e)) {
            if (!live_ && !loading_) waiting_.push_back(std::move(e));
            else add(std::move(e));
        }
        at = nl + 1;
    }
    buf_.erase(0, at);
    // with -f, journalctl says nothing more once the last of the old ones is out: the load is done when
    // nothing more came at once
    if (got < sizeof chunk) loading_ = false;
    if (all_.size() > kKeep) {
        size_t drop = all_.size() - kKeep + kKeep / 5;
        all_.erase(all_.begin(), all_.begin() + (long)drop);
        std::fill(std::begin(counts_), std::end(counts_), 0);
        for (auto& e : all_) count(e, 1);
        long keep = sel_ >= 0 && sel_ < (long)vis_.size() ? (long)vis_[sel_] - (long)drop : -1;
        refilter();
        sel_ = -1;
        if (keep >= 0)
            for (size_t i = 0; i < vis_.size(); i++)
                if ((long)vis_[i] == keep) sel_ = (long)i;
    }
    redraw();
}

void Logs::add(Entry e) {
    count(e, 1);
    all_.push_back(std::move(e));
    if (shows(all_.back())) vis_.push_back(all_.size() - 1);
}

void Logs::refilter() {
    size_t keep = sel_ >= 0 && sel_ < (long)vis_.size() ? vis_[sel_] : (size_t)-1;
    vis_.clear();
    sel_ = -1;
    for (size_t i = 0; i < all_.size(); i++)
        if (shows(all_[i])) {
            if (i == keep) sel_ = (long)vis_.size();
            vis_.push_back(i);
        }
    if (sel_ >= 0) reveal(sel_);
    else stick_ = true;
    redraw();
}

std::string Logs::lineOf(const Entry& e) const {
    std::string who = e.proc + (e.pid ? "[" + std::to_string(e.pid) + "]" : "");
    return timeOf(e.usec, true) + " " + who + ": " + e.msg;
}

void Logs::saveAs() {
    auto write = [this](const std::string& p) {
        if (p.empty()) return;
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        for (size_t i : vis_) f << lineOf(all_[i]) << '\n';
        if (!f) notify(tr("Logs"), trf("“%1” couldn't be saved.", p));
    };
    char stamp[32];
    time_t now = time(nullptr);
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H.%M", localtime(&now));
    std::string name = trf("Logs %1", stamp) + ".txt";
    if (sys::saveFile(tr("Save Messages As"), name, sysinfo::homeDir(), write)) return;
    TextQuestion q;
    q.title = tr("Save Messages As");
    q.message = tr("Where to save the messages shown:");
    q.initial = sysinfo::homeDir() + "/" + name;
    q.ok = tr("Save");
    q.done = write;
    askText(q);
}

std::vector<std::string> Logs::wrap(const std::string& s, Font f, float size, float maxW) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t nl = s.find('\n', start);
        std::string para = s.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        // greedy: as many words as fit; a word too long for a line is cut where it fills it
        std::string line;
        size_t i = 0;
        while (i < para.size()) {
            size_t j = para.find(' ', i);
            std::string word = para.substr(i, j == std::string::npos ? std::string::npos : j - i + 1);
            std::string tryLine = line + word;
            if (ts().measure(f, size, tryLine) <= maxW || line.empty()) {
                if (line.empty() && ts().measure(f, size, word) > maxW) {
                    size_t cut = word.size();
                    while (cut > 1 && ts().measure(f, size, word.substr(0, cut)) > maxW) {
                        cut--;
                        while (cut > 1 && ((unsigned char)word[cut] & 0xC0) == 0x80) cut--;
                    }
                    out.push_back(word.substr(0, cut));
                    i += cut;
                    continue;
                }
                line = tryLine;
            } else {
                out.push_back(line);
                line = word;
            }
            i = j == std::string::npos ? para.size() : j + 1;
        }
        out.push_back(line);
        if (nl == std::string::npos || out.size() > 200) break;
        start = nl + 1;
    }
    return out;
}

void Logs::reveal(long i) {
    if (i < 0 || viewH_ <= 0) return;
    float y = i * kRowH;
    if (y < scroll_) scroll_ = y;
    else if (y + kRowH > scroll_ + viewH_) scroll_ = y + kRowH - viewH_;
    stick_ = false;
}

void Logs::select(long i) {
    if (vis_.empty()) return;
    sel_ = std::clamp(i, 0L, (long)vis_.size() - 1);
    reveal(sel_);
    redraw();
}

// ============================================================================================== building

void Logs::buildSidebar(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    ui::Node& outer = L.box().w(kSideW).pad(kSideInset);
    ui::Node& panel = L.box().column().grow().shrink(1).pad(6, 0).padEdge(YGEdgeTop, kToolbarH - kSideInset);
    bool see = seeThrough();
    panel.onPaint([&R, focused, see](const Rect& f) { sidebarPanel(R, f, focused, see); });
    auto row = [&](const std::string& hid, const std::string& label, const std::string& sym, Color tint, bool sel,
                   long n) {
        bool hot = hover() == hid, white = sel && focused;
        ui::Node& r = L.box().row().h(28).pad(8, 0).gap(8).align(YGAlignCenter).hit(hid);
        r.onPaint([&R, sel, hot, focused](const Rect& f) {
            Rect b = f.inset(0, 1);
            if (sel) R.rect(b, 9, focused ? Color{kAccent.r, kAccent.g, kAccent.b, 0.9f} : fg(0.12f));
            else if (hot) R.rect(b, 9, kHover);
        });
        ui::Node& ic = L.box().size(16, 16);
        ic.onPaint([this, sym, white, tint](const Rect& f) {
            symbol(f.inset(0.5f), sym, white ? Color::white() : tint, 0);
        });
        r.add(ic);
        r.add(L.label(ts().ellipsize(Medium, 13, label, kSideW - 2 * kSideInset - 56), Medium, 13,
                      white ? Color::white() : kInk).grow().shrink(1));
        if (n >= 0) r.add(L.label(std::to_string(n), Regular, 11, white ? Color::white(0.8f) : kInk2, 2).shrink(0));
        panel.add(r);
    };
    auto header = [&](const std::string& t, float top) {
        ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter).margin(YGEdgeTop, top);
        hd.add(L.label(t, Semibold, 11, fg(0.38f)));
        panel.add(hd);
    };
    struct C { int id; const char* name; const char* sym; Color tint; };
    const C cats[] = {{CatAll, N_("All Messages"), "list.bullet", kAccent},
                      {CatProblems, N_("Errors and Warnings"), "exclamationmark.triangle.fill", kOrange},
                      {CatKernel, N_("Kernel"), "cpu", kAccent},
                      {CatSystem, N_("System Services"), "gearshape.fill", kAccent},
                      {CatVelocity, N_("Velocity OS"), "desktopcomputer", kAccent},
                      {CatMine, N_("My Apps"), "person.fill", kAccent}};
    header(tr("Messages"), 2);
    for (const C& c : cats)
        row("cat:" + std::to_string(c.id), tr(c.name), c.sym, c.tint, cat_ == c.id, (long)counts_[c.id]);
    header(tr("Starts"), 13);
    // (another system's journal: its last start, not this one)
    row("boot:0", dir_.empty() ? tr("This Start") : tr("The Last Start"), "power", kAccent, !prevBoot_, -1);
    row("boot:1", tr("The Start Before"), "clock.fill", kAccent, prevBoot_, -1);
    outer.add(panel);
    root.add(outer);
}

void Logs::buildToolbar(ui::Node& tb) {
    auto& L = layout();
    auto& R = r();
    ui::Node& title = L.box().column().grow().shrink(1).justify(YGJustifyCenter);
    title.add(L.label(tr("Logs"), kTitleFont, 15, kInk).shrink(1));
    std::string sub = loading_ && all_.empty() ? tr("Reading the journal…")
                    : trn("%1 message", "%1 messages", (long long)vis_.size());
    if (!waiting_.empty()) sub += " — " + trn("%1 new", "%1 new", (long long)waiting_.size());
    title.add(L.label(sub, Regular, 11, kInk2).shrink(1));
    tb.add(title);

    ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    c.onPaint([&R](const Rect& f) { capsule(R, f); });
    struct B { const char* hit; const char* sym; bool on; };
    for (B b : {B{"tb:live", live_ ? "pause.fill" : "play.fill", !prevBoot_ && dir_.empty()}, B{"tb:clear", "trash", !all_.empty()},
                B{"tb:reload", "arrow.clockwise", true}}) {
        std::string h = b.hit, s = b.sym;
        bool on = b.on, hot = on && hover() == h;
        ui::Node& n = L.box().size(40, 30).center();
        if (on) n.hit(h);
        n.onPaint([this, &R, s, hot, on](const Rect& f) {
            if (hot) R.rect(f, 15, fg(0.09f));
            symbol(f.inset(12, 8), s, fg(on ? 0.92f : 0.3f), 0);
        });
        c.add(n);
    }
    tb.add(c);

    ui::Node& sf = L.box().size(200, 30).hit("search");
    bool active = searching_;
    sf.onPaint([this, &R, active](const Rect& f) {
        R.rect(f, 15, fg(active ? 0.1f : 0.07f));
        if (active) R.rectBorder(f, 15, Color::black(0), 2, kAccent.alpha(0.8f));
        symbol({f.x + 10, f.cy() - 6.5f, 13, 13}, "magnifyingglass", fg(0.5f), 0);
        Rect tf{f.x + 26, f.y + 4, f.w - 32, f.h - 8};
        if (active) drawTextField(search_, tf, 12.5f, 0, caretT0_, true);
        else if (search_.text.empty()) ts().draw(R, Regular, 12.5f, tf.x + 6, f.cy() - 8, tr("Search"), fg(0.4f));
        else
            ts().draw(R, Regular, 12.5f, tf.x + 6, f.cy() - 8, ts().ellipsize(Regular, 12.5f, search_.text, tf.w - 8),
                      kInk);
    });
    tb.add(sf);
}

void Logs::paintTable(const Rect& f, bool focused) {
    auto& R = r();
    float top = f.y;
    // the header
    const float timeW = std::ceil(ts().measure(Mono, 11.5f, "00:00:00.000")) + 20, procW = 170;
    const float xTime = f.x + kPadX + 14, xProc = xTime + timeW, xMsg = xProc + procW;
    R.rect({f.x, top, f.w, kHeadH}, 0, fg(0.03f));
    ts().draw(R, Semibold, 11, xTime, top + 6, tr("Time"), kInk2);
    ts().draw(R, Semibold, 11, xProc, top + 6, tr("Process"), kInk2);
    ts().draw(R, Semibold, 11, xMsg, top + 6, tr("Message"), kInk2);
    R.rect({f.x, top + kHeadH - 1, f.w, 1}, 0, kLine);
    top += kHeadH;
    table_ = {f.x, top, f.w, f.bottom() - top};
    viewH_ = table_.h;
    max_ = std::max(0.f, vis_.size() * kRowH - viewH_);
    if (stick_) scroll_ = max_;
    scroll_ = std::clamp(scroll_, 0.f, max_);

    if (vis_.empty()) {
        std::string say = noJournal_ ? tr("There's no system journal here (journalctl wasn't found).")
                        : loading_ ? tr("Reading the journal…")
                        : prevBoot_ && all_.empty() ? tr("No messages from the start before: the journal may be kept "
                                                         "only until the computer restarts.")
                        : tr("No messages.");
        ts().drawIn(R, Regular, 13, {table_.x + 20, table_.y, table_.w - 40, std::min(table_.h, 200.f)}, say, kInk2, 1);
        return;
    }
    R.pushClip(table_);
    size_t first = (size_t)std::max(0.f, std::floor(scroll_ / kRowH));
    size_t last = std::min(vis_.size(), (size_t)std::ceil((scroll_ + viewH_) / kRowH) + 1);
    const float msgW = std::max(40.f, f.right() - xMsg - kPadX);
    for (size_t i = first; i < last; i++) {
        const Entry& e = all_[vis_[i]];
        float y = table_.y + i * kRowH - scroll_;
        bool sel = (long)i == sel_;
        if (sel) R.rect({f.x + 6, y, f.w - 12, kRowH}, 6, focused ? kAccent.alpha(0.9f) : fg(0.12f));
        else if (i % 2) R.rect({f.x, y, f.w, kRowH}, 0, fg(0.025f));
        Color ink = sel && focused ? Color::white() : e.prio == 7 ? kInk2 : kInk;
        Color dim = sel && focused ? Color::white(0.8f) : kInk2;
        if (e.prio <= 4) {   // errors red, warnings orange
            Color d = e.prio <= 3 ? kRed : kOrange;
            R.rect({f.x + kPadX, y + kRowH / 2 - 3.5f, 7, 7}, 3.5f, sel && focused ? Color::white() : d);
        }
        ts().draw(R, Mono, 11.5f, xTime, y + 3.5f, timeOf(e.usec, false), dim);
        ts().draw(R, Regular, 12, xProc, y + 3, ts().ellipsize(Regular, 12, e.proc, procW - 14), ink);
        std::string m = e.msg.size() > 600 ? e.msg.substr(0, 600) : e.msg;
        for (auto& ch : m)
            if (ch == '\n' || ch == '\t' || ch == '\r') ch = ' ';
        ts().draw(R, Regular, 12, xMsg, y + 3, ts().ellipsize(Regular, 12, m, msgW), ink);
    }
    R.popClip();
    // the scroll bar
    if (max_ > 0) {
        float h = std::max(30.f, viewH_ * viewH_ / (vis_.size() * kRowH));
        float y = table_.y + 2 + (viewH_ - 4 - h) * (scroll_ / max_);
        R.rect({f.right() - 8, y, 5, h}, 2.5f, fg(0.22f));
    }
}

void Logs::buildDetail(ui::Node& n, float w) {
    auto& R = r();
    const Entry e = all_[vis_[sel_]];
    std::string who = e.proc.empty() ? tr("Unknown") : e.proc;
    if (e.pid) who += "  ·  " + trf("PID %1", e.pid);
    std::string meta = timeOf(e.usec, true) + "  ·  " + tr(prioName(e.prio));
    if (!e.unit.empty()) meta += "  ·  " + e.unit;
    std::vector<std::string> lines = wrap(e.msg, Mono, 12, w - 2 * kPadX - 10);
    n.onPaint([this, &R, e, who, meta, lines](const Rect& f) {
        R.rect({f.x, f.y, f.w, 1}, 0, kLine);
        R.rect({f.x, f.y + 1, f.w, f.h - 1}, 0, fg(0.02f));
        float x = f.x + kPadX, y = f.y + 12;
        if (e.prio <= 4) {
            symbol({x, y + 1, 14, 14}, "exclamationmark.triangle.fill", e.prio <= 3 ? kRed : kOrange, 0);
            x += 20;
        }
        ts().draw(R, Semibold, 13, x, y, ts().ellipsize(Semibold, 13, who, f.w - 2 * kPadX), kInk);
        ts().draw(R, Regular, 11.5f, f.x + kPadX, y + 19, ts().ellipsize(Regular, 11.5f, meta, f.w - 2 * kPadX), kInk2);
        R.pushClip({f.x, y + 40, f.w, f.bottom() - y - 46});
        float ly = y + 44, lh = ts().lineHeight(Mono, 12) + 2;
        for (const auto& l : lines) {
            if (ly > f.bottom()) break;
            ts().draw(R, Mono, 12, f.x + kPadX, ly, l, kInk);
            ly += lh;
        }
        R.popClip();
    });
}

void Logs::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.row().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });
    root.add(L.box().absolute(0, 0).size(W.w, kToolbarH).hit("title"));
    buildSidebar(root, focused);

    ui::Node& content = L.box().column().grow().shrink(1);
    ui::Node& tb = L.box().row().h(kToolbarH).padEdge(YGEdgeLeft, 14).padEdge(YGEdgeRight, 12).gap(10)
                       .align(YGAlignCenter).hit("title");
    buildToolbar(tb);
    content.add(tb);
    const float mainW = W.w - kSideW;
    if (!whole_ && !noJournal_) {
        ui::Node& banner = L.box().h(kBannerH).w(mainW);
        std::string t = tr("Only your own messages are shown. Members of the “adm” or “systemd-journal” group see "
                           "the whole system's.");
        banner.onPaint([this, &R, t](const Rect& f) {
            R.rect(f, 0, kAccent.alpha(0.12f));
            symbol({f.x + kPadX, f.cy() - 7, 14, 14}, "info.circle", kAccent, 0);
            ts().draw(R, Regular, 12, f.x + kPadX + 22, f.cy() - 8,
                      ts().ellipsize(Regular, 12, t, f.w - kPadX * 2 - 26), kInk);
        });
        content.add(banner);
    }
    bool detail = sel_ >= 0 && sel_ < (long)vis_.size();
    ui::Node& table = L.box().grow().shrink(1).w(mainW).clip().hit("table");
    table.onPaint([this, focused](const Rect& f) { paintTable(f, focused); });
    content.add(table);
    if (detail) {
        ui::Node& d = L.box().h(kDetailH).w(mainW).shrink(0).hit("detail");
        buildDetail(d, mainW);
        content.add(d);
    }
    root.add(content);
}

// ============================================================================================== input

void Logs::click(const std::string& hit, bool dbl) {
    (void)dbl;
    if (hit == "search") {
        searching_ = true;
        caretT0_ = now();
    } else if (hit == "rclick:search") {
        searching_ = true;
        textMenu(search_, mouseX(), mouseY(), [this] {
            query_ = lowerAscii(search_.text);
            refilter();
        });
    } else {
        if (searching_ && search_.text.empty()) searching_ = false;
        if (hit.rfind("cat:", 0) == 0) {
            cat_ = std::stoi(hit.substr(4));
            refilter();
        } else if (hit.rfind("boot:", 0) == 0) {
            bool prev = hit == "boot:1";
            if (prev != prevBoot_) {
                prevBoot_ = prev;
                start();
            }
        } else if (hit == "tb:live") action(ActLive);
        else if (hit == "tb:clear") action(ActClear);
        else if (hit == "tb:reload") action(ActReload);
        else if (hit == "table" && table_.h > 0) {
            float y = mouseY() - table_.y + scroll_;
            long i = y < 0 ? -1 : (long)(y / kRowH);
            if (i >= 0 && i < (long)vis_.size()) {
                sel_ = i;
                stick_ = false;
            } else sel_ = -1;
        }
    }
    redraw();
}

void Logs::scroll(const std::string& hit, float dy) {
    if (hit != "table" && hit.rfind("table", 0) != 0) return;
    scroll_ = std::clamp(scroll_ + dy, 0.f, max_);
    stick_ = scroll_ >= max_ - 1;
    redraw();
}

bool Logs::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    const bool cmd = e.super || e.ctrl;
    uint32_t k = e.latin ? e.latin : e.keysym;
    if (k >= 'A' && k <= 'Z') k += 'a' - 'A';
    if (cmd && !e.alt) {
        switch (k) {
        case 'f': action(ActFind); return true;
        case 'k': action(ActClear); return true;
        case 's': action(ActSave); return true;
        case 'r': action(ActReload); return true;
        case 'c':
            if (!searching_ || !search_.hasSelection()) {
                action(ActCopy);
                return true;
            }
            break;
        }
    }
    if (searching_) {
        if (e.keysym == XKB_KEY_Escape) {
            search_.clear();
            query_.clear();
            searching_ = false;
            refilter();
            return true;
        }
        if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_Down || e.keysym == XKB_KEY_Tab) {
            searching_ = false;
            if (sel_ < 0) select((long)vis_.size() - 1);
            redraw();
            return true;
        }
        caretT0_ = now();
        bool took = textKey(search_, e, [this] {
            query_ = lowerAscii(search_.text);
            refilter();
        });
        redraw();
        return took;
    }
    int page = std::max(1, (int)(viewH_ / kRowH) - 1);
    switch (e.keysym) {
    case XKB_KEY_Up: select(sel_ < 0 ? (long)vis_.size() - 1 : sel_ - 1); return true;
    case XKB_KEY_Down: select(sel_ < 0 ? (long)vis_.size() - 1 : sel_ + 1); return true;
    case XKB_KEY_Page_Up: select(sel_ < 0 ? (long)vis_.size() - 1 - page : sel_ - page); return true;
    case XKB_KEY_Page_Down: select(sel_ + page); return true;
    case XKB_KEY_Home: select(0); return true;
    case XKB_KEY_End:
        select((long)vis_.size() - 1);
        stick_ = true;
        return true;
    case XKB_KEY_Escape:
        sel_ = -1;
        stick_ = scroll_ >= max_ - 1;
        redraw();
        return true;
    case XKB_KEY_space:
        if (dir_.empty()) action(ActLive);
        return true;
    }
    // typing anywhere searches
    if (e.utf32 >= 0x21 && e.utf32 != 0x7F && !cmd) {
        searching_ = true;
        search_.selectAll();
        caretT0_ = now();
        textKey(search_, e, [this] {
            query_ = lowerAscii(search_.text);
            refilter();
        });
        redraw();
        return true;
    }
    return false;
}

void Logs::tick() {
    sys::pump();   // the file chooser's answer
    if (searching_) {
        bool phase = std::fmod(now() - caretT0_, 1.f) < 0.55f;
        if (phase != caretPhase_) {
            caretPhase_ = phase;
            redraw();
        }
    }
    if (loading_ && all_.empty()) animate();
}

std::vector<Menu> Logs::menus() {
    bool sel = sel_ >= 0 && sel_ < (long)vis_.size();
    return {{tr("File"),
             {{tr("Save Messages As…"), "⌘S", ActSave, false, vis_.empty()}}},
            {tr("Edit"),
             {{tr("Copy"), "⌘C", ActCopy, false, !sel},
              separator(),
              {tr("Find"), "⌘F", ActFind},
              {tr("Clear"), "⌘K", ActClear, false, all_.empty()}}},
            {trc("menu", "View"),
             {{tr("Live Updates"), "Space", ActLive, false, prevBoot_ || !dir_.empty(), live_ && !prevBoot_ && dir_.empty()},
              {tr("Reload"), "⌘R", ActReload},
              separator(),
              {dir_.empty() ? tr("This Start") : tr("The Last Start"), "", ActThisBoot, false, false, !prevBoot_},
              {tr("The Start Before"), "", ActPrevBoot, false, false, prevBoot_},
              separator(),
              {tr("Show Debug Messages"), "", ActDebug, false, false, debug_}}}};
}

void Logs::action(int id) {
    switch (id) {
    case ActCopy:
        if (sel_ >= 0 && sel_ < (long)vis_.size()) copyText(lineOf(all_[vis_[sel_]]));
        break;
    case ActFind:
        searching_ = true;
        search_.selectAll();
        caretT0_ = now();
        break;
    case ActClear:
        // the ones so far go (the journal keeps them; Reload brings them back)
        all_.clear();
        vis_.clear();
        waiting_.clear();
        std::fill(std::begin(counts_), std::end(counts_), 0);
        sel_ = -1;
        stick_ = true;
        break;
    case ActSave: saveAs(); break;
    case ActLive:
        if (prevBoot_) break;
        live_ = !live_;
        if (live_) {
            for (auto& e : waiting_) add(std::move(e));
            waiting_.clear();
            stick_ = true;
        }
        break;
    case ActReload: start(); break;
    case ActThisBoot:
    case ActPrevBoot:
        if ((id == ActPrevBoot) != prevBoot_) {
            prevBoot_ = id == ActPrevBoot;
            start();
        }
        break;
    case ActDebug:
        debug_ = !debug_;
        std::fill(std::begin(counts_), std::end(counts_), 0);
        for (auto& e : all_) count(e, 1);
        refilter();
        break;
    }
    redraw();
}

} // namespace

int main(int argc, char** argv) {
    Logs app;
    return app.run(argc, argv);
}
