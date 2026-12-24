// the menu bar: its menus, other apps' windows, minimised windows' tiles, the battery
#include "shell/shell.h"
#include "shell/appmenus.h"   // compositorCtl
#include "sphere/fonts.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include "sphere/sysinfo.h"
#include "sphere/system.h"
#include "sphere/wallpaper.h"
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <linux/input-event-codes.h>
#include <optional>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fstream>
#include <set>
#include <gio/gdesktopappinfo.h>

namespace shell {

using namespace text;
using namespace sphere;

namespace {
// menu / Control Center text: follows the appearance (sphere::setDark)
Color menuInk() { return isDark() ? Color::white(0.92f) : Color::black(0.85f); }

} // namespace

// ============================================================== menu bar
Client* Shell::activeClient() {
    Client* best = nullptr;
    for (auto& c : clients_)
        if (c.focused && !c.menus.empty() && (!best || c.focusSeq > best->focusSeq)) best = &c;
    return best;
}


std::vector<Menu> Shell::menus() {
    if (menuOpen_ >= 0) return openMenus_;
    BarOwner o = barOwner(barScreen_ != kNoScreen ? barScreen_ : activeScreen_);
    if (o.c) return o.c->menus;
    if (o.ft) {
        std::vector<std::function<void()>> fns;
        return appMenus_.build(dpy_, *o.ft, fns);
    }
    return desktopMenus();
}

uint32_t Shell::screenOfWindow(const platform::ForeignToplevel& t) const {
    if (t.minimized || t.outputs.empty()) return kNoScreen;   // (on another desktop: no screen)
    for (auto& w : screenWalls_)
        if (w->output && std::find(t.outputs.begin(), t.outputs.end(), w->output) != t.outputs.end()) return w->global;
    return 0;   // the main display
}

// the window focused most recently among those shown on the screen
const platform::ForeignToplevel* Shell::frontWindow(uint32_t screen) const {
    const platform::ForeignToplevel* best = nullptr;
    uint64_t bestSeq = 0;
    for (auto& t : dpy_.toplevels()) {
        if (screenOfWindow(t) != screen) continue;
        auto it = windowFocusSeq_.find(t.id);
        uint64_t seq = it == windowFocusSeq_.end() ? 0 : it->second;
        if (!best || seq > bestSeq) best = &t, bestSeq = seq;
    }
    return best;
}

uint32_t Shell::focusScreen() const {
    const platform::ForeignToplevel* best = nullptr;
    uint64_t bestSeq = 0;
    for (auto& t : dpy_.toplevels()) {
        auto it = windowFocusSeq_.find(t.id);
        if (it == windowFocusSeq_.end() || screenOfWindow(t) == kNoScreen) continue;
        if (!best || it->second > bestSeq) best = &t, bestSeq = it->second;
    }
    return best ? screenOfWindow(*best) : kNoScreen;
}

Shell::BarOwner Shell::barOwner(uint32_t screen) {
    BarOwner o;
    uint32_t fs = focusScreen();
    if (fs == kNoScreen) return o;   // no window shown anywhere (all minimised, an empty desktop): the desktop's
    if (screenWalls_.empty() || screen == fs) {   // the active app's
        o.c = activeClient();
        if (!o.c) o.ft = activeForeign();
        return o;
    }
    const platform::ForeignToplevel* t = frontWindow(screen);
    if (!t) return o;   // no window there: the desktop's
    o.window = t->id;
    if (!isSphereToplevel(*t)) {
        o.ft = t;
        return o;
    }
    // one of ours: its process (the window with that title, else the app's focused last)
    auto cs = clientsOf(t->appId.substr(15));
    for (Client* c : cs)
        if (c->title == t->title && !c->menus.empty()) o.c = c;
    if (!o.c)
        for (Client* c : cs)
            if (!c->menus.empty()) { o.c = c; break; }
    return o;
}

// The compositor minimises a window into its Dock icon (genie): tell it where the icons are.
void Shell::sendDockIconRects() {
    platform::Surface* dock = views_[PDock].surf;
    if (!dock) return;
    for (auto it = iconRectsSent_.begin(); it != iconRectsSent_.end();) {   // windows that are gone
        bool alive = std::any_of(dpy_.toplevels().begin(), dpy_.toplevels().end(), [&](auto& t) {
            return t.id == it->first;
        });
        it = alive ? std::next(it) : iconRectsSent_.erase(it);
    }
    const bool toApp = settings_.flag("dock.minimizeToApp");
    for (auto& t : dpy_.toplevels()) {
        Rect r;
        auto tile = minTiles_.find(t.id);
        if (!toApp && t.minimized && tile != minTiles_.end()) r = tile->second;   // restores out of its tile
        else if (!toApp && !t.minimized && nextMinTile_.w > 0) r = nextMinTile_;  // minimises into a new one
        else {
            auto it = dockIcons_.find(t.appId);
            if (it == dockIcons_.end() && t.appId.rfind("org.velocityos.", 0) == 0)
                it = dockIcons_.find(t.appId.substr(15));
            if (it == dockIcons_.end()) continue;
            r = it->second;
        }
        auto sent = iconRectsSent_.find(t.id);
        if (sent != iconRectsSent_.end() && std::fabs(sent->second.x - r.x) < 0.5f &&
            std::fabs(sent->second.y - r.y) < 0.5f &&
            std::fabs(sent->second.w - r.w) < 0.5f)
            continue;
        iconRectsSent_[t.id] = r;
        dpy_.toplevelSetRectangle(t.id, dock, r);
    }
}

// ------------------------------------------------ other apps' windows
bool isSphereToplevel(const platform::ForeignToplevel& t) { return t.appId.rfind("org.velocityos.", 0) == 0; }

std::string pinnedAliasForForeign(const std::string& appId) {
    if (appId == "kitty" || appId == "org.gnome.Console") return "terminal";
    if (appId == "brave-origin" || appId == "brave-browser" || appId == "Brave-browser") return "browser";
    return "";
}

const platform::ForeignToplevel* Shell::activeForeign() const {
    if (!foreignActive_) return nullptr;
    for (auto& t : dpy_.toplevels())
        if (t.id == foreignActive_) return &t;
    return nullptr;
}

// ------------------------------------------------ minimised windows' tiles
// The compositor's pictures: $XDG_RUNTIME_DIR/velocity-compositor-<socket>.minimized/<seq>-<app id>.png,
// written just before the window's minimised state is sent (so the newest unclaimed one for the app).
static std::string minimizedDir() {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    std::string w = wd && *wd ? wd : "wayland-0";
    if (size_t p = w.rfind('/'); p != std::string::npos) w = w.substr(p + 1);
    return std::string(rt && *rt ? rt : "/tmp") + "/velocity-compositor-" + w + ".minimized";
}

std::string Shell::claimMinPicture(const std::string& app) {
    std::string tail = app;
    for (char& c : tail)   // as the compositor names it
        if (!isalnum((unsigned char)c) && c != '.' && c != '-' && c != '_') c = '_';
    tail = "-" + tail + ".png";
    std::error_code ec;
    std::string best;
    long bestSeq = -1;
    for (auto& e : std::filesystem::directory_iterator(minimizedDir(), ec)) {
        std::string name = e.path().filename().string();
        if (name.size() <= tail.size() || name.compare(name.size() - tail.size(), tail.size(), tail) != 0) continue;
        std::string path = e.path().string();
        if (std::any_of(minWins_.begin(), minWins_.end(), [&](const MinWin& m) { return m.pic == path; })) continue;
        long seq = atol(name.c_str());
        if (seq > bestSeq) { bestSeq = seq; best = path; }
    }
    return best;
}

void Shell::dropMinPicture(const std::string& path) {
    if (path.empty()) return;
    for (auto& v : views_)
        if (v.r) v.r->dropImage(path);
    unlink(path.c_str());
}

void Shell::syncMinimized() {
    const auto& tl = dpy_.toplevels();
    for (auto it = minWins_.begin(); it != minWins_.end();) {   // restored or closed
        uint32_t id = it->id;
        if (std::any_of(tl.begin(), tl.end(), [&](auto& t) { return t.id == id && t.minimized; })) { ++it; continue; }
        dropMinPicture(it->pic);
        minTiles_.erase(id);
        it = minWins_.erase(it);
    }
    for (auto& t : tl) {
        if (!t.minimized || std::any_of(minWins_.begin(), minWins_.end(), [&](auto& m) { return m.id == t.id; }))
            continue;
        MinWin m;
        m.id = t.id;
        m.app = t.appId;
        m.pic = claimMinPicture(t.appId);
        minWins_.push_back(m);
    }
}

void Shell::toplevelsChanged() {
    syncMinimized();
    // the order windows were focused in (each screen's menu bar: the app in front there)
    const auto& tls = dpy_.toplevels();
    for (auto& t : tls)
        if (t.activated && t.id != lastActivated_) {
            lastActivated_ = t.id;
            windowFocusSeq_[t.id] = ++windowSeq_;
        }
    for (auto it = windowFocusSeq_.begin(); it != windowFocusSeq_.end();)
        it = std::any_of(tls.begin(), tls.end(), [&](auto& t) { return t.id == it->first; }) ? std::next(it)
                                                                                           : windowFocusSeq_.erase(it);
    uint32_t act = 0;
    std::string app;
    bool sphereActive = false;
    for (auto& t : dpy_.toplevels())
        if (t.activated) {
            if (isSphereToplevel(t)) sphereActive = true;
            else { act = t.id; app = t.appId; }
        }
    // keep the last app while nothing is active (e.g. the menu bar was clicked)
    if (act || sphereActive || !activeForeign()) {
        if (app != foreignApp_ || act != foreignActive_) {
            if (!app.empty()) appMenus_.probe(app);   // its actions/menus, fresh (enabled states change)
            foreignApp_ = app;
            foreignActive_ = act;
        }
    }
    redrawAll();
}

std::vector<std::string> Shell::foreignApps() const {
    std::vector<std::string> out;
    for (auto& t : dpy_.toplevels())
        if (!isSphereToplevel(t) && !t.appId.empty() && pinnedAliasForForeign(t.appId).empty() &&
            std::find(out.begin(), out.end(), t.appId) == out.end())
            out.push_back(t.appId);
    return out;
}

std::vector<platform::ForeignToplevel> Shell::foreignForPin(const std::string& pinAppId) const {
    std::vector<platform::ForeignToplevel> out;
    if (pinAppId.empty()) return out;
    for (auto& t : dpy_.toplevels())
        if (!isSphereToplevel(t) && pinnedAliasForForeign(t.appId) == pinAppId) out.push_back(t);
    return out;
}

void Shell::activateForeignForPin(const std::string& pinAppId) {
    auto wins = foreignForPin(pinAppId);
    if (wins.empty()) return;
    bool anyVisible = std::any_of(wins.begin(), wins.end(), [](auto& t) { return !t.minimized; });
    for (auto& t : wins) {
        if (t.minimized && anyVisible) continue;
        if (t.minimized) dpy_.toplevelSetMinimized(t.id, false);
        dpy_.toplevelActivate(t.id);
    }
}

void Shell::activateForeignApp(const std::string& appId) {
    // clicking a running app brings its windows forward (minimised ones only if nothing else is open)
    std::vector<platform::ForeignToplevel> wins;
    for (auto& t : dpy_.toplevels())
        if (t.appId == appId) wins.push_back(t);
    if (wins.empty()) return;
    bool anyVisible = std::any_of(wins.begin(), wins.end(), [](auto& t) { return !t.minimized; });
    for (auto& t : wins) {
        if (t.minimized && anyVisible) continue;
        if (t.minimized) dpy_.toplevelSetMinimized(t.id, false);
        dpy_.toplevelActivate(t.id);
    }
}

// menu bar: no background. Over a dark wallpaper the text is white with a soft, diffuse
// halo (a blurred shadow, not an offset copy); over a bright one it turns dark and needs none.
// The halo is drawn as faint copies on two rings around a point 0.5 px down: about a Gaussian blur
// of 1.3 px at ~30 % black where they all overlap.
template <class F> static void softShadow(bool dark, F&& draw);

void Shell::drawBattery(const Rect& f, int pct, bool chg, Color ink, Color charge, bool inside, bool dark) {
    auto& r = R();
    // the shape of the battery symbols: a rounded body, a small terminal a gap to its right
    float tw = std::round(f.w * 0.07f * 2) / 2, gap = std::max(1.f, std::round(f.w * 0.045f));
    Rect body{f.x, f.y, f.w - tw - gap, f.h};
    float rad = f.h * 0.30f;
    Rect term{body.right() + gap, f.cy() - f.h * 0.2f, tw, f.h * 0.4f};
    softShadow(dark, [&](float dx, float dy, Color sc) {
        r.rect(body.offset(dx, dy), rad, sc);
        r.rect(term.offset(dx, dy), tw / 2, sc);
    });
    Color dim = ink.alpha(ink.a * 0.32f);
    r.rect(body, rad, dim);
    r.rect(term, tw / 2, dim);
    // the charge: from the left, never less than the rounded end (so an empty one still shows its colour)
    float frac = std::clamp(pct / 100.f, 0.f, 1.f);
    float lw = std::max(rad * 1.4f, body.w * frac);
    Rect lvl{body.x, body.y, lw, body.h};
    r.pushClip(lvl);
    r.rect(body, rad, charge);
    r.popClip();

    // the charger: plugged in, the bolt springs in and a light sweeps across the charge once; out, it shrinks
    const bool still = motion::reduceMotion();
    float t = now();
    float boltK = chg ? 1.f : 0.f;   // its size (1: at rest)
    if (!still && chg && t - batPlugAt_ < 1.4f) boltK = std::max(0.f, motion::spring(t - batPlugAt_, 0.42f, 0.55f));
    if (!still && !chg && t - batUnplugAt_ < 0.25f) boltK = 1 - motion::outCubic((t - batUnplugAt_) / 0.25f);
    if (!still && chg && t - batPlugAt_ < 1.1f) {
        float k = motion::outCubic((t - batPlugAt_ - 0.15f) / 0.95f);   // (after the bolt has begun)
        float bandW = body.h * 1.6f, x = body.x - bandW + (lw + bandW) * k;
        r.pushClip(lvl);
        for (int i = 0; i < 8; i++) {   // a soft band: brightest in its middle
            float a = 1 - std::abs(i - 3.5f) / 4.f;
            r.rect({x + bandW * i / 8, body.y, bandW / 8 + 0.5f, body.h}, 0, Color::white(0.55f * a * (1 - k * 0.6f)));
        }
        r.popClip();
    }

    // what reads on the charge, and what reads on the empty part
    Color onCharge = dark || charge.r + charge.g + charge.b < 1.6f ? Color::white(0.97f) : Color::black(0.82f);
    auto bolt = [&](Rect b, Color c, Color halo) {
        if (boltK <= 0.01f) return;
        b = {b.cx() - b.w * boltK / 2, b.cy() - b.h * boltK / 2, b.w * boltK, b.h * boltK};
        if (halo.a > 0)
            for (float dx : {-0.9f, 0.9f})
                for (float dy : {-0.9f, 0.9f}) symbol(b.offset(dx, dy), "bolt.fill", halo, -1);
        symbol(b, "bolt.fill", c, -1);
    };
    if (!inside) {
        if (boltK > 0.01f) {   // over the middle, outlined in what's behind it
            float bh = body.h + 2, bw = bh * 0.63f;
            Color halo = dark ? Color::white(0.75f) : Color::black(0.45f);
            bolt({body.cx() - bw / 2, body.cy() - bh / 2, bw, bh}, dark ? Color::black(0.86f) : Color::white(0.97f),
                 halo);
        }
        return;
    }
    // the number in it (and the bolt after it while charging): one colour on the charge, another past it
    std::string num = std::to_string(pct);
    float fs = body.h * (pct >= 100 ? 0.70f : 0.76f);
    float nw = ts_.measure(Bold, fs, num);
    float bw = boltK > 0.01f ? body.h * 0.5f * boltK + 1 : 0;
    float x0 = std::round(body.cx() - (nw + bw) / 2);
    Rect numBox{x0, body.y, nw + 1, body.h},
        boltBox{x0 + nw + 1, body.y + body.h * 0.14f, body.h * 0.5f, body.h * 0.72f};
    auto content = [&](Color c) {
        ts_.drawIn(r, Bold, fs, numBox, num, c, 0);
        if (bw > 0) bolt(boltBox, c, Color::black(0));
    };
    r.pushClip(lvl);
    content(onCharge);
    r.popClip();
    if (lvl.right() < body.right()) {
        r.pushClip({lvl.right(), body.y, body.right() - lvl.right(), body.h});
        content(ink);
        r.popClip();
    }
}

template <class F> static void softShadow(bool dark, F&& draw) {
    if (dark) return;
    draw(0.f, 0.5f, Color::black(0.10f));
    for (int i = 0; i < 8; i++) {
        float a = i * 0.785398f;
        draw(std::cos(a) * 1.0f, 0.5f + std::sin(a) * 1.0f, Color::black(0.05f));
        draw(std::cos(a + 0.39f) * 2.0f, 0.6f + std::sin(a + 0.39f) * 2.0f, Color::black(0.018f));
    }
}

// How bright the wallpaper is where the menu bar sits (its top ~3 %), decoded small once per change.
void Shell::measureBarBackdrop() { barDark_ = brightUnderBar(wallpaper_); }

bool Shell::brightUnderBar(const std::string& picture) {
    if (picture.empty()) return false;   // the built-in scene: a deep sky up there
    GdkPixbuf* pb = gdk_pixbuf_new_from_file_at_scale(picture.c_str(), 192, -1, TRUE, nullptr);
    if (!pb) return false;
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb), n = gdk_pixbuf_get_n_channels(pb);
    int stride = gdk_pixbuf_get_rowstride(pb);
    const guchar* px = gdk_pixbuf_read_pixels(pb);
    int rows = std::max(1, (int)std::lround(h * 0.035));
    double sum = 0;
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < w; x++) {
            const guchar* p = px + (size_t)y * stride + (size_t)x * n;
            sum += (0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]) / 255.0;
        }
    g_object_unref(pb);
    double mean = sum / (rows * (double)w);
    fprintf(stderr, "[shell] menu bar over %s wallpaper (%.2f): %s text\n", mean > 0.62 ? "a bright" : "a dark", mean,
            mean > 0.62 ? "dark" : "white");
    return mean > 0.62;
}

