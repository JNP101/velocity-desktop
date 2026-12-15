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

// dock padding around the icons and gap to the screen edge, relative to the icon size
constexpr float kDockPad = 0.19f, kDockMargin = 0.17f;

namespace fs = std::filesystem;
using gfx::GlassStyle;
using namespace text;
using namespace sphere;

namespace {
// menu / Control Center text: follows the appearance (sphere::setDark)
Color menuInk() { return isDark() ? Color::white(0.92f) : Color::black(0.85f); }

} // namespace

float Shell::now() const {
    return std::chrono::duration<float>(std::chrono::steady_clock::now() - t0_).count();
}

// ============================================================== start-up
static void usage() {
    printf("usage: velocity-shell [options]\n"
           "  --scale N            buffer scale (default: what the compositor prefers)\n"
           "  --fullscreen         one fullscreen window even if the compositor has layer-shell\n"
           "  --size WxH           size for the fullscreen window if the compositor leaves it to us\n"
           "  --blur K             frosted blur strength, 0.25-2 (default 1 = sigma 16 px)\n"
           "  --wallpaper FILE     photo wallpaper (JPEG/PNG...) instead of the procedural one\n"
           "  --screenshot FILE    render, write a PNG and exit (implies --fullscreen)\n"
           "  --frames N           minimum frames before the screenshot (default 3)\n"
           "  --wallpaper-only     draw only the wallpaper\n"
           "  --send CMD           tell the running shell: mission-control | launchpad | spotlight | clipboard |\n"
           "                       volume-up | volume-down | volume-mute | brightness-up | brightness-down |\n"
           "                       menu-item MENU ITEM (the active app's menu bar)\n"
           "  --askpass [PROMPT]   ask for a password in the running shell, print it (SUDO_ASKPASS)\n"
           "  --pick-screen        ask which screen to share (xdg-desktop-portal-wlr's chooser: sources\n"
           "                       on stdin, the pick on stdout)\n"
           "  --ask-access --app ID --title T [--subtitle S] [--body B] [--grant L] [--deny L] [--icon I]\n"
           "                       ask the user to allow something (prints allow / deny; exit 0 / 1)\n"
           "  --script \"CMDS\"      scripted input, ';'-separated:\n"
           "                       move X Y | click X Y | dblclick X Y | rclick X Y | wait N |\n"
           "                       scroll X Y DY | type TEXT | key KEYSYM\n");
}

int Shell::run(int argc, char** argv) {
    int scale = 0, fw = 1440, fh = 900, frames = 3;
    bool forceSingle = false;
    std::string script;
    for (int i = 1; i < argc; i++) {
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (!strcmp(argv[i], "--scale")) scale = std::max(1, atoi(next()));
        else if (!strcmp(argv[i], "--size")) sscanf(next(), "%dx%d", &fw, &fh);
        else if (!strcmp(argv[i], "--blur")) blur_ = std::clamp((float)atof(next()), 0.25f, 2.0f);
        else if (!strcmp(argv[i], "--fullscreen")) forceSingle = true;
        else if (!strcmp(argv[i], "--send")) {   // tell the running shell (bind to a keyboard shortcut)
            std::string cmd = next();
            sphere::IpcConn c;
            if (!c.connect(sphere::ipcPath())) {
                fprintf(stderr, "[shell] no running velocity-shell at %s\n", sphere::ipcPath().c_str());
                return 1;
            }
            std::vector<std::string> msg{cmd};
            while (i + 1 < argc) msg.push_back(argv[++i]);   // menu-item MENU ITEM
            c.send(msg);
            return 0;
        }
        else if (!strcmp(argv[i], "--pick-screen")) return pickScreenClient();   // screen sharing chooser
        else if (!strcmp(argv[i], "--ask-access")) return askAccessClient(argc, argv, i);   // the portal's Access dialog
        else if (!strcmp(argv[i], "--askpass")) {   // SUDO_ASKPASS / SSH_ASKPASS: prompt in the running shell
            std::string prompt;
            for (int k = i + 1; k < argc; k++) prompt += (prompt.empty() ? "" : " ") + std::string(argv[k]);
            return askpassClient(prompt);
        }
        else if (!strcmp(argv[i], "--screenshot")) shotPath_ = next();
        else if (!strcmp(argv[i], "--frames")) frames = std::max(1, atoi(next()));
        else if (!strcmp(argv[i], "--script")) script = next();
        else if (!strcmp(argv[i], "--wallpaper-only")) wallpaperOnly_ = true;
        else if (!strcmp(argv[i], "--wallpaper")) wallpaper_ = next();
        else if (!strcmp(argv[i], "--icons")) next();          // gone: kept so old scripts still run
        else if (!strcmp(argv[i], "--no-icons")) {}
        else { usage(); return strcmp(argv[i], "--help") ? 1 : 0; }
    }
    if (!shotPath_.empty()) {
        shotFrames_ = frames;
        forceSingle = true;
    }
    settings_.load();
    if (const char* li = getenv("VELOCITY_LOGIN_INTRO"); li && *li == '1') {
        intro_ = true;
        unsetenv("VELOCITY_LOGIN_INTRO");   // (not for the apps started from here)
    }
    if (!dpy_.connect(scale)) return 1;
    fonts::useHere(fonts::load(settings_));   // the fonts chosen in Appearance > Advanced
    if (!ts_.init(scale > 0 ? (float)scale : 1.f)) {
        fprintf(stderr, "[shell] no usable font found (fontconfig)\n");
        return 1;
    }
    layout_ = std::make_unique<ui::Layout>(ts_);
    dock_ = {
        // names in English (compared below), shown through tr()
        {"files", N_("Files"), 0, "Files"},
        {"", N_("Apps"), 11, "Launchpad"},
        {"browser", "Brave Origin", 1, "Brave Origin"},
        {"terminal", N_("Terminal"), 5, "Terminal"},
        {"settings", N_("System Settings"), 8, "Settings"},
    };
    applyDockOrder();

    wallpaperFixed_ = !wallpaper_.empty();
    if (wallpaperFixed_) measureBarBackdrop();
    if (!wallpaperFixed_) refreshWallpaper(true);
    followAppearance();      // (Auto: what the hour says; no fade, nothing drawn yet)
    setDark(wantDark());
    applyGlass(settings_);   // the glass chosen in Appearance
    single_ = forceSingle || !dpy_.hasLayerShell();
    if (!(single_ ? setupSingle(fw, fh) : setupLayers())) return 1;
    fprintf(stderr, "[shell] %.0fx%.0f @%dx, %s, on %s\n", W_, H_, scale_,
            single_ ? "one fullscreen surface (no layer-shell)"
                    : dpy_.isWestonShell() ? "Weston desktop-shell client (background + panel)" : "layer-shell surfaces",
            views_[PWall].r->glRendererName().c_str());
    fprintf(stderr, "[shell] UI font: %s\n", ts_.fontPath(Regular).c_str());
    if (!icons_.symbolDir().empty()) fprintf(stderr, "[shell] symbols: %s\n", icons_.symbolDir().c_str());

    if (server_.listen(ipcPath())) {
        dpy_.watch(server_.fd(), [this] { acceptClients(); });
        fprintf(stderr, "[shell] apps connect at %s\n", ipcPath().c_str());
    } else {
        fprintf(stderr, "[shell] another shell owns %s; app menus won't show here\n", ipcPath().c_str());
    }
    dpy_.onToplevelsChanged = [this] { toplevelsChanged(); };
    dpy_.onOutputsChanged = [this] {
        syncScreens();
        if (!wallpaperFixed_) refreshWallpaper(false);   // which screen is main, where the screens are (Span)
    };
    dpy_.onGraphicsChanged = [this] { graphicsChanged(); };
    syncScreens();
    if (dpy_.lite()) fprintf(stderr, "[shell] graphics: lite (no blur)\n");
    if (!script.empty()) loadScript(script);
    // (not in scripted tests, which must not take the session's name, unless asked: VELOCITY_NOTIFY_SERVER=1)
    if (script.empty() || getenv("VELOCITY_NOTIFY_SERVER")) {
        startNotificationServer();
        startFileManagerService();
        appMenus_.startRegistrar();   // Qt / KDE / Electron menus (com.canonical.dbusmenu)
        tray_.start();                // tray icons (StatusNotifierItem)
        startPolkitAgent();   // only where no other agent serves this session (not under GNOME)
    }
    if (!single_) clips_.start(dpy_.display());   // the clipboard's history (Super+V)
    // the menu bar's settings changed in System Settings (Show battery percentage...): shown at once
    sys::gsWatch("org.gnome.desktop.interface", [this] { redrawAll(); });
    // the trackpad's and the mouse's settings, and the gestures: to velocity-compositor, now and on each change
    if (!single_) {
        sys::gsWatch("org.gnome.desktop.peripherals.touchpad", [this] { sendPointerPrefs(); });
        sys::gsWatch("org.gnome.desktop.peripherals.mouse", [this] { sendPointerPrefs(); });
        sys::gsWatch("org.gnome.desktop.wm.preferences", [this] { sendWindowPrefs(); });
        sendPointerPrefs();
        sendWindowPrefs();
        sendGlassBlur();
        sendAppearance();
    }
    if (!getenv("VELOCITY_NO_DISKS")) startDiskWatch();   // plugged-in disks ask before they open
    if (const char* t = getenv("VELOCITY_TEST_DISK")) {   // tests: a disk asking to connect ("Name|Drive")
        std::string n = t;
        size_t bar = n.find('|');
        pushAsk(diskAsk(n.substr(0, bar), bar == std::string::npos ? "" : n.substr(bar + 1)));
    }
    if (const char* t = getenv("VELOCITY_TEST_AUTH"))   // tests: show the password prompt
        showAuth({true, tr("Velocity OS wants to make changes."), t, sysinfo::username(), "", "", ""});
    tick();
    dpy_.run([this] { tick(); });
    return 0;
}

// App icons: the Velocity OS icon theme by name, a file by absolute path
// (installed apps, other apps' notifications), else the procedural tile.
bool Shell::pictureThumb(const Rect& f, const std::string& path) {
    if (path.empty() || path[0] != '/') return false;
    if (R().takeDecoded()) animating_ = true;   // (it arrives on a later frame)
    int px = (int)std::lround(std::max(f.w, f.h) * R().scale() * 1.5f);
    gfx::Texture t = R().loadImageAsync(path, px, px, true);
    if (!t || t.w <= 0) return false;
    float k = std::min(f.w / t.w, f.h / t.h);
    Rect d{f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k};
    d = {std::round(d.x), std::round(d.y), std::round(d.w), std::round(d.h)};
    R().shadow(d.offset(0, 1.5f), 5, 5, Color::black(0.28f));
    R().image(d, t.id, 5);
    R().rectBorder(d, 5, Color::black(0), 0.5f, Color::white(isDark() ? 0.18f : 0.5f));
    return true;
}

void Shell::appIcon(const Rect& f, int procId, const std::string& file) {
    if (procId == kRecordingIcon) {   // a screen recording: a film frame on red
        Rect b = f.inset(f.w * 0.06f);
        R().rect(b, b.w * 0.24f, Color::rgb(255, 69, 58));
        symbol(b.inset(b.w * 0.2f), "video", Color::white(), -1);
        return;
    }
    if (procId == kBatteryIcon && file.rfind("battery:", 0) == 0) {   // a battery at its level (notifications)
        int pct = std::clamp(atoi(file.c_str() + 8), 0, 100);
        Color line = fg(0.80f);
        Color fill = pct <= 20 ? Color::rgb(255, 69, 58) : pct >= 100 ? Color::rgb(48, 209, 88) : fg(0.90f);
        float bw = f.w * 0.78f, bh = f.w * 0.40f;
        Rect body{f.cx() - bw / 2 - f.w * 0.03f, f.cy() - bh / 2, bw, bh};
        float rad = bh * 0.30f;
        R().rectBorder(body, rad, Color::black(0), 2.f, line);
        R().rect({body.right() + 1.5f, body.cy() - bh * 0.18f, f.w * 0.06f, bh * 0.36f}, 1.5f, line);   // the terminal
        Rect in = body.inset(4.f);
        float w = std::max(in.h * 0.45f, in.w * pct / 100.f);   // a sliver even near empty
        R().rect({in.x, in.y, w, in.h}, std::max(1.f, rad - 3), fill);
        return;
    }
    if (!file.empty() && file[0] == '/') {
        Rect in = f.inset(f.w * 0.04f);
        // decoded at a few sizes only (about 1.5x apart, drawn smaller with mipmaps): the Dock's
        // magnification changes the size every frame, and each new size was a file decoded and a
        // texture uploaded right then - the stutter when the pointer swept the Dock
        int want = (int)std::lround(in.w * R().scale()), px = 16;
        while (px < want && px < 1024) px = px % 3 == 0 ? px * 4 / 3 : px * 3 / 2;   // 16 24 32 48 64 96 128 192 ...
        if (gfx::Texture t = R().loadImage(file, px, px, true)) {
            float k = std::min(in.w / t.w, in.h / t.h);
            R().image({in.cx() - t.w * k / 2, in.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 0);
            return;
        }
    }
    icons_.appIcon(R(), f, procId, file);
}

bool Shell::setupSingle(int fw, int fh) {
    platform::SurfaceConfig c;
    c.role = platform::Role::Fullscreen;
    c.title = "Velocity Shell Desktop";
    c.appId = "org.velocityos.shell";
    c.width = fw;
    c.height = fh;
    platform::Surface* s = dpy_.create(c);
    if (!dpy_.waitConfigured(s)) return false;
    W_ = (float)s->width();
    H_ = (float)s->height();
    attach(PWall, s);
    return true;
}

bool Shell::setupLayers() {
    using namespace platform;
    SurfaceConfig wall;
    wall.role = Role::Layer;
    wall.layer = Layer::Background;
    wall.anchor = AnchorAll;
    wall.exclusive = -1;
    wall.width = wall.height = 0;
    wall.ns = "velocity-wallpaper";
    Surface* ws = dpy_.create(wall);
    if (!dpy_.waitConfigured(ws)) return false;
    W_ = (float)ws->width();
    H_ = (float)ws->height();
    attach(PWall, ws);

    SurfaceConfig bar;
    bar.role = Role::Layer;
    bar.layer = Layer::Top;
    bar.anchor = AnchorTop | AnchorLeft | AnchorRight;
    bar.width = 0;
    bar.height = (int)kMenuBarH;
    bar.exclusive = (int)kMenuBarH;
    bar.ns = "velocity-menubar";
    Surface* bs = dpy_.create(bar);

    SurfaceConfig dock;
    dock.role = Role::Layer;
    dock.layer = Layer::Top;
    dock.anchor = AnchorBottom | AnchorLeft | AnchorRight;
    dock.width = 0;
    dock.height = (int)std::ceil(dockSurfaceH());
    dock.exclusive = dockExclusive();
    dock.ns = "velocity-dock";
    Surface* ds = dpy_.create(dock);
    if (!dpy_.waitConfigured(bs) || !dpy_.waitConfigured(ds)) return false;
    attach(PBar, bs);
    attach(PDock, ds);
    // menus, Spotlight, Control Center... open on an overlay made when needed: its renderer is
    // ready beforehand, so the first menu opens as fast as the next
    if (!views_[POverlay].r && !makeRenderer(views_[POverlay])) return false;
    // Keep PWall clickable so right-clicking the desktop opens the Desktop context menu.
    return true;
}

bool Shell::makeRenderer(View& v) {
    v.r = std::make_unique<gfx::Renderer>();
    if (v.r->init()) return true;
    fprintf(stderr, "[shell] renderer init failed\n");
    v.r.reset();
    dpy_.quit();
    return false;
}

void Shell::attach(Part p, platform::Surface* s) {
    View& v = views_[p];
    v.surf = s;
    v.glass.clear();      // a new surface has no blur region yet: send this frame's, even if it is the same
    v.glassSent = false;
    v.animated = false;
    // (a part's renderer outlives its surface: the overlay comes and goes with every menu, and
    // compiling the shaders again each time held up its first frame)
    if (!v.r && !makeRenderer(v)) return;
    v.r->setBlurScale(blur_);
    v.r->setSeeThrough(wantSeeThrough(p));
    v.r->setLite(dpy_.lite());
    if (!wallpaper_.empty()) v.r->setWallpaperImage(wallpaper_);
    applyWallFit(*v.r, nullptr);
    scale_ = s->scale();
    ts_.setScale((float)scale_);   // no-op when unchanged
    v.r->resize(s->width() * scale_, s->height() * scale_, (float)scale_);
    layoutViews();
    s->onRender = [this, p] { renderPart(p); };
    s->onResize = [this, p](int w, int h) {
        View& vv = views_[p];
        int sc = vv.surf->scale();
        if (sc != scale_) {
            scale_ = sc;
            ts_.setScale((float)sc);
        }
        vv.r->resize(w * sc, h * sc, (float)sc);
        if (p == PWall) {
            W_ = (float)w;
            H_ = (float)h;
        }
        layoutViews();
        redrawAll();
    };
    s->onInput = [this, p](const platform::InputEvent& e) { surfaceInput(p, e); };
    if (p == POverlay) s->onClose = [] {};
    else s->onClose = [this] { dpy_.quit(); };
}

// the compositor blurs live windows behind the dock and panels (velocity-compositor,
// KWin...): draw only tint over it instead of a blur of the wallpaper
bool Shell::wantSeeThrough(Part p) const {
    const char* see = getenv("VELOCITY_SEE_THROUGH");
    return (p == PDock || p == POverlay) && dpy_.canBlur() && !(see && !strcmp(see, "0"));
}

// velocity-compositor turned its blur off (this GPU was too slow for it): flat glass everywhere
void Shell::graphicsChanged() {
    for (int p = 0; p < PCount; p++) {
        View& v = views_[p];
        if (!v.r) continue;
        v.r->setLite(dpy_.lite());
        v.r->setSeeThrough(wantSeeThrough((Part)p));
        v.glass.clear();
        v.glassSent = false;
    }
    for (auto& w : screenWalls_)
        if (w->bar.r) w->bar.r->setLite(dpy_.lite());
    fprintf(stderr, "[shell] graphics: %s\n", dpy_.lite() ? "lite (no blur)" : "full");
    redrawAll();
}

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
        if (std::any_of(screenWalls_.begin(), screenWalls_.end(), [&](auto& w) { return w->global == o.global; })) continue;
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
        fprintf(stderr, "[shell] screen %s (%s) at %d,%d %dx%d: wallpaper %s, menu bar\n", o.name.c_str(), o.description.c_str(), o.x, o.y,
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

void Shell::layoutViews() {
    views_[PWall].rect = {0, 0, W_, H_};
    if (View& b = views_[PBar]; b.surf) b.rect = {0, 0, (float)b.surf->width(), (float)b.surf->height()};
    if (View& d = views_[PDock]; d.surf) d.rect = {0, H_ - d.surf->height(), (float)d.surf->width(), (float)d.surf->height()};
    if (View& o = views_[POverlay]; o.surf) o.rect = {0, 0, (float)o.surf->width(), (float)o.surf->height()};
}

// The dock surface is taller than the dock: magnified icons grow upward and
// the tooltip floats above them. Only the dock itself reserves space.
float Shell::dockSurfaceHFor(float t) const {
    float mag = std::max(1.6f, std::clamp(settings_.num("dock.magnify.size"), 1.15f, 2.2f));
    return t * (mag + 2 * kDockPad + kDockMargin) + 58;
}
// (dragging a divider) the Dock at this size now; the surface grows as it needs to, and shrinks back
// when the drag ends
void Shell::dockResizeTo(float tile) {
    tile = std::clamp(std::round(tile), 32.f, 72.f);   // Settings' range
    if (tile == settings_.num("dock.size")) return;
    settings_.set("dock.size", tile);
    dockTile_ = tile;
    if (!single_ && views_[PDock].surf) {
        float need = dockSurfaceH();
        if (need > (float)views_[PDock].surf->height()) {
            views_[PDock].surf->setLayerSize(0, (int)std::ceil(need + 40));   // some to spare: fewer resizes
            dockSurfaceBig_ = true;
        }
    }
    redrawAll();
}

int Shell::dockHideMode() const {
    int m = (int)std::round(settings_.num("dock.hide"));
    if (m >= DockHideNever && m <= DockHideAuto) {
        if (m == DockHideNever && settings_.flag("dock.autohide")) return DockHideAuto;
        return m;
    }
    return settings_.flag("dock.autohide") ? DockHideAuto : DockHideNever;
}

int Shell::dockExclusive() const {
    if (dockCanHide()) return 0;   // the Dock floats over windows in Auto & Smart Hide modes
    return (int)std::ceil(settings_.num("dock.size") * (1 + 2 * kDockPad + kDockMargin));
}

bool Shell::overlayNeeded() const {
    return menuOpen_ >= 0 || !dockMenuFor_.empty() || ccOpen_ || ccAppear_ > 0 || lpOpen_ || lpAppear_ > 0 ||
           spOpen_ || spAppear_.value() > 0.001f || cbOpen_ || cbAppear_.value() > 0.001f ||
           ncOpen_ || ncAppear_ > 0 || alert_.open || alertAppear_ > 0 || auth_.open || authAppear_ > 0 ||
           share_.open || shareAppear_ > 0 || !asks_.empty() || askAppear_ > 0 || mcOpen_ || mcAppear_ > 0 ||
           !wpFor_.empty() || wpTw_.value() > 0.001f || dlOpen_ || dlTw_.value() > 0.001f ||
           noteShowing() || now() - flashTime_ < 0.3f * sphere::motion::slow() ||
           now() - hud_.at < kHudHold + 0.4f || now() - layoutHud_.at < kLayoutHudHold + kLayoutHudOut;
}

// Creates / removes the fullscreen overlay layer surface on demand (only
// from tick(), never inside a surface's own callbacks).
void Shell::updateOverlay() {
    if (single_) return;
    View& o = views_[POverlay];
    bool need = overlayNeeded();
    if (need && o.surf && overlayScreen_ != activeScreen_) {   // what is open moved to another screen
        dpy_.destroy(o.surf);
        o.surf = nullptr;
        o.hits.clear();
        o.glass.clear();
        o.glassSent = false;
    }
    if (!need && activeScreen_) setActiveScreen(0);   // nothing open: the next opens on the main display
    if (need && !o.surf) {
        platform::SurfaceConfig c;
        c.role = platform::Role::Layer;
        c.layer = platform::Layer::Overlay;
        c.anchor = platform::AnchorAll;
        c.exclusive = -1;
        c.width = c.height = 0;
        c.ns = "velocity-popups";
        ScreenWall* s = screenOf(activeScreen_);
        c.output = s ? s->output : nullptr;
        overlayScreen_ = s ? s->global : 0;
        c.keyboard = lpOpen_ || spOpen_ || cbOpen_ || alert_.open || auth_.open || share_.open || !asks_.empty() || mcOpen_ ? 1 : 0;   // typing / Esc / Return
        attach(POverlay, dpy_.create(c));
    } else if (need && o.surf) {
        o.surf->setKeyboardInteractivity(lpOpen_ || spOpen_ || cbOpen_ || alert_.open || auth_.open || share_.open || !asks_.empty() || mcOpen_ ? 1 : 0);
    } else if (!need && o.surf) {
        dpy_.destroy(o.surf);
        o.surf = nullptr;   // (the renderer stays for the next time)
        o.hits.clear();
        o.glass.clear();
        o.glassSent = false;
    }
}

void Shell::redrawAll() {
    for (int p = single_ ? PWall : PBar; p < PCount; p++)
        if (views_[p].surf) views_[p].surf->requestRedraw();
    for (auto& w : screenWalls_)
        if (w->barSurf) w->barSurf->requestRedraw();
}

Rect Shell::hitRect(const std::string& id) const {
    if (ScreenWall* s = screenOf(activeScreen_))   // a status item: the one on the screen its menu opens on
        for (auto& h : s->bar.hits)
            if (h.id == id) return h.rect;
    for (auto& v : views_)
        for (auto& h : v.hits)
            if (h.id == id) return h.rect;
    return {};
}

std::string Shell::hitAt(float x, float y) const {
    // top-most surface first, on the screen the pointer is on
    if (pointerScreen_) {
        std::vector<const std::vector<ui::Hit>*> on;
        if (overlayScreen_ == pointerScreen_) on.push_back(&views_[POverlay].hits);
        if (ScreenWall* s = screenOf(pointerScreen_)) on.push_back(&s->bar.hits);
        for (auto* hits : on)
            for (auto it = hits->rbegin(); it != hits->rend(); ++it)
                if (it->rect.contains(x, y)) return it->id;
        return {};
    }
    for (int p : {POverlay, PBar, PDock, PWall}) {
        if (p == POverlay && overlayScreen_) continue;
        const auto& hits = views_[p].hits;
        for (auto it = hits.rbegin(); it != hits.rend(); ++it)
            if (it->rect.contains(x, y)) return it->id;
    }
    return {};
}

// ================================================================ render
void Shell::renderPart(Part p) {
    View& v = views_[p];
    std::optional<OnScreen> on;
    if (p == POverlay && overlayScreen_ && v.surf) on.emplace(this, (float)v.surf->width(), (float)v.surf->height());
    cur_ = &v;
    float t = now();
    // a frame after a rest (the pointer moved, a click) is one frame later, not the whole rest:
    // otherwise anything that eases on frameDt_ jumps on the first frame
    frameDt_ = v.animated ? std::clamp(t - v.lastFrame, 0.001f, 0.05f) : 1 / 60.f;
    v.lastFrame = t;
    // ⌥ pressed or let go while a Dock menu is open: it shows (or hides) its Option items
    if (dockMenuFor_.rfind("dock:", 0) == 0 && dpy_.altHeld() != dockMenuAlt_) {
        openDockMenu(dockMenuFor_);
        redrawAll();
    }
    if (p == PWall && single_ && !script_.empty()) {
        platform::InputEvent ev = script_.front();
        script_.erase(script_.begin());
        onInput(ev);
    }
    animating_ = false;

    gfx::Renderer& r = *v.r;
    r.setScreen(W_, H_);
    r.setOrigin(v.rect.x, v.rect.y);
    layout_->reset();
    if (p == PDock || p == POverlay || single_) updateWindowPicker();
    v.hits.clear();
    if (intro_) {
        if (introT0_ < 0 && p == PWall) introT0_ = t;
        if ((introT0_ >= 0 ? (t - introT0_) / motion::slow() : 0) > 1.6f) {
            intro_ = false;   // over: everything where it belongs
            redrawAll();
        } else {
            animating_ = true;
        }
    }
    // the intro moves the menu bar down from above the screen and the Dock up from below it
    float barIn = motion::ease(introAt(0.35f, 0.5f));
    float dockIn = motion::spring(introAt(0.45f, 1.f), 0.5f, 0.86f);   // (seconds into a spring)
    if (intro_ && !single_) {
        if (p == PBar) r.setOrigin(v.rect.x, v.rect.y + (1 - barIn) * (kMenuBarH + 6));
        if (p == PDock) r.setOrigin(v.rect.x, v.rect.y - (1 - std::min(dockIn, 1.f)) * v.rect.h * 0.6f);
    }

    if (single_) {
        r.beginFrame(false);
        r.drawWallpaper();
        introWallpaper(r, W_, H_);
        if (!wallpaperOnly_) {
            // everything above the wallpaper samples a blur of it
            r.captureBackdrop();
            drawMissionControl();
            drawDock();
            r.setOpacity(1 - mcAppear_);   // Mission Control hides the menu bar
            if (mcAppear_ < 1) drawMenuBar();
            r.setOpacity(1);
            drawNotification();
            drawNotificationCenter();
            drawLaunchpad();
            drawSpotlight();
            drawClipboard();
            drawMenu();
            drawWindowPicker();
            drawDownloads();
            drawControlCenter();
            drawTooltip();
            drawAlert();
            drawAuth();
            drawSharePicker();
            drawAccess();
        }
    } else {
        switch (p) {
        case PWall:
            r.beginFrame(false);
            r.drawWallpaper();
            r.readSceneBand(std::max(0, (int)std::floor(H_) - 220), 220, wallBandW_, wallBandH_, wallBandPy0_, wallBand_);
            introWallpaper(r, W_, H_);
            break;
        case PBar:
            r.beginFrame(true);
            r.setOpacity(barIn);
            drawBarOf(0, mainBarRects_);
            r.setOpacity(1);
            break;
        case PDock:
            // glass needs what is behind: the wallpaper (windows never sit
            // under the dock), blurred, then the surface is cleared again
            r.beginFrame(true);
            if (!r.seeThrough() && !r.lite()) {
                r.drawWallpaper();
                r.captureBackdrop();
                r.clear();
            }
            r.setOpacity(std::min(1.f, dockIn * 1.4f));
            drawDock();
            r.setOpacity(1);
            drawTooltip();
            break;
        case POverlay:
            r.beginFrame(true);
            if (!r.seeThrough() && !r.lite()) {
                r.drawWallpaper();
                r.captureBackdrop();
                r.clear();
            }
            drawMissionControl();
            drawLevelHud();
            drawLayoutHud();
            drawNotification();
            drawNotificationCenter();
            drawLaunchpad();
            drawSpotlight();
            drawClipboard();
            drawMenu();
            drawWindowPicker();
            drawDownloads();
            drawControlCenter();
            drawAlert();
            drawAuth();
            drawSharePicker();
            drawAccess();
            break;
        default: break;
        }
    }
    if (themeFade(r)) animating_ = true;
    r.endFrame();
    if (p == PDock && !single_) sendDockIconRects();
    if (r.seeThrough()) {
        // blur region = this frame's glass panels (sent with this commit)
        const auto& g = r.glassRects();
        bool same = v.glassSent && g.size() == v.glass.size();
        for (size_t i = 0; same && i < g.size(); i++)
            same = g[i].x == v.glass[i].x && g[i].y == v.glass[i].y && g[i].w == v.glass[i].w && g[i].h == v.glass[i].h;
        if (!same) {
            v.glass = g;
            v.glassSent = true;
            v.surf->setBlurRegion(g);
        }
    }

    // input regions (surface-local)
    if (!single_) {
        if (p == PDock) {
            float sh = (float)v.surf->height();
            if (dockCanHide() && dockHide_ > 0.5f) {
                v.surf->setInputRegion({{0, sh - 6, W_, 6}});   // only the bottom hot edge
            } else {
                Rect z = dockRect_;
                float mag = std::clamp(settings_.num("dock.magnify.size"), 1.15f, 2.2f);
                float lift = mouseInDock_ ? dockTile() * std::max(0.75f, mag - 0.85f) : 0;
                z.y -= lift;
                z.h += lift;
                if (dockCanHide()) {
                    z.h = std::max(z.h, H_ - z.y);
                    v.surf->setInputRegion({z.offset(-v.rect.x, -v.rect.y), {0, sh - 6, W_, 6}});
                } else {
                    v.surf->setInputRegion({z.offset(-v.rect.x, -v.rect.y)});
                }
            }
        } else if (p == POverlay) {
            if (menuOpen_ >= 0 || !dockMenuFor_.empty() || ccOpen_ || ncOpen_ || alert_.open || auth_.open || share_.open || !asks_.empty() || spOpen_ || cbOpen_ || dlOpen_)
                v.surf->setInputRegionAll();
            else if (!wpFor_.empty() && wpRect_.w > 0) {
                // the window picker and the gap down to its icon (the Dock keeps the rest)
                std::vector<Rect> rs = {wpRect_, wpBridge_};
                if (noteShowing()) rs.push_back(noteRect_);
                for (auto& r : rs) r = r.offset(-v.rect.x, -v.rect.y);
                v.surf->setInputRegion(rs);
            }
            else if (lpOpen_ || mcOpen_) {
                // everything but the Dock, which stays clickable under Launchpad
                Rect d = dockRect_;
                std::vector<Rect> rs = {{0, 0, W_, d.y}, {0, d.y, d.x, H_ - d.y}, {d.x + d.w, d.y, W_ - d.x - d.w, H_ - d.y}};
                if (d.w <= 0) rs = {{0, 0, W_, H_}};
                for (auto& r : rs) r = r.offset(-v.rect.x, -v.rect.y);
                v.surf->setInputRegion(rs);
            } else v.surf->setInputRegion({noteRect_.offset(-v.rect.x, -v.rect.y)});
        }
    }

    std::string h = hitAt(mx_, my_);
    if (h != hover_) {
        hover_ = h;
        redrawAll();
    }
    v.animated = animating_;
    if (animating_) v.surf->requestRedraw();

    // tests in a real compositor (Weston session): VELOCITY_DUMP_DIR=dir saves each part once it has settled
    if (static const char* dump = getenv("VELOCITY_DUMP_DIR"); dump && !single_ && !animating_ && t > 3 && !v.dumped) {
        static const char* names[] = {"wall", "bar", "dock", "overlay"};
        v.dumped = r.screenshot(std::string(dump) + "/" + names[p] + ".png");
    }
    if (p == PWall && shotFrames_ >= 0) {
        frameCount_++;
        bool settled = !animating_ && script_.empty();
        if (frameCount_ >= shotFrames_ && (settled || frameCount_ > 600)) {
            bool ok = r.screenshot(shotPath_);
            fprintf(stderr, "[shell] screenshot %s -> %s\n", ok ? "written" : "FAILED", shotPath_.c_str());
            shotFrames_ = -1;
            dpy_.quit();
        } else {
            v.surf->requestRedraw();
        }
    }
}

// ============================================================== menu bar
Client* Shell::activeClient() {
    Client* best = nullptr;
    for (auto& c : clients_)
        if (c.focused && !c.menus.empty() && (!best || c.focusSeq > best->focusSeq)) best = &c;
    return best;
}

bool isSphereToplevel(const platform::ForeignToplevel& t);   // (below)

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
        bool alive = std::any_of(dpy_.toplevels().begin(), dpy_.toplevels().end(), [&](auto& t) { return t.id == it->first; });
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
            if (it == dockIcons_.end() && t.appId.rfind("org.velocityos.", 0) == 0) it = dockIcons_.find(t.appId.substr(15));
            if (it == dockIcons_.end()) continue;
            r = it->second;
        }
        auto sent = iconRectsSent_.find(t.id);
        if (sent != iconRectsSent_.end() && std::fabs(sent->second.x - r.x) < 0.5f && std::fabs(sent->second.y - r.y) < 0.5f &&
            std::fabs(sent->second.w - r.w) < 0.5f)
            continue;
        iconRectsSent_[t.id] = r;
        dpy_.toplevelSetRectangle(t.id, dock, r);
    }
}

