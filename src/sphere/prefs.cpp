#include "sphere/prefs.h"
#include "sphere/sysinfo.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sphere {

using namespace text;
namespace fs = std::filesystem;

// ================================================================ AppPrefs
AppPrefs::AppPrefs(std::string appId, std::map<std::string, std::string> defaults)
    : id_(std::move(appId)), defaults_(std::move(defaults)) {
    load();
}

std::string AppPrefs::path() const {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : sysinfo::homeDir() + "/.config";
    return base + "/velocityos/apps/" + id_ + ".conf";
}

static long long stampOf(const std::string& p) {
    struct stat st;
    if (stat(p.c_str(), &st) != 0) return 0;
    return (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec + st.st_size;
}

void AppPrefs::load() {
    v_.clear();
    stamp_ = stampOf(path());
    std::ifstream f(path());
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos || line.empty() || line[0] == '#') continue;
        std::string k = line.substr(0, eq), val = line.substr(eq + 1);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        while (!val.empty() && val.front() == ' ') val.erase(0, 1);
        while (!val.empty() && (val.back() == ' ' || val.back() == '\r')) val.pop_back();
        if (!k.empty()) v_[k] = val;
    }
}

void AppPrefs::save() const {
    std::error_code ec;
    fs::create_directories(fs::path(path()).parent_path(), ec);
    std::string tmp = path() + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f) return;
    fprintf(f, "# %s settings (Velocity OS)\n", id_.c_str());
    for (auto& [k, v] : v_) fprintf(f, "%s = %s\n", k.c_str(), v.c_str());
    fclose(f);
    fs::rename(tmp, path(), ec);
    const_cast<AppPrefs*>(this)->stamp_ = stampOf(path());   // (our own change: no reload for it)
}

std::string AppPrefs::str(const std::string& key) const {
    auto it = v_.find(key);
    if (it != v_.end()) return it->second;
    auto d = defaults_.find(key);
    return d != defaults_.end() ? d->second : "";
}

int AppPrefs::watch() {
    if (fd_ >= 0) return fd_;
    std::error_code ec;
    std::string dir = fs::path(path()).parent_path().string();
    fs::create_directories(dir, ec);
    fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd_ >= 0 && inotify_add_watch(fd_, dir.c_str(), IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE) < 0) {
        close(fd_);
        fd_ = -1;
    }
    return fd_;
}

bool AppPrefs::changed() {
    if (fd_ >= 0) {
        char buf[4096];
        while (read(fd_, buf, sizeof buf) > 0) {}
    }
    if (stampOf(path()) == stamp_) return false;
    load();
    return true;
}

// ================================================================ one window at a time
namespace {

std::string runtimeFile(const std::string& appId, const char* what) {
    const char* r = getenv("XDG_RUNTIME_DIR");
    std::string dir = r && *r ? r : "/tmp";
    return dir + "/velocity-" + appId + "-settings." + what;
}

int gLock = -1, gFifo = -1;

} // namespace