void Shell::drawMenuBar() {
    // No bar background: text and symbols carry their
    // own soft shadow, which keeps them legible over the sky.
    // Over a full-screen window (the compositor slides the bar down while the pointer is at the top
    // edge) there is no sky to read it against: a solid bar in the system's appearance.
    // (each screen its own: the window in front there; one screen alone: the focused window)
    bool full = false;
    if (screenWalls_.empty()) {
        for (auto& t : dpy_.toplevels())
            if (t.activated && t.fullscreen) full = true;
    } else if (const platform::ForeignToplevel* t = frontWindow(barScreen_ != kNoScreen ? barScreen_ : activeScreen_)) {
        full = t->fullscreen;
    }
    const bool dark = full ? !isDark() : barDark_;
    const Color ink = dark ? Color::black(0.86f) : Color::white(0.97f);
    // an open menu's title / status item: a 24 px pill in the bar's ink
    const Color openBg = dark ? Color::black(0.13f) : Color::white(0.22f);
    auto pill = [](const Rect& f) { return f.inset(0, (f.h - 24) / 2); };
    auto& L = *layout_;
    auto label = [&](const std::string& t, Font f, float size, Color c) -> ui::Node& {
        float w = ts_.measure(f, size, t), h = ts_.lineHeight(f, size);
        ui::Node& n = L.box().size(std::ceil(w) + 1, h);
        n.onPaint([this, t, f, size, c, dark](const Rect& rc) {
            softShadow(dark, [&](float dx, float dy, Color sc) {
                ts_.drawIn(R(), f, size, rc.offset(dx, dy), t, sc, 0);
            });
            ts_.drawIn(R(), f, size, rc, t, c, 0);
        });
        return n;
    };
    ui::Node& root = L.box().row().size(W_, kMenuBarH).align(YGAlignCenter).pad(10, 0);
    if (full)
        root.onPaint([this](const Rect& f) {
            R().rect(f, 0, isDark() ? Color{0.15f, 0.15f, 0.16f, 1} : Color{0.93f, 0.93f, 0.94f, 1});
        });
    auto ms = menus();
    std::vector<std::string> titles{""};
    for (auto& m : ms) titles.push_back(m.title);
    menuBarRects_.assign(titles.size(), {});
    for (size_t i = 0; i < titles.size(); i++) {
        ui::Node& item = L.box().row().h(kMenuBarH).pad(i == 0 ? 10 : 8, 0).center();
        item.hit("menubar:" + std::to_string(i));
        int idx = (int)i;
        item.onPaint([this, idx, openBg, pill](const Rect& f) {
            menuBarRects_[idx] = f;
            if (menuOpen_ == idx) R().rect(pill(f), 6, openBg);
        });
        if (i == 0) {
            // the Velocity menu, monochrome in the bar's ink: Velocity OS's logo (its small cut, for 14 px)
            // on Velocity OS; on another distribution its logo where we have it (Ubuntu, Arch, their
            // derivatives), else Velocity OS's
            static const std::string distro = sysinfo::distroFamily();
            static const std::string sym =
                !sysinfo::isVelocityOS() && (distro == "ubuntu" || distro == "arch") ? "logo." + distro
                    : "logo.velocity-small";
            ui::Node& logo = L.box().size(14, 14);
            logo.onPaint([this, ink, dark](const Rect& f) {
                softShadow(dark, [&](float dx, float dy, Color sc) { symbol(f.offset(dx, dy), sym, sc, -1); });
                symbol(f, sym, ink, -1);
            });
            item.add(logo);
        } else {
            item.add(label(titles[i], i == 1 ? Bold : Regular, 13, ink));
        }
        root.add(item);
    }
    root.add(L.spacer());

    // status items with the same soft shadow as the text
    auto glyph = [&](const std::string& sym, int fallback, float w, float h, const std::string& id) {
        ui::Node& b = L.box().row().h(kMenuBarH).pad(8, 0).center().hit(id);
        bool open = (id == "status:control" && ccOpen_) || id == dockMenuFor_;
        b.onPaint([this, open, openBg, pill](const Rect& f) { if (open) R().rect(pill(f), 6, openBg); });
        ui::Node& ic = L.box().size(w, h);
        ic.onPaint([this, sym, fallback, ink, dark](const Rect& f) {
            softShadow(dark, [&](float dx, float dy, Color sc) { symbol(f.offset(dx, dy), sym, sc, fallback); });
            symbol(f, sym, ink, fallback);
        });
        b.add(ic);
        root.add(b);
    };
    // other apps' tray icons, monochrome in the bar's ink (left of the system's)
    for (const auto& ti : tray_.items()) {
        std::string id = "status:tray:" + ti.key;
        ui::Node& b = L.box().row().h(kMenuBarH).pad(7, 0).center().hit(id);
        bool topen = id == dockMenuFor_;
        b.onPaint([this, topen, openBg, pill](const Rect& f) { if (topen) R().rect(pill(f), 6, openBg); });
        ui::Node& ic = L.box().size(16, 16);
        std::string key = ti.key;
        bool att = ti.attention;
        ic.onPaint([this, key, ink, dark, att](const Rect& f) {
            softShadow(dark, [&](float dx, float dy, Color sc) { tray_.drawIcon(R(), key, f.offset(dx, dy), sc); });
            tray_.drawIcon(R(), key, f, ink);
            if (att) R().rect({f.right() - 4, f.y - 1, 6, 6}, 3, Color::rgb(255, 149, 0));   // needs attention
        });
        b.add(ic);
        root.add(b);
    }
    // the camera (green) and the microphone (orange) while an app uses them, as a capsule with its symbol
    auto inUse = [&](const char* id, const char* sym, Color c, float sw, float sh) {
        ui::Node& b = L.box().row().h(kMenuBarH).pad(4, 0).center().hit(id);
        bool open = dockMenuFor_ == id;
        b.onPaint([this, open, openBg, pill](const Rect& f) { if (open) R().rect(pill(f), 6, openBg); });
        ui::Node& cap = L.box().size(26, 17);
        std::string s = sym;
        cap.onPaint([this, s, c, sw, sh](const Rect& f) {
            R().rect(f, 8.5f, c);
            symbol({f.cx() - sw / 2, f.cy() - sh / 2, sw, sh}, s, Color::white(), 0);
        });
        b.add(cap);
        root.add(b);
    };
    if (!privacy_.camera().empty()) inUse("status:camera", "video", Color::rgb(52, 199, 89), 13, 9);
    if (!privacy_.mic().empty()) inUse("status:mic", "microphone.fill", Color::rgb(255, 149, 0), 8, 11);
    // screen sharing: a purple capsule while a screen is recorded
    if (sharing_.active) {
        ui::Node& b = L.box().row().h(kMenuBarH).pad(6, 0).center().hit("status:share");
        bool sopen = dockMenuFor_ == "status:share";
        b.onPaint([this, sopen, openBg, pill](const Rect& f) { if (sopen) R().rect(pill(f), 6, openBg); });
        ui::Node& cap = L.box().size(30, 17);
        cap.onPaint([this](const Rect& f) {
            R().rect(f, 8.5f, Color::rgb(142, 68, 230));
            symbol(f.inset(8, 3), "rectangle.on.rectangle", Color::white(), 0);
        });
        b.add(cap);
        root.add(b);
    }
    // a screen recording: a stop button and how long it has run; a click stops it
    if (recording_) {
        int sec = std::max(0, (int)(now() - recordingAt_));
        char t[16];
        snprintf(t, sizeof t, sec >= 3600 ? "%d:%02d:%02d" : "%d:%02d", sec >= 3600 ? sec / 3600 : sec / 60,
                 sec >= 3600 ? sec / 60 % 60 : sec % 60, sec % 60);
        ui::Node& b = L.box().row().h(kMenuBarH).pad(8, 0).center().gap(5).hit("status:record");
        ui::Node& ic = L.box().size(15, 15);
        ic.onPaint([this, ink, dark](const Rect& f) {
            softShadow(dark, [&](float dx, float dy, Color sc) {
                R().rectBorder(f.offset(dx, dy), 7.5f, Color::black(0), 1.5f, sc);
            });
            R().rectBorder(f, 7.5f, Color::black(0), 1.5f, ink);
            R().rect(f.inset(4.5f), 1.2f, ink);
        });
        b.add(ic);
        b.add(label(t, Regular, 12, ink));
        root.add(b);
    }
    if (doNotDisturb()) glyph("moon.fill", 123, 13, 13, "status:focus");
    if (sys::bluetooth().present ? sys::bluetooth().powered : settings_.flag("bluetooth"))
        glyph("bluetooth", 121, 15, 15, "status:bt");
    if (batReadAt_ < -50) readBattery();   // (the first time)
    int bat = batPct_;
    if (bat >= 0) {
        bool chg = batChg_;
        // the percentage beside the battery, in it (menubar.battery = inside), or not at all
        bool pct = sys::gsBool("org.gnome.desktop.interface", "show-battery-percentage", true);
        bool inside = pct && settings_.str("menubar.battery") == "inside";
        ui::Node& b = L.box().row().h(kMenuBarH).pad(8, 0).center().gap(5).hit("status:battery");
        bool bopen = dockMenuFor_ == "status:battery";
        b.onPaint([this, bopen, openBg, pill](const Rect& f) { if (bopen) R().rect(pill(f), 6, openBg); });
        if (pct && !inside) b.add(label(std::to_string(bat) + "%", Regular, 12, ink));
        // the charge in a colour of its own: green while charging, red when low (from the first warning,
        // 20 %), yellow in Low Power Mode; the dim body and the terminal stay in the bar's ink. Deeper
        // shades over a bright wallpaper (dark ink), the bright ones over a dark one.
        Color charge = ink;
        bool tinted = true;
        if (chg) charge = dark ? Color::rgb(36, 160, 66) : Color::rgb(48, 209, 88);
        else if (bat <= 20) charge = dark ? Color::rgb(230, 45, 35) : Color::rgb(255, 69, 58);
        else if (sys::power().profile == "power-saver")
            charge = dark ? Color::rgb(214, 160, 0) : Color::rgb(255, 214, 10);
        else tinted = false;
        if (!tinted) charge = ink;
        ui::Node& ic = L.box().size(inside ? 31 : 27, inside ? 14 : 13);
        ic.onPaint([this, bat, chg, ink, charge, inside, dark](const Rect& f) {
            drawBattery(f, bat, chg, ink, charge, inside, dark);
        });
        b.add(ic);
        root.add(b);
        float t = now();
        if (!motion::reduceMotion() && (t - batPlugAt_ < 1.4f || t - batUnplugAt_ < 0.4f)) animating_ = true;
    }
    // the desktop shown, once there are two or more: its number in an outlined square
    if (desktops_.size() >= 2 && desktop_ >= 0 && desktop_ < (int)desktops_.size()) {
        std::string num = std::to_string(desktop_ + 1);
        ui::Node& b = L.box().row().h(kMenuBarH).pad(8, 0).center().hit("status:desktops");
        bool dopen = dockMenuFor_ == "status:desktops";
        b.onPaint([this, dopen, openBg, pill](const Rect& f) { if (dopen) R().rect(pill(f), 6, openBg); });
        ui::Node& badge = L.box().size(18, 15);
        badge.onPaint([this, num, ink, dark](const Rect& f) {
            softShadow(dark, [&](float dx, float dy, Color sc) {
                R().rectBorder(f.offset(dx, dy), 4, Color::black(0), 1.4f, sc);
            });
            R().rectBorder(f, 4, Color::black(0), 1.4f, ink);
            ts_.drawIn(R(), Bold, 10, f, num, ink, 1);
        });
        b.add(badge);
        root.add(b);
    }
    // the input menu: which keyboard layout types (EN / TH)
    if (inputLayouts_.size() >= 2 && inputLayout_ >= 0 && inputLayout_ < (int)inputLayouts_.size()) {
        std::string code = layoutBadge(inputLayout_);
        ui::Node& b = L.box().row().h(kMenuBarH).pad(8, 0).center().hit("status:input");
        bool iopen = dockMenuFor_ == "status:input";
        b.onPaint([this, iopen, openBg, pill](const Rect& f) { if (iopen) R().rect(pill(f), 6, openBg); });
        float tw = ts_.measure(Bold, 10, code);
        ui::Node& badge = L.box().size(std::max(22.f, std::ceil(tw) + 10), 15);
        badge.onPaint([this, code, ink, dark](const Rect& f) {
            softShadow(dark, [&](float dx, float dy, Color sc) { R().rect(f.offset(dx, dy), 4, sc); });
            R().rect(f, 4, ink);
            ts_.drawIn(R(), Bold, 10, f, code, dark ? Color::white(0.95f) : Color::black(0.78f), 1);
        });
        b.add(badge);
        root.add(b);
    }
    const sys::Wifi& wf = sys::wifi();
    bool wifi = wf.present ? wf.enabled : settings_.flag("wifi");
    int signal = 100;
    for (const auto& n : wf.nets)
        if (n.active) signal = n.strength;
    if (!sys::vpns().empty()) {   // a VPN set up: its status (filled while one is connected)
        bool up = false;
        for (auto& v : sys::vpns()) up |= v.active;
        glyph(up ? "lock.fill" : "lock", 101, 12, 15, "status:vpn");
    }
    // joining a network (from our menu, or NetworkManager on its own): the tiers light up in turn
    bool joining = wifi && (wifiBusy() || wf.connecting);
    if (joining) animating_ = true;
    glyph(!wifi ? "wifi.slash" : joining ? wifiSearchingSymbol(motion::now())
                 : wf.present && wf.current.empty() ? "wifi.exclamationmark" : sys::wifiSymbol(signal), 101, 18,
          14, "status:wifi");
    if (settings_.flag("menubar.spotlight") && !recovery_) glyph("magnifyingglass", 103, 15, 15, "status:search");
    glyph("switch.2", 104, 18, 14, "status:control");
    ui::Node& clock = L.box().row().h(kMenuBarH).pad(7, 0).center().hit("status:clock");
    clock.onPaint([this, openBg, pill](const Rect& f) { if (ncOpen_) R().rect(pill(f), 6, openBg); });
    clock.add(label(clockText_, Regular, 13, ink));
    root.add(clock);

    L.compute(root, W_, kMenuBarH);
    L.paint(R(), root, &cur_->hits);

    // MacBook Pro Notch-style Dynamic HUD (Dynamic Island bezel morph, art, UTF-8 width)
    if (W_ >= 800) {
        float t = now();
        float dt = notchLastT_ < 0.f ? 0.016f : std::clamp(t - notchLastT_, 0.001f, 0.05f);
        notchLastT_ = t;

        int activeMode = 0; // 1 = charging, 2 = recording, 3 = now playing
        float targetW = notchW_;
        if (batChg_ && t - batPlugAt_ >= 0.f && t - batPlugAt_ < 2.8f) {
            activeMode = 1;
            targetW = 192.f;
        } else if (recording_) {
            activeMode = 2;
            targetW = 156.f;
        } else if (ccMedia_.playing && !ccMedia_.title.empty()) {
            activeMode = 3;
            float tw = ts_.measure(Medium, 11.5f, ccMedia_.title);
            targetW = std::clamp(tw + 74.f, 196.f, std::min(400.f, W_ * 0.38f));
        }
        if (activeMode > 0) notchMode_ = activeMode;
        else if (!notchOpen_) notchOpen_ = false;

        float targetAppear = activeMode > 0 ? 1.f : 0.f;
        if (motion::reduceMotion()) {
            notchAppear_ = targetAppear;
            notchAppearV_ = 0.f;
            notchW_ = targetW;
        } else {
        float sdt = std::min(dt, 0.025f);
        float kAp = activeMode > 0 ? 260.f : 320.f;
        float cAp = activeMode > 0 ? 23.f : 36.f;
        float aAp = kAp * (targetAppear - notchAppear_) - cAp * notchAppearV_;
        notchAppearV_ += aAp * sdt;
        notchAppear_ += notchAppearV_ * sdt;
        if (std::abs(targetAppear - notchAppear_) < 0.002f && std::abs(notchAppearV_) < 0.005f) {
            notchAppear_ = targetAppear;
            notchAppearV_ = 0.f;
        } else {
            animating_ = true;
        }
        }

        notchW_ += (targetW - notchW_) * std::min(1.f, dt * 11.f);
        if (std::abs(targetW - notchW_) < 0.4f) notchW_ = targetW;
        else if (notchAppear_ > 0.01f) animating_ = true;

        if (activeMode > 0) animating_ = true;

        float bounce = 0.f;
        float bdt = t - notchBounceAt_;
        if (!motion::reduceMotion() && bdt >= 0.f && bdt < 0.42f) {
            bounce = (bdt < 0.09f)
                ? (-0.045f * (bdt / 0.09f))
                : (-0.045f * std::exp(-(bdt - 0.09f) * 12.f) * std::cos((bdt - 0.09f) * 20.f));
            animating_ = true;
        }

        // Hide compact bar pill while expanded overlay card is shown
        if (notchAppear_ > 0.01f && notchMode_ > 0 && notchExp_ <= 0.05f) {
            float eased = std::max(0.f, notchAppear_);
            float nw = (52.f + (notchW_ - 52.f) * eased) * (1.f + bounce);
            float nh = (kMenuBarH + 10.f) * (1.f - bounce * 0.5f);
            float ny = -12.f - (1.f - eased) * (kMenuBarH + 4.f);
            float alpha = motion::clamp01((notchAppear_ - 0.08f) / 0.65f);
            Rect nr{W_ * 0.5f - nw * 0.5f, ny, nw, nh};
            R().rect(nr, 12.f, Color{0.05f, 0.05f, 0.06f, 0.94f * alpha});
            if (settings_.flag("glass.edges"))
                R().rectBorder(nr, 12.f, Color::black(0), 1.f, Color::white(0.11f * alpha));

            if (notchAppear_ > 0.5f)
                cur_->hits.push_back({"notch:hud", Rect{nr.x, 0.f, nr.w, kMenuBarH}});

            float cAlpha = motion::clamp01((notchAppear_ - 0.45f) / 0.5f);
            if (cAlpha > 0.01f) {
                Rect inner{nr.x + 12.f, ny + 12.f, nw - 24.f, kMenuBarH - 2.f};
                if (notchMode_ == 1) {
                    R().rect({inner.x + 2.f, inner.cy() - 4.f, 8.f, 8.f}, 4.f, Color::rgb(48, 209, 88).alpha(cAlpha));
                    std::string txt = tr("Charging") + "  " + std::to_string(batPct_) + "%";
                    ts_.drawIn(R(), Semibold, 11.5f, {inner.x + 16.f, inner.y, inner.w - 16.f, inner.h},
                               txt, Color::white(0.95f * cAlpha), 1);
                } else if (notchMode_ == 2) {
                    float pulse = 0.55f + 0.45f * std::sin(t * 4.5f);
                    R().rect({inner.x + 4.f, inner.cy() - 4.f, 8.f, 8.f}, 4.f, Color::rgb(255, 69, 58).alpha(cAlpha * pulse));
                    int secs = std::max(0, (int)(t - recordingAt_));
                    char buf[32];
                    snprintf(buf, sizeof buf, "%02d:%02d", secs / 60, secs % 60);
                    ts_.drawIn(R(), Semibold, 11.5f, {inner.x + 16.f, inner.y, inner.w - 16.f, inner.h},
                               buf, Color::white(0.95f * cAlpha), 1);
                } else if (notchMode_ == 3) {
                    // Left: 18x18 album art (if available) or accent dot
                    float tx = inner.x;
                    Rect artR{inner.x, inner.cy() - 9.f, 18.f, 18.f};
                    bool drewArt = false;
                    if (!ccMedia_.art.empty()) {
                        auto tex = R().loadImage(ccMedia_.art);
                        if (tex.id && tex.w > 0 && tex.h > 0) {
                            R().pushClip(artR);
                            float k = std::max(artR.w / tex.w, artR.h / tex.h);
                            R().image({artR.cx() - tex.w * k * 0.5f, artR.cy() - tex.h * k * 0.5f, tex.w * k, tex.h * k}, tex.id, 4.f);
                            R().popClip();
                            drewArt = true;
                        }
                    }
                    if (!drewArt) R().rect(artR.inset(4.f), 5.f, kAccent.alpha(cAlpha));
                    tx = artR.right() + 8.f;
                    // Right: 3-bar accent equalizer
                    float eqW = 16.f;
                    float eqX = inner.right() - eqW;
                    for (int i = 0; i < 3; i++) {
                        float bh = 4.f + 7.f * (0.5f + 0.5f * std::sin(t * 6.5f + i * 1.4f));
                        R().rect({eqX + i * 5.f, inner.cy() - bh * 0.5f, 3.f, bh}, 1.5f, kAccent.alpha(cAlpha));
                    }
                    // Center: UTF-8 safe ellipsized title
                    float textW = std::max(20.f, eqX - tx - 8.f);
                    std::string shown = ts_.ellipsize(Medium, 11.5f, ccMedia_.title, textW);
                    ts_.drawIn(R(), Medium, 11.5f, {tx, inner.y, textW, inner.h},
                               shown, Color::white(0.94f * cAlpha), 0);
                }
            }
        }
    }
}