// ------------------------------------------------ other apps' windows
bool isSphereToplevel(const platform::ForeignToplevel& t) { return t.appId.rfind("org.velocityos.", 0) == 0; }

static std::string pinnedAliasForForeign(const std::string& appId) {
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
        if (!t.minimized || std::any_of(minWins_.begin(), minWins_.end(), [&](auto& m) { return m.id == t.id; })) continue;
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
            bolt({body.cx() - bw / 2, body.cy() - bh / 2, bw, bh}, dark ? Color::black(0.86f) : Color::white(0.97f), halo);
        }
        return;
    }
    // the number in it (and the bolt after it while charging): one colour on the charge, another past it
    std::string num = std::to_string(pct);
    float fs = body.h * (pct >= 100 ? 0.70f : 0.76f);
    float nw = ts_.measure(Bold, fs, num);
    float bw = boltK > 0.01f ? body.h * 0.5f * boltK + 1 : 0;
    float x0 = std::round(body.cx() - (nw + bw) / 2);
    Rect numBox{x0, body.y, nw + 1, body.h}, boltBox{x0 + nw + 1, body.y + body.h * 0.14f, body.h * 0.5f, body.h * 0.72f};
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
            softShadow(dark, [&](float dx, float dy, Color sc) { ts_.drawIn(R(), f, size, rc.offset(dx, dy), t, sc, 0); });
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
                !sysinfo::isVelocityOS() && (distro == "ubuntu" || distro == "arch") ? "logo." + distro : "logo.velocity-small";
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
            softShadow(dark, [&](float dx, float dy, Color sc) { R().rectBorder(f.offset(dx, dy), 7.5f, Color::black(0), 1.5f, sc); });
            R().rectBorder(f, 7.5f, Color::black(0), 1.5f, ink);
            R().rect(f.inset(4.5f), 1.2f, ink);
        });
        b.add(ic);
        b.add(label(t, Regular, 12, ink));
        root.add(b);
    }
    if (doNotDisturb()) glyph("moon.fill", 123, 13, 13, "status:focus");
    if (sys::bluetooth().present ? sys::bluetooth().powered : settings_.flag("bluetooth")) glyph("bluetooth", 121, 15, 15, "status:bt");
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
        else if (sys::power().profile == "power-saver") charge = dark ? Color::rgb(214, 160, 0) : Color::rgb(255, 214, 10);
        else tinted = false;
        if (!tinted) charge = ink;
        ui::Node& ic = L.box().size(inside ? 31 : 27, inside ? 14 : 13);
        ic.onPaint([this, bat, chg, ink, charge, inside, dark](const Rect& f) { drawBattery(f, bat, chg, ink, charge, inside, dark); });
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
            softShadow(dark, [&](float dx, float dy, Color sc) { R().rectBorder(f.offset(dx, dy), 4, Color::black(0), 1.4f, sc); });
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
    if (settings_.flag("menubar.spotlight")) glyph("magnifyingglass", 103, 15, 15, "status:search");
    glyph("switch.2", 104, 18, 14, "status:control");
    ui::Node& clock = L.box().row().h(kMenuBarH).pad(7, 0).center().hit("status:clock");
    clock.onPaint([this, openBg, pill](const Rect& f) { if (ncOpen_) R().rect(pill(f), 6, openBg); });
    clock.add(label(clockText_, Regular, 13, ink));
    root.add(clock);

    L.compute(root, W_, kMenuBarH);
    L.paint(R(), root, &cur_->hits);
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

void Shell::drawPopupMenu(const std::vector<MenuEntry>& entries, float x, float y, const std::string& prefix, float minW) {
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
        ui::Node& row = L.box().row().h(24).pad(gutter ? 4.f : 10.5f, 0).padEdge(YGEdgeRight, 10.5f).align(YGAlignCenter);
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
                r.rect(f, f.w / 2, on ? (hot ? Color::white(0.28f) : kMenuAccent) : hot ? Color::white(0.28f) : fg(0.16f));
                bool wifiSym = e.icon.rfind("wifi", 0) == 0;
                Rect g = wifiSym ? Rect{f.x + 6, f.y + 7, 14, 12} : f.inset(6.5f);
                bool onColour = on || hot || isDark();
                symbol(g, e.icon, onColour ? Color::white() : menuInk(), 101);   // wifi.1 / .2 dim their empty tiers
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
                ck.onPaint([this, ink](const Rect& f) { symbol({f.x + 3, f.cy() - 5.5f, 11, 11}, "checkmark", ink, 0); });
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
        R().glass(f, kMenuR, menuGlass());
        popoverBorder(R(), f, kMenuR);
    });
    L.compute(root, YGUndefined, YGUndefined, x, y);
    L.paint(R(), root, &cur_->hits);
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
    if (menuOpen_ < 0 || menuOpen_ >= (int)menuBarRects_.size()) return;
    const auto& items = menuOpen_ == 0 ? sphereMenu() : openMenus_[menuOpen_ - 1].items;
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

