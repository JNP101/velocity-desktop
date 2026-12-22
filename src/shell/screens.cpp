// the shell on every screen: other screens' wallpaper and menu bar, and the wallpaper itself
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

namespace fs = std::filesystem;

using namespace text;
using namespace sphere;

// ============================================================== other screens
void Shell::syncScreens() {
    if (single_ || dpy_.isWestonShell()) return;
    View& main = views_[PWall];
    // where the main wallpaper is must be known first (wl_surface.enter)
    if (!main.surf || !main.surf->shownAnywhere()) return;
    const auto& outs = dpy_.outputs();
    auto info = [&](uint32_t global) -> const platform::OutputInfo* {
        for (auto& o : outs)
            if (o.global == global) return &o;
        return nullptr;
    };
    for (auto it = screenWalls_.begin(); it != screenWalls_.end();) {
        const platform::OutputInfo* o = info((*it)->global);
        // gone, closed by the compositor (turned off), or now the main display
        bool keep = o && o->ready && !main.surf->isOn(o->output) && !(*it)->surf->closed();
        if (keep) { ++it; continue; }
        fprintf(stderr, "[shell] screen %s: wallpaper and menu bar dropped\n", (*it)->name.c_str());
        if ((*it)->barSurf) dpy_.destroy((*it)->barSurf);
        dpy_.destroy((*it)->surf);
        uint32_t g = (*it)->global;
        it = screenWalls_.erase(it);
        if (activeScreen_ == g) setActiveScreen(0);
        if (pointerScreen_ == g) pointerScreen_ = 0;
    }
    for (auto& o : outs) {
        if (!o.ready || main.surf->isOn(o.output)) continue;
        if (std::any_of(screenWalls_.begin(), screenWalls_.end(), [&](auto& w) { return w->global == o.global; }))
            continue;
        platform::SurfaceConfig c;
        c.role = platform::Role::Layer;
        c.layer = platform::Layer::Background;
        c.anchor = platform::AnchorAll;
        c.exclusive = -1;
        c.width = c.height = 0;
        c.ns = "velocity-wallpaper";
        c.output = o.output;
        auto w = std::make_unique<ScreenWall>();
        w->global = o.global;
        w->name = o.name;
        w->surf = dpy_.create(c);
        w->r = std::make_unique<gfx::Renderer>();
        if (!w->r->init()) {
            dpy_.destroy(w->surf);
            continue;
        }
        w->r->setLite(dpy_.lite());
        if (wallpaperFixed_) w->path = wallpaper_;
        else {
            Settings cur;
            cur.load();
            w->path = resolveWallpaper(cur, wallFit_ == WallFit::Span ? "" : o.name).path;
        }
        if (!w->path.empty()) w->r->setWallpaperImage(w->path);
        applyWallFit(*w->r, &o);
        w->surf->setInputRegion({});   // clicks on the desktop go to the compositor
        ScreenWall* p = w.get();
        w->surf->onRender = [this, p] { renderScreenWall(*p); };
        w->surf->onResize = [p](int, int) { p->surf->requestRedraw(); };
        w->surf->onClose = [] {};    // dropped on the next syncScreens
        w->output = o.output;
        w->lh = (float)o.lh;
        // its menu bar: the same as the main display's (the active app's menus, the status items),
        // keeping room for itself at the top of that screen
        platform::SurfaceConfig b;
        b.role = platform::Role::Layer;
        b.layer = platform::Layer::Top;
        b.anchor = platform::AnchorTop | platform::AnchorLeft | platform::AnchorRight;
        b.width = 0;
        b.height = (int)kMenuBarH;
        b.exclusive = (int)kMenuBarH;
        b.ns = "velocity-menubar";
        b.output = o.output;
        w->bar.r = std::make_unique<gfx::Renderer>();
        if (w->bar.r->init()) {
            w->bar.r->setLite(dpy_.lite());
            w->barSurf = dpy_.create(b);
            w->bar.surf = w->barSurf;
            w->barSurf->onRender = [this, p] { renderScreenBar(*p); };
            w->barSurf->onResize = [p](int, int) { p->barSurf->requestRedraw(); };
            w->barSurf->onInput = [this, p](const platform::InputEvent& e) { screenBarInput(*p, e); };
            w->barSurf->onClose = [] {};
        } else {
            w->bar.r.reset();
        }
        fprintf(stderr, "[shell] screen %s (%s) at %d,%d %dx%d: wallpaper %s, menu bar\n", o.name.c_str(),
                o.description.c_str(), o.x, o.y,
                o.lw, o.lh, w->path.empty() ? "procedural Golden Hour" : w->path.c_str());
        screenWalls_.push_back(std::move(w));
    }
}