void Shell::drawNotchOverlay() {
    float t = now();
    float dt = notchExpLastT_ < 0.f ? 0.016f : std::clamp(t - notchExpLastT_, 0.001f, 0.025f);
    notchExpLastT_ = t;
    float target = notchOpen_ ? 1.f : 0.f;
    if (motion::reduceMotion()) {
        notchExp_ = target;
        notchExpV_ = 0.f;
        notchExpLastT_ = -1.f;
    } else {
    float kEx = notchOpen_ ? 290.f : 360.f;
    float cEx = notchOpen_ ? 25.f : 38.f;
    float aEx = kEx * (target - notchExp_) - cEx * notchExpV_;
    notchExpV_ += aEx * dt;
    notchExp_ += notchExpV_ * dt;
    if (std::abs(target - notchExp_) < 0.002f && std::abs(notchExpV_) < 0.005f) {
        notchExp_ = target;
        notchExpV_ = 0.f;
        notchExpLastT_ = -1.f;
    } else {
        animating_ = true;
    }
    }
    if (notchExp_ <= 0.004f || notchMode_ <= 0) return;

    float e = std::max(0.f, notchExp_);
    float startW = std::max(140.f, notchW_);
    float expW = 368.f, expH = notchMode_ == 3 ? 132.f : 86.f;
    float w = startW + (expW - startW) * e;
    float h = (kMenuBarH + 10.f) + (expH - (kMenuBarH + 10.f)) * e;
    float rad = 12.f + 12.f * e;
    Rect nr{W_ * 0.5f - w * 0.5f, -12.f, w, h};
    R().shadow(nr.offset(0, 10), rad, 28, Color::black(0.38f * e));
    R().rect(nr, rad, Color{0.05f, 0.05f, 0.06f, 0.96f});
    if (settings_.flag("glass.edges"))
        R().rectBorder(nr, rad, Color::black(0), 1.f, Color::white(0.12f));
    cur_->hits.push_back({"notch:card", Rect{nr.x, 0.f, nr.w, h - 12.f}});

    float p = motion::clamp01(notchExp_);
    float subA = motion::clamp01((p - 0.25f) / 0.55f);
    if (notchMode_ == 2 || (notchMode_ == 3 && ccMedia_.playing)) animating_ = true;

    R().pushClip(nr);
    Color w1 = Color::white(0.95f), w2 = Color::white(0.62f * subA);
    if (notchMode_ == 3) {
        // Shared-element morph: album art 18x18 -> 64x64
        float artS = 18.f + (64.f - 18.f) * p;
        float artR = 4.f + (12.f - 4.f) * p;
        float artX = nr.x + 12.f + 6.f * p;
        float compactArtY = (kMenuBarH - 2.f) * 0.5f - 9.f;
        float artY = compactArtY + (18.f - compactArtY) * p;
        Rect art{artX, artY, artS, artS};
        bool pic = false;
        if (!ccMedia_.art.empty()) {
            auto tex = R().loadImage(ccMedia_.art);
            if (tex.id && tex.w > 0 && tex.h > 0) {
                R().pushClip(art);
                float k = std::max(art.w / tex.w, art.h / tex.h);
                R().image({art.cx() - tex.w * k * 0.5f, art.cy() - tex.h * k * 0.5f, tex.w * k, tex.h * k}, tex.id, artR);
                R().popClip();
                pic = true;
            }
        }
        if (!pic) {
            R().rect(art, artR, Color::white(0.10f));
            if (p > 0.35f) symbol(art.inset(artS * 0.28f), "music.note", Color::white(0.65f * subA), 0);
        }

        // Equalizer continuously anchored right
        float eqX = nr.right() - (12.f + 16.f) - (6.f * p);
        float eqY = (kMenuBarH - 2.f) * 0.5f + (38.f - (kMenuBarH - 2.f) * 0.5f) * p;
        for (int i = 0; i < 3; i++) {
            float bh = ccMedia_.playing ? (4.f + (7.f + 2.f * p) * (0.5f + 0.5f * std::sin(t * 6.5f + i * 1.4f))) : 4.f;
            R().rect({eqX + i * 5.f, eqY - bh * 0.5f, 3.f, bh}, 1.5f, kAccent);
        }

        // Title continuously slides & scales next to morphing album art
        float tx = art.right() + 8.f + 6.f * p;
        float tw = std::max(20.f, eqX - tx - 8.f);
        float tSize = 11.5f + 2.f * p;
        float tY = 0.f + 24.f * p;
        float tH = (kMenuBarH - 2.f) + (20.f - (kMenuBarH - 2.f)) * p;
        ts_.drawIn(R(), p > 0.5f ? Semibold : Medium, tSize, {tx, tY, tw, tH},
                   ts_.ellipsize(p > 0.5f ? Semibold : Medium, tSize, ccMedia_.title, tw), w1, 0);

        // Artist subtitle & playback controls fade + slide in smoothly
        if (subA > 0.01f) {
            float slide = 6.f * (1.f - subA);
            std::string sub = !ccMedia_.artist.empty() ? ccMedia_.artist : ccMedia_.app;
            ts_.drawIn(R(), Regular, 11.5f, {tx, 46.f + slide, tw, 18.f},
                       ts_.ellipsize(Regular, 11.5f, sub, tw), w2, 0);
            const char* syms[3] = {"backward.fill", ccMedia_.playing ? "pause.fill" : "play.fill", "forward.fill"};
            const char* ids[3] = {"notch:prev", "notch:play", "notch:next"};
            float by = nr.bottom() - 46.f + slide;
            for (int i = 0; i < 3; i++) {
                Rect b{nr.cx() + (i - 1) * 58.f - 18.f, by, 36.f, 32.f};
                if (hover_ == ids[i]) R().rect(b, 10.f, Color::white(0.14f * subA));
                symbol(b.inset(8.f), syms[i], Color::white(0.95f * subA), 0);
                if (subA > 0.4f) cur_->hits.push_back({ids[i], b});
            }
        }
    } else if (notchMode_ == 2) {
        float pulse = 0.55f + 0.45f * std::sin(t * 4.5f);
        float cy = (kMenuBarH - 2.f) * 0.5f + ((nr.h - 12.f) * 0.5f - (kMenuBarH - 2.f) * 0.5f) * p;
        float dotR = 4.f + 2.f * p;
        R().rect({nr.x + 16.f, cy - dotR, dotR * 2.f, dotR * 2.f}, dotR, Color::rgb(255, 69, 58).alpha(pulse));
        int secs = std::max(0, (int)(t - recordingAt_));
        char buf[64];
        snprintf(buf, sizeof buf, p > 0.4f ? "Recording  %02d:%02d" : "%02d:%02d", secs / 60, secs % 60);
        ts_.drawIn(R(), Semibold, 11.5f + 2.f * p, {nr.x + 36.f, cy - 11.f, nr.w - 130.f, 22.f}, buf, w1, 0);
        if (subA > 0.01f) {
            Rect stop{nr.right() - 96.f, cy - 15.f, 78.f, 30.f};
            R().rect(stop, 15.f, Color::rgb(255, 69, 58).alpha(subA));
            ts_.drawIn(R(), Semibold, 12.f, stop, tr("Stop"), Color::white(subA), 1);
            if (subA > 0.4f) cur_->hits.push_back({"notch:stoprec", stop});
        }
    } else if (notchMode_ == 1) {
        float cy = (kMenuBarH - 2.f) * 0.5f + ((nr.h - 12.f) * 0.5f - (kMenuBarH - 2.f) * 0.5f) * p;
        float dotR = 4.f + 4.f * p;
        R().rect({nr.x + 16.f, cy - dotR, dotR * 2.f, dotR * 2.f}, dotR, Color::rgb(48, 209, 88));
        std::string txt = tr("Charging") + " · " + std::to_string(batPct_) + "%";
        ts_.drawIn(R(), Semibold, 11.5f + 2.5f * p, {nr.x + 40.f, cy - 11.f, nr.w - 56.f, 22.f}, txt, w1, 0);
    }
    R().popClip();
}