// ================================================================== dock
void Shell::drawDock() {
    auto& L = *layout_;
    {   // a new size: the icons grow or shrink to it over a moment (not while a divider is dragged: that follows the hand)
        float want = settings_.num("dock.size");
        if (dockTile_ <= 0 || dockResizing_) dockTile_ = want;
        float k = 1 - std::exp(-frameDt_ * 14.f);
        dockTile_ += (want - dockTile_) * k;
        if (std::fabs(want - dockTile_) > 0.05f) animating_ = true;
        else {
            dockTile_ = want;
            if (dockSurfaceBig_ && !dockResizing_ && !single_ && views_[PDock].surf) {   // the glide is over: the surface's own size again
                dockSurfaceBig_ = false;
                views_[PDock].surf->setLayerSize(0, (int)std::ceil(dockSurfaceH()));
            }
        }
    }
    const float tile = dockTile();
    // Dock metrics, all relative to the tile size
    // even padding on all sides; corners concentric with the icons' (icon radius 0.225 + padding)
    const float padTop = kDockPad * tile, padBot = kDockPad * tile, padX = kDockPad * tile;
    const float slot = 1.10f * tile, sepW = 0.50f * tile;
    const float radius = (0.225f + kDockPad) * tile, margin = kDockMargin * tile;
    const float large = std::clamp(settings_.num("dock.magnify.size"), 1.15f, 2.2f);   // magnified size / tile
    const float reach = 3.5f;          // slots affected on each side (cos² falloff)
    const bool magnify = settings_.flag("dock.magnify"), indicators = settings_.flag("dock.indicators");
    const bool animate = settings_.flag("dock.animate");
    const bool autoHide = dockCanHide();

    // auto-hide: animate the whole bar off the bottom edge (it slides away)
    {
        float k = 1 - std::exp(-frameDt_ * 16.f);
        float nh = dockHide_ + (dockHideTarget_ - dockHide_) * k;
        if (std::fabs(nh - dockHideTarget_) > 0.001f) {
            dockHide_ = nh;
            animating_ = true;
        } else if (dockHide_ != dockHideTarget_) {
            dockHide_ = dockHideTarget_;
            animating_ = true;
        }
    }
    if (!autoHide && dockHide_ != 0) {
        dockHide_ = dockHideTarget_ = 0;
        animating_ = true;
    }
    const float hide = autoHide ? std::clamp(dockHide_, 0.f, 1.f) : 0.f;
    const float hideEase = hide * hide * (3 - 2 * hide);
    const float barH = tile + padTop + padBot;
    const float slide = hideEase * (barH + margin + 12);

    // ---- slots, in order: pinned | running but not pinned | Downloads, Trash
    struct Slot { std::string id; int kind; int pin = -1; std::string app; uint32_t win = 0; };
    enum { KPin, KRun, KSep, KDownloads, KTrash, KForeign, KMin };
    std::vector<Slot> slots;
    for (int i = 0; i < (int)dock_.size(); i++) slots.push_back({"dock:" + std::to_string(i), KPin, i});
    bool sepRun = false;
    for (auto& c : clients_) {
        if (c.appId.empty() || c.appId == "forcequit") continue;   // Force Quit is a window of the system's
        bool listed = std::any_of(dock_.begin(), dock_.end(), [&](auto& d) { return d.appId == c.appId; }) ||
                      std::any_of(slots.begin(), slots.end(), [&](auto& s) { return s.kind == KRun && s.app == c.appId; });
        if (listed) continue;
        if (!sepRun) { slots.push_back({"dock:sep0", KSep}); sepRun = true; }
        slots.push_back({"dock:run:" + c.appId, KRun, -1, c.appId});
    }
    for (const std::string& app : foreignApps()) {   // other apps with windows (compositors that tell us)
        if (!sepRun) { slots.push_back({"dock:sep0", KSep}); sepRun = true; }
        slots.push_back({"dock:fapp:" + app, KForeign, -1, app});
    }
    slots.push_back({"dock:sep1", KSep});
    slots.push_back({"dock:downloads", KDownloads});
    if (!settings_.flag("dock.minimizeToApp"))   // minimised windows sit by the Trash
        for (const MinWin& m : minWins_) slots.push_back({"dock:min:" + std::to_string(m.id), KMin, -1, m.app, m.id});
    slots.push_back({"dock:trash", KTrash});
    for (auto it = minTiles_.begin(); it != minTiles_.end();)   // re-measured below
        it = std::any_of(slots.begin(), slots.end(), [&](auto& s) { return s.win == it->first; }) ? std::next(it) : minTiles_.erase(it);

    // ---- magnification against the un-magnified layout
    float total = padX * 2;
    std::vector<float> c0;
    for (auto& sl : slots) {
        float wd = sl.kind == KSep ? sepW : slot;
        c0.push_back(total - padX * 2 + wd / 2);
        total += wd;
    }
    dockSmartX_ = (W_ - total) * 0.5f;
    dockSmartW_ = total;
    if (hide >= 0.995f) {
        dockRect_ = {0, H_, 0, 0};
        dockLabels_.clear();
        dockPinRects_.assign(dock_.size(), Rect{});
        return;
    }

    // what each icon is and whether it is running (also drives the launch bounce)
    std::vector<bool> running(slots.size(), false);
    std::vector<std::string> labels(slots.size());
    for (size_t i = 0; i < slots.size(); i++) {
        const Slot& sl = slots[i];
        switch (sl.kind) {
        case KPin:
            labels[i] = tr(dock_[sl.pin].name);
            running[i] = !dock_[sl.pin].appId.empty() &&
                         (!clientsOf(dock_[sl.pin].appId).empty() || !foreignForPin(dock_[sl.pin].appId).empty());
            break;
        case KRun: {
            auto cs = clientsOf(sl.app);
            labels[i] = cs.empty() ? sl.app : tr(cs[0]->name);
            running[i] = true;
            break;
        }
        case KForeign: labels[i] = appMenus_.info(sl.app).name; running[i] = true; break;
        case KDownloads: labels[i] = tr("Downloads"); break;
        case KTrash: labels[i] = tr("Trash"); break;
        case KMin:
            for (auto& t : dpy_.toplevels())
                if (t.id == sl.win) labels[i] = t.title;
            if (labels[i].empty()) labels[i] = appMenus_.info(sl.app).name;
            break;
        case KSep: break;
        }
    }

    float left0 = (W_ - total) / 2 + padX;
    float kAnim = 1 - std::exp(-frameDt_ * 24);
    std::vector<float> scale(slots.size(), 1.f);
    for (size_t i = 0; i < slots.size(); i++) {
        if (slots[i].kind == KSep) continue;
        float target = 1;
        if (magnify && (mouseInDock_ || !wpFor_.empty() || dlOpen_) && dockMenuFor_.empty() && !dockDragging_ && !dockResizing_ &&
            hide < 0.02f) {
            float d = std::fabs(dockHoverX_ - (left0 + c0[i])) / slot;
            if (d < reach) {
                float k = std::cos(d / reach * 1.5707963f);
                target = 1 + (large - 1) * k * k;
            }
        }
        DockAnim& an = dockAnim_[slots[i].id];
        an.scale += (target - an.scale) * kAnim;
        if (std::fabs(target - an.scale) > 0.002f) animating_ = true;
        else an.scale = target;
        if (!animate) an.bounce = -1;
        if (an.bounce >= 0) {
            an.bounce += frameDt_;
            // keep bouncing while launching; once the window is there, let it settle
            if (an.bounceHold && (running[i] || an.bounce > 12.f)) {
                an.bounceHold = false;
                an.bounceEnd = an.bounce + 0.32f;
            }
            if (!an.bounceHold && an.bounce >= an.bounceEnd) an.bounce = -1;
            if (an.bounce >= 0) animating_ = true;
        }
        scale[i] = an.scale;
    }

    if (!wpCandidate_.empty() && wpFor_.empty()) animating_ = true;   // resting on an icon: the picker's wait

    dockLabels_.clear();
    dockPinRects_.assign(dock_.size(), Rect{});
    ui::Node& screen = L.box().column().size(W_, H_).justify(YGJustifyFlexEnd).align(YGAlignCenter)
                           .padEdge(YGEdgeBottom, margin);
    ui::Node& bar = L.box().row().h(barH).padEdge(YGEdgeTop, padTop).padEdge(YGEdgeBottom, padBot)
                        .padEdge(YGEdgeLeft, padX).padEdge(YGEdgeRight, padX).align(YGAlignFlexEnd)
                        .margin(YGEdgeBottom, -slide);
    bar.onPaint([this, radius, hideEase](const Rect& f) {
        dockRect_ = f;
        float sa = (isDark() ? 0.30f : 0.18f) * (1.f - hideEase);
        if (sa > 0.005f) R().shadow(f.offset(0, 10), radius, 30, Color::black(sa));
        GlassStyle g = liquidGlass();
        if (isDark()) {
            g.tint = Color{0.11f, 0.11f, 0.12f, 1};   // dark-mode dock glass
            g.tintAmount = 0.30f;
        } else {
            g.tint = Color::white();                  // light: clear, slightly milky
            g.tintAmount = 0.28f;
        }
        R().glass(f, radius, g);
    });

    for (size_t i = 0; i < slots.size(); i++) {
        const Slot sl = slots[i];
        if (sl.kind == KSep) {
            // a divider: drag it up or down to resize the Dock (it brightens under the pointer)
            ui::Node& sep = L.box().size(sepW, tile).alignSelf(YGAlignCenter).hit(sl.id);
            bool hot = hover_ == sl.id || dockPressHit_ == sl.id;
            sep.onPaint([this, tile, hot](const Rect& f) {
                float w = hot ? 2.f : 1.f;
                R().rect({f.cx() - w / 2, f.cy() - tile * 0.40f, w, tile * 0.80f}, w / 2, fg(hot ? 0.55f : 0.28f));
            });
            bar.add(sep);
            continue;
        }
        float s = tile * scale[i];
        // the cell keeps the Dock's height: magnified icons grow upward
        ui::Node& cell = L.box().size(slot * scale[i], tile).align(YGAlignCenter).justify(YGJustifyFlexEnd);
        ui::Node& icon = L.box().size(s, s).hit(sl.id);
        dockLabels_[sl.id] = labels[i];
        icon.onPaint([this, sl, running = running[i], padBot, indicators, tile, slot](const Rect& f0) {
            gfx::Renderer& r = R();
            Rect f = f0;
            {   // genie target for this app's windows (surface-local)
                std::string app = sl.kind == KPin ? std::string(dock_[sl.pin].appId) : sl.kind == KRun || sl.kind == KForeign ? sl.app : "";
                if (!app.empty()) {
                    Rect target{f0.x - r.originX(), f0.y - r.originY(), f0.w, f0.h};
                    if (dockCanHide() && dockHideTarget_ > 0.5f) {
                        target.y = std::max(0.f, r.height() - 6);
                        target.h = 6;
                    }
                    dockIcons_[app] = target;
                }
            }
            if (sl.kind == KPin) dockPinRects_[sl.pin] = f0;
            if (dockDragging_ && sl.kind == KPin && dockDragPin_ == sl.pin) f.y -= tile * 0.22f;
            auto an = dockAnim_.find(sl.id);
            if (an != dockAnim_.end() && an->second.bounce >= 0) {
                float t = an->second.bounce, amp = tile * 0.42f, off = 0;
                if (an->second.bounceHold)
                    off = std::fabs(std::sin(t * 6.2831853f / 0.82f)) * amp * (0.80f + 0.20f * std::exp(-t * 0.10f));
                else {
                    float u = std::clamp((t - (an->second.bounceEnd - 0.32f)) / 0.32f, 0.f, 1.f);
                    off = std::sin(u * 3.14159265f) * amp * 0.55f;
                }
                f.y -= off;
            }
            bool pressed = dockMenuFor_ == sl.id || dockPressHit_ == sl.id;
            switch (sl.kind) {
            case KPin: {
                const DockItem& it = dock_[sl.pin];
                if (!strcmp(it.name, "Calendar")) {
                    // drawn live so it shows today's date (the theme PNG has a fixed one)
                    float m = f.w * 0.06f, b = f.w - 2 * m;
                    Rect body{f.x + m, f.y + m, b, b};
                    r.shadow(body.offset(0, b * 0.02f), b * 0.225f, b * 0.05f, Color::black(0.30f));
                    r.rectGradient(body, b * 0.225f, Color::white(), Color{0.95f, 0.95f, 0.96f, 1});
                    time_t tt = time(nullptr);
                    tm lt{};
                    localtime_r(&tt, &lt);
                    char num[8];
                    std::string day = i18n::weekdayName(lt.tm_wday, true);   // "THU", "พฤ."
                    if (!i18n::thai())
                        for (char& c : day) c = (char)toupper((unsigned char)c);
                    snprintf(num, sizeof num, "%d", lt.tm_mday);
                    ts_.drawIn(r, Semibold, b * 0.17f, {body.x, body.y + b * 0.08f, b, b * 0.22f}, day, Color{0.96f, 0.23f, 0.21f, 1}, 1);
                    ts_.drawIn(r, Regular, b * 0.56f, {body.x, body.y + b * 0.26f, b, b * 0.66f}, num, Color{0.16f, 0.16f, 0.17f, 1}, 1);
                } else {
                    if (!themeIcon(it.file))
                        r.shadow(f.inset(f.w * 0.1f).offset(0, f.h * 0.05f), f.w * 0.2f, f.w * 0.10f, Color::black(0.30f));
                    appIcon(f, it.icon, it.file);
                }
                break;
            }
            case KRun: {
                const AppDesc* d = findApp(sl.app);
                appIcon(f, d ? d->procIcon : 8, d ? d->iconFile : "");
                break;
            }
            case KForeign: {
                std::string ic = appMenus_.info(sl.app).icon;
                if (!ic.empty() && ic[0] == '/' && !themeIcon(ic))
                    r.shadow(f.inset(f.w * 0.1f).offset(0, f.h * 0.05f), f.w * 0.2f, f.w * 0.10f, Color::black(0.25f));
                appIcon(f, 8, ic);
                break;
            }
            case KDownloads:
                // the Downloads tile from our own icon set, else the theme's Downloads folder
                if (gfx::Texture t = themeIcon("Downloads")) r.image(f.inset(-f.w * 0.06f), t.id, 0);
                else if (gfx::Texture t = themeIcon("folder downloads")) r.image(f.inset(-f.w * 0.06f), t.id, 0);
                else {
                    symbolScaled(f.inset(f.w * 0.06f), "folder.fill", Color::rgb(100, 178, 255), 105);
                    symbolScaled(f.inset(f.w * 0.34f).offset(0, f.h * 0.06f), "arrow.down.circle.fill", Color::white(0.9f), 114);
                }
                break;
            case KTrash: {
                if (gfx::Texture t = themeIcon(trashFull_ ? "trashfull@2x" : "trashempty@2x")) r.image(f.inset(-f.w * 0.06f), t.id, 0);
                else symbolScaled(f.inset(f.w * 0.12f), "trash", Color::white(0.85f), 10);
                // a newly minimised window's tile opens just left of the Trash (the dock grows by a slot)
                float cx = f0.cx() - slot / 2;
                nextMinTile_ = Rect{cx - tile / 2 - r.originX(), f0.bottom() - tile - r.originY(), tile, tile};
                break;
            }
            case KMin: {
                minTiles_[sl.win] = Rect{f0.x - r.originX(), f0.y - r.originY(), f0.w, f0.h};
                // its app's icon, small at the bottom right (the whole tile without a picture)
                auto drawApp = [&](const Rect& b) {
                    std::string app = sl.app;
                    if (app.rfind("org.velocityos.", 0) == 0) app = app.substr(15);
                    if (const AppDesc* d = findApp(app)) appIcon(b, d->procIcon, d->iconFile);
                    else appIcon(b, 8, appMenus_.info(sl.app).icon);
                };
                std::string pic;
                for (auto& m : minWins_)
                    if (m.id == sl.win) pic = m.pic;
                gfx::Texture t = pic.empty() ? gfx::Texture{} : r.loadImage(pic);
                if (t && t.w > 0 && t.h > 0) {
                    Rect box = f.inset(f.w * 0.02f);
                    float k = std::min(box.w / t.w, box.h / t.h);
                    Rect p{box.cx() - t.w * k / 2, box.cy() - t.h * k / 2, t.w * k, t.h * k};
                    r.shadow(p.offset(0, f.h * 0.03f), f.w * 0.06f, f.w * 0.08f, Color::black(0.35f));
                    r.image(p, t.id, 0);
                    float b = f.w * 0.42f;
                    drawApp({f.right() - b * 0.92f, f.bottom() - b * 0.92f, b, b});
                } else {
                    drawApp(f);
                }
                break;
            }
            }
            if (pressed) r.rect(f.inset(f.w * 0.06f), f.w * 0.2f, Color::black(0.35f));
            if (running && indicators)
                r.rect({f.cx() - 2, dockRect_.bottom() - padBot * 0.5f - 2, 4, 4}, 2, fg(0.85f));
        });
        cell.add(icon);
        bar.add(cell);
    }
    screen.add(bar);
    L.compute(screen, W_, H_);
    L.paint(R(), screen, &cur_->hits);
}

void Shell::drawTooltip() {
    auto hideTip = [this] {
        dockTipFor_.clear();
        dockTipAt_ = -1;
    };
    if (menuOpen_ >= 0 || !dockMenuFor_.empty() || dockDragging_ || dockHide_ > 0.10f ||
        !wpFor_.empty() || wpTw_.value() > 0.001f || dlOpen_ || dlTw_.value() > 0.001f) {   // a popover says it
        hideTip();
        return;
    }
    if (hover_.rfind("dock:", 0) != 0 || dockResizing_) {   // (none while the Dock is resized)
        hideTip();
        return;
    }
    auto lb = dockLabels_.find(hover_);
    if (lb == dockLabels_.end()) {
        hideTip();
        return;
    }
    Rect icon = hitRect(hover_);
    if (icon.w <= 0) {
        hideTip();
        return;
    }
    if (dockTipFor_ != hover_) {   // wait before naming the icon under the pointer
        dockTipFor_ = hover_;
        dockTipAt_ = now();
    }
    const float delay = 0.38f, fade = 0.16f;
    float t = (float)(now() - dockTipAt_);
    if (t < delay) {
        animating_ = true;   // keep frames coming until the label is due
        return;
    }
    float e = std::clamp((t - delay) / fade, 0.f, 1.f);
    e = motion::outCubic(e);
    if (e < 1) animating_ = true;
    const std::string& name = lb->second;
    float tw = ts_.measure(Medium, 13, name);
    Rect tip{icon.cx() - tw / 2 - 12, icon.y - 40 + (1 - e) * 5, tw + 24, 26};
    // Dock tooltip: a capsule, fading in above the icon
    float old = R().opacity();
    R().setOpacity(old * e);
    R().shadow(tip.offset(0, 4), tip.h / 2, 12, Color::black(isDark() ? 0.35f : 0.18f));
    R().glass(tip, tip.h / 2, menuGlass());
    popoverBorder(R(), tip, tip.h / 2);
    ts_.drawIn(R(), Medium, 13, tip, name, menuInk(), 1);
    R().setOpacity(old);
}

// ------------------------------------------------------------ dock: apps
std::vector<Client*> Shell::clientsOf(const std::string& appId) {
    std::vector<Client*> out;
    for (auto& c : clients_)
        if (c.appId == appId) out.push_back(&c);
    std::sort(out.begin(), out.end(), [](Client* a, Client* b) { return a->focusSeq > b->focusSeq; });
    return out;
}

void Shell::startApp(const std::string& appId, const std::string& arg, const std::string& bounceId) {
    auto bounce = [this](const std::string& id) {
        DockAnim& a = dockAnim_[id];
        a.bounce = settings_.flag("dock.animate") ? 0.f : -1.f;
        a.bounceHold = a.bounce >= 0;
        a.bounceEnd = 12.32f;   // upper bound; the window appearing ends it earlier
    };
    if (!bounceId.empty()) bounce(bounceId);
    else
        for (size_t i = 0; i < dock_.size(); i++)
            if (dock_[i].appId == appId && clientsOf(appId).empty()) bounce("dock:" + std::to_string(i));
    std::vector<std::string> args;
    if (!arg.empty()) args.push_back(arg);
    platform::Surface* from = views_[single_ ? PWall : PDock].surf;
    dpy_.activationToken(from, "org.velocityos." + appId, [appId, args](std::string token) {
        sphere::launch(appId, args, token);
    });
    redrawAll();
}

void Shell::activateApp(const std::string& appId) {
    auto cs = clientsOf(appId);
    if (cs.empty()) return;
    int fd = cs[0]->fd;
    platform::Surface* from = views_[single_ ? PWall : PDock].surf;
    dpy_.activationToken(from, "org.velocityos." + appId, [this, fd](std::string token) {
        for (auto& c : clients_)
            if (c.fd == fd) c.conn->send({"activate", token});
    });
}

void Shell::toggleDockToplevels(const std::vector<platform::ForeignToplevel>& wins) {
    if (wins.empty()) return;
    bool anyActive = std::any_of(wins.begin(), wins.end(), [](auto& t) { return t.activated && !t.minimized; });
    if (anyActive) {
        for (auto& t : wins)
            if (!t.minimized) dpy_.toplevelSetMinimized(t.id, true);
        return;
    }
    bool anyVisible = std::any_of(wins.begin(), wins.end(), [](auto& t) { return !t.minimized; });
    for (auto& t : wins) {
        if (t.minimized && anyVisible) continue;
        if (t.minimized) dpy_.toplevelSetMinimized(t.id, false);
        dpy_.toplevelActivate(t.id);
    }
}

void Shell::toggleDockApp(const std::string& appId) {
    const std::string want = "org.velocityos." + appId;
    std::vector<platform::ForeignToplevel> wins;
    for (auto& t : dpy_.toplevels())
        if (t.appId == want) wins.push_back(t);
    if (!wins.empty()) {
        toggleDockToplevels(wins);
        return;
    }
    auto cs = clientsOf(appId);
    bool anyFocused = std::any_of(cs.begin(), cs.end(), [](Client* c) { return c->focused; });
    if (anyFocused) {
        for (Client* c : cs)
            if (c->focused) c->conn->send({"hide"});
        return;
    }
    activateApp(appId);
}

void Shell::toggleDockForeign(const std::string& appId) {
    std::vector<platform::ForeignToplevel> wins;
    for (auto& t : dpy_.toplevels())
        if (t.appId == appId) wins.push_back(t);
    toggleDockToplevels(wins);
}

// Pinned Dock items have stable ids in settings ("dock.order"), so drag-to-reorder
// survives a logout. Fixed items (Launchpad, Downloads, Trash) are matched by name.
static std::string dockKey(const DockItem& it) {
    return it.appId.empty() ? std::string("name:") + it.name : it.appId;
}

void Shell::applyDockOrder() {
    std::string order = settings_.str("dock.order");
    if (order.empty()) return;
    std::vector<DockItem> out;
    std::vector<bool> used(dock_.size(), false);
    size_t pos = 0;
    while (pos <= order.size()) {
        size_t end = order.find(',', pos);
        if (end == std::string::npos) end = order.size();
        std::string key = order.substr(pos, end - pos);
        if (!key.empty())
            for (size_t i = 0; i < dock_.size(); i++)
                if (!used[i] && dockKey(dock_[i]) == key) {
                    out.push_back(dock_[i]);
                    used[i] = true;
                    break;
                }
        if (end == order.size()) break;
        pos = end + 1;
    }
    for (size_t i = 0; i < dock_.size(); i++)
        if (!used[i]) out.push_back(dock_[i]);
    if (!out.empty()) dock_ = out;
}

void Shell::saveDockOrder() {
    std::string order;
    for (auto& it : dock_) {
        if (!order.empty()) order += ',';
        order += dockKey(it);
    }
    settings_.setStr("dock.order", order);
    settings_.save();
}

void Shell::moveDockPin(int from, int to) {
    if (from < 0 || to < 0 || from >= (int)dock_.size() || to >= (int)dock_.size() || from == to) return;
    DockItem it = dock_[from];
    dock_.erase(dock_.begin() + from);
    dock_.insert(dock_.begin() + to, it);
}

void Shell::dockClick(const std::string& h) {
    std::string home = sysinfo::homeDir();
    if (h != "dock:1") closeLaunchpad();
    if (h == "dock:downloads") {   // a List stack (right-click: Open in Files)
        if (dlOpen_) closeDownloads();
        else openDownloads();
        return;
    }
    if (h == "dock:trash") { startApp("files", "trash"); return; }
    if (h.rfind("dock:run:", 0) == 0) { toggleDockApp(h.substr(9)); return; }
    if (h.rfind("dock:fapp:", 0) == 0) { toggleDockForeign(h.substr(10)); return; }
    if (h.rfind("dock:min:", 0) == 0) {   // back out of its tile
        uint32_t id = (uint32_t)strtoul(h.c_str() + 9, nullptr, 10);
        dpy_.toplevelSetMinimized(id, false);
        dpy_.toplevelActivate(id);
        return;
    }
    if (h.size() > 5 && isdigit((unsigned char)h[5])) {
        const DockItem& it = dock_[std::stoi(h.substr(5))];
        if (std::string(it.file) == "Launchpad") {
            if (lpOpen_) closeLaunchpad();
            else openLaunchpad();
            return;
        }
        closeLaunchpad();
        if (it.appId.empty()) {
            DockAnim& a = dockAnim_[h];
            a.bounce = settings_.flag("dock.animate") ? 0.f : -1.f;
            a.bounceHold = false;
            a.bounceEnd = 0.82f;
            notify(tr(it.name), trf("%1 isn't part of Velocity OS yet.", tr(it.name)), it.icon, it.file);
        } else if (!clientsOf(it.appId).empty()) {
            toggleDockApp(it.appId);
        } else if (!foreignForPin(it.appId).empty()) {
            toggleDockToplevels(foreignForPin(it.appId));
        } else {
            startApp(it.appId, "", h);
        }
    }
}

std::string Shell::appFile(const std::string& appId) {
    if (findApp(appId)) {
        std::error_code ec;
        auto dir = fs::read_symlink("/proc/self/exe", ec).parent_path();
        std::string p = (dir / ("velocity-" + appId)).string();
        if (!ec && access(p.c_str(), F_OK) == 0) return p;
    }
    std::vector<std::string> ids = {appMenus_.info(appId).desktopId};
    for (auto& t : foreignForPin(appId)) ids.push_back(appMenus_.info(t.appId).desktopId);   // a pin standing for another app
    for (auto id : ids) {
        if (id.empty()) continue;
        if (id.size() < 8 || id.compare(id.size() - 8, 8, ".desktop") != 0) id += ".desktop";
        if (GDesktopAppInfo* info = g_desktop_app_info_new(id.c_str())) {
            const char* f = g_desktop_app_info_get_filename(info);
            std::string p = f ? f : "";
            g_object_unref(info);
            if (!p.empty()) return p;
        }
    }
    return "";
}