const platform::OutputInfo* Shell::mainOutput() const {
    const View& main = views_[PWall];
    if (!main.surf || single_) return nullptr;
    for (auto& o : dpy_.outputs())
        if (o.ready && main.surf->isOn(o.output)) return &o;
    return nullptr;
}

Rect Shell::spanBox(const platform::OutputInfo* o) const {
    if (!o) return {};
    int x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
    for (auto& s : dpy_.outputs()) {
        if (!s.ready || s.lw <= 0 || s.lh <= 0) continue;
        x0 = std::min(x0, s.x), y0 = std::min(y0, s.y);
        x1 = std::max(x1, s.x + s.lw), y1 = std::max(y1, s.y + s.lh);
    }
    if (x0 >= x1 || y0 >= y1) return {};
    return {(float)(x0 - o->x), (float)(y0 - o->y), (float)(x1 - x0), (float)(y1 - y0)};
}

// o: the screen this renderer draws (null = the main display's surfaces)
void Shell::applyWallFit(gfx::Renderer& r, const platform::OutputInfo* o) const {
    if (!o) o = mainOutput();
    r.setWallpaperFit(wallFit_, wallFit_ == WallFit::Span ? spanBox(o) : Rect{});
}

void Shell::renderScreenWall(ScreenWall& w) {
    int sc = std::max(1, w.surf->scale()), W = w.surf->width(), H = w.surf->height();
    if (W <= 0 || H <= 0 || !w.r) return;
    gfx::Renderer& r = *w.r;
    r.resize(W * sc, H * sc, (float)sc);   // no-op while the size stays
    r.setScreen((float)W, (float)H);
    r.setOrigin(0, 0);
    r.beginFrame(false);
    r.drawWallpaper();
    drawDynamicAtmosphere(r, w.surf->width(), w.surf->height());
    introWallpaper(r, (float)W, (float)H);
    r.endFrame();
    if (intro_) w.surf->requestRedraw();
}

Shell::ScreenWall* Shell::screenOf(uint32_t global) const {
    if (!global) return nullptr;
    for (auto& w : screenWalls_)
        if (w->global == global) return w.get();
    return nullptr;
}

// menus open under the menu bar that was clicked: from now on the overlay goes to that screen
void Shell::setActiveScreen(uint32_t global) {
    if (global && !screenOf(global)) global = 0;
    if (global == activeScreen_) return;
    activeScreen_ = global;
    ScreenWall* s = screenOf(global);
    menuBarRects_ = s ? s->barRects : mainBarRects_;
    redrawAll();
}

void Shell::drawBarOf(uint32_t global, std::vector<Rect>& rects) {
    // a menu, Control Center or a status menu is open on one screen: its title is lit there only
    bool here = global == activeScreen_;
    int menu = menuOpen_;
    bool cc = ccOpen_;
    std::string dm = dockMenuFor_;
    if (!here) {
        menuOpen_ = -1;
        ccOpen_ = false;
        dockMenuFor_.clear();
    }
    barScreen_ = global;
    drawMenuBar();
    barScreen_ = kNoScreen;
    rects = menuBarRects_;
    menuOpen_ = menu;
    ccOpen_ = cc;
    dockMenuFor_ = dm;
    ScreenWall* s = screenOf(activeScreen_);
    if (!here) menuBarRects_ = s ? s->barRects : mainBarRects_;
}