float Shell::menuWidth(const std::vector<MenuEntry>& entries, float minW) {
    float labelW = 0, keyW = 0, badge = 0, trail = 0;
    bool gutter = false;
    for (auto& e : entries) {
        labelW = std::max(labelW, ts_.measure(e.header ? Semibold : Regular, e.header ? 11.5f : 13, e.label));
        keyW = std::max(keyW, ts_.measure(Regular, 13, e.shortcut));
        gutter |= e.checked;
        if (!e.icon.empty()) badge = 34;
        if (!e.trailing.empty() || (e.busy && e.icon.empty())) trail = 20;
    }
    return std::max(minW, labelW + keyW + (keyW > 0 ? 64 : 40) + (gutter ? 12 : 0) + badge + trail);
}

void Shell::drawPopupMenu(const std::vector<MenuEntry>& entries, float x, float y, const std::string& prefix,
                          float minW) {
    std::string mkey = prefix + std::to_string((int)x) + ":" + std::to_string((int)y);
    if (mkey != menuAnimKey_) {
        menuAnimKey_ = mkey;
        menuOpenAt_ = now();
    }
    float dt = now() - menuOpenAt_;
    float mdur = 0.11f * motion::slow();
    float mAlpha = 1.f;
    if (!motion::reduceMotion() && dt >= 0.f && dt < mdur) {
        animating_ = true;
        mAlpha = motion::easeOut(dt / mdur);
    }
    auto& L = *layout_;
    bool gutter = std::any_of(entries.begin(), entries.end(), [](const MenuEntry& e) { return e.checked; });
    float width = menuWidth(entries, minW);
    x = std::clamp(x, 6.f, W_ - width - 6);

    ui::Node& root = L.box().column().w(width).pad(kMenuPad).hit(prefix + "bg");
    for (size_t i = 0; i < entries.size(); i++) {
        const MenuEntry& e = entries[i];
        if (e.separator) {
            ui::Node& s = L.box().h(11);
            s.onPaint([this](const Rect& f) { R().rect({f.x + 10, f.cy() - 0.5f, f.w - 20, 1}, 0, fg(0.12f)); });
            root.add(s);
            continue;
        }
        if (e.header) {
            ui::Node& row = L.box().row().h(22).pad(10.5f, 0).align(YGAlignCenter);
            row.add(L.label(e.label, Semibold, 11.5f, fg(0.50f)).grow().shrink(1));
            if (!e.shortcut.empty()) row.add(L.label(e.shortcut, Regular, 11.5f, fg(0.50f)));
            if (e.busy) {   // looking for networks: a small spinner at its end
                ui::Node& sp = L.box().size(11, 11).margin(YGEdgeLeft, 8);
                sp.onPaint([this](const Rect& f) { spinner(R(), f, fg(0.55f), motion::now()); });
                row.add(sp);
                animating_ = true;
            }
            root.add(row);
            continue;
        }
        std::string id = prefix + std::to_string(i);
        bool hot = !e.disabled && hover_ == id;
        Color ink = e.disabled ? fg(0.30f) : hot ? Color::white() : menuInk();
        ui::Node& row = L.box().row().h(24).pad(gutter ? 4.f : 10.5f, 0).padEdge(YGEdgeRight, 10.5f)
            .align(YGAlignCenter);
        if (!e.disabled) row.hit(id);
        row.onPaint([this, hot](const Rect& f) { if (hot) R().rect(f, kMenuHiR, kMenuAccent); });
        // busy: a Wi-Fi network (its badge is its signal) gets a spinner where its lock goes; a device
        // (its badge is what it is) a ring going round the badge
        const bool busyBadge = e.busy && !e.icon.empty() && e.keepOpen;
        const bool busyTrail = e.busy && !busyBadge;
        if (e.busy) animating_ = true;
        if (!e.icon.empty()) {   // round badge (Wi-Fi list, devices), the row grows to fit it
            row.h(32);
            ui::Node& badge = L.box().size(26, 26).margin(YGEdgeRight, 8);
            badge.onPaint([this, e, hot, busyBadge](const Rect& f) {
                gfx::Renderer& r = R();
                bool on = e.iconOn && !busyBadge;
                if (on) {
                    r.shadow(f.offset(0, 1.f), f.w / 2, 4.f, Color::black(0.16f));
                    r.rect(f, f.w / 2, Color::white(0.95f));
                } else {
                    r.rect(f, f.w / 2, hot ? Color::white(0.28f) : fg(0.16f));
                }
                bool wifiSym = e.icon.rfind("wifi", 0) == 0;
                Rect g = wifiSym ? Rect{f.x + 6, f.y + 7, 14, 12} : f.inset(6.5f);
                Color symCol = on ? kAccent : (hot || isDark()) ? Color::white() : menuInk();
                symbol(g, e.icon, symCol, 101);   // wifi.1 / .2 dim their empty tiers
                if (busyBadge) {
                    Color c = hot ? Color::white() : kMenuAccent;
                    c.a = 1;
                    ringSpinner(r, f.inset(-3), c, motion::now(), 2.f);
                }
            });
            row.add(badge);
        }
        if (gutter) {
            ui::Node& ck = L.box().size(18, 24);
            if (e.checked)
                ck.onPaint([this, ink](const Rect& f) {
                    symbol({f.x + 3, f.cy() - 5.5f, 11, 11}, "checkmark", ink, 0);
                });
            row.add(ck);
        }
        row.add(L.label(e.label, Regular, 13, ink).grow().shrink(1));
        if (!e.shortcut.empty())
            row.add(L.label(e.shortcut, Regular, 13, e.disabled || hot ? ink : fg(0.45f)));
        if (busyTrail) {
            ui::Node& tr = L.box().size(13, 13).margin(YGEdgeLeft, 8);
            Color tc = hot ? Color::white() : fg(0.60f);
            tr.onPaint([this, tc](const Rect& f) { spinner(R(), f, tc, motion::now()); });
            row.add(tr);
        } else if (!e.trailing.empty()) {
            ui::Node& tr = L.box().size(12, 14).margin(YGEdgeLeft, 8);
            Color tc = hot ? Color::white() : fg(0.50f);
            std::string sym = e.trailing;
            tr.onPaint([this, sym, tc](const Rect& f) { symbol(f.inset(1), sym, tc, 0); });
            row.add(tr);
        }
        root.add(row);
    }
    root.onPaint([this](const Rect& f) {
        R().shadow(f.offset(0, 10), kMenuR, 30, Color::black(isDark() ? 0.40f : 0.2f));
        gfx::GlassStyle mg = menuGlass();
        mg.refract = 0.45f;
        mg.chroma = 0.42f;
        R().glass(f, kMenuR, mg);
        popoverBorder(R(), f, kMenuR);
    });
    L.compute(root, YGUndefined, YGUndefined, x, y);
    R().setOpacity(mAlpha);
    L.paint(R(), root, &cur_->hits);
    R().setOpacity(1.f);
}