void Shell::openDockMenu(const std::string& h) {
    dockMenu_.clear();
    dockMenuFns_.clear();
    // ⌥ (Alt) held: Quit becomes Force Quit, Show in Files, Empty Trash without asking
    const bool alt = dpy_.altHeld();
    dockMenuAlt_ = alt;
    auto add = [&](const std::string& label, std::function<void()> fn, bool disabled = false) {
        dockMenu_.push_back({label, "", fn ? 1 : 0, false, disabled || !fn});
        dockMenuFns_.push_back(std::move(fn));
    };
    auto sep = [&] { dockMenu_.push_back(separator()); dockMenuFns_.push_back(nullptr); };

    std::string appId;
    if (h.size() > 5 && isdigit((unsigned char)h[5])) appId = dock_[std::stoi(h.substr(5))].appId;
    else if (h.rfind("dock:run:", 0) == 0) appId = h.substr(9);

    if (!appId.empty()) {
        auto cs = clientsOf(appId);
        auto fw = foreignForPin(appId);
        for (Client* c : cs) {
            int fd = c->fd;
            add(c->title.empty() ? tr(c->name) : c->title, [this, fd, appId] {
                platform::Surface* from = views_[single_ ? PWall : PDock].surf;
                dpy_.activationToken(from, "org.velocityos." + appId, [this, fd](std::string token) {
                    for (auto& x : clients_)
                        if (x.fd == fd) x.conn->send({"activate", token});
                });
            });
        }
        for (auto& t : fw) {
            uint32_t id = t.id;
            add(t.title.empty() ? appMenus_.info(t.appId).name : t.title, [this, id] {
                dpy_.toplevelSetMinimized(id, false);
                dpy_.toplevelActivate(id);
            });
        }
        bool hasAny = !cs.empty() || !fw.empty();
        if (hasAny) sep();
        // System Settings has one window (a second launch shows its page there): no New Window
        if (!hasAny || appId != "settings") add(!hasAny ? tr("Open") : tr("New Window"), [this, appId] { startApp(appId); });
        if (alt) {   // the app's program (Velocity's own) or its desktop entry, selected in Files
            std::string where = appFile(appId);
            add(tr("Show in Files"), where.empty() ? nullptr : std::function<void()>([this, where] { startApp("files", where); }));
        }
        if (hasAny) {
            add(tr("Hide"), [this, appId] {
                for (Client* c : clientsOf(appId)) c->conn->send({"hide"});
                for (auto& t : foreignForPin(appId)) dpy_.toplevelSetMinimized(t.id, true);
            });
            add(tr("Hide Others"), [this, appId] {
                for (auto& c : clients_)
                    if (c.appId != appId) c.conn->send({"hide"});
                for (auto& t : dpy_.toplevels())
                    if (t.appId != appId && pinnedAliasForForeign(t.appId) != appId && !t.minimized)
                        dpy_.toplevelSetMinimized(t.id, true);
            });
            if (alt)
                add(tr("Force Quit"), [this, appId] {
                    std::set<int> pids;
                    for (Client* c : clientsOf(appId))
                        if (c->pid > 0) pids.insert(c->pid);
                    for (int pid : pids) forceQuit("sphere:" + std::to_string(pid));
                    std::set<std::string> other;
                    for (auto& t : foreignForPin(appId)) other.insert(t.appId);
                    for (auto& a : other) forceQuit("wl:" + a);
                });
            else
                add(tr("Quit"), [this, appId] {
                    for (Client* c : clientsOf(appId)) c->conn->send({"quit"});
                    std::vector<uint32_t> ids;
                    for (auto& t : foreignForPin(appId)) ids.push_back(t.id);
                    for (uint32_t id : ids) dpy_.toplevelClose(id);
                });
        }
    } else if (h.rfind("dock:fapp:", 0) == 0) {
        std::string app = h.substr(10);
        std::vector<platform::ForeignToplevel> wins;
        for (auto& t : dpy_.toplevels())
            if (t.appId == app) wins.push_back(t);
        for (auto& t : wins) {
            uint32_t id = t.id;
            add(t.title.empty() ? appMenus_.info(app).name : t.title, [this, id] {
                dpy_.toplevelSetMinimized(id, false);
                dpy_.toplevelActivate(id);
            });
        }
        if (!wins.empty()) sep();
        add(tr("Hide"), [this, app] {
            for (auto& t : dpy_.toplevels())
                if (t.appId == app) dpy_.toplevelSetMinimized(t.id, true);
        });
        add(tr("Hide Others"), [this, app] {
            for (auto& c : clients_)
                if (c.appId != app) c.conn->send({"hide"});
            for (auto& t : dpy_.toplevels())
                if (t.appId != app && !t.minimized) dpy_.toplevelSetMinimized(t.id, true);
        });
        if (alt) {
            std::string where = appFile(app);
            add(tr("Show in Files"), where.empty() ? nullptr : std::function<void()>([this, where] { startApp("files", where); }));
            add(tr("Force Quit"), [this, app] { forceQuit("wl:" + app); });
        } else {
            add(tr("Quit"), [this, app] {
                std::vector<uint32_t> ids;
                for (auto& t : dpy_.toplevels())
                    if (t.appId == app) ids.push_back(t.id);
                for (uint32_t id : ids) dpy_.toplevelClose(id);
            });
        }
    } else if (h.rfind("dock:min:", 0) == 0) {
        uint32_t id = (uint32_t)strtoul(h.c_str() + 9, nullptr, 10);
        add(tr("Show Window"), [this, h] { dockClick(h); });
        sep();
        add(tr("Close Window"), [this, id] { dpy_.toplevelClose(id); });
        if (alt) {   // every minimised window of its app
            std::string app;
            for (auto& t : dpy_.toplevels())
                if (t.id == id) app = t.appId;
            add(tr("Close All Minimized Windows"), app.empty() ? nullptr : std::function<void()>([this, app] {
                std::vector<uint32_t> ids;
                for (auto& t : dpy_.toplevels())
                    if (t.appId == app && t.minimized) ids.push_back(t.id);
                for (uint32_t x : ids) dpy_.toplevelClose(x);
            }));
        }
    } else if (h == "dock:downloads") {
        // the stack shows the newest files in ~/Downloads, then the folder itself
        std::string dir = sysinfo::homeDir() + "/Downloads";
        std::error_code ec;
        std::vector<fs::directory_entry> files;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec)) files.push_back(*it);
        std::sort(files.begin(), files.end(), [](const fs::directory_entry& a, const fs::directory_entry& b) {
            std::error_code e1, e2;
            return fs::last_write_time(a, e1) > fs::last_write_time(b, e2);
        });
        int shown = 0;
        for (auto& e : files) {
            std::string name = e.path().filename().string();
            if (name.empty() || name[0] == '.') continue;
            std::string path = e.path().string();
            add(name, [path] { spawnDetached({"gio", "open", path}); });
            if (++shown == (alt ? 30 : 8)) break;   // ⌥: more of them
        }
        if (shown) sep();
        add(tr("Open in Files"), [this] { startApp("files", "downloads"); });
        if (alt) add(tr("Open in Terminal"), [this, dir] { startApp("terminal", dir); });
    } else if (h == "dock:trash") {
        add(tr("Open"), [this] { startApp("files", "trash"); });
        sep();
        if (alt)   // ⌥: no question first
            add(tr("Empty Trash Now"), trashFull_ ? std::function<void()>([this] {
                sys::emptyTrash();
                trashChecked_ = -10;
            }) : nullptr, !trashFull_);
        else
            add(tr("Empty Trash"), trashFull_ ? std::function<void()>([this] { shellAction(SEmptyTrash); }) : nullptr, !trashFull_);
    } else if (h.size() > 5 && isdigit((unsigned char)h[5])) {
        add(tr("Open"), [this, h] { dockClick(h); });
    }
    dockMenuFor_ = dockMenu_.empty() ? "" : h;
}

// ---- the search fields of Spotlight and Launchpad
bool Shell::searchFieldKey(std::string& q, bool& all, const platform::InputEvent& e, std::function<void()> changed) {
    bool cmd = e.ctrl || e.super;
    uint32_t k = e.latin ? e.latin : e.keysym;
    if (k >= 'A' && k <= 'Z') k += 'a' - 'A';
    if (cmd && !e.alt && (k == 'a' || k == 'c' || k == 'x' || k == 'v')) {
        if (k == 'a') {
            all = !q.empty();
        } else if (k == 'c' || k == 'x') {
            if (all && !q.empty()) {
                dpy_.setClipboard(q);
                if (k == 'x') {
                    q.clear();
                    all = false;
                    if (changed) changed();
                }
            }
        } else {
            dpy_.readClipboard([this, &q, &all, changed](std::string s) {
                std::string t;
                for (char c : s) t += c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
                while (!t.empty() && t.back() == ' ') t.pop_back();   // a copied line's break
                if (t.empty()) return;
                if (all) q.clear();
                q += t;
                all = false;
                if (changed) changed();
                redrawAll();
            });
        }
        redrawAll();
        return true;
    }
    if (!all) return false;
    // the query is selected: typing replaces it, deleting clears it, moving ends it
    if (e.keysym == XKB_KEY_BackSpace || e.keysym == XKB_KEY_Delete) {
        q.clear();
        all = false;
        if (changed) changed();
        redrawAll();
        return true;
    }
    if (e.utf32 >= 0x20 && e.utf32 != 0x7F && !cmd) {
        q = sphere::utf8Of(e.utf32);
        all = false;
        if (changed) changed();
        redrawAll();
        return true;
    }
    if (e.keysym == XKB_KEY_Left || e.keysym == XKB_KEY_Right || e.keysym == XKB_KEY_Home || e.keysym == XKB_KEY_End ||
        e.keysym == XKB_KEY_Escape)
        all = false;
    return false;
}

void Shell::openFieldMenu(std::string& q, bool& all, float x, float y, std::function<void()> changed) {
    dockMenu_.clear();
    dockMenuFns_.clear();
    auto add = [&](const std::string& label, const std::string& keys, bool on, std::function<void()> fn) {
        dockMenu_.push_back({label, keys, 1, false, !on});
        dockMenuFns_.push_back(on ? std::move(fn) : nullptr);
    };
    auto key = [this, &q, &all, changed](uint32_t sym) {
        platform::InputEvent k{platform::EventType::Key};
        k.pressed = true;
        k.ctrl = true;
        k.keysym = sym;
        searchFieldKey(q, all, k, changed);
    };
    bool sel = all && !q.empty();
    add(tr("Cut"), "⌘X", sel, [key] { key('x'); });
    add(tr("Copy"), "⌘C", sel, [key] { key('c'); });
    add(tr("Paste"), "⌘V", dpy_.hasClipboard(), [key] { key('v'); });
    dockMenu_.push_back(separator());
    dockMenuFns_.push_back(nullptr);
    add(tr("Select All"), "⌘A", !q.empty() && !all, [key] { key('a'); });
    dockMenuX_ = x;
    dockMenuY_ = y + 2;
    dockMenuFor_ = "field";
}

void Shell::openDesktopMenu(float x, float y) {
    dockMenu_.clear();
    dockMenuFns_.clear();
    auto add = [&](const std::string& label, std::function<void()> fn, const std::string& shortcut = "") {
        dockMenu_.push_back({label, shortcut, fn ? 1 : 0, false, !fn});
        dockMenuFns_.push_back(std::move(fn));
    };
    auto sep = [&] { dockMenu_.push_back(separator()); dockMenuFns_.push_back(nullptr); };

    add("New Folder", [this] {
        std::string desk = sysinfo::homeDir() + "/Desktop";
        std::error_code ec;
        fs::create_directories(desk, ec);
        std::string target = desk + "/Untitled Folder";
        for (int n = 2; fs::exists(target, ec) && n < 100; n++)
            target = desk + "/Untitled Folder " + std::to_string(n);
        fs::create_directory(target, ec);
        startApp("files", desk);
    });
    add("Open Desktop in Files", [this] { startApp("files", sysinfo::homeDir() + "/Desktop"); });
    add("Open Terminal", [this] { startApp("terminal"); }, "⌘T");
    sep();
    add("Brave Origin", [this] { startApp("browser"); });
    add("Task Manager", [] {
        pid_t pid = fork();
        if (pid == 0) {
            if (fork() != 0) _exit(0);
            setsid();
            execlp("tuxmanager", "tuxmanager", nullptr);
            _exit(127);
        }
        if (pid > 0) waitpid(pid, nullptr, 0);
    }, "⌃⇧⎋");
    add("Spotlight Search", [this] { openSpotlight(); }, "⌥Space");
    add("Launchpad", [this] { openLaunchpad(); }, "F4");
    add("Mission Control", [this] { openMissionControl(); }, "F3");
    sep();
    add("Change Wallpaper…", [this] { startApp("settings", "wallpaper"); });
    add("Display Settings…", [this] { startApp("settings", "displays"); });
    add("System Settings…", [this] { startApp("settings"); });
    sep();
    add("Take Screenshot", [] {
        pid_t pid = fork();
        if (pid == 0) {
            if (fork() != 0) _exit(0);
            setsid();
            execlp("/opt/velocityos/bin/velocity-screenshot", "velocity-screenshot", nullptr);
            _exit(127);
        }
        if (pid > 0) waitpid(pid, nullptr, 0);
    }, "⇧⌘3");

    dockMenuX_ = x;
    dockMenuY_ = y;
    dockMenuFor_ = "desktop";
}

// ======================================================== control center
// Control Center: no panel, a grid of glass modules.
//   connectivity 2x2 | now playing 2x2
//   focus 2x1 | dark mode | screen mirroring
//   display slider 4x1
//   sound slider 4x1
//   screenshot | low power | input source | settings
// Every module is clickable as a whole and changes at once (the system catches up).
void Shell::drawControlCenter() {
    ccAppear_ = tweenTo(ccTw_, ccOpen_, motion::kQuick, motion::kFast);
    if (ccAppear_ <= 0) return;
    float e = ccAppear_;
    BlurFx fx{this, 1 - e};   // blurs in as it appears, out as it goes
    const float u = 70, gap = 12, CW = 4 * u + 3 * gap;
    auto span = [&](int n) { return n * u + (n - 1) * gap; };
    // coming: drops from the menu bar on a spring, its modules rippling in from the top right (where its
    // icon is); going: lifts and fades. A detail view (Sound) slides in over where the grid was.
    if (ccDetail_ != ccDetailShown_) {
        ccDetailShown_ = ccDetail_;
        ccDetailAt_ = motion::now();
    }
    const float tOpen = ccOpen_ ? (float)(motion::now() - ccTw_.t0) / motion::slow() : 9.f;
    const float tView = ccOpen_ ? std::min(tOpen, (float)(motion::now() - ccDetailAt_) / motion::slow()) : 9.f;
    if (tView < 1.0f || tOpen < 1.0f) animating_ = true;
    float drop = ccOpen_ ? -(1 - motion::spring(std::max(0.f, tOpen), 0.42f, 0.72f)) * 14 : -(1 - e) * 10;
    float x0 = W_ - CW - 10, y0 = kMenuBarH + 6 + drop;
    gfx::Renderer& r = R();
    r.setOpacity(e);
    auto& hits = cur_->hits;
    const bool dark = isDark();
    if (ccMedia_.checkAt >= 0 && now() >= ccMedia_.checkAt) refreshMedia();

    GlassStyle g = liquidGlass();
    g.frost = 0.6f;
    g.refract = 0.55f;
    if (dark) {
        g.tint = Color{0.07f, 0.07f, 0.08f, 1};
        g.tintAmount = 0.36f;
        g.seeAmount = 0.36f;
    } else {
        g.tint = Color::white();
        g.tintAmount = 0.46f;
        g.seeAmount = 0.46f;
    }
    auto cell = [&](int col, int row, int w, int h) {   // a module's box; sets its opacity (called once per module)
        Rect f{x0 + col * (u + gap), y0 + row * (u + gap), span(w), span(h)};
        float delay = 0.028f * ((4 - col - w) + row);
        float t = tView - delay;
        float k = motion::outCubic(t / 0.26f), s = motion::spring(std::max(0.f, t), 0.38f, 0.74f);
        r.setOpacity(e * k);
        return f.offset((1 - s) * 10, -(1 - s) * 12);
    };
    auto module = [&](const Rect& f, float rad, const std::string& id) {
        r.shadow(f.offset(0, 8), rad, 22, Color::black(dark ? 0.28f : 0.12f));
        r.glass(f, rad, g);
        r.rectBorder(f.inset(0.5f), rad - 0.5f, Color::black(0), 1, Color::white(dark ? 0.12f : 0.6f));
        if (!id.empty() && hover_ == id) r.rect(f, rad, fg(0.05f));
        if (!id.empty()) hits.push_back({id, f});
    };
    const Color ink = menuInk(), ink2 = fg(0.55f);
    // a round toggle: accent when on
    auto circle = [&](const Rect& c, const std::string& sym, int fallback, bool on) {
        r.rect(c, c.w / 2, on ? kMenuAccent : fg(dark ? 0.12f : 0.08f));
        float s = c.w * 0.46f;
        symbol({c.cx() - s / 2, c.cy() - s / 2, s, s}, sym, on ? Color::white() : ink, fallback);
    };

    // ---- Sound detail: volume, the output devices and the inputs (ALSA's, plus the server's others: Bluetooth...)
    if (ccDetail_ == "sound") {
        x0 += (1 - motion::spring(std::max(0.f, tView), 0.40f, 0.80f)) * 36;
        r.setOpacity(e * motion::outCubic(tView / 0.24f));
        const sys::Audio& au = sys::audio();
        struct Out { std::string name, detail, sym; bool on; };
        std::vector<Out> outs;
        ccOutFns_.clear();
        for (auto& o : au.alsa) {
            if (!o.plugged) continue;   // an HDMI port with nothing on it
            const char* sym = o.kind == sys::AlsaOutput::Headphones ? "headphones"
                            : o.kind == sys::AlsaOutput::Hdmi ? "tv" : o.kind == sys::AlsaOutput::Usb ? "hifispeaker.fill"
                            : "speaker.wave.2.fill";
            outs.push_back({tr(o.name), o.detail, sym, o.active});
            sys::AlsaOutput copy = o;
            ccOutFns_.push_back([this, copy] { pickAlsaOutput(copy); });
        }
        for (auto& d : au.outputs) {   // not an ALSA PCM: Bluetooth, network, virtual sinks
            if (d.name == "auto_null" || d.alsaCard >= 0 || !d.alsaPath.empty()) continue;
            bool alsaKnown = false;
            for (auto& o : au.alsa) alsaKnown = alsaKnown || o.sink == d.name;
            if (alsaKnown) continue;
            std::string n = d.name;
            outs.push_back({d.description, "", d.name.find("bluez") != std::string::npos ? "earbuds" : "hifispeaker.fill", d.isDefault});
            ccOutFns_.push_back([this, n] {
                sys::setDefaultOutput(n);
                settings_.setStr("sound.output", "");
                settings_.save();
                redrawAll();
            });
        }
        std::vector<Out> ins;
        ccInFns_.clear();
        for (auto& i : au.alsaIn) {
            if (!i.plugged) continue;   // the mic jack with nothing in it
            ins.push_back({tr(i.name), "", i.kind == sys::AlsaOutput::MicJack ? "headset" : "microphone.fill", i.active});
            sys::AlsaInput copy = i;
            ccInFns_.push_back([this, copy] { pickAlsaInput(copy); });
        }
        for (auto& d : au.inputs) {   // not an ALSA PCM: Bluetooth headsets, network, virtual sources
            if (d.alsaCard >= 0 || !d.alsaPath.empty()) continue;
            bool alsaKnown = false;
            for (auto& i : au.alsaIn) alsaKnown = alsaKnown || i.sink == d.name;
            if (alsaKnown) continue;
            std::string n = d.name;
            ins.push_back({d.description, "", d.name.find("bluez") != std::string::npos ? "earbuds" : "microphone.fill", d.isDefault});
            ccInFns_.push_back([this, n] {
                sys::setDefaultInput(n);
                settings_.setStr("sound.input", "");
                settings_.save();
                redrawAll();
            });
        }
        const float pad = 16, rowH = 44;
        float h = pad + 22 + 8 + 26 + 18 + 18 + std::max<size_t>(outs.size(), 1) * rowH + 10 + 18 +
                  std::max<size_t>(ins.size(), 1) * rowH + 10 + 1 + 6 + 30 + 8;
        Rect P{x0, y0, CW, h};
        hits.push_back({"cc", P});
        fx.r = P.inset(-6);
        fx.rad = 30;
        module(P, 26, "");
        // header: back to the grid
        Rect head{P.x + 8, P.y + pad - 4, P.w - 16, 30};
        if (hover_ == "cc:back") r.rect(head, 8, fg(0.06f));
        symbol({head.x + 8, head.cy() - 7, 9, 14}, "chevron.left", ink2, 0);
        ts_.drawIn(r, Semibold, 14, {head.x + 24, head.y, head.w - 30, head.h}, tr("Sound"), ink, 0);
        hits.push_back({"cc:back", head});
        float y = P.y + pad + 22 + 8;
        // the volume (drags like the grid's slider)
        float vol = au.ok ? (au.muted ? 0.f : std::min(1.f, au.volume / maxVolume())) : settings_.num("sound.volume");
        Rect t{P.x + pad, y, P.w - 2 * pad, 26};
        ccSlider_[1] = t;
        r.rect(t, t.h / 2, fg(dark ? 0.14f : 0.10f));
        ccVolumeFill(r, t, vol, dark);
        symbol({t.x + 8, t.cy() - 7, 15, 14}, vol <= 0.01f ? "speaker.slash.fill" : "speaker.wave.2.fill", Color::black(0.55f), 125);
        if (std::string over = overVolumeText(); !over.empty())   // past 100%: how far, at the header's end
            ts_.drawIn(r, Semibold, 13, {head.right() - 72, head.y, 64, head.h}, over, Color::rgb(255, 69, 58), 2);
        hits.push_back({"cc:slider:1", t.inset(-2, -6)});
        y += 26 + 18;
        // a section of device rows: "Output" (cc:out:N), "Input" (cc:in:N)
        auto section = [&](const std::string& title, const std::vector<Out>& list, const char* idp, const std::string& none) {
            ts_.drawIn(r, Semibold, 11.5f, {P.x + pad, y, P.w - 2 * pad, 16}, title, ink2, 0);
            y += 18;
            if (list.empty()) {
                ts_.drawIn(r, Regular, 12.5f, {P.x + pad, y, P.w - 2 * pad, rowH}, none, ink2, 0);
                y += rowH;
            }
            for (size_t k = 0; k < list.size(); k++) {
                const Out& o = list[k];
                std::string id = std::string(idp) + std::to_string(k);
                Rect row{P.x + 8, y, P.w - 16, rowH - 4};
                if (hover_ == id) r.rect(row, 10, fg(0.06f));
                Rect c{row.x + 8, row.cy() - 15, 30, 30};
                r.rect(c, 15, o.on ? kMenuAccent : fg(dark ? 0.12f : 0.08f));
                symbol(c.inset(7), o.sym, o.on ? Color::white() : ink, 125);
                float tx = c.right() + 10, tw = row.right() - 10 - tx;
                if (o.detail.empty()) {
                    ts_.drawIn(r, Medium, 13, {tx, row.y, tw, row.h}, ts_.ellipsize(Medium, 13, o.name, tw), ink, 0);
                } else {
                    ts_.drawIn(r, Medium, 13, {tx, row.cy() - 16, tw, 17}, ts_.ellipsize(Medium, 13, o.name, tw), ink, 0);
                    ts_.drawIn(r, Regular, 11, {tx, row.cy() + 1, tw, 15}, ts_.ellipsize(Regular, 11, o.detail, tw), ink2, 0);
                }
                hits.push_back({id, row});
                y += rowH;
            }
        };
        section(tr("Output"), outs, "cc:out:", tr("No output devices"));
        y += 10;
        section(tr("Input"), ins, "cc:in:", tr("No microphones"));
        y += 10;
        r.rect({P.x + pad, y, P.w - 2 * pad, 1}, 0, fg(0.12f));
        y += 7;
        Rect set{P.x + 8, y, P.w - 16, 30};
        if (hover_ == "cc:soundsettings") r.rect(set, 8, fg(0.06f));
        ts_.drawIn(r, Regular, 13, set.inset(10, 0), tr("Audio Settings…"), ink, 0);
        hits.push_back({"cc:soundsettings", set});
        r.setOpacity(1);
        return;
    }

    // everything in the grid's box is Control Center (gaps too: a click there keeps it open)
    const auto& vpnList = sys::vpns();
    // Lineup (velocity-compositor only): a row of its own
    const bool lineupRow = compositorCtlAvailable();
    float rows = 6 + (lineupRow ? 1 : 0) + (vpnList.empty() ? 0 : 1);
    Rect all{x0, y0, CW, rows * u + (rows - 1) * gap};
    hits.push_back({"cc", all});
    fx.r = all.inset(-6);
    fx.rad = 30;

    // ---- connectivity 2x2: Wi-Fi, Bluetooth, Nearby, Airplane Mode
    const sys::Wifi& wf = sys::wifi();
    const sys::Bluetooth& bth = sys::bluetooth();
    bool wifi = wf.present ? wf.enabled : settings_.flag("wifi");
    bool bt = bth.present ? bth.powered : settings_.flag("bluetooth");
    bool nearby = settings_.flag("nearby"), airplane = !wifi && !bt;
    Rect conn = cell(0, 0, 2, 2);
    module(conn, 28, "");
    struct C { const char* id; const char* sym; int fb; bool on; };
    const bool joining = wifi && (wifiBusy() || wf.connecting), btWorking = bt && !btBusy_.empty();
    C cs[4] = {{"cc:wifi", !wifi ? "wifi.slash" : joining ? wifiSearchingSymbol(motion::now()) : "wifi", 101, wifi},
               {"cc:bluetooth", "bluetooth", 121, bt},
               {"cc:nearby", "dot.radiowaves.left.and.right", 122, nearby},
               {"cc:airplane", "airplane", 127, airplane}};
    for (int i = 0; i < 4; i++) {
        float cw = conn.w / 2, ch = conn.h / 2;
        Rect area{conn.x + (i % 2) * cw, conn.y + (i / 2) * ch, cw, ch};
        // symbols only: the circles sit centred in their quarter
        Rect c{area.cx() - 26, area.cy() - 26, 52, 52};
        circle(c, cs[i].sym, cs[i].fb, cs[i].on);
        if (hover_ == cs[i].id) r.rect(c, 26, Color::white(0.10f));
        if ((i == 0 && joining) || (i == 1 && btWorking)) {   // working on it: a ring going round the circle
            Color rc = kMenuAccent;
            rc.a = 1;
            ringSpinner(r, c.inset(-6), rc, motion::now(), 2.5f);
            animating_ = true;
        }
        hits.push_back({cs[i].id, area.inset(4)});
    }

    // ---- now playing 2x2: whatever plays, from any MPRIS player - music, video, browsers (media.cpp)
    Rect np = cell(2, 0, 2, 2);
    module(np, 28, "");
    {
        const Media& m = ccMedia_;
        Rect art{np.x + 14, np.y + 14, 46, 46};
        // the player's icon: the one its app has, else one named like the player ("Brave"), else none
        auto usable = [&](const std::string& ic) {
            return !ic.empty() && (ic[0] == '/' ? access(ic.c_str(), R_OK) == 0 : (bool)themeIcon(ic));
        };
        const std::string icon = !m.have ? "" : usable(m.icon) ? m.icon : usable(m.app) ? m.app : "";
        bool pic = false;
        if (m.have && !m.art.empty()) {
            int px = (int)std::lround(art.w * r.scale());
            if (gfx::Texture t = r.loadImage(m.art, px, px, false); t.id && t.w > 0 && t.h > 0) {
                pic = true;
                float aspect = t.w / t.h;
                if (std::fabs(aspect - 1) < 0.15f) {   // album art: the square, rounded
                    r.image(art, t.id, 9);
                } else {                                // a video's frame: whole, on black
                    r.rect(art, 9, Color::black(0.85f));
                    float k = std::min(art.w / t.w, art.h / t.h);
                    Rect in{art.cx() - t.w * k / 2, art.cy() - t.h * k / 2, t.w * k, t.h * k};
                    r.image(in, t.id, 3);
                }
                if (!icon.empty()) {   // whose it is: its app's icon on the picture's corner
                    Rect badge{art.right() - 13, art.bottom() - 13, 20, 20};
                    r.shadow(badge.offset(0, 1), 6, 4, Color::black(0.30f));
                    appIcon(badge, 8, icon);
                }
            }
        }
        if (!pic) {
            if (!icon.empty()) appIcon(art, 8, icon);   // the player's own icon
            else appIcon(art, 3, "Music");
        }
        float tx = np.x + 14, tw = np.w - 28;
        std::string title = m.have ? m.title : tr("Not Playing");
        // under the title: the artist, else which app plays it (a browser tab, a video)
        std::string sub = !m.have ? tr("Music") : !m.artist.empty() ? m.artist : m.app;
        ts_.drawIn(r, Semibold, 12.5f, {tx, art.bottom() + 10, tw, 16}, ts_.ellipsize(Semibold, 12.5f, title, tw), ink, 0);
        ts_.drawIn(r, Regular, 11.5f, {tx, art.bottom() + 27, tw, 15}, ts_.ellipsize(Regular, 11.5f, sub, tw), ink2, 0);
        const char* syms[3] = {"backward.fill", m.playing ? "pause.fill" : "play.fill", "forward.fill"};
        const char* ids[3] = {"cc:prev", "cc:play", "cc:next"};
        bool on[3] = {m.have && m.canPrev, m.have && m.canPlay, m.have && m.canNext};
        float by = np.bottom() - 40, bw = (np.w - 20) / 3;
        for (int i = 0; i < 3; i++) {
            Rect b{np.x + 10 + i * bw, by, bw, 32};
            if (on[i] && hover_ == ids[i]) r.rect(b.inset(4, 0), 16, fg(0.08f));
            float s = i == 1 ? 17 : 15;
            symbol({b.cx() - s / 2, b.cy() - s / 2, s, s}, syms[i], on[i] ? ink : fg(0.3f), 126);
            if (on[i]) hits.push_back({ids[i], b});
        }
    }

    // ---- focus 2x1, dark mode, screen mirroring
    bool focus = doNotDisturb();
    Rect fo = cell(0, 2, 2, 1);
    module(fo, u / 2, "cc:focus");
    {   // the circle concentric with the pill's end: the same padding on three sides
        const float d = 46, p = (fo.h - d) / 2;
        Rect c{fo.x + p, fo.y + p, d, d};
        circle(c, "moon.fill", 123, focus);
        float tx = c.right() + 10, tw = fo.right() - p - 4 - tx;
        ts_.drawIn(r, Semibold, 13, {tx, fo.cy() - 17, tw, 17}, ts_.ellipsize(Semibold, 13, tr("Focus"), tw), ink, 0);
        ts_.drawIn(r, Regular, 11.5f, {tx, fo.cy() + 1, tw, 15}, focus ? tr("On") : tr("Off"), ink2, 0);
    }
    auto roundModule = [&](int col, int row, const std::string& id, const std::string& sym, int fb, bool on) {
        Rect f = cell(col, row, 1, 1);
        module(f, u / 2, id);
        if (on) r.rect(f.inset(1), u / 2 - 1, Color{kMenuAccent.r, kMenuAccent.g, kMenuAccent.b, 0.92f});
        float s = 24;
        symbol({f.cx() - s / 2, f.cy() - s / 2, s, s}, sym, on ? Color::white() : ink, fb);
        return f;
    };
    roundModule(2, 2, "cc:dark", "circle.lefthalf.filled", 134, dark);
    roundModule(3, 2, "cc:mirror", "rectangle.on.rectangle", 112, false);

    // ---- sliders: Display, Sound (the whole module drags)
    auto slider = [&](int idx, int row, const std::string& title, float value, const std::string& sym, int fb) {
        Rect f = cell(0, row, 4, 1);
        std::string id = "cc:slider:" + std::to_string(idx);
        module(f, 26, "");
        hits.push_back({id, f});
        ts_.drawIn(r, Semibold, 12.5f, {f.x + 16, f.y + 9, f.w - 32, 16}, title, ink, 0);
        Rect t{f.x + 14, f.y + 33, f.w - 28, 26};
        ccSlider_[idx] = t;
        r.rect(t, t.h / 2, fg(dark ? 0.14f : 0.10f));
        if (idx == 1) {
            ccVolumeFill(r, t, value, dark);
        } else {
            float fw = std::max(t.h, t.w * std::clamp(value, 0.f, 1.f));
            r.rect({t.x, t.y, fw, t.h}, t.h / 2, Color::white(0.95f));
            if (!dark) r.rectBorder({t.x, t.y, fw, t.h}, t.h / 2, Color::black(0), 0.75f, Color::black(0.10f));
        }
        symbol({t.x + 8, t.cy() - 7, 15, 14}, sym, Color::black(0.55f), fb);
        if (idx == 1) {   // the outputs (the button at the title's end)
            Rect b{f.right() - 14 - 22, f.y + 6, 22, 22};
            std::string over = overVolumeText();   // past 100%: how far, in red, before the button
            if (!over.empty())
                ts_.drawIn(r, Semibold, 12.5f, {b.x - 66, f.y + 9, 60, 16}, over, Color::rgb(255, 69, 58), 2);
            if (hover_ == "cc:audio") r.rect(b, 11, fg(0.10f));
            symbol(b.inset(4), "audio.output", ink, 125);
            hits.push_back({"cc:audio", b.inset(-4)});
        }
    };
    float bri = sys::hasBacklight() ? sys::brightness() : settings_.num("display.brightness");
    float vol = sys::audio().ok ? (sys::audio().muted ? 0.f : std::min(1.f, sys::audio().volume / maxVolume()))
                                : settings_.num("sound.volume");
    slider(0, 3, tr("Display"), bri, "sun.max.fill", 124);
    slider(1, 4, tr("Sound"), vol,
           vol <= 0.01f ? "speaker.slash.fill" : vol < 0.34f ? "speaker.wave.1.fill" : vol < 0.67f ? "speaker.wave.2.fill" : "speaker.wave.3.fill",
           125);

    // ---- screenshot, low power, input source, settings
    const sys::Power& pw = sys::power();
    bool canLow = std::find(pw.profiles.begin(), pw.profiles.end(), "power-saver") != pw.profiles.end();
    roundModule(0, 5, "cc:shot", "camera.viewfinder", 112, false);
    roundModule(1, 5, "cc:lowpower", "battery.25percent", 102, canLow && pw.profile == "power-saver");
    {
        Rect f = cell(2, 5, 1, 1);
        module(f, u / 2, inputLayouts_.size() >= 2 ? "cc:input" : "");
        std::string code = inputLayouts_.size() >= 2 ? layoutBadge(inputLayout_) : "EN";
        ts_.drawIn(r, Bold, 17, f, code, inputLayouts_.size() >= 2 ? ink : fg(0.35f), 1);
    }
    roundModule(3, 5, "cc:settings", "gearshape.fill", 8, false);

    // ---- Lineup 4x1: one app in the middle, the others' windows waiting in a line on the left
    if (lineupRow) {
        bool on = lineupIsOn();
        Rect f = cell(0, 6, 4, 1);
        module(f, u / 2, "cc:lineup");
        const float d = 46, p = (f.h - d) / 2;
        Rect c{f.x + p, f.y + p, d, d};
        circle(c, "rectangle.lineup", 112, on);
        float tx = c.right() + 10, tw = f.right() - p - 4 - tx;
        ts_.drawIn(r, Semibold, 13, {tx, f.cy() - 17, tw, 17}, ts_.ellipsize(Semibold, 13, tr("Lineup"), tw), ink, 0);
        std::string state = on ? tr("On · other apps wait on the left") : tr("Off");
        ts_.drawIn(r, Regular, 11.5f, {tx, f.cy() + 1, tw, 15}, ts_.ellipsize(Regular, 11.5f, state, tw), ink2, 0);
    }

    // ---- VPN 4x1, once there is one: the one that is up (or was used last), its switch
    if (!vpnList.empty()) {
        const sys::Vpn* v = nullptr;
        for (auto& x : vpnList)
            if (x.active || x.connecting) v = v ? v : &x;
        if (!v)
            for (auto& x : vpnList)
                if (x.path == settings_.str("vpn.last")) v = &x;
        if (!v) v = &vpnList.front();
        Rect f = cell(0, lineupRow ? 7 : 6, 4, 1);
        module(f, u / 2, "cc:vpn");
        const float d = 46, p = (f.h - d) / 2;
        Rect c{f.x + p, f.y + p, d, d};
        circle(c, v->active ? "lock.fill" : "lock", 101, v->active);
        if (v->connecting) {
            Color rc = kMenuAccent;
            rc.a = 1;
            ringSpinner(r, c.inset(-6), rc, motion::now(), 2.5f);
            animating_ = true;
        }
        float tx = c.right() + 10, tw = f.right() - p - 4 - tx;
        std::string state = v->connecting ? tr("Connecting…") : v->active ? tr("Connected") : tr("Not Connected");
        ts_.drawIn(r, Semibold, 13, {tx, f.cy() - 17, tw, 17}, ts_.ellipsize(Semibold, 13, trf("VPN · %1", v->name), tw), ink, 0);
        ts_.drawIn(r, Regular, 11.5f, {tx, f.cy() + 1, tw, 15}, state, ink2, 0);
    }

    r.setOpacity(1);
}