void Shell::renderScreenBar(ScreenWall& w) {
    View& v = w.bar;
    if (!w.barSurf || !v.r) return;
    int sc = std::max(1, w.barSurf->scale()), BW = w.barSurf->width(), BH = w.barSurf->height();
    if (BW <= 0 || BH <= 0) return;
    OnScreen on(this, (float)BW, w.lh > 0 ? w.lh : (float)BH);
    View* was = cur_;
    cur_ = &v;
    v.rect = {0, 0, (float)BW, (float)BH};
    float t = now();
    frameDt_ = v.animated ? std::clamp(t - v.lastFrame, 0.001f, 0.05f) : 1 / 60.f;
    v.lastFrame = t;
    if (sc != scale_) ts_.setScale((float)sc);
    gfx::Renderer& r = *v.r;
    r.resize(BW * sc, BH * sc, (float)sc);   // no-op while the size stays
    r.setScreen(W_, H_);
    float barIn = intro_ ? motion::ease(introAt(0.35f, 0.5f)) : 1;
    r.setOrigin(0, (1 - barIn) * (kMenuBarH + 6));
    layout_->reset();
    v.hits.clear();
    bool anim = animating_;
    animating_ = false;
    if (w.barDarkFor != w.path) {   // its own picture: the text dark or white for it
        w.barDarkFor = w.path;
        w.barDark = brightUnderBar(w.path);
    }
    bool dark = barDark_;
    barDark_ = wallFit_ == WallFit::Span ? barDark_ : w.barDark;
    r.beginFrame(true);
    r.setOpacity(barIn);
    drawBarOf(w.global, w.barRects);
    r.setOpacity(1);
    barDark_ = dark;
    if (themeFade(r)) animating_ = true;
    r.endFrame();
    if (sc != scale_) ts_.setScale((float)scale_);
    v.animated = animating_ || intro_;
    animating_ = anim;
    cur_ = was;
    if (v.animated) w.barSurf->requestRedraw();
    if (pointerScreen_ == w.global) {
        std::string h = hitAt(mx_, my_);
        if (h != hover_) {
            hover_ = h;
            redrawAll();
        }
    }
}

void Shell::screenBarInput(ScreenWall& w, platform::InputEvent e) {
    if (e.type == platform::EventType::Leave) {
        if (pointerScreen_ == w.global && pointerPart_ == PBar) {
            mx_ = my_ = -1;
            hover_.clear();
            pointerScreen_ = 0;
            redrawAll();
        }
        return;
    }
    pointerPart_ = PBar;
    pointerScreen_ = w.global;
    if (e.type == platform::EventType::Button && e.pressed) setActiveScreen(w.global);
    OnScreen on(this, (float)w.barSurf->width(), w.lh > 0 ? w.lh : H_);
    onInput(e);   // (the bar is at 0,0 of its screen: its coordinates are the screen's)
}

float Shell::introAt(float delay, float dur) const {
    if (!intro_ || introT0_ < 0) return intro_ ? 0.f : 1.f;
    return motion::clamp01(((now() - introT0_) / motion::slow() - delay) / dur);
}

// the login's hand-over: from black, and from a blur, to the wallpaper (every screen at once)
void Shell::introWallpaper(gfx::Renderer& r, float W, float H) {
    if (!intro_) return;
    float t = (introT0_ < 0 ? 0 : now() - introT0_) / motion::slow();
    float sharp = motion::ease(motion::clamp01((t - 0.1f) / 0.9f));
    float black = 1 - motion::outCubic(t / 0.7f);
    if (sharp < 1) r.blurShape({0, 0, W, H}, 0, 1 - sharp);
    if (black > 0) r.rect({0, 0, W, H}, 0, Color::black(black));
}