void Shell::drawMenu() {
    if (dockMenuFor_.rfind("status:", 0) == 0) {   // status-item menus hang under the item
        Rect icon = hitRect(dockMenuFor_);
        if (icon.w <= 0) return;
        float w = menuWidth(dockMenu_, 250);
        drawPopupMenu(dockMenu_, icon.x + icon.w - w, kMenuBarH + 2, "dockmenu:", w);
        return;
    }
    if (dockMenuFor_ == "desktop" || dockMenuFor_ == "field") {
        float w = menuWidth(dockMenu_, 220);
        float h = kMenuPad * 2;
        for (auto& e : dockMenu_) h += e.separator ? 11 : e.header ? 22 : !e.icon.empty() ? 32 : 24;
        float x = std::clamp(dockMenuX_, 6.f, std::max(6.f, W_ - w - 6.f));
        float y = std::clamp(dockMenuY_, kMenuBarH + 4.f, std::max(kMenuBarH + 4.f, H_ - h - 6.f));
        drawPopupMenu(dockMenu_, x, y, "dockmenu:", w);
        return;
    }
    if (!dockMenuFor_.empty()) {
        Rect icon = hitRect(dockMenuFor_);
        if (icon.w <= 0) return;
        float h = kMenuPad * 2;
        for (auto& e : dockMenu_) h += e.separator ? 11 : e.header ? 22 : !e.icon.empty() ? 32 : 24;
        float w = 200;
        drawPopupMenu(dockMenu_, icon.cx() - w / 2, icon.y - h - 12, "dockmenu:", w);
        return;
    }
    if (menuOpen_ < 0 || menuOpen_ >= (int)menuBarRects_.size()) { menuAnimKey_.clear(); return; }
    const auto items = withOption(menuOpen_ == 0 ? sphereMenu() : openMenus_[menuOpen_ - 1].items, menuAlt_);
    drawPopupMenu(items, menuBarRects_[menuOpen_].x, kMenuBarH + 2, "menuitem:", 230);
}

void Shell::menuAction(int menu, const MenuEntry& e) {
    if (menu > 0 && menuClientFd_ == -2) {
        if (e.action > 0 && e.action <= (int)foreignFns_.size()) {
            auto fn = foreignFns_[e.action - 1];
            if (fn) fn();
        }
        return;
    }
    if (menu > 0 && menuClientFd_ >= 0) {
        for (auto& c : clients_)
            if (c.fd == menuClientFd_) c.conn->send({"action", std::to_string(e.action)});
        return;
    }
    shellAction(e.action);
}

} // namespace shell