// an output from ALSA: the sound server opens it if it hasn't, and plays there from now on
void Shell::pickAlsaOutput(const sys::AlsaOutput& o) {
    std::string err;
    if (sys::setAlsaOutput(o, &err)) {
        settings_.setStr("sound.output", o.pcm);   // reopened after the sound server restarts
        settings_.save();
    } else {
        notify(tr("Sound"), err, 125, "");
    }
    redrawAll();
}

// an input from ALSA (Built-in Microphone, the mic jack, USB): opened if need be, the default input from now on
void Shell::pickAlsaInput(const sys::AlsaInput& i) {
    std::string err;
    if (sys::setAlsaInput(i, &err)) {
        settings_.setStr("sound.input", i.pcm);   // reopened at login
        settings_.save();
    } else {
        notify(tr("Sound"), err, 125, "");
    }
    redrawAll();
}

void Shell::ccVolumeFill(gfx::Renderer& r, const Rect& t, float v, bool dark) {
    float fw = std::max(t.h, t.w * std::clamp(v, 0.f, 1.f));
    Rect fill{t.x, t.y, fw, t.h};
    auto white = [&] {
        r.rect(fill, t.h / 2, Color::white(0.95f));
        if (!dark) r.rectBorder(fill, t.h / 2, Color::black(0), 0.75f, Color::black(0.10f));
    };
    if (maxVolume() <= 1.f) {
        white();
        return;
    }
    const Color red = Color::rgb(255, 69, 58);
    float mid = t.x + t.w * 0.5f;   // 100%
    Rect past{mid, t.y - 1, t.right() - mid + 1, t.h + 2}, upTo{t.x - 1, t.y - 1, mid - t.x + 1, t.h + 2};
    r.pushClip(past);   // the range past 100%, faintly red: where it starts shows at any volume
    r.rect(t, t.h / 2, red.alpha(dark ? 0.18f : 0.14f));
    r.popClip();
    r.pushClip(upTo);
    white();
    r.popClip();
    if (fw > mid - t.x) {
        r.pushClip(past);
        r.rect(fill, t.h / 2, red);
        r.popClip();
    } else {
        r.rect({mid - 1, t.y + 7, 2, t.h - 14}, 1, red.alpha(0.85f));   // the notch at 100%
    }
}

std::string Shell::overVolumeText() const {
    const auto& a = sys::audio();
    if (maxVolume() <= 1.f || !a.ok || a.muted || a.volume < 1.005f) return "";
    return std::to_string((int)std::lround(std::min(a.volume, maxVolume()) * 100)) + "%";
}

void Shell::setSlider(int idx, float x) {
    if (idx < 0 || idx > 1) return;
    Rect t = ccSlider_[idx];
    if (t.w <= 0) return;
    float v = std::clamp((x - t.x) / t.w, 0.f, 1.f);
    // the real backlight and sound server; settings.conf only without them
    if (idx == 0 && sys::hasBacklight()) sys::setBrightness(v);
    else if (idx == 1 && sys::audio().ok) sys::setVolume(v * maxVolume());
    else settings_.set(idx == 0 ? "display.brightness" : "sound.volume", v);
    redrawAll();
}

// ======================================================== notifications
uint64_t Shell::notify(const std::string& title, const std::string& body, int icon, const std::string& file,
                       const std::string& app) {
    Note n{title, body, file, icon, time(nullptr), ++noteUid_, app};
    history_.push_back(n);   // Notification Center keeps them
    if (history_.size() > 50) {
        ncMore_.erase(history_.front().id);
        history_.erase(history_.begin());
    }
    if (doNotDisturb()) return n.id;
    bannerNote_ = n.id;
    noteTitle_ = title;
    noteBody_ = body;
    noteIcon_ = icon;
    noteFile_ = file;
    noteClipPic_ = false;
    noteTime_ = now();
    noteExpanded_ = noteClosing_ = false;
    noteExpTw_.snap(0);
    redrawAll();
    return n.id;
}

Note* Shell::findNote(uint64_t id) {
    for (auto& n : history_)
        if (n.id == id) return &n;
    return nullptr;
}

void Shell::openNote(uint64_t id) {
    const Note* np = findNote(id);
    if (!np) return;
    Note n = *np;
    if (!n.openFile.empty()) {   // a screenshot: the picture
        spawnDetached({"gio", "open", n.openFile});
        return;
    }
    if (!n.appId.empty()) {   // a Velocity OS app's own
        if (!clientsOf(n.appId).empty()) activateApp(n.appId);
        else startApp(n.appId);
        return;
    }
    // another app: its windows forward (it may open another one for its "default" action: that comes after)
    std::string want = n.desktopId;
    if (want.size() > 8 && want.compare(want.size() - 8, 8, ".desktop") == 0) want.resize(want.size() - 8);
    bool running = false;
    if (!want.empty())
        for (auto& t : dpy_.toplevels()) {
            if (isSphereToplevel(t)) continue;
            std::string d = appMenus_.info(t.appId).desktopId;
            if (d.size() > 8 && d.compare(d.size() - 8, 8, ".desktop") == 0) d.resize(d.size() - 8);
            if (t.appId == want || d == want) {
                running = true;
                activateForeignApp(t.appId);
                break;
            }
        }
    if (n.dbusId && n.defaultAction && notifyBus_) {
        // its "default" action, with a token so the window it raises may take the focus
        std::string sender = n.sender;
        uint32_t did = n.dbusId;
        platform::Surface* from = views_[single_ ? PWall : PDock].surf;
        dpy_.activationToken(from, want, [this, sender, did](std::string token) {
            if (!notifyBus_) return;
            const char* to = sender.empty() ? nullptr : sender.c_str();
            const char* path = "/org/freedesktop/Notifications";
            const char* iface = "org.freedesktop.Notifications";
            if (!token.empty())
                g_dbus_connection_emit_signal(notifyBus_, to, path, iface, "ActivationToken", g_variant_new("(us)", did, token.c_str()), nullptr);
            g_dbus_connection_emit_signal(notifyBus_, to, path, iface, "ActionInvoked", g_variant_new("(us)", did, "default"), nullptr);
            g_dbus_connection_emit_signal(notifyBus_, to, path, iface, "NotificationClosed", g_variant_new("(uu)", did, 2u), nullptr);
        });
        return;
    }
    if (running || n.desktopId.empty()) return;
    for (const auto& a : apps::all())   // not open: started
        if (a.id == n.desktopId) {
            launchApp(a);
            return;
        }
}

void Shell::vpnSwitch(const std::string& path, bool on) {
    const sys::Vpn* v = nullptr;
    for (auto& x : sys::vpns())
        if (x.path == path) v = &x;
    if (!v) return;
    std::string name = v->name;
    auto done = [this, name](bool ok, const std::string& e) {
        if (!ok) notify(trf("Couldn't connect to “%1”", name), e.empty() ? tr("The request failed.") : e, 101, "");
        sys::refreshStatus();
        checkVpns();
        redrawAll();
    };
    if (!on) {
        vpnState_[path] = 0;   // asked: no "disconnected" notice
        sys::vpnDisconnect(path, done);
        return;
    }
    if (v->needsPassword) {   // no secret agent here: Settings asks for it, then keeps it
        startApp("settings", "network");
        return;
    }
    settings_.setStr("vpn.last", path);
    settings_.save();
    vpnState_[path] = 1;   // asked: a later "down" is a failure
    sys::vpnConnect(path, done);
}

// a VPN that was up (or connecting) and isn't any more: say so (NetworkManager gave up, the server hung up)
void Shell::checkVpns() {
    std::map<std::string, int> now;
    bool changed = false;
    for (auto& v : sys::vpns()) {
        int st = v.active ? 2 : v.connecting ? 1 : 0;
        now[v.path] = st;
        auto it = vpnState_.find(v.path);
        int was = it == vpnState_.end() ? 0 : it->second;
        changed |= was != st;
        if (st == 0 && was == 1) notify(trf("Couldn't connect to “%1”", v.name), tr("The VPN server didn't accept the connection."), 101, "");
        else if (st == 0 && was == 2) notify(tr("VPN disconnected"), trf("“%1” is no longer connected.", v.name), 101, "");
    }
    changed |= now.size() != vpnState_.size();
    vpnState_ = now;
    if (changed) redrawAll();
}

void Shell::checkBattery() {
    // UPower every 15 s (the status poll is every 3 s; tests with a fake battery: each time)
    static const bool fake = getenv("VELOCITY_FAKE_BATTERY") != nullptr;
    if (!fake && now() - batteryPolledAt_ < 15) return;
    batteryPolledAt_ = now();
    sys::refreshPower();
    const sys::Power& p = sys::power();
    if (!p.hasBattery) return;
    int pct = (int)std::lround(p.percent);
    bool onBattery = !p.onAC && !p.charging && !p.full;
    if (!batteryChecked_) {   // a battery already full when the session starts: nothing to say about it
        batteryChecked_ = true;
        batteryFullSaid_ = p.full || pct >= 100;
    }
    batteryLowest_ = std::min(batteryLowest_, pct);
    if (!onBattery) {
        batteryWarned_ = 101;   // plugged in: the warnings may come again next time
        if ((p.full || pct >= 100) && !batteryFullSaid_ && batteryLowest_ <= 80) {
            batteryFullSaid_ = true;
            notify(tr("Battery Fully Charged"), tr("You can unplug the power adapter."), kBatteryIcon, "battery:100", "battery");
        }
        if (p.full || pct >= 100) batteryLowest_ = pct;
        return;
    }
    batteryFullSaid_ = false;
    int level = pct <= 5 ? 5 : pct <= 10 ? 10 : pct <= 20 ? 20 : 0;
    if (!level || level >= batteryWarned_) return;
    batteryWarned_ = level;   // a lower level only from now on (starting at 8%: the 10% warning, not 20% as well)
    std::string body = level == 5    ? trf("%1%% battery left. Your computer will turn off soon unless you plug it in.", pct)
                       : level == 10 ? trf("%1%% battery left. Plug in your computer, or save your work.", pct)
                                     : trf("%1%% battery left. Plug in your computer soon.", pct);
    if (int64_t m = p.secondsLeft / 60; m > 0 && m < 600) body += " " + trf("About %1 min left.", (long long)m);
    notify(level == 5 ? tr("Battery Critically Low") : level == 10 ? tr("Battery Very Low") : tr("Low Battery"), body,
           kBatteryIcon, "battery:" + std::to_string(pct), "battery");
}

bool Shell::noteShowing() const {
    float t = now() - noteTime_;
    return t >= 0 && t <= kNoteLife;
}

void Shell::showLevelHud(int kind, float level, bool muted) {
    if (now() - hud_.at > kHudHold + 0.4f || hud_.kind != kind) hud_.shown = -1;   // a new one starts from its level
    hud_.at = now();
    hud_.kind = kind;
    hud_.level = std::clamp(level, 0.f, 1.f);
    hud_.muted = muted;
    redrawAll();
}

// The level HUD: a glass capsule that drops in under the right end of the menu bar - the symbol (the
// speaker's waves follow the level, crossed out when muted; a small or a full sun), the level as a bar
// that slides to each new step - held while the keys are pressed, then fading up and away.
void Shell::drawLevelHud() {
    float t = now() - hud_.at;
    if (t < 0 || t > kHudHold + 0.4f) {
        hud_.shown = -1;
        return;
    }
    animating_ = true;
    float in = motion::spring(t / motion::slow(), 0.36f, 0.72f);
    float out = t > kHudHold ? motion::easeIn(std::min(1.f, (t - kHudHold) / 0.4f)) : 0.f;
    float a = std::min(1.f, t / (0.12f * motion::slow())) * (1 - out);
    if (a <= 0.01f) return;
    if (hud_.shown < 0) hud_.shown = hud_.level;
    hud_.shown += (hud_.level - hud_.shown) * (1 - std::exp(-frameDt_ * 18.f));   // glides to each step

    gfx::Renderer& r = R();
    const bool dark = isDark();
    const float w = 250, h = 50;
    Rect f{W_ - w - 12, kMenuBarH + 8 - (1 - in) * 14 - out * 10, w, h};
    r.setOpacity(a);
    r.shadow(f.offset(0, 10), h / 2, 26, Color::black(dark ? 0.32f : 0.16f));
    GlassStyle g = liquidGlass();
    g.frost = 0.7f;
    if (dark) {
        g.tint = Color{0.08f, 0.08f, 0.09f, 1};
        g.tintAmount = 0.45f;
        g.seeAmount = 0.42f;
    } else {
        g.tint = Color::white();
        g.tintAmount = 0.55f;
        g.seeAmount = 0.5f;
    }
    r.glass(f, h / 2, g);
    popoverBorder(r, f, h / 2);
    const Color ink = menuInk();
    float lv = hud_.muted ? 0.f : hud_.shown;
    std::string sym = hud_.kind == 1 ? (lv < 0.5f ? "sun.min.fill" : "sun.max.fill")
                    : hud_.muted || lv <= 0.01f ? "speaker.slash.fill"
                    : lv < 0.34f ? "speaker.wave.1.fill" : lv < 0.67f ? "speaker.wave.2.fill" : "speaker.wave.3.fill";
    Rect ic{f.x + 16, f.cy() - 10, 22, 20};
    symbol(ic, sym, ink, hud_.kind == 1 ? 124 : 125);
    Rect track{ic.right() + 14, f.cy() - 4, f.right() - ic.right() - 14 - 20, 8};
    r.rect(track, 4, fg(dark ? 0.18f : 0.14f));
    if (lv > 0.003f) r.rect({track.x, track.y, std::max(track.h, track.w * std::clamp(lv, 0.f, 1.f)), track.h}, 4, ink);
    r.setOpacity(1);
}