// Follows the wallpaper chosen in Velocity OS settings / GNOME / KDE (polled:
// cheap, and needs no D-Bus or main-loop integration). Each screen can have its own picture
// (wallpaper.<connector>); with Span one picture covers the whole desktop.
void Shell::refreshWallpaper(bool startup) {
    Settings cur;
    cur.load();
    wallFit_ = wallpaperFit(cur);
    bool span = wallFit_ == WallFit::Span;
    const platform::OutputInfo* mo = mainOutput();
    Wallpaper w = resolveWallpaper(cur, span || !mo ? "" : mo->name);
    std::string sig = std::string(wallFitName(wallFit_)) + "|" + w.path;
    auto where = [](const platform::OutputInfo* o) {
        return o ? o->name + "@" + std::to_string(o->x) + "," + std::to_string(o->y) + ":" + std::to_string(o->lw) +
            "x" +
                       std::to_string(o->lh)
                 : std::string("?");
    };
    sig += "|" + where(mo);
    auto info = [&](uint32_t global) -> const platform::OutputInfo* {
        for (auto& o : dpy_.outputs())
            if (o.global == global) return &o;
        return nullptr;
    };
    std::vector<std::string> paths;
    for (auto& sw : screenWalls_) {
        const platform::OutputInfo* o = info(sw->global);
        paths.push_back(resolveWallpaper(cur, span || !o ? "" : sw->name).path);
        sig += "|" + where(o) + "=" + paths.back();
    }
    if (span)
        for (auto& o : dpy_.outputs()) sig += "|" + where(&o);
    if (!startup && sig == wallSig_) return;
    wallSig_ = sig;
    if (cur.str("accent") == "auto") {
        Color wc = wallpaperAccent(w.path);
        std::string gn = nearestGnomeAccent(wc);
        if (sys::gsString("org.gnome.desktop.interface", "accent-color") != gn)
            sys::gsSetString("org.gnome.desktop.interface", "accent-color", gn);
        applyGlass(cur);
        for (auto& c : clients_) c.conn->send({"settings"});
    }
    if (mo) {   // which screen is main, for System Settings (the compositor's choice when none is saved)
        const char* rt = getenv("XDG_RUNTIME_DIR");
        const char* wd = getenv("WAYLAND_DISPLAY");
        if (rt && *rt) {
            std::error_code ec;
            fs::create_directories(std::string(rt) + "/velocityos", ec);
            std::ofstream(std::string(rt) + "/velocityos/main-display-" + (wd ? wd : "wayland-0")) << mo->name << "\n";
        }
    }
    bool mainChanged = startup || w.path != wallpaper_;
    wallpaper_ = w.path;
    if (mainChanged) {
        fprintf(stderr, "[shell] wallpaper (%s, %s): %s\n", w.source.c_str(), wallFitName(wallFit_),
                w.path.empty() ? "procedural Golden Hour" : w.path.c_str());
        measureBarBackdrop();
    }
    if (startup) return;
    for (auto& v : views_)
        if (v.r) {
            v.r->setWallpaperImage(wallpaper_);
            applyWallFit(*v.r, mo);
        }
    for (size_t i = 0; i < screenWalls_.size(); i++) {
        ScreenWall& sw = *screenWalls_[i];
        if (sw.path != paths[i])
            fprintf(stderr, "[shell] screen %s: wallpaper %s\n", sw.name.c_str(),
                    paths[i].empty() ? "procedural Golden Hour" : paths[i].c_str());
        sw.path = paths[i];
        sw.r->setWallpaperImage(sw.path);
        applyWallFit(*sw.r, info(sw.global));
        sw.surf->requestRedraw();
    }
    redrawAll();
    if (View& wv = views_[PWall]; wv.surf) wv.surf->requestRedraw();
}

} // namespace shell