bool PrefsWindow::alreadyOpen(const std::string& appId) {
    std::string lockPath = runtimeFile(appId, "lock"), fifoPath = runtimeFile(appId, "fifo");
    gLock = open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (gLock >= 0 && flock(gLock, LOCK_EX | LOCK_NB) == 0) {
        // this one is the settings window: others hand it their activation token (to come forward)
        unlink(fifoPath.c_str());
        if (mkfifo(fifoPath.c_str(), 0600) == 0) gFifo = open(fifoPath.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        return false;
    }
    if (gLock >= 0) close(gLock);
    gLock = -1;
    int fd = open(fifoPath.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;   // (no window listening after all: be the window)
    const char* tok = getenv("XDG_ACTIVATION_TOKEN");
    std::string line = std::string(tok ? tok : "") + "\n";
    ssize_t n = write(fd, line.data(), line.size());
    (void)n;
    close(fd);
    return true;
}

// ================================================================ PrefsWindow
PrefsWindow::Row PrefsWindow::switchRow(std::string label, std::string key, std::string detail) {
    Row r;
    r.kind = Row::Switch;
    r.label = std::move(label);
    r.key = std::move(key);
    r.detail = std::move(detail);
    return r;
}

PrefsWindow::Row PrefsWindow::popupRow(std::string label, std::string key, std::vector<std::string> options,
                                       std::vector<std::string> values) {
    Row r;
    r.kind = Row::Popup;
    r.label = std::move(label);
    r.key = std::move(key);
    r.options = std::move(options);
    r.values = std::move(values);
    return r;
}

PrefsWindow::Row PrefsWindow::checkRow(std::string label, std::string key, std::string symbol) {
    Row r;
    r.kind = Row::Check;
    r.label = std::move(label);
    r.key = std::move(key);
    r.symbol = std::move(symbol);
    return r;
}

namespace {
constexpr float kW = 620;        // the window's width
constexpr float kBarH = 84;      // the panes along the top
constexpr float kPad = 28;       // the content's sides
constexpr float kMinH = 240, kMaxH = 640;
} // namespace

PrefsWindow::PrefsWindow(const AppDesc& desc, AppPrefs& prefs) : App(desc, (int)kW, 420), prefs_(prefs) {
    setMinSize((int)kW, (int)kMinH);
}

void PrefsWindow::started(const std::vector<std::string>& args) {
    // velocity-<id> --settings [PANE]: a pane by its number
    if (!args.empty()) pane_ = std::max(0, atoi(args[0].c_str()));
    languageChanged();
    if (gFifo >= 0)
        watchFd(gFifo, [this] {   // opened again: come forward
            char buf[512];
            ssize_t n = read(gFifo, buf, sizeof buf - 1);
            if (n <= 0) return;
            buf[n] = 0;
            std::string tok = buf;
            tok = tok.substr(0, tok.find('\n'));
            activateWith(tok);
            redraw();
        });
    if (int fd = prefs_.watch(); fd >= 0)
        watchFd(fd, [this] {   // changed elsewhere (another window, by hand): show it
            if (prefs_.changed()) redraw();
        });
}

void PrefsWindow::languageChanged() {
    cached_ = panes();
    if (pane_ >= (int)cached_.size()) pane_ = 0;
    // "Files Settings" while there is one pane, else the pane's name (as each pane is chosen)
    setTitle(cached_.size() > 1 ? cached_[pane_].title : trf("%1 Settings", desc().name));
}

void PrefsWindow::choosePane(int i) {
    if (i < 0 || i >= (int)cached_.size() || i == pane_) return;
    pane_ = i;
    scroll_ = 0;
    popup_.open = false;
    setTitle(cached_[pane_].title);
    redraw();
}

void PrefsWindow::fit() {
    if (fittedPane_ == pane_ || contentPane_ != pane_ || contentH_ <= 0) return;   // (the pane as drawn)
    bool first = fittedPane_ < 0;
    fittedPane_ = pane_;
    float h = std::clamp(kBarH + contentH_, kMinH, kMaxH);
    resizeWindow((int)window().w, (int)std::ceil(h), !first);
}

const PrefsWindow::Row* PrefsWindow::rowFor(const std::string& id) {
    // id: "<group>.<row>" in the pane shown
    size_t dot = id.find('.');
    if (dot == std::string::npos || pane_ >= (int)cached_.size()) return nullptr;
    int g = atoi(id.substr(0, dot).c_str()), r = atoi(id.substr(dot + 1).c_str());
    auto& groups = cached_[pane_].groups;
    if (g < 0 || g >= (int)groups.size() || r < 0 || r >= (int)groups[g].rows.size()) return nullptr;
    return &groups[g].rows[r];
}

void PrefsWindow::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    cached_ = panes();
    if (pane_ >= (int)cached_.size()) pane_ = 0;
    root.column().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kGrouped); });

    // ---- the panes along the top (the window's buttons on the left of them)
    ui::Node& bar = L.box().h(kBarH).w(W.w).row().justify(YGJustifyCenter).align(YGAlignCenter).gap(4).hit("title")
        .shrink(0);
    bar.onPaint([&R](const Rect& f) {
        R.rect({f.x, f.y, f.w, f.h}, 0, fg(isDark() ? 0.035f : 0.025f));
        R.rect({f.x, f.bottom() - 0.5f, f.w, 0.5f}, 0, fg(0.1f));
    });
    if (cached_.size() > 1) {
        for (size_t i = 0; i < cached_.size(); i++) {
            std::string hid = "pane:" + std::to_string(i);
            bool sel = (int)i == pane_, hot = hover() == hid;
            float lw = ts().measure(Medium, 11, cached_[i].title);
            ui::Node& tab = L.box().column().align(YGAlignCenter).justify(YGJustifyCenter).gap(5).h(58)
                                .w(std::max(72.f, std::ceil(lw) + 22)).hit(hid).margin(YGEdgeTop, 8);
            std::string sym = cached_[i].symbol;
            tab.onPaint([&R, sel, hot](const Rect& f) {
                if (sel) R.rect(f, 10, fg(isDark() ? 0.1f : 0.07f));
                else if (hot) R.rect(f, 10, fg(0.05f));
            });
            ui::Node& ic = L.box().size(24, 24);
            ic.onPaint([this, sym, sel, focused](const Rect& f) {
                symbol(f, sym, sel ? (focused ? kAccent : fg(0.55f)) : fg(focused ? 0.62f : 0.4f), 0);
            });
            tab.add(ic);
            tab.add(L.label(cached_[i].title, Medium, 11, sel ? kInk : fg(focused ? 0.7f : 0.45f), 1));
            bar.add(tab);
        }
    } else {
        bar.add(L.label(trf("%1 Settings", desc().name), Semibold, 13, focused ? kInk : fg(0.45f), 1));
    }
    root.add(bar);

    // ---- the pane: grouped boxes
    ui::Node& area = L.box().grow().shrink(1).clip().hit("body");
    ui::Node& col = L.box().column().pad(kPad, 22).gap(22).shrink(0).relative(0, -scroll_);
    if (pane_ < (int)cached_.size()) {
        auto& groups = cached_[pane_].groups;
        ui::Node* pair = nullptr;   // the row holding two half groups
        for (size_t g = 0; g < groups.size(); g++) {
            const Group& gr = groups[g];
            ui::Node& gc = L.box().column().gap(7);
            float textW = W.w - 2 * kPad - 8;
            if (gr.half) {
                gc.w((W.w - 2 * kPad - 16) / 2).shrink(0);
                textW = (W.w - 2 * kPad - 16) / 2 - 8;
            }
            if (!gr.title.empty()) gc.add(L.label(gr.title, Semibold, 13, kInk).padEdge(YGEdgeLeft, 4));
            ui::Node& card = L.box().column();
            card.onPaint([&R](const Rect& f) { R.rectBorder(f, 12, kCard, 0.5f, fg(0.07f)); });
            for (size_t k = 0; k < gr.rows.size(); k++)
                buildRow(card, gr.rows[k], std::to_string(g) + "." + std::to_string(k), k + 1 == gr.rows.size());
            gc.add(card);
            if (!gr.footer.empty()) {
                for (auto& l : wrapLines(gr.footer, Regular, 11.5f, textW))
                    gc.add(L.label(l, Regular, 11.5f, fg(0.5f)).h(15).padEdge(YGEdgeLeft, 4));
            }
            if (!gr.half) {
                pair = nullptr;
                col.add(gc);
                continue;
            }
            if (!pair) {
                pair = &L.box().row().gap(16).align(YGAlignFlexStart);
                pair->add(gc);
                col.add(*pair);
            } else {
                pair->add(gc);
                pair = nullptr;
            }
        }
    }
    col.onPaint([this, W, p = pane_](const Rect& f) {
        contentH_ = f.h;
        contentPane_ = p;
        maxScroll_ = std::max(0.f, f.h - (W.h - kBarH));
        scroll_ = std::clamp(scroll_, 0.f, maxScroll_);
        if (fittedPane_ != pane_) animate();   // (tick fits the window to it)
    });
    area.add(col);
    root.add(area);
    if (popup_.open) buildPopup(root);
}