// The banner: slides in at the top right for kNoteLife seconds. Hovered, it stays and shows a ✕ (top
// left corner) and, when the text is longer than a line, a chevron that opens it up to the whole
// text (and back); opened up, it stays until it is closed or clicked.
void Shell::drawNotification() {
    // the screenshot flash: white, gone in 300 ms
    float ft = now() - flashTime_;
    if (ft >= 0 && ft < 0.3f * motion::slow()) {
        R().rect({0, 0, W_, H_}, 0, Color::white(0.6f * (1 - motion::easeIn(ft / (0.3f * motion::slow())))));
        animating_ = true;
    }
    float t = now() - noteTime_;
    const float life = kNoteLife;
    noteRect_ = {};
    if (t < 0 || t > life) {
        noteExpanded_ = false;
        return;
    }
    animating_ = true;
    // in: a spring from the right edge (a touch past its place and back), out: easeIn off to the right
    const float spResp = 0.50f, spDamp = 0.78f;
    float in = motion::springDuration(spResp, spDamp) * motion::slow(), out = motion::kQuick * motion::slow();
    bool hot = hover_.rfind("note", 0) == 0;
    if ((hot || noteExpanded_) && !noteClosing_ && t > in) {   // held: the countdown starts again after
        noteTime_ = now() - in;
        t = in;
    }
    float e = t < in ? motion::spring(t / motion::slow(), spResp, spDamp)
            : t > life - out ? 1 - motion::easeIn((t - (life - out)) / out) : 1.f;
    R().setOpacity(std::min(1.f, t / (0.12f * motion::slow())) * (t > life - out ? e : 1.f));

    const float W = 356, textX = 62;
    float bodyW = W - textX - 14 - 30;   // room for the chevron
    auto lines = wrapLines(ts_, Regular, 12.5f, noteBody_, bodyW);
    bool canExpand = lines.size() > 1 || ts_.measure(Semibold, 13.5f, noteTitle_) > W - textX - 14;
    if (lines.size() > 12) {
        lines.resize(12);
        lines[11] = ts_.ellipsize(Regular, 12.5f, lines[11] + "…", bodyW);
    }
    float ex = tweenTo(noteExpTw_, noteExpanded_ && canExpand, motion::kQuick, motion::kQuick);
    float hx = std::max(68.f, 15 + 20 + lines.size() * 17.f + 14);
    float h = 68 + (hx - 68) * ex;
    Rect f{W_ - W - 12 + (1 - e) * 380, kMenuBarH + 8 + (ccOpen_ ? 500 : 0), W, std::round(h)};
    noteRect_ = f.inset(-10);   // the ✕ sticks out of the corner
    R().shadow(f.offset(0, 10), 18, 28, Color::black(isDark() ? 0.35f : 0.18f));
    R().glass(f, 18, menuGlass());
    popoverBorder(R(), f, 18);
    if (noteIcon_ == 107) {   // a screenshot: the picture itself (the symbol while it is read, or with none)
        std::string pic = noteFile_;
        if (noteClipPic_ && !clips_.items().empty() && clips_.items().front().image) pic = clips_.items().front().text;
        if (!pictureThumb({f.x + 10, f.y + 12, 44, 44}, pic))
            symbol({f.x + 14, f.y + 16, 36, 36}, "photo", Color::rgb(100, 178, 255), 106);
    }
    else if (noteIcon_ == 108)
        symbol({f.x + 14, f.y + 16, 36, 36}, "externaldrive", menuInk(), 116);
    else if (noteIcon_ == 106 || noteIcon_ == 105)
        symbol({f.x + 14, f.y + 16, 36, 36}, noteIcon_ == 105 ? "folder.fill" : "text.document",
               noteIcon_ == 105 ? Color::rgb(100, 178, 255) : menuInk(), noteIcon_);
    else appIcon({f.x + 12, f.y + 14, 40, 40}, noteIcon_, noteFile_);
    float titleW = W - textX - 14 - (hot && canExpand ? 30 : 0);
    ts_.draw(R(), Semibold, 13.5f, f.x + textX, f.y + 15, ts_.ellipsize(Semibold, 13.5f, noteTitle_, titleW), menuInk());
    if (ex <= 0.001f || lines.empty()) {
        ts_.draw(R(), Regular, 12.5f, f.x + textX, f.y + 35, ts_.ellipsize(Regular, 12.5f, noteBody_, bodyW), fg(0.62f));
    } else {   // opening up: the lines below the first fade in as the banner grows
        R().pushClip(f);
        for (size_t i = 0; i < lines.size(); i++) {
            float a = i == 0 ? 1.f : ex;
            ts_.draw(R(), Regular, 12.5f, f.x + textX, f.y + 35 + i * 17, lines[i], fg(0.62f * a));
        }
        R().popClip();
    }
    cur_->hits.push_back({"note", f});
    if (hot && !noteClosing_) {
        if (canExpand) {
            Rect cr{f.x + f.w - 36, f.y + 12, 24, 24};
            R().rect(cr, 12, fg(hover_ == "note:more" ? 0.22f : 0.12f));
            symbol(cr.inset(7), noteExpanded_ ? "chevron.up" : "chevron.down", menuInk(), -1);
            cur_->hits.push_back({"note:more", cr});
        }
        Rect xr{f.x - 7, f.y - 7, 22, 22};
        R().shadow(xr.offset(0, 2), 11, 6, Color::black(0.25f));
        R().glass(xr, 11, menuGlass());
        popoverBorder(R(), xr, 11);
        symbol(xr.inset(6.5f), "xmark", hover_ == "note:x" ? menuInk() : fg(0.7f), -1);
        cur_->hits.push_back({"note:x", xr});
    }
    R().setOpacity(1);
}

void Shell::noteClick(const std::string& h) {
    auto idOf = [&](size_t prefix) { return (uint64_t)strtoull(h.c_str() + prefix, nullptr, 10); };
    if (h == "note:x") {   // the banner goes, without opening anything (it stays in Notification Center)
        noteClosing_ = true;
        noteExpanded_ = false;
        noteTime_ = now() - (kNoteLife - motion::kQuick * motion::slow());
    } else if (h == "note:more") {
        noteExpanded_ = !noteExpanded_;
    } else if (h.rfind("nc:x:", 0) == 0) {   // one notification
        uint64_t id = idOf(5);
        ncLeave([id](const Note& n) { return n.id == id; });
        ncMore_.erase(id);
        history_.erase(std::remove_if(history_.begin(), history_.end(), [id](const Note& n) { return n.id == id; }),
                       history_.end());
    } else if (h.rfind("nc:more:", 0) == 0) {   // its whole text, or back to two lines
        uint64_t id = idOf(8);
        if (!ncMore_.erase(id)) ncMore_.insert(id);
    } else if (h.rfind("nc:grp:", 0) == 0) {   // a stack opens into its notifications
        ncGroupsOpen_.insert(h.substr(7));
    } else if (h.rfind("nc:less:", 0) == 0) {
        ncGroupsOpen_.erase(h.substr(8));
    } else if (h.rfind("nc:gx:", 0) == 0) {   // the whole group
        std::string key = h.substr(6);
        ncLeave([&](const Note& n) { return n.groupKey() == key; });
        for (const Note& n : history_)
            if (n.groupKey() == key) ncMore_.erase(n.id);
        history_.erase(std::remove_if(history_.begin(), history_.end(), [&](const Note& n) { return n.groupKey() == key; }),
                       history_.end());
        ncGroupsOpen_.erase(key);
    }
    redrawAll();
}

// ================================================================== ipc
void Shell::acceptClients() {
    int fd;
    while ((fd = server_.accept()) >= 0) {
        Client c;
        c.fd = fd;
        c.conn = std::make_unique<IpcConn>(fd);
        clients_.push_back(std::move(c));
        dpy_.watch(fd, [this, fd] {
            bool alive = true;
            for (auto& c : clients_)
                if (c.fd == fd) {
                    alive = c.conn->read([this, fd](const Msg& m) {
                        for (auto& x : clients_)
                            if (x.fd == fd) { clientMessage(x, m); break; }
                    });
                    break;
                }
            if (!alive) dropClient(fd);
        });
    }
}

void Shell::dropClient(int fd) {
    dpy_.unwatch(fd);
    for (auto& c : clients_)
        if (c.fd == fd && !c.snapPath.empty()) {
            for (auto& v : views_)
                if (v.r) v.r->dropImage(c.snapPath);
            unlink(c.snapPath.c_str());
        }
    clients_.erase(std::remove_if(clients_.begin(), clients_.end(), [&](auto& c) { return c.fd == fd; }), clients_.end());
    if (menuClientFd_ == fd && menuOpen_ > 0) menuOpen_ = -1;
    if (auth_.open && auth_.ownerFd == fd) {   // sudo gave up waiting
        auth_.cancel = nullptr;
        closeAuth();
    }
    if (share_.open && share_.ownerFd == fd) share_.open = false;   // the portal gave up asking
    // an app's dialog whose app closed it (or quit): taken down unanswered
    alertQueue_.erase(std::remove_if(alertQueue_.begin(), alertQueue_.end(), [fd](const Alert& a) { return a.ownerFd == fd; }),
                      alertQueue_.end());
    if (alert_.open && alert_.ownerFd == fd) {
        alert_.open = false;
        nextAlert();
    }
    dropAsks(fd);
    redrawAll();
}

void Shell::clientMessage(Client& c, const Msg& m) {
    if (m.empty()) return;
    const std::string& v = m[0];
    if (v == "hello" && m.size() >= 4) {
        c.appId = m[1];
        c.name = m[2];
        c.pid = atoi(m[3].c_str());
    } else if (v == "ask-access") {   // velocity-shell --ask-access (the portal's Access dialog)
        askAccess(c, m);
    } else if (v == "ask-dialog" && m.size() >= 9) {   // another app's GTK message dialog (velocity-gtk-dialogs)
        askDialog(c, m);
    } else if (v == "pick-screen") {   // velocity-shell --pick-screen (xdg-desktop-portal-wlr's chooser)
        pickScreen(c, std::vector<std::string>(m.begin() + 1, m.end()));
    } else if (v == "sharing" && m.size() >= 2) {   // its exec_before / exec_after: start | stop
        sharingState(m[1]);
    } else if (v == "askpass") {   // velocity-shell --askpass (sudo -A, ssh): ask, reply with the password
        askpass(c, m.size() >= 2 ? m[1] : "");
    } else if (v == "focus" && m.size() >= 2) {
        c.focused = m[1] == "1";
        if (c.focused) {
            c.focusSeq = ++focusSeq_;
            for (auto& o : clients_)
                if (&o != &c) o.focused = false;
        }
    } else if (v == "title" && m.size() >= 2) {
        c.title = m[1];
    } else if (v == "menus") {
        c.menus = decodeMenus(m, 1);
        // its menu is open: it shows the new items (⌥ held swaps in the Option items), same menus, same places
        if (menuOpen_ > 0 && menuClientFd_ == c.fd && c.menus.size() == openMenus_.size()) openMenus_ = c.menus;
    } else if (v == "notify" && m.size() >= 4) {
        const AppDesc* d = findApp(c.appId);
        uint64_t nid = notify(m[1], m[2], d ? d->procIcon : 8, m[3], d ? tr(d->name) : "");
        if (Note* n = findNote(nid)) n->appId = c.appId;
    } else if (v == "open" && m.size() >= 2) {
        startApp(m[1], m.size() >= 3 ? m[2] : "");
    } else if (v == "settings") {
        settingsChanged(&c);
    } else if (v == "apps") {   // velocity-forcequit: the apps open now
        c.conn->send(forceQuitList());
    } else if (v == "force-quit") {   // velocity-forcequit: these (keys from the list), then the list again
        for (size_t i = 1; i < m.size(); i++) forceQuit(m[i]);
        c.conn->send(forceQuitList());
    } else if (v == "snapshot") {
        snapshotReady(c, m);
    } else if (v == "mission-control") {   // velocity-shell --send mission-control (a keyboard shortcut)
        if (mcOpen_) closeMissionControl();
        else openMissionControl();
    } else if (v == "launchpad") {   // (a trackpad pinch says which: "open" / "close")
        std::string want = m.size() >= 2 ? m[1] : "";
        if (lpOpen_ && want != "open") closeLaunchpad();
        else if (!lpOpen_ && want != "close") openLaunchpad();
    } else if (v == "screenshot" && m.size() >= 2) {   // a screenshot was saved: flash, tell
        // velocity-compositor has put it on the clipboard too ("copied"); velocity-screenshot (labwc...)
        // hasn't: the shell does
        bool copied = m.size() >= 3 && m[2] == "copied";
        if (!copied && clips_.available()) {
            std::ifstream in(m[1], std::ios::binary);
            auto png = std::make_shared<std::vector<unsigned char>>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (png->size() > 8) {
                clips_.copyPng(png);
                copied = true;
            }
        }
        flashTime_ = now();
        uint64_t nid = notify(tr("Screenshot"), copied ? tr("Saved and copied to the clipboard") : tr("Saved to Pictures ▸ Screenshots"), 107, m[1]);
        if (Note* n = findNote(nid)) n->openFile = m[1];
        redrawAll();
    } else if (v == "recording" && m.size() >= 2) {   // velocity-compositor: a screen recording began / was saved
        if (m[1] == "start") {
            recording_ = true;
            recordingAt_ = now();
        } else {
            recording_ = false;
            if (dockMenuFor_ == "status:record") dockMenuFor_.clear();
            if (m[1] == "saved" && m.size() >= 3) {
                uint64_t nid = notify(tr("Screen Recording"), tr("Saved to Videos ▸ Screen Recordings"), kRecordingIcon, m[2]);
                if (Note* n = findNote(nid)) n->openFile = m[2];
            } else if (m[1] == "failed") {
                notify(tr("Screen Recording"), tr("The recording couldn't be saved."), kRecordingIcon, "");
            }
        }
        redrawAll();
    } else if (v == "screenshot-copied") {   // velocity-compositor: Ctrl held, the picture is on the clipboard
        flashTime_ = now();
        notify(tr("Screenshot"), tr("Copied to the clipboard"), 107, "");
        noteClipPic_ = true;
        redrawAll();
    } else if (v == "clipboard") {   // velocity-shell --send clipboard (Super+V): the clipboard's history
        if (cbOpen_) closeClipboard();
        else openClipboard();
    } else if (v == "spotlight") {   // velocity-shell --send spotlight (⌘Space)
        if (spOpen_) closeSpotlight();
        else openSpotlight();
    } else if (v == "menu-item" && m.size() >= 3) {   // tests / scripting: velocity-shell --send menu-item View "Always on top"
        if (const platform::ForeignToplevel* t = activeForeign()) {
            std::vector<std::function<void()>> fns;
            for (auto& menu : appMenus_.build(dpy_, *t, fns))
                if (menu.title == m[1])
                    for (auto& e : menu.items)
                        if (e.label == m[2] && e.action > 0 && e.action <= (int)fns.size()) {
                            fprintf(stderr, "[shell] menu-item: %s > %s\n", m[1].c_str(), m[2].c_str());
                            fns[e.action - 1]();
                        }
        }
    } else if (v == "volume-up" || v == "volume-down" || v == "volume-mute") {   // media keys (velocity-compositor's key bindings)
        sys::refreshStatus();
        float mx = maxVolume(), cur = std::min(sys::audio().volume, mx);
        if (v == "volume-mute") {
            bool m = !sys::audio().muted;
            sys::setMuted(m);
            showLevelHud(0, cur / mx, m);
        } else {
            if (sys::audio().muted) sys::setMuted(false);
            float nv = std::clamp(cur + (v == "volume-up" ? 0.0625f : -0.0625f), 0.f, mx);
            sys::setVolume(nv);
            showLevelHud(0, nv / mx, false);
        }
    } else if (v == "brightness-up" || v == "brightness-down") {
        float b = sys::brightness();
        if (b >= 0) {
            float nb = std::clamp(b + (v == "brightness-up" ? 0.0625f : -0.0625f), 0.02f, 1.f);
            sys::setBrightness(nb);
            showLevelHud(1, nb, false);
        }
    }
    redrawAll();
}

// velocity-compositor's "pointer" line (gesture.cpp): System Settings' Trackpad and Mouse choices
void Shell::sendPointerPrefs() {
    const char* T = "org.gnome.desktop.peripherals.touchpad";
    const char* M = "org.gnome.desktop.peripherals.mouse";
    auto b = [](bool v) { return v ? "1" : "0"; };
    char num[32];
    std::string l = "pointer";
    if (sys::gsHas(T, "tap-to-click")) l += std::string(" touchpad.tap=") + b(sys::gsBool(T, "tap-to-click"));
    if (sys::gsHas(T, "natural-scroll")) l += std::string(" touchpad.natural=") + b(sys::gsBool(T, "natural-scroll", true));
    if (sys::gsHas(T, "speed")) {
        snprintf(num, sizeof num, "%.3f", sys::gsDouble(T, "speed"));
        l += std::string(" touchpad.speed=") + num;
    }
    if (sys::gsHas(T, "click-method")) l += " touchpad.click=" + sys::gsString(T, "click-method", "default");
    if (sys::gsHas(T, "disable-while-typing")) l += std::string(" touchpad.dwt=") + b(sys::gsBool(T, "disable-while-typing", true));
    if (sys::gsHas(T, "two-finger-scrolling-enabled")) {
        bool two = sys::gsBool(T, "two-finger-scrolling-enabled", true), edge = sys::gsBool(T, "edge-scrolling-enabled");
        l += std::string(" touchpad.scroll=") + (two && edge ? "both" : two ? "twofinger" : edge ? "edge" : "none");
    }
    if (sys::gsHas(T, "send-events")) {
        std::string e = sys::gsString(T, "send-events", "enabled");
        l += " touchpad.events=" + std::string(e == "disabled-on-external-mouse" ? "external" : e);
    }
    if (sys::gsHas(M, "natural-scroll")) l += std::string(" mouse.natural=") + b(sys::gsBool(M, "natural-scroll"));
    if (sys::gsHas(M, "speed")) {
        snprintf(num, sizeof num, "%.3f", sys::gsDouble(M, "speed"));
        l += std::string(" mouse.speed=") + num;
    }
    if (sys::gsHas(M, "left-handed")) l += std::string(" mouse.left=") + b(sys::gsBool(M, "left-handed"));
    if (sys::gsHas(M, "accel-profile")) l += " mouse.accel=" + sys::gsString(M, "accel-profile", "default");
    l += std::string(" gesture.mission=") + b(settings_.flag("gesture.mission"));
    l += std::string(" gesture.apps=") + b(settings_.flag("gesture.apps"));
    l += std::string(" gesture.launchpad=") + b(settings_.flag("gesture.launchpad"));
    compositorCtl(l);
    if (sys::gsHas(M, "double-click")) {
        int dc = std::clamp(sys::gsInt(M, "double-click", 400), 100, 1000);
        compositorCtl("double-click " + std::to_string(dc));
    }
}

void Shell::sendWindowPrefs() {
    std::string act = sys::gsString("org.gnome.desktop.wm.preferences", "action-double-click-titlebar", "minimize");
    compositorCtl("titlebar-dbl " + act);
}

// velocity-compositor's backdrop blur (behind sidebars, menus) as the chosen glass wants it
void Shell::sendGlassBlur() {
    char l[48];
    snprintf(l, sizeof l, "blur-scale %.2f", glassBlurScale(settings_));
    compositorCtl(l);
}

void Shell::followAppearance() {
    const char* I = "org.gnome.desktop.interface";
    if (!getenv("VELOCITY_APPEARANCE")) {
        Settings saved;   // the file as it is now: System Settings may have just written the choice
        saved.load();
        int a = appearance(saved);
        std::string cs = sys::gsString(I, "color-scheme", "prefer-dark"), want = colorSchemeFor(a);
        if (cs != want) {
            bool mine = cs == "default" || (a == AppearAuto && (autoWrote_.empty() || cs == autoWrote_));
            if (mine) {   // Auto's hour came round (or "default"): every app is told through color-scheme
                sys::gsSetString(I, "color-scheme", want);
            } else {      // set elsewhere (gsettings, another desktop's switch): that is the choice now
                settings_.setStr("appearance", cs == "prefer-dark" ? "dark" : "light");
                settings_.save();
                for (auto& c : clients_) c.conn->send({"settings"});
            }
        }
        // what Auto holds now ("" once the choice is light or dark)
        autoWrote_ = a == AppearAuto && sys::gsString(I, "color-scheme") == want ? want : "";
    }
    bool d = wantDark();
    if (d == isDark()) return;
    // the old look fades out over the new (themeFade); the wallpaper stays as it is
    if (views_[PBar].r || views_[POverlay].r) {
        themeFadeT0_ = now();
        for (int p = single_ ? PWall : PBar; p < PCount; p++)
            if (views_[p].r && views_[p].surf) views_[p].r->keepFrame();
        for (auto& w : screenWalls_)
            if (w->bar.r) w->bar.r->keepFrame();
    }
    setDark(d);
    applyGlass(settings_);
    if (!single_) sendAppearance();
    redrawAll();
}

void Shell::sendAppearance() {
    compositorCtl(isDark() ? "appearance dark" : "appearance light");
    // GTK 3 / 4 apps (the session set them up: VELOCITYOS_GTK_THEME): the Velocity OS theme, light or
    // dark. GTK reads gtk-theme again at once; libadwaita, Qt and browsers follow color-scheme.
    if (const char* t = getenv("VELOCITYOS_GTK_THEME"); t && *t) {
        std::string want = std::string(t) + (isDark() ? "-dark" : "");
        if (sys::gsString("org.gnome.desktop.interface", "gtk-theme") != want)
            sys::gsSetString("org.gnome.desktop.interface", "gtk-theme", want);
    }
}

bool Shell::themeFade(gfx::Renderer& r) {
    if (themeFadeT0_ < 0 || !r.hasKeptFrame()) return false;
    float k = motion::clamp01((now() - themeFadeT0_) / (0.45f * motion::slow()));
    if (k >= 1) {
        r.dropKeptFrame();
        return false;
    }
    r.drawKeptFrame(1 - motion::easeInOut(k));
    return true;
}