std::vector<std::string> PrefsWindow::wrapLines(const std::string& s, Font f, float size, float maxW) {
    std::vector<std::string> out;
    std::string line;
    size_t i = 0;
    while (i <= s.size()) {
        size_t sp = s.find(' ', i);
        if (sp == std::string::npos) sp = s.size();
        std::string word = s.substr(i, sp - i);
        std::string t = line.empty() ? word : line + " " + word;
        if (line.empty() || ts().measure(f, size, t) <= maxW) line = t;
        else {
            out.push_back(line);
            line = word;
        }
        i = sp + 1;
    }
    if (!line.empty()) out.push_back(line);
    return out;
}

void PrefsWindow::tick() { fit(); }

void PrefsWindow::buildRow(ui::Node& box, const Row& rw, const std::string& id, bool last) {
    auto& L = layout();
    auto& R = r();
    float h = !rw.detail.empty() ? 52 : rw.kind == Row::Check ? 34 : 40;
    float a = rw.enabled ? 1.f : 0.4f;
    std::string hid = !rw.enabled ? "" : rw.kind == Row::Check ? "chk:" + id : rw.kind == Row::Switch ? "sw:" + id
        : "pop:" + id;
    bool hot = !hid.empty() && hover() == hid;
    bool on = prefs_.flag(rw.key);
    ui::Node& row = L.box().row().h(h).align(YGAlignCenter).pad(14, 0).gap(10).shrink(0);
    float sepX = rw.kind == Row::Check ? 14 + 18 + 10 : 14;
    row.onPaint([&R, last, sepX, hot, rw](const Rect& f) {
        if (hot && rw.kind == Row::Check) R.rect(f.inset(5, 3), 7, kHover);
        if (!last) R.rect({f.x + sepX, f.bottom() - 0.5f, f.w - sepX - 14, 0.5f}, 0, fg(0.08f));
    });
    if (rw.kind == Row::Check) {   // the whole row is the check box
        row.hit(hid);
        ui::Node& b = L.box().size(18, 18);
        b.onPaint([this, &R, on, hot, a](const Rect& f) {
            Rect c = f.inset(1);
            if (on) {
                R.rect(c, 4.5f, kAccent.alpha(a));
                symbol(c.inset(3.5f), "checkmark", Color::white(a), -1);
            } else {
                R.rectBorder(c, 4.5f, fg(hot ? 0.08f : 0.03f), 1.f, fg(0.3f * a));
            }
        });
        row.add(b);
        if (!rw.symbol.empty()) {
            ui::Node& s = L.box().size(17, 17);
            std::string sym = rw.symbol;
            s.onPaint([this, sym, a](const Rect& f) { symbol(f, sym, kAccent.alpha(a), 0); });
            row.add(s);
        }
    }
    ui::Node& text = L.box().column().grow().shrink(1).gap(2);
    text.add(L.label(rw.label, Regular, 13, kInk.alpha(a)));
    if (!rw.detail.empty()) text.add(L.label(rw.detail, Regular, 11, fg(0.5f * a)));
    row.add(text);
    if (rw.kind == Row::Switch) {
        ui::Node& sw = L.box().size(40, 22).hit(hid);
        sw.onPaint([this, &R, on, a](const Rect& f) {
            const float TW = 36, TH = 18;
            Rect t{f.right() - TW, f.cy() - TH / 2, TW, TH};
            Color c = on ? kAccent : fg(0.18f);
            c.a *= a;
            R.rect(t, TH / 2, c);
            float kw = 22, kx = t.x + 2 + (on ? TW - 4 - kw : 0);
            Rect k{kx, t.y + 2, kw, TH - 4};
            R.rect(k.offset(0, 0.6f), k.h / 2, Color::black(0.16f * a));
            R.rect(k, k.h / 2, Color::white(a < 1 ? 0.7f : 1.f));
        });
        row.add(sw);
    } else if (rw.kind == Row::Popup) {
        std::string v = prefs_.str(rw.key), cur = "—";
        for (size_t i = 0; i < rw.values.size() && i < rw.options.size(); i++)
            if (rw.values[i] == v) cur = rw.options[i];
        float tw = ts().measure(Regular, 13, cur);
        ui::Node& b = L.box().row().h(26).w(std::ceil(tw) + 40).align(YGAlignCenter).padEdge(YGEdgeLeft, 11).hit(hid)
            .shrink(0);
        b.onPaint([this, &R, id, hot, a](const Rect& f) {
            anchors_[id] = f;
            R.rect(f, 7, fg(hot ? 0.16f : 0.1f));
            symbol({f.right() - 18, f.cy() - 6, 8, 12}, "chevron.up.chevron.down", fg(0.75f * a), 0);
        });
        b.add(L.label(cur, Regular, 13, kInk.alpha(a)));
        row.add(b);
    }
    box.add(row);
}

void PrefsWindow::buildPopup(ui::Node& root) {
    const Row* rw = rowFor(popup_.row);
    if (!rw) {
        popup_.open = false;
        return;
    }
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.add(L.box().absolute(0, 0).size(W.w, W.h).hit("dismiss"));
    const float itemH = 26;
    std::string v = prefs_.str(rw->key);
    int sel = 0;
    for (size_t i = 0; i < rw->values.size(); i++)
        if (rw->values[i] == v) sel = (int)i;
    float w = 0;
    for (auto& o : rw->options) w = std::max(w, ts().measure(Regular, 13, o));
    w = std::max(w + 52, popup_.anchor.w + 16);
    float h = rw->options.size() * itemH + 12;
    // the menu opens with the chosen item over the button
    float y = std::clamp(popup_.anchor.y - 6 - sel * itemH, W.y + 8, W.bottom() - h - 8);
    float x = std::clamp(popup_.anchor.x - 26, W.x + 8, W.right() - w - 8);
    ui::Node& menu = L.box().absolute(x - W.x, y - W.y).size(w, h).column().pad(6);
    menu.onPaint([&R](const Rect& f) { popoverGlass(R, f, kMenuR); });
    for (size_t i = 0; i < rw->options.size(); i++) {
        std::string hid = "opt:" + std::to_string(i);
        bool hot = hover() == hid, chosen = (int)i == sel;
        ui::Node& it = L.box().row().h(itemH).align(YGAlignCenter).hit(hid);
        it.onPaint([this, &R, hot, chosen](const Rect& f) {
            if (hot) R.rect(f, kMenuHiR, kMenuAccent);
            if (chosen) symbol({f.x + 8, f.cy() - 5.5f, 12, 11}, "checkmark", hot ? Color::white() : kInk, 0);
        });
        it.add(L.box().w(26));
        it.add(L.label(rw->options[i], Regular, 13, hot ? Color::white() : kInk));
        menu.add(it);
    }
    root.add(menu);
}