void Shell::settingsChanged(Client* from) {
    float oldTile = settings_.num("dock.size");
    float oldMag = settings_.num("dock.magnify.size");
    int oldHideMode = dockHideMode();
    settings_.load();
    applyGlass(settings_);
    if (fonts::useHere(fonts::load(settings_))) ts_.reloadFonts();
    i18n::reload();
    if (!single_) {
        sendPointerPrefs();   // (the gestures' switches)
        sendWindowPrefs();
        sendGlassBlur();
    }
    for (auto& c : clients_)
        if (&c != from) c.conn->send({"settings"});
    int newHideMode = dockHideMode();
    if ((settings_.num("dock.size") != oldTile || settings_.num("dock.magnify.size") != oldMag ||
         newHideMode != oldHideMode) && !single_ && views_[PDock].surf) {
        views_[PDock].surf->setExclusiveZone(dockExclusive());
        // big enough for the glide from the size drawn now to the new one; back to its size after it
        float drawn = dockTile_ > 0 ? dockTile_ : oldTile;
        float h = std::max(dockSurfaceHFor(drawn), dockSurfaceH());
        dockSurfaceBig_ = h > dockSurfaceH() + 0.5f;
        views_[PDock].surf->setLayerSize(0, (int)std::ceil(h));
    }
    if (newHideMode != oldHideMode) {
        dockTouched_ = false;
        smartProbeAt_ = -10;
        if (newHideMode == DockHideNever) dockHide_ = dockHideTarget_ = 0;
        else {
            dockHide_ = 0;
            dockHideTarget_ = 0;
            dockLastInside_ = now();
        }
    }
    redrawAll();
}

// ================================================================ input
void Shell::surfaceInput(Part p, platform::InputEvent e) {
    const uint32_t screen = p == POverlay ? overlayScreen_ : 0;
    if (e.type == platform::EventType::Leave) {
        if (p == pointerPart_ && screen == pointerScreen_) {
            mx_ = my_ = -1;
            mouseInDock_ = false;
            hover_.clear();
            if (!dockPressHit_.empty()) {
                if (dockDragging_) saveDockOrder();
                dockPressHit_.clear();
                dockDragging_ = false;
                dockDragPin_ = -1;
            }
            redrawAll();
        }
        return;
    }
    pointerPart_ = p;
    if (e.type != platform::EventType::Key) pointerScreen_ = screen;
    if (e.type == platform::EventType::Button && e.pressed && p != POverlay) setActiveScreen(0);
    if (e.type != platform::EventType::Key) {
        e.x += views_[p].rect.x;
        e.y += views_[p].rect.y;
    }
    std::optional<OnScreen> on;
    if (screen && views_[p].surf) on.emplace(this, (float)views_[p].surf->width(), (float)views_[p].surf->height());
    onInput(e);
}

void Shell::onInput(const platform::InputEvent& e) {
    using platform::EventType;
    switch (e.type) {
    case EventType::Leave:
        mx_ = my_ = -1;
        mouseInDock_ = false;
        hover_.clear();
        break;

    case EventType::Motion: {
        mx_ = e.x;
        my_ = e.y;
        if (ccDrag_ >= 0) {
            setSlider(ccDrag_, mx_);
            break;
        }
        const bool autoHide = dockCanHide();
        if (autoHide && my_ >= H_ - 8 && menuOpen_ < 0 && dockMenuFor_.empty()) dockHideTarget_ = 0;

        // drag a divider up or down: the Dock grows or shrinks with it
        if (dockPressHit_.rfind("dock:sep", 0) == 0) {
            if (!dockResizing_ && std::fabs(e.y - dockPressY_) > 3) {
                dockResizing_ = true;
                dockResizeFrom_ = settings_.num("dock.size");
            }
            if (dockResizing_) dockResizeTo(dockResizeFrom_ + (dockPressY_ - e.y) * 0.8f);
            break;
        }
        // drag a pinned icon sideways to reorder the Dock (the order is kept)
        if (!dockPressHit_.empty() && dockPressHit_.size() > 5 && isdigit((unsigned char)dockPressHit_[5])) {
            if (!dockDragging_ && (std::fabs(e.x - dockPressX_) > 6 || std::fabs(e.y - dockPressY_) > 6)) {
                int pin = std::stoi(dockPressHit_.substr(5));
                if (pin >= 0 && pin < (int)dock_.size() && !dock_[pin].appId.empty() &&
                    strcmp(dock_[pin].file, "Launchpad") != 0) {
                    dockDragging_ = true;
                    dockDragPin_ = pin;
                    dockMenuFor_.clear();
                    hover_.clear();
                }
            }
            if (dockDragging_) {
                int best = -1;
                float bd = 1e9f;
                for (size_t i = 0; i < dockPinRects_.size(); i++) {
                    const Rect& r = dockPinRects_[i];
                    if (r.w <= 0) continue;
                    float d = std::fabs(mx_ - r.cx());
                    if (d < bd) { bd = d; best = (int)i; }
                }
                if (best >= 0 && best != dockDragPin_) {
                    moveDockPin(dockDragPin_, best);
                    dockDragPin_ = best;
                }
                mouseInDock_ = true;
                dockHoverX_ = mx_;
                dockLastInside_ = now();
                redrawAll();
                break;
            }
        }

        Rect zone = dockRect_;
        if (autoHide && dockHide_ > 0.5f) {
            zone = {0, H_ - 6, W_, 6};   // the hot edge that brings a hidden Dock back
        } else {
            float mag = std::clamp(settings_.num("dock.magnify.size"), 1.15f, 2.2f);
            float lift = mouseInDock_ ? dockTile() * std::max(0.75f, mag - 0.85f) : 0.f;   // = the input region's
            zone.y -= lift;
            zone.h += lift;
        }
        bool inDock = zone.contains(mx_, my_) && menuOpen_ < 0 && dockMenuFor_.empty();
        if (autoHide && my_ >= H_ - 8 && menuOpen_ < 0 && dockMenuFor_.empty()) inDock = true;
        if (inDock != mouseInDock_ || inDock) {
            mouseInDock_ = inDock;
            dockHoverX_ = mx_;
            if (inDock) dockLastInside_ = now();
        }
        std::string h = hitAt(mx_, my_);
        if (menuOpen_ >= 0 && h.rfind("menubar:", 0) == 0) {
            menuOpen_ = std::stoi(h.substr(8));
            setActiveScreen(pointerScreen_);   // onto another screen's menu bar: the menu follows
        }
        hover_ = h;
        updateWindowPicker();
        break;
    }

    case EventType::Button: {
        if (e.button == BTN_RIGHT && e.pressed) {
            std::string h = hitAt(e.x, e.y);
            menuOpen_ = -1;
            ccOpen_ = false;
            closeDownloads();
            wpFor_.clear();
            if (alert_.open || mcOpen_) break;
            ncOpen_ = false;
            if (spOpen_ && h == "sp:bar") {
                openFieldMenu(spQuery_, spAll_, e.x, e.y, [this] { spSel_ = 0; spScroll_ = 0; });
                break;
            }
            if (lpOpen_ && h == "lp:field") {
                openFieldMenu(lpQuery_, lpAll_, e.x, e.y, [this] { lpSel_ = 0; lpScroll_ = 0; });
                break;
            }
            if (lpOpen_ && h.rfind("dock:", 0) != 0) break;
            if (h.rfind("dock:", 0) == 0) openDockMenu(h);
            else if (h.empty() || h == "dockmenu:bg") openDesktopMenu(e.x, e.y);
            else dockMenuFor_.clear();
            break;
        }
        if (e.button != BTN_LEFT) break;
        if (!e.pressed) {
            if (!dockPressHit_.empty()) {
                if (dockResizing_) {   // the new size, kept and told to the apps (Settings' slider follows)
                    dockResizing_ = false;
                    settings_.save();
                    settingsChanged(nullptr);
                    if (!single_ && views_[PDock].surf) {
                        dockSurfaceBig_ = false;
                        views_[PDock].surf->setExclusiveZone(dockExclusive());
                        views_[PDock].surf->setLayerSize(0, (int)std::ceil(dockSurfaceH()));
                    }
                } else if (dockPressHit_.rfind("dock:sep", 0) == 0) {
                    // a click on a divider does nothing
                } else if (dockDragging_) {
                    saveDockOrder();
                } else if (hitAt(e.x, e.y) == dockPressHit_) {
                    dockClick(dockPressHit_);   // opens on mouse-up, which lets drag reorder work
                }
                dockPressHit_.clear();
                dockDragging_ = false;
                dockDragPin_ = -1;
                redrawAll();
            }
            if (ccDrag_ >= 0) {
                settings_.save();
                settingsChanged(nullptr);
            }
            ccDrag_ = -1;
            break;
        }
        std::string h = hitAt(e.x, e.y);
        float t = now();
        lastClickId_ = h;
        lastClickTime_ = t;

        // a click on the bottom hot edge only reveals an auto-hidden Dock
        if (dockCanHide() && dockHide_ > 0.5f && e.y >= H_ - 8) {
            dockHideTarget_ = 0;
            mouseInDock_ = true;
            dockLastInside_ = t;
            redrawAll();
            break;
        }

        if (auth_.open) {   // modal
            authClick(h);
            break;
        }
        if (share_.open) {   // modal
            shareClick(h);
            break;
        }
        if (!asks_.empty()) {   // modal
            accessClick(h);
            break;
        }
        if (alert_.open) {   // modal
            alertClick(h);
            break;
        }
        if (dlOpen_) {
            downloadsClick(h);
            break;
        }
        if (h.rfind("winpick:", 0) == 0) {
            size_t i = h == "winpick:bg" ? SIZE_MAX : std::stoul(h.substr(8));
            if (i < wpWins_.size()) {
                auto fn = wpWins_[i].pick;
                wpFor_.clear();
                if (fn) fn();
            }
            break;
        }
        wpFor_.clear();
        wpCandidate_.clear();
        if (!dockMenuFor_.empty()) {
            if (h.rfind("dockmenu:", 0) == 0 && h != "dockmenu:bg") {
                size_t i = std::stoul(h.substr(9));
                auto fn = i < dockMenuFns_.size() ? dockMenuFns_[i] : nullptr;
                bool keep = i < dockMenu_.size() && dockMenu_[i].keepOpen;
                std::string menu = dockMenuFor_;
                if (!keep) dockMenuFor_.clear();
                if (fn) fn();
                if (keep && dockMenuFor_ == menu && menu.rfind("status:", 0) == 0) openStatusMenu(menu);   // shows it working
            } else if (h != "dockmenu:bg") {
                // another status item switches menus
                bool other = h.rfind("status:", 0) == 0 && h != dockMenuFor_;
                dockMenuFor_.clear();
                if (other) statusClick(h);
            }
            break;
        }
        if (mcOpen_) {
            missionClick(h);
            break;
        }
        if (ncOpen_ && h.rfind("nc:", 0) != 0) {
            ncOpen_ = false;
            if (h.rfind("status:", 0) == 0 && h != "status:clock") statusClick(h);
            break;
        }
        if (h == "nc:clear") {
            ncLeave([](const Note&) { return true; });
            history_.clear();
            ncMore_.clear();
            ncGroupsOpen_.clear();
            break;
        }
        if (h.rfind("note:", 0) == 0 || h.rfind("nc:x:", 0) == 0 || h.rfind("nc:more:", 0) == 0 ||
            h.rfind("nc:grp:", 0) == 0 || h.rfind("nc:less:", 0) == 0 || h.rfind("nc:gx:", 0) == 0) {
            noteClick(h);
            break;
        }
        if (h == "note") {   // the banner: what it is about (the app, the picture)
            openNote(bannerNote_);
            noteTime_ = -10;
            break;
        }
        if (h.rfind("nc:card:", 0) == 0) {   // a card in Notification Center: the same, and the panel goes
            uint64_t id = strtoull(h.c_str() + 8, nullptr, 10);
            if (id) {
                ncOpen_ = false;
                openNote(id);
            }
            break;
        }
        if (h.rfind("nc:", 0) == 0) break;
        if (lpOpen_ && h.rfind("dock:", 0) != 0) {
            launchpadClick(h);
            break;
        }
        if (spOpen_) {
            if (h.rfind("sp:", 0) == 0) {
                spotlightClick(h);
                break;
            }
            closeSpotlight();   // a click elsewhere (the menu bar, the Dock) closes it and goes through
        }
        if (cbOpen_) {
            if (h.rfind("cb:", 0) == 0) {
                clipboardClick(h);
                break;
            }
            closeClipboard();   // a click elsewhere closes it and goes through
        }
        if (ccOpen_ && h.rfind("cc", 0) != 0 && h != "status:control") {
            ccOpen_ = false;
            break;
        }
        if (h.rfind("cc:", 0) == 0) {
            if (h.rfind("cc:slider:", 0) == 0) {
                ccDrag_ = h.back() - '0';
                setSlider(ccDrag_, e.x);
            } else {
                ccToggle(h.substr(3));
            }
            break;
        }
        if (menuOpen_ >= 0) {
            if (h.rfind("menuitem:", 0) == 0) {
                int i = std::stoi(h.substr(9));
                int menu = menuOpen_;
                const auto items = menu == 0 ? sphereMenu() : openMenus_[menu - 1].items;
                menuOpen_ = -1;
                if (i >= 0 && i < (int)items.size()) menuAction(menu, items[i]);
            } else if (h.rfind("menubar:", 0) == 0) {
                int i = std::stoi(h.substr(8));
                menuOpen_ = i == menuOpen_ ? -1 : i;
            } else if (h != "menuitem:bg") {
                menuOpen_ = -1;
            }
            break;
        }
        if (h.rfind("menubar:", 0) == 0) {
            // snapshot the menus (and their owner) for as long as the menu is open: the owner of the
            // clicked screen's bar; its window in front there comes forward (when it isn't focused)
            BarOwner o = barOwner(activeScreen_);
            Client* c = o.c;
            const platform::ForeignToplevel* ft = c ? nullptr : o.ft;
            if (o.window) dpy_.toplevelActivate(o.window);
            if (c) openMenus_ = c->menus;
            else if (ft) openMenus_ = appMenus_.build(dpy_, *ft, foreignFns_);
            else openMenus_ = desktopMenus();
            menuClientFd_ = c ? c->fd : ft ? -2 : -1;   // -2: another app's (foreignFns_)
            menuOpen_ = std::stoi(h.substr(8));
        } else if (h.rfind("dock:", 0) == 0) {
            dockPressHit_ = h;
            dockPressX_ = e.x;
            dockPressY_ = e.y;
            dockDragging_ = false;
            dockDragPin_ = -1;
            redrawAll();
        } else if (h.rfind("status:", 0) == 0) {
            statusClick(h);
        }
        break;
    }

    case EventType::Scroll:
        if (cbOpen_) clipboardScroll(e.scroll);
        else if (spOpen_) spotlightScroll(e.scroll);
        else if (lpOpen_) launchpadScroll(e.scroll);
        break;

    case EventType::Key: {
        if (!e.pressed) return;
        if (auth_.open) {
            authKey(e);
            break;
        }
        if (share_.open) {
            shareKey(e);
            break;
        }
        if (!asks_.empty()) {
            accessKey(e);
            break;
        }
        if (alert_.open) {
            if (e.keysym == XKB_KEY_Escape) alertClick("alert:cancel");
            else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) alertClick("alert:ok");
            break;
        }
        if (e.keysym == XKB_KEY_F3 || (e.ctrl && e.keysym == XKB_KEY_Up)) {   // Mission Control
            if (mcOpen_) closeMissionControl();
            else openMissionControl();
            break;
        }
        if (mcOpen_) {
            if (e.keysym == XKB_KEY_Escape) closeMissionControl();
            break;
        }
        if (cbOpen_ && menuOpen_ < 0 && dockMenuFor_.empty()) {
            clipboardKey(e);
            break;
        }
        if (spOpen_ && menuOpen_ < 0 && dockMenuFor_.empty()) {
            spotlightKey(e);
            break;
        }
        if (lpOpen_ && menuOpen_ < 0 && dockMenuFor_.empty()) {
            launchpadKey(e);
            break;
        }
        if (e.keysym == XKB_KEY_Escape) {
            menuOpen_ = -1;
            closeDownloads();
            wpFor_.clear();
            dockMenuFor_.clear();
            ccOpen_ = false;
            ncOpen_ = false;
        } else if ((e.ctrl || e.super) && (e.keysym == XKB_KEY_q || e.keysym == XKB_KEY_Q) && single_) {
            dpy_.quit();
            return;
        }
        break;
    }
    }
    redrawAll();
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
        return o ? o->name + "@" + std::to_string(o->x) + "," + std::to_string(o->y) + ":" + std::to_string(o->lw) + "x" +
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
            fprintf(stderr, "[shell] screen %s: wallpaper %s\n", sw.name.c_str(), paths[i].empty() ? "procedural Golden Hour" : paths[i].c_str());
        sw.path = paths[i];
        sw.r->setWallpaperImage(sw.path);
        applyWallFit(*sw.r, info(sw.global));
        sw.surf->requestRedraw();
    }
    redrawAll();
    if (View& wv = views_[PWall]; wv.surf) wv.surf->requestRedraw();
}

bool Shell::doNotDisturb() const {
    return settings_.flag("focus") || !sys::gsBool("org.gnome.desktop.notifications", "show-banners", true);
}

// Control Center switches act on the machine (NetworkManager, BlueZ,
// GSettings); settings.conf keeps a copy for machines without them.
void Shell::ccToggle(const std::string& what) {
    if (what == "wifi" && sys::wifi().present) {
        sys::setWifiEnabled(!sys::wifi().enabled);
    } else if (what == "bluetooth" && sys::bluetooth().present) {
        sys::setBluetoothPowered(!sys::bluetooth().powered);
    } else if (what == "focus") {
        bool on = !doNotDisturb();
        sys::gsSetBool("org.gnome.desktop.notifications", "show-banners", !on);
        settings_.setFlag("focus", on);
        settings_.save();
    } else if (what == "dark") {
        // Dark Mode: on or off for good (Auto ends here; Settings > Appearance brings it back)
        setAppearance(settings_, isDark() ? AppearLight : AppearDark);
        settings_.save();
        settingsChanged(nullptr);   // the apps see the new choice (and follow color-scheme)
        followAppearance();         // now, not at the next poll
    } else if (what == "airplane") {   // on: Wi-Fi and Bluetooth off; off: Wi-Fi back on
        bool wifi = sys::wifi().present ? sys::wifi().enabled : settings_.flag("wifi");
        bool bt = sys::bluetooth().present ? sys::bluetooth().powered : settings_.flag("bluetooth");
        if (wifi || bt) {
            if (sys::wifi().present) sys::setWifiEnabled(false); else settings_.setFlag("wifi", false);
            if (sys::bluetooth().present) sys::setBluetoothPowered(false); else settings_.setFlag("bluetooth", false);
        } else if (sys::wifi().present) sys::setWifiEnabled(true);
        else settings_.setFlag("wifi", true);
        settings_.save();
    } else if (what == "prev" || what == "play" || what == "next") {
        mediaControl(what == "play" ? "PlayPause" : what == "prev" ? "Previous" : "Next");
        ccMedia_.checkAt = now() + 0.35f;
        animating_ = true;
        return;
    } else if (what == "audio") {   // the Sound detail
        sys::refreshAudio();
        ccDetail_ = "sound";
        redrawAll();
        return;
    } else if (what == "back") {
        ccDetail_.clear();
        redrawAll();
        return;
    } else if (what.rfind("out:", 0) == 0) {
        size_t i = (size_t)atoi(what.c_str() + 4);
        if (i < ccOutFns_.size()) {
            auto fn = ccOutFns_[i];
            fn();
        }
        redrawAll();
        return;
    } else if (what.rfind("in:", 0) == 0) {
        size_t i = (size_t)atoi(what.c_str() + 3);
        if (i < ccInFns_.size()) {
            auto fn = ccInFns_[i];
            fn();
        }
        redrawAll();
        return;
    } else if (what == "soundsettings") {
        ccOpen_ = false;
        ccDetail_.clear();
        startApp("settings", "sound");
        return;
    } else if (what == "mirror" || what == "settings") {
        ccOpen_ = false;
        // screen mirroring: velocity-compositor's screen-mode chooser (Super+P), else Settings > Displays
        if (what == "mirror" && compositorCtl("screen-mode")) {
            redrawAll();
            return;
        }
        startApp("settings", what == "mirror" ? "displays" : "");
        return;
    } else if (what == "shot") {   // once Control Center has gone
        ccOpen_ = false;
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        std::string dir = n > 0 ? std::string(exe, n) : std::string();
        dir = dir.substr(0, dir.rfind('/'));
        spawnDetached({"sh", "-c", "sleep 0.4; exec \"$0\"", dir + "/velocity-screenshot"});
        redrawAll();
        return;
    } else if (what == "lineup") {
        compositorCtl(lineupIsOn() ? "lineup off" : "lineup on");
        lineupWant_ = !lineupIsOn();   // the compositor writes its file in a moment: shown as asked till then
        lineupWantAt_ = motion::now();
        redrawAll();
        return;
    } else if (what == "lowpower") {
        const sys::Power& p = sys::power();
        if (std::find(p.profiles.begin(), p.profiles.end(), "power-saver") != p.profiles.end())
            sys::setPowerProfile(p.profile == "power-saver" ? "balanced" : "power-saver");
        sys::refreshPower();
    } else if (what == "input") {
        if (inputLayouts_.size() >= 2) setInputLayout((inputLayout_ + 1) % (int)inputLayouts_.size());
        return;
    } else if (what == "vpn") {   // off if one is up; else the last one used (or the first)
        const auto& vs = sys::vpns();
        bool any = false;
        for (auto& v : vs)
            if (v.active || v.connecting) {
                any = true;
                vpnSwitch(v.path, false);
            }
        if (!any && !vs.empty()) {
            std::string pick = vs.front().path;
            for (auto& v : vs)
                if (v.path == settings_.str("vpn.last")) pick = v.path;
            vpnSwitch(pick, true);
        }
        redrawAll();
        return;
    } else {
        settings_.toggle(what);
        settings_.save();
    }
    sys::refreshStatus();
    settingsChanged(nullptr);
    redrawAll();
}

bool Shell::readBattery() {
    batReadAt_ = now();
    int p = sysinfo::batteryPercent();
    bool c = p >= 0 && sysinfo::batteryCharging();
    bool s = sys::power().profile == "power-saver";   // Low Power Mode turned on or off elsewhere: the charge's colour
    if (p == batPct_ && c == batChg_ && s == batSaver_) return false;
    if (batPct_ >= 0 && c != batChg_) (c ? batPlugAt_ : batUnplugAt_) = now();   // (not on the first read)
    batPct_ = p;
    batChg_ = c;
    batSaver_ = s;
    return true;
}

void Shell::tick() {
    sys::pump();
    if (clips_.poll() && (cbOpen_ || spOpen_)) redrawAll();   // something new on the clipboard
    // the battery: at once when a charger comes or goes (the kernel's event; the battery's own state
    // follows a moment later: read again after a second), else every 5 s
    if (sysinfo::powerEvent()) {
        if (readBattery()) redrawAll();
        batReadAt_ = now() - 4;
    } else if (now() - batReadAt_ > 5 && readBattery()) {
        redrawAll();
    }
    if (recording_ && (int)(now() - recordingAt_) != recordingShown_) {   // the recording's time, each second
        recordingShown_ = (int)(now() - recordingAt_);
        redrawAll();
    }
    if (ccOpen_ && now() >= mediaPollAt_) {   // Now Playing follows the players while Control Center is open
        mediaPollAt_ = now() + 1;
        if (refreshMedia()) redrawAll();
    }
    // a screen turned off: the compositor closed its wallpaper
    if (std::any_of(screenWalls_.begin(), screenWalls_.end(), [](auto& w) { return w->surf->closed(); })) syncScreens();
    if (appMenus_.poll()) redrawAll();
    if (tray_.changed()) redrawAll();
    // the Wi-Fi menu while it looks for networks: the list as it fills, the spinner until it is done
    if (dockMenuFor_ == "status:wifi" && now() - wifiMenuPoll_ > 0.8f) {
        wifiMenuPoll_ = now();
        bool scanning = sys::wifiScanning();
        if (scanning || wifiMenuScanning_) {
            sys::refreshNetwork();
            openStatusMenu("status:wifi");
            redrawAll();
        }
        wifiMenuScanning_ = scanning;
    }
    if (static const bool dumpMenus = getenv("VELOCITY_DUMP_MENUS"); dumpMenus) {   // tests: print the menu bar's menus
        std::string all;
        for (auto& m : menus()) {
            all += "  [" + m.title + "]";
            for (auto& e : m.items)
                all += e.separator ? std::string(" |") : " " + std::string(e.header ? "#" : "") + e.label + (e.disabled ? "(-)" : "") + (e.checked ? "(v)" : "") + (e.shortcut.empty() ? "" : "[" + e.shortcut + "]");
            all += "\n";
        }
        static std::string last;
        if (all != last) { fprintf(stderr, "[menus]\n%s", all.c_str()); last = all; }
    }
    if (share_.open && !share_.thumbReady && shareThumbDone_ && shareThumbDone_->load()) {
        share_.thumbReady = true;
        redrawAll();
    }
    checkSharing();
    if (!screenCastChecked_ && now() > 5) {   // screen sharing can't work without the portal backend
        screenCastChecked_ = true;
        const char *desk = getenv("XDG_CURRENT_DESKTOP"), *test = getenv("VELOCITY_TEST");   // headless tests set it
        if (!(test && *test) && desk && !strncmp(desk, "Velocity OS", 8))
            if (std::string why = screenCastProblem(); !why.empty()) notify(tr("Screen Sharing Isn't Set Up"), why, 101, "");
    }
    if (!audioRestored_ && now() > 2) {   // the output / input picked last time, if the server lost them
        audioRestored_ = true;
        std::string pcm = settings_.str("sound.output"), mic = settings_.str("sound.input");
        if (!pcm.empty() || !mic.empty()) sys::refreshAudio();
        if (!pcm.empty()) sys::restoreAlsaOutput(pcm);
        if (!mic.empty()) sys::restoreAlsaInput(mic);   // and the microphone (Settings › Sound › Audio Input)
    }
    if (now() > 8 && now() - fwChecked_ > 3) {   // an app started accepting connections (access.cpp)
        fwChecked_ = now();
        checkFirewall();
    }
    if (now() - layoutChecked_ > 0.1f) {   // Super+Space switched the keyboard layout
        layoutChecked_ = now();
        refreshInputLayouts();
        refreshDesktops();
    }
    // Wi-Fi / Bluetooth / volume changed elsewhere: asked over D-Bus, which takes a few ms of this
    // thread, so not while something moves (unless that goes on and on)
    bool moving = false;
    for (auto& v : views_) moving |= v.surf && v.animated;
    bool waiting = wifiBusy();   // joining a network: looked at every second, moving or not
    if ((now() - statusChecked_ > 3 && (!moving || now() - statusChecked_ > 10)) || (waiting && now() - statusChecked_ > 1)) {
        statusChecked_ = now();
        sys::Wifi w0 = sys::wifi();
        bool bt0 = sys::bluetooth().powered;
        float v0 = sys::audio().volume;
        bool m0 = sys::audio().muted;
        sys::refreshStatus();
        checkWifiJoin();
        checkBattery();
        checkVpns();
        if (w0.enabled != sys::wifi().enabled || w0.current != sys::wifi().current || bt0 != sys::bluetooth().powered ||
            v0 != sys::audio().volume || m0 != sys::audio().muted)
            redrawAll();
    }
    if (!wallpaperFixed_ && now() - wallpaperChecked_ > 2) {
        wallpaperChecked_ = now();
        refreshWallpaper(false);
    }
    if (now() - appearanceChecked_ > 1) {   // Dark Mode switched (Settings, elsewhere), Auto's hour
        appearanceChecked_ = now();
        followAppearance();
    }
    time_t t = time(nullptr);
    tm lt{};
    localtime_r(&t, &lt);
    // the desktop's clock options (System Settings > Control Center > Clock); the names and the
    // order of day and month follow the language (made again every tick: a language switch shows)
    const char* I = "org.gnome.desktop.interface";
    bool weekday = sys::gsBool(I, "clock-show-weekday", true), date = sys::gsBool(I, "clock-show-date", true);
    std::string fmt = weekday && date ? tr("%a %b %-d") + "  " : date ? tr("%b %-d") + "  " : weekday ? "%a " : "";
    bool h12 = sys::gsString(I, "clock-format", "24h") == "12h", sec = sys::gsBool(I, "clock-show-seconds", false);
    fmt += h12 ? (sec ? "%-I:%M:%S %p" : "%-I:%M %p") : (sec ? "%H:%M:%S" : "%H:%M");
    std::string clock = i18n::strftime(fmt, lt);
    if (clockText_ != clock) {
        clockText_ = clock;
        if (View& v = views_[single_ ? PWall : PBar]; v.surf) v.surf->requestRedraw();
    }
    if (now() - trashChecked_ > 3) {
        trashChecked_ = now();
        std::error_code ec;
        fs::directory_iterator it(sysinfo::homeDir() + "/.local/share/Trash/files", ec);
        bool full = !ec && it != fs::directory_iterator();
        if (full != trashFull_) {
            trashFull_ = full;
            redrawAll();
        }
    }
    if (spOpen_) {   // Spotlight's caret blinks
        bool on = std::fmod(now() - spCaretT0_, 1.06f) < 0.53f;
        if (on != spCaretOn_) {
            spCaretOn_ = on;
            if (View& v = views_[single_ ? PWall : POverlay]; v.surf) v.surf->requestRedraw();
        }
    }
    if (lpOpen_) {   // the search field's caret blinks
        bool on = std::fmod(now() - lpCaretT0_, 1.06f) < 0.53f;
        if (on != lpCaretOn_) {
            lpCaretOn_ = on;
            if (View& v = views_[single_ ? PWall : POverlay]; v.surf) v.surf->requestRedraw();
        }
    }
    // auto-hide & Smart Hide ("When a window touches it")
    const int hideMode = dockHideMode();
    if (hideMode == DockHideSmart) probeDockTouch();
    else dockTouched_ = false;

    if (hideMode != DockHideNever) {
        bool keep = mouseInDock_ || dockDragging_ || menuOpen_ >= 0 || !dockMenuFor_.empty() || ccOpen_ ||
                    ncOpen_ || lpOpen_ || mcOpen_ || spOpen_ || cbOpen_ || alert_.open || auth_.open || share_.open;
        if (keep) dockLastInside_ = now();
        bool wantHide = (hideMode == DockHideAuto) || (hideMode == DockHideSmart && dockTouched_);
        float target = (!wantHide || keep || now() - dockLastInside_ < 0.45f) ? 0.f : 1.f;
        if (target != dockHideTarget_) {
            dockHideTarget_ = target;
            redrawAll();
        }
    } else if (dockHideTarget_ != 0) {
        dockHideTarget_ = 0;
        redrawAll();
    }
    updateOverlay();
}

void Shell::probeDockTouch() {
    bool hasVisible = false;
    bool hasMaximized = false;
    if (dpy_.hasForeignToplevels()) {
        for (const auto& t : dpy_.toplevels()) {
            if (t.minimized) continue;
            hasVisible = true;
            if (t.maximized || t.fullscreen) hasMaximized = true;
        }
    } else {
        hasVisible = !clients_.empty();
    }
    if (!hasVisible) {
        if (dockTouched_) { dockTouched_ = false; redrawAll(); }
        return;
    }
    if (hasMaximized) {
        if (!dockTouched_) { dockTouched_ = true; redrawAll(); }
        return;
    }
    // Floating windows: probe the 1px strip just above the Dock's top edge against the wallpaper
    if (single_ || !dpy_.hasScreencopy() || wallBand_.empty() || dockSmartW_ <= 0) return;
    if (mouseInDock_ || dockDragging_ || menuOpen_ >= 0 || !dockMenuFor_.empty() || ccOpen_ ||
        ncOpen_ || lpOpen_ || mcOpen_ || spOpen_ || cbOpen_ || alert_.open || auth_.open || share_.open) return;
    if (dockHide_ > 0.02f && dockHide_ < 0.98f) return;
    for (const auto& kv : dockAnim_)
        if (kv.second.bounce >= 0 || kv.second.scale > 1.03f) return;
    float t = now();
    if (t - smartProbeAt_ < 0.22f) return;
    smartProbeAt_ = t;

    const float tile = dockTile();
    const float barH = tile * (1 + 2 * kDockPad);
    const float margin = kDockMargin * tile;
    const int scale = views_[PWall].surf ? views_[PWall].surf->scale() : 1;
    const int probeY = std::clamp((int)std::floor(H_ - margin - barH - 2), 0, (int)H_ - 1);
    const int probeX = std::clamp((int)std::floor(dockSmartX_), 0, (int)W_ - 1);
    const int probeW = std::clamp((int)std::ceil(dockSmartW_), 1, (int)W_ - probeX);
    const int px = probeX * scale;
    const int py = probeY * scale;
    const bool hidden = dockHide_ > 0.5f;

    dpy_.captureRow(probeX, probeY, probeW, [this, px, py, hidden](int cw, const unsigned char* rgb) {
        if (!rgb || cw <= 0 || wallBand_.empty() || wallBandW_ <= 0) return;
        int row = py - wallBandPy0_;
        if (row < 0 || row >= wallBandH_) return;
        const unsigned char* wrow = &wallBand_[(size_t)row * wallBandW_ * 4];
        const float sMin = hidden ? 0.95f : 0.78f;
        const float sMax = 1.04f;
        const float thresh = hidden ? 16.f : 22.f;
        int diffCount = 0;
        for (int i = 0; i < cw; i++) {
            int wx = px + i;
            if (wx < 0 || wx >= wallBandW_) continue;
            float cr = rgb[i * 3], cg = rgb[i * 3 + 1], cb = rgb[i * 3 + 2];
            float wr = wrow[wx * 4], wg = wrow[wx * 4 + 1], wb = wrow[wx * 4 + 2];
            float dotCW = cr * wr + cg * wg + cb * wb;
            float dotWW = wr * wr + wg * wg + wb * wb;
            float s = dotWW > 16.f ? std::clamp(dotCW / dotWW, sMin, sMax) : 1.f;
            float d = std::max({std::fabs(cr - s * wr), std::fabs(cg - s * wg), std::fabs(cb - s * wb)});
            if (d > thresh) diffCount++;
        }
        bool touched = diffCount >= 16;
        if (touched != dockTouched_) {
            dockTouched_ = touched;
            redrawAll();
        }
    });
}

void Shell::loadScript(const std::string& script) {
    for (int i = 0; i < 2; i++) script_.push_back({platform::EventType::Key});
    size_t pos = 0;
    while (pos < script.size()) {
        size_t end = script.find(';', pos);
        if (end == std::string::npos) end = script.size();
        std::string cmd = script.substr(pos, end - pos);
        pos = end + 1;
        char verb[16] = {0};
        float x = 0, y = 0;
        if (sscanf(cmd.c_str(), " %15s %f %f", verb, &x, &y) < 1) continue;
        std::string v = verb;
        if (v == "move" || v == "click" || v == "dblclick" || v == "rclick") {
            script_.push_back({platform::EventType::Motion, x, y});
            int clicks = v == "dblclick" ? 2 : v == "move" ? 0 : 1;
            for (int c = 0; c < clicks; c++) {
                platform::InputEvent b{platform::EventType::Button, x, y};
                b.button = v == "rclick" ? BTN_RIGHT : BTN_LEFT;
                b.pressed = true;
                script_.push_back(b);
                b.pressed = false;
                script_.push_back(b);
            }
        } else if (v == "press" || v == "release") {
            // hold / let go of the left button, so a script can drag the Dock
            script_.push_back({platform::EventType::Motion, x, y});
            platform::InputEvent b{platform::EventType::Button, x, y};
            b.button = BTN_LEFT;
            b.pressed = v == "press";
            script_.push_back(b);
        } else if (v == "wait") {
            for (int i = 0; i < (int)x; i++) script_.push_back({platform::EventType::Key});
        } else if (v == "scroll") {
            float dy = 0;
            sscanf(cmd.c_str(), " %*s %*f %*f %f", &dy);
            script_.push_back({platform::EventType::Motion, x, y});
            platform::InputEvent s{platform::EventType::Scroll, x, y};
            s.scroll = dy;
            script_.push_back(s);
        } else if (v == "type") {
            size_t at = cmd.find("type") + 5;
            for (size_t i = at; i < cmd.size(); i++) {
                platform::InputEvent k{platform::EventType::Key};
                k.pressed = true;
                k.utf32 = (unsigned char)cmd[i];
                k.keysym = k.utf32;
                script_.push_back(k);
            }
        } else if (v == "key") {
            char name[64] = {0};
            sscanf(cmd.c_str(), " %*s %63s", name);
            platform::InputEvent k{platform::EventType::Key};
            k.pressed = true;
            k.keysym = xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE);
            script_.push_back(k);
        }
    }
}

// ------------------------------------------------------- keyboard layouts
static std::string layoutPath(const char* ext) {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    if (!rt || !*rt || !wd || !*wd || wd[0] == '/') return {};
    return std::string(rt) + "/velocity-compositor-" + wd + ext;
}

void Shell::refreshInputLayouts() {
    std::string path = layoutPath(".layout");
    struct stat st{};
    if (path.empty() || stat(path.c_str(), &st) != 0) {
        if (!inputLayouts_.empty()) {
            inputLayouts_.clear();
            inputLayout_ = -1;
            redrawAll();
        }
        layoutStamp_ = -1;
        return;
    }
    long long stamp = ((long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec) ^ ((long long)st.st_ino << 20);
    if (stamp == layoutStamp_) return;
    layoutStamp_ = stamp;
    std::ifstream in(path);
    std::string line;
    int active = -1;
    std::vector<std::pair<std::string, std::string>> all;
    if (std::getline(in, line)) active = atoi(line.c_str());
    while (std::getline(in, line)) {
        size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        all.push_back({line.substr(0, tab), line.substr(tab + 1)});
    }
    if (all != inputLayouts_ || active != inputLayout_) {
        int was = inputLayout_;
        bool same = all == inputLayouts_;
        inputLayouts_ = all;
        inputLayout_ = active;
        if (same && was >= 0 && active >= 0) showLayoutHud(was, active);   // switched (not just read at the start)
        redrawAll();
    }
}

void Shell::refreshDesktops() {
    std::string path = layoutPath(".spaces");
    struct stat st{};
    if (path.empty() || stat(path.c_str(), &st) != 0) {
        if (!desktops_.empty()) {
            desktops_.clear();
            redrawAll();
        }
        desktopsStamp_ = -1;
        return;
    }
    long long stamp = ((long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec) ^ ((long long)st.st_ino << 20);
    if (stamp == desktopsStamp_) return;
    desktopsStamp_ = stamp;
    std::ifstream in(path);
    std::string line;
    int cur = 0, count = 0, pinned = 0;
    if (std::getline(in, line)) sscanf(line.c_str(), "%d %d %d", &cur, &count, &pinned);
    std::vector<DesktopInfo> all;
    while (std::getline(in, line) && (int)all.size() < count) {
        size_t t1 = line.find('\t'), t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
        DesktopInfo d;
        d.name = line.substr(0, t1);
        if (t1 != std::string::npos) d.windows = atoi(line.substr(t1 + 1, t2 - t1 - 1).c_str());
        // "Desktop N" from the compositor: in this language
        if (t2 != std::string::npos && line.substr(t2 + 1) == "0") d.name = trf("Desktop %1", (int)all.size() + 1);
        all.push_back(d);
    }
    bool changed = cur != desktop_ || all.size() != desktops_.size() || (pinned != 0) != desktopAll_;
    for (size_t i = 0; !changed && i < all.size(); i++)
        changed = all[i].name != desktops_[i].name || all[i].windows != desktops_[i].windows;
    if (!changed) return;
    desktop_ = cur;
    desktops_ = all;
    desktopAll_ = pinned != 0;
    if (dockMenuFor_ == "status:desktops") openStatusMenu("status:desktops");   // open: kept up to date
    redrawAll();
}

// Lineup's state, as velocity-compositor keeps it (~/.config/velocityos/lineup); just after a click, as asked
bool Shell::lineupIsOn() const {
    if (lineupWantAt_ > 0 && motion::now() - lineupWantAt_ < 1.0) return lineupWant_;
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    FILE* f = fopen((base + "/velocityos/lineup").c_str(), "r");
    if (!f) return false;
    char b[8] = {};
    bool on = fgets(b, sizeof b, f) && !strncmp(b, "on", 2);
    fclose(f);
    return on;
}

bool compositorCtlAvailable() {
    std::string path = layoutPath(".ctl");
    return !path.empty() && access(path.c_str(), W_OK) == 0;
}

bool compositorCtl(const std::string& line) {
    std::string path = layoutPath(".ctl");
    if (path.empty()) return false;
    int fd = open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    std::string cmd = line + "\n";
    bool ok = write(fd, cmd.data(), cmd.size()) == (ssize_t)cmd.size();
    close(fd);
    return ok;
}

void Shell::setInputLayout(int index) {
    int was = inputLayout_;
    if (compositorCtl("layout " + std::to_string(index))) inputLayout_ = index;
    if (inputLayout_ != was && was >= 0) showLayoutHud(was, inputLayout_);
    redrawAll();
}

void Shell::showLayoutHud(int from, int to) {
    if (inputLayouts_.size() < 2 || to < 0 || to >= (int)inputLayouts_.size()) return;
    float t = now() - layoutHud_.at;
    if (t >= 0 && t < kLayoutHudHold) {   // switched again while up: the accent goes on from where it is
        layoutHud_.from = layoutHud_.to;
        layoutHud_.at = now() - 0.06f;   // (already in: no second zoom)
    } else {
        layoutHud_.from = from;
        layoutHud_.at = now();
    }
    layoutHud_.to = to;
    updateOverlay();
    redrawAll();
}

// The input source switcher: zooms in (a spring) in the middle of the screen, the accent pill glides
// from the layout that was on to the new one (a quicker spring of its own) and the new one's badge
// lights up; then it holds a moment and fades out, settling a little smaller.
void Shell::drawLayoutHud() {
    const int n = (int)inputLayouts_.size();
    float t = now() - layoutHud_.at;
    if (n < 2 || t < 0 || t > kLayoutHudHold + kLayoutHudOut || layoutHud_.to < 0 || layoutHud_.to >= n) return;
    animating_ = true;
    const float sl = motion::slow();
    float in = motion::spring(t / sl, 0.34f, 0.74f);
    float out = t > kLayoutHudHold ? motion::easeIn(std::min(1.f, (t - kLayoutHudHold) / (kLayoutHudOut * sl))) : 0.f;
    float a = std::min(1.f, t / (0.1f * sl)) * (1 - out);
    if (a <= 0.01f) return;
    float glide = motion::spring(std::max(0.f, t - 0.04f) / sl, 0.28f, 0.80f);

    gfx::Renderer& r = R();
    const bool dark = isDark();
    const float rowH = 36, pad = 8, chipW = 34;
    float nameW = 0;
    for (auto& l : inputLayouts_) nameW = std::max(nameW, ts_.measure(Medium, 14, l.second.empty() ? l.first : l.second));
    const int shown = std::min(n, 8);
    const float w = std::clamp(pad * 2 + 12 + chipW + 12 + nameW + 18, 240.f, 380.f), h = pad * 2 + shown * rowH;
    Rect f{std::round((W_ - w) / 2), std::round(H_ * 0.40f - h / 2), w, h};
    // the rows on show: from the first, or scrolled so the new one is in them
    int first = std::clamp(layoutHud_.to - shown + 1, 0, n - shown);
    first = std::min(first, layoutHud_.to);

    r.setOpacity(a);
    r.pushTransform(0.92f + 0.08f * in - 0.03f * out, f.cx(), f.cy());
    r.shadow(f.offset(0, 16), kMenuR + 4, 36, Color::black(dark ? 0.38f : 0.18f));
    r.glass(f, kMenuR + 4, menuGlass());
    popoverBorder(r, f, kMenuR + 4);
    const Color ink = menuInk();
    // the accent pill, gliding between the rows
    int from = std::clamp(layoutHud_.from, 0, n - 1);
    float yFrom = f.y + pad + std::clamp(from - first, -1, shown) * rowH, yTo = f.y + pad + (layoutHud_.to - first) * rowH;
    float py = yFrom + (yTo - yFrom) * glide;
    Rect pill{f.x + pad, py, w - 2 * pad, rowH};
    r.pushClip(f.inset(pad, pad));
    r.rect(pill, rowH / 2, kMenuAccent);
    r.popClip();
    for (int i = first; i < first + shown; i++) {
        Rect row{f.x + pad, f.y + pad + (i - first) * rowH, w - 2 * pad, rowH};
        // how much the pill is over this row: its text turns white as it arrives
        float over = std::clamp(1 - std::abs(py - row.y) / rowH, 0.f, 1.f);
        Color txt = Color::lerp(ink, Color::white(), over);
        Rect chip{row.x + 12, row.cy() - 11, chipW, 22};
        if (over > 0.01f) r.rect(chip, 7, Color::white(0.95f * over));
        r.rectBorder(chip, 7, Color::black(0), 1.2f, Color::lerp(fg(0.45f), Color::white(0), over));
        ts_.drawIn(r, text::Bold, 11.5f, chip, layoutBadge(i), Color::lerp(ink, kMenuAccent, over), 1);
        const auto& l = inputLayouts_[i];
        Rect name{chip.right() + 12, row.y, row.right() - chip.right() - 24, rowH};
        ts_.drawIn(r, i == layoutHud_.to ? text::Semibold : Medium, 14, name,
                   ts_.ellipsize(Medium, 14, l.second.empty() ? l.first : l.second, name.w), txt, 0);
    }
    r.popTransform();
    r.setOpacity(1);
}

// what the menu bar shows: EN for the English layouts, else the code ("TH")
std::string Shell::layoutBadge(int index) const {
    if (index < 0 || index >= (int)inputLayouts_.size()) return "";
    std::string c = inputLayouts_[index].first;
    if (c == "us" || c == "gb" || c == "au" || c == "nz" || c == "ie") return "EN";
    std::string up;
    for (char ch : c.substr(0, 2)) up += (char)toupper((unsigned char)ch);
    return up;
}

} // namespace shell