void PrefsWindow::click(const std::string& hit, bool) {
    auto changedKey = [this](const std::string& key) {
        prefs_.save();
        prefChanged(key);
        redraw();
    };
    if (popup_.open) {
        if (hit.rfind("opt:", 0) == 0) {
            if (const Row* rw = rowFor(popup_.row)) {
                size_t i = (size_t)atoi(hit.c_str() + 4);
                if (i < rw->values.size()) {
                    std::string key = rw->key;
                    prefs_.set(key, rw->values[i]);
                    popup_.open = false;
                    changedKey(key);
                    return;
                }
            }
        }
        popup_.open = false;
        redraw();
        return;
    }
    if (hit.rfind("pane:", 0) == 0) {
        choosePane(atoi(hit.c_str() + 5));
        return;
    }
    if (hit.rfind("sw:", 0) == 0 || hit.rfind("chk:", 0) == 0) {
        if (const Row* rw = rowFor(hit.substr(hit.find(':') + 1))) {
            std::string key = rw->key;
            prefs_.setFlag(key, !prefs_.flag(key));
            changedKey(key);
        }
        return;
    }
    if (hit.rfind("pop:", 0) == 0) {
        std::string id = hit.substr(4);
        auto a = anchors_.find(id);
        if (a == anchors_.end() || !rowFor(id)) return;
        popup_.open = true;
        popup_.row = id;
        popup_.anchor = a->second;
        redraw();
    }
}

bool PrefsWindow::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    if (popup_.open && e.keysym == XKB_KEY_Escape) {
        popup_.open = false;
        redraw();
        return true;
    }
    bool cmd = e.super || e.ctrl;
    if (e.ctrl && e.keysym == XKB_KEY_Tab) {   // ⌃Tab / ⌃⇧Tab: the next / previous pane
        int n = (int)cached_.size();
        if (n > 1) choosePane((pane_ + (e.shift ? n - 1 : 1)) % n);
        return true;
    }
    if (e.keysym == XKB_KEY_ISO_Left_Tab && e.ctrl) {
        int n = (int)cached_.size();
        if (n > 1) choosePane((pane_ + n - 1) % n);
        return true;
    }
    if (cmd && e.latin >= '1' && e.latin <= '9') {   // ⌘1…: a pane by its place
        choosePane((int)(e.latin - '1'));
        return true;
    }
    return false;
}

void PrefsWindow::scroll(const std::string&, float dy) {
    if (popup_.open || maxScroll_ <= 0) return;
    scroll_ = std::clamp(scroll_ + dy * 2.5f, 0.f, maxScroll_);
    redraw();
}

} // namespace sphere
