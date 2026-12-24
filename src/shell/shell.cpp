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
        // the portal's Access dialog
        else if (!strcmp(argv[i], "--ask-access")) return askAccessClient(argc, argv, i);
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
                    : dpy_.isWestonShell() ? "Weston desktop-shell client (background + panel)"
                        : "layer-shell surfaces",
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
    if (!single_ && script.empty()) startLockWatch();   // logind's Lock, and locking before sleep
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
        sendNightShift();
        sendHotCorners();
        sendIdlePrefs();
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
        Rect in = f.inset(-f.w * 0.05f);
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

void Shell::layoutViews() {
    views_[PWall].rect = {0, 0, W_, H_};
    if (View& b = views_[PBar]; b.surf) b.rect = {0, 0, (float)b.surf->width(), (float)b.surf->height()};
    if (View& d = views_[PDock]; d.surf)
        d.rect = {0, H_ - d.surf->height(), (float)d.surf->width(), (float)d.surf->height()};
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
    if (recovery_ || dockCanHide()) return 0;   // the Dock floats over windows in Auto & Smart Hide modes
    return (int)std::ceil(settings_.num("dock.size") * (1 + 2 * kDockPad + kDockMargin));
}

bool Shell::overlayNeeded() const {
    return menuOpen_ >= 0 || !dockMenuFor_.empty() || ccOpen_ || ccAppear_ > 0 || lpOpen_ || lpAppear_ > 0 ||
           spOpen_ || spAppear_.value() > 0.001f || cbOpen_ || cbAppear_.value() > 0.001f ||
           ncOpen_ || ncAppear_ > 0 || alert_.open || alertAppear_ > 0 || auth_.open || authAppear_ > 0 ||
           share_.open || shareAppear_ > 0 || !asks_.empty() || askAppear_ > 0 || mcOpen_ || mcAppear_ > 0 ||
           !wpFor_.empty() || wpTw_.value() > 0.001f || dlOpen_ || dlTw_.value() > 0.001f ||
           notchOpen_ || notchExp_ > 0.004f ||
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
        // typing / Esc / Return
        c.keyboard = lpOpen_ || spOpen_ || cbOpen_ || alert_.open || auth_.open || share_.open || !asks_.empty() ||
            mcOpen_ ? 1 : 0;
        attach(POverlay, dpy_.create(c));
    } else if (need && o.surf) {
        o.surf->setKeyboardInteractivity(lpOpen_ || spOpen_ || cbOpen_ || alert_.open || auth_.open || share_.open ||
                                         !asks_.empty() || mcOpen_ ? 1 : 0);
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

void Shell::drawDynamicAtmosphere(gfx::Renderer& r, float w, float h) {
    if (!settings_.flag("wallpaper.dynamic")) return;
    time_t nowt = time(nullptr);
    struct tm lt{};
    localtime_r(&nowt, &lt);
    double hr = lt.tm_hour + lt.tm_min / 60.0;
    auto blend = [](const Color& a, const Color& b, double t) {
        float k = (float)std::clamp(t, 0.0, 1.0);
        return Color{a.r + (b.r - a.r) * k, a.g + (b.g - a.g) * k, a.b + (b.b - a.b) * k, a.a + (b.a - a.a) * k};
    };
    const Color dawnT{0.40f, 0.52f, 0.85f, 0.08f}, dawnB{1.00f, 0.62f, 0.40f, 0.18f};
    const Color dayT{0.f, 0.f, 0.f, 0.f}, dayB{0.f, 0.f, 0.f, 0.f};
    const Color duskT{0.42f, 0.24f, 0.56f, 0.14f}, duskB{1.00f, 0.48f, 0.24f, 0.24f};
    const Color nightT{0.04f, 0.07f, 0.20f, 0.34f}, nightB{0.07f, 0.11f, 0.25f, 0.20f};
    Color topC = dayT, botC = dayB;
    if (hr >= 5.0 && hr < 8.5) {
        double k = (hr - 5.0) / 3.5;
        topC = blend(nightT, dawnT, k * 2.0);
        botC = blend(nightB, dawnB, k * 2.0);
        if (k > 0.5) { topC = blend(dawnT, dayT, (k - 0.5) * 2.0); botC = blend(dawnB, dayB, (k - 0.5) * 2.0); }
    } else if (hr >= 16.5 && hr < 19.5) {
        double k = (hr - 16.5) / 3.0;
        topC = blend(dayT, duskT, k * 2.0);
        botC = blend(dayB, duskB, k * 2.0);
        if (k > 0.5) { topC = blend(duskT, nightT, (k - 0.5) * 2.0); botC = blend(duskB, nightB, (k - 0.5) * 2.0); }
    } else if (hr >= 19.5 || hr < 5.0) {
        topC = nightT;
        botC = nightB;
    }
    if (topC.a > 0.005f || botC.a > 0.005f) r.rectGradient({0, 0, w, h}, 0, topC, botC);
}

void Shell::drawDesktopWidgets(gfx::Renderer& r, float w, float h) {
    if (!settings_.flag("desktop.widgets") || w < 520 || h < 360) return;
    if (!r.lite()) r.captureBackdrop();
    time_t nowt = time(nullptr);
    struct tm lt{};
    localtime_r(&nowt, &lt);
    const float gap = 14, padR = 24, topY = kMenuBarH + 22;
    const float sq = 162, wideW = sq * 2 + gap;
    const float x0 = w - padR - wideW;
    const Color ink = kInk, ink2 = kInk2;
    GlassStyle wg = liquidGlass();
    if (isDark()) {
        wg.tint = Color{0.11f, 0.11f, 0.12f, 1};
        wg.tintAmount = 0.30f;
    } else {
        wg.tint = Color::white();
        wg.tintAmount = 0.28f;
    }
    wg.frost = 0.55f;

    // 1. Clock & Date card
    Rect c1{x0, topY, sq, sq};
    r.shadow(c1.offset(0, 6), 22, 18, Color::black(0.24f));
    r.glass(c1, 22, wg);
    char dayBuf[32], timeBuf[16], dateBuf[32];
    strftime(dayBuf, sizeof dayBuf, "%A", &lt);
    strftime(timeBuf, sizeof timeBuf, "%H:%M", &lt);
    strftime(dateBuf, sizeof dateBuf, "%-d %B", &lt);
    ts_.drawIn(r, Semibold, 11.5f, {c1.x + 16, c1.y + 14, sq - 32, 18}, dayBuf, accentInk(), 0);
    ts_.drawIn(r, Bold, 36.f, {c1.x + 16, c1.y + 42, sq - 32, 46}, timeBuf, ink, 0);
    ts_.drawIn(r, Medium, 12.5f, {c1.x + 16, c1.y + 94, sq - 32, 20}, dateBuf, ink2, 0);
    float dayProg = (float)((lt.tm_hour * 60 + lt.tm_min) / 1440.0);
    Rect dp{c1.x + 16, c1.bottom() - 22, sq - 32, 4.5f};
    r.rect(dp, 2.25f, fg(0.14f));
    r.rect({dp.x, dp.y, std::max(5.f, dp.w * dayProg), dp.h}, 2.25f, kAccent);

    // 2. Calendar card
    Rect c2{x0 + sq + gap, topY, sq, sq};
    r.shadow(c2.offset(0, 6), 22, 18, Color::black(0.24f));
    r.glass(c2, 22, wg);
    char monBuf[32];
    strftime(monBuf, sizeof monBuf, "%B", &lt);
    ts_.drawIn(r, Semibold, 11.5f, {c2.x + 14, c2.y + 12, sq - 28, 16}, monBuf, accentInk(), 0);
    static const char* kDow[7] = {"S", "M", "T", "W", "T", "F", "S"};
    float cw = (sq - 24) / 7.f, ch = 17.f, gy0 = c2.y + 34;
    for (int d = 0; d < 7; d++)
        ts_.drawIn(r, Semibold, 9.f, {c2.x + 12 + d * cw, gy0, cw, 14}, kDow[d], ink2, 1);
    int year = lt.tm_year + 1900, mon = lt.tm_mon;
    static const int kDim[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int dim = kDim[mon] + ((mon == 1 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) ? 1 : 0);
    int firstWday = (lt.tm_wday - (lt.tm_mday - 1) % 7 + 7) % 7;
    for (int day = 1; day <= dim; day++) {
        int slot = firstWday + day - 1;
        int col = slot % 7, row = slot / 7;
        if (row >= 6) break;
        Rect cell{c2.x + 12 + col * cw, gy0 + 16 + row * ch, cw, ch};
        bool today = (day == lt.tm_mday);
        if (today) r.rect({cell.cx() - 7.5f, cell.cy() - 7.5f, 15, 15}, 7.5f, kAccent);
        ts_.drawIn(r, today ? Bold : Medium, 9.5f, cell, std::to_string(day), today ? Color::white() : ink, 1);
    }

    // 3. Battery & Power card
    if (batPct_ >= 0) {
        Rect c3{x0, topY + sq + gap, wideW, 88};
        r.shadow(c3.offset(0, 6), 22, 18, Color::black(0.24f));
        r.glass(c3, 22, wg);
        ts_.drawIn(r, Semibold, 12.f, {c3.x + 18, c3.y + 16, 180, 18}, tr("Battery"), ink2, 0);
        const char* st = batChg_ ? "Charging" : batSaver_ ? "Low Power Mode" : "On Battery";
        ts_.drawIn(r, Regular, 11.5f, {c3.x + 18, c3.y + 34, 180, 16}, tr(st), ink2, 0);
        ts_.drawIn(r, Bold, 26.f, {c3.right() - 108, c3.y + 16, 90, 32}, std::to_string(batPct_) + "%", ink, 2);
        Rect bt{c3.x + 18, c3.bottom() - 22, c3.w - 36, 8};
        r.rect(bt, 4, fg(0.14f));
        Color bc = batChg_ ? Color::rgb(52, 199, 89) : (batPct_ <= 20 ? Color::rgb(255, 59, 48) : kAccent);
        float bw = bt.w * std::clamp(batPct_ / 100.f, 0.f, 1.f);
        if (bw > 2) r.rect({bt.x, bt.y, bw, bt.h}, 4, bc);
    }
    // 4. System Monitor card (CPU & Memory)
    {
        static float lastPoll = -10, cpuPct = 0, memUsedGb = 0, memTotGb = 0;
        static unsigned long long prevIdle = 0, prevTot = 0;
        if (now() - lastPoll >= 2.0f) {
            lastPoll = now();
            if (FILE* f = fopen("/proc/stat", "r")) {
                unsigned long long u=0,n=0,sy=0,id=0,io=0,ir=0,so=0;
                if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu", &u,&n,&sy,&id,&io,&ir,&so) >= 4) {
                    unsigned long long tot = u+n+sy+id+io+ir+so, dTot = tot - prevTot, dId = (id+io) - prevIdle;
                    if (prevTot > 0 && dTot > 0) cpuPct = (float)(100.0 * (double)(dTot - dId) / (double)dTot);
                    prevTot = tot; prevIdle = id + io;
                }
                fclose(f);
            }
            if (FILE* f = fopen("/proc/meminfo", "r")) {
                char key[64]; unsigned long long val = 0, mt = 0, ma = 0;
                while (fscanf(f, "%63s %llu %*s", key, &val) == 2) {
                    if (!strcmp(key, "MemTotal:")) mt = val;
                    else if (!strcmp(key, "MemAvailable:")) ma = val;
                }
                fclose(f);
                if (mt > 0) { memTotGb = mt / 1048576.0f; memUsedGb = (mt - ma) / 1048576.0f; }
            }
        }
        float c4y = topY + sq + gap + (batPct_ >= 0 ? 88 + gap : 0);
        Rect c4{x0, c4y, wideW, 88};
        r.shadow(c4.offset(0, 6), 22, 18, Color::black(0.24f));
        r.glass(c4, 22, wg);
        char cpuBuf[24], memBuf[48];
        snprintf(cpuBuf, sizeof cpuBuf, "%.0f%%", cpuPct);
        snprintf(memBuf, sizeof memBuf, "%.1f / %.1f GB", memUsedGb, memTotGb);
        ts_.drawIn(r, Semibold, 11.5f, {c4.x + 18, c4.y + 13, 120, 16}, "CPU", ink2, 0);
        ts_.drawIn(r, Semibold, 11.5f, {c4.right() - 88, c4.y + 13, 70, 16}, cpuBuf, ink, 2);
        Rect cp{c4.x + 18, c4.y + 32, c4.w - 36, 6};
        r.rect(cp, 3, fg(0.14f));
        r.rect({cp.x, cp.y, std::max(4.f, cp.w * std::clamp(cpuPct / 100.f, 0.f, 1.f)), cp.h}, 3, kAccent);
        ts_.drawIn(r, Semibold, 11.5f, {c4.x + 18, c4.y + 47, 120, 16}, tr("Memory"), ink2, 0);
        ts_.drawIn(r, Semibold, 11.5f, {c4.right() - 128, c4.y + 47, 110, 16}, memBuf, ink, 2);
        Rect mp{c4.x + 18, c4.y + 66, c4.w - 36, 6};
        r.rect(mp, 3, fg(0.14f));
        float mfr = memTotGb > 0 ? std::clamp(memUsedGb / memTotGb, 0.f, 1.f) : 0.f;
        r.rect({mp.x, mp.y, std::max(4.f, mp.w * mfr), mp.h}, 3, Color::rgb(48, 176, 199));
    }
    // 5. Now Playing card (MPRIS)
    if (ccMedia_.have && !ccMedia_.title.empty()) {
        float c5y = topY + sq + gap + (batPct_ >= 0 ? 88 + gap : 0) + 88 + gap;
        if (c5y + 80 < h - 86) {
            Rect c5{x0, c5y, wideW, 80};
            r.shadow(c5.offset(0, 6), 22, 18, Color::black(0.24f));
            r.glass(c5, 22, wg);
            Rect art{c5.x + 14, c5.y + 14, 52, 52};
            if (!ccMedia_.art.empty()) {
                if (gfx::Texture t = r.loadImage(ccMedia_.art, 104, 104, true); t.id) r.image(art, t.id, 12);
                else { r.rect(art, 12, kAccent.alpha(0.22f)); symbol(art.inset(14), "music.note", accentInk(), 0); }
            } else {
                r.rect(art, 12, kAccent.alpha(0.22f));
                symbol(art.inset(14), "music.note", accentInk(), 0);
            }
            float tx = art.right() + 14, tw = c5.right() - tx - 16;
            ts_.drawIn(r, Semibold, 10.f, {tx, c5.y + 15, tw, 14}, ccMedia_.playing ? "NOW PLAYING" : "PAUSED", accentInk(), 0);
            ts_.drawIn(r, Semibold, 13.f, {tx, c5.y + 30, tw, 18}, ts_.ellipsize(Semibold, 13.f, ccMedia_.title, tw), ink, 0);
            if (!ccMedia_.artist.empty())
                ts_.drawIn(r, Regular, 11.5f, {tx, c5.y + 49, tw, 16}, ts_.ellipsize(Regular, 11.5f, ccMedia_.artist, tw), ink2, 0);
        }
    }
}

void Shell::playSystemSound(const char* kind) {
    if (!settings_.flag("sound.effects")) return;
    std::string path = std::string("/tmp/velocity-sfx-") + kind + ".wav";
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        const int sr = 44100;
        bool chg = !strcmp(kind, "charge");
        int n = chg ? sr / 5 : sr / 8;
        std::vector<int16_t> pcm(n);
        for (int i = 0; i < n; i++) {
            double t = (double)i / sr;
            double env = std::min(1.0, t / 0.006) * std::exp(-t * (chg ? 16.0 : 24.0));
            double sig = chg
                ? (i < n / 2 ? std::sin(2 * M_PI * 523.25 * t) : std::sin(2 * M_PI * 783.99 * t))
                : std::sin(2 * M_PI * 659.25 * t);
            pcm[i] = (int16_t)(sig * env * 12000.0);
        }
        if (FILE* f = fopen(path.c_str(), "wb")) {
            uint32_t dataSz = (uint32_t)(n * 2), riffSz = 36 + dataSz, br = sr * 2;
            uint16_t pcmFmt = 1, ch = 1, ba = 2, bps = 16;
            fwrite("RIFF", 1, 4, f); fwrite(&riffSz, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
            uint32_t fmtSz = 16; fwrite(&fmtSz, 4, 1, f); fwrite(&pcmFmt, 2, 1, f); fwrite(&ch, 2, 1, f);
            uint32_t sru = sr; fwrite(&sru, 4, 1, f); fwrite(&br, 4, 1, f); fwrite(&ba, 2, 1, f); fwrite(&bps, 2, 1, f);
            fwrite("data", 1, 4, f); fwrite(&dataSz, 4, 1, f); fwrite(pcm.data(), 2, n, f);
            fclose(f);
        }
    }
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        execlp("paplay", "paplay", "--volume=32000", path.c_str(), nullptr);
        _exit(127);
    }
}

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
    // ⌥ pressed or let go while a menu is open: it shows (or hides) its Option items. The Dock's and the
    // status items' menus are made again; the menu bar's are filtered as they are drawn
    if (dpy_.altHeld() != dockMenuAlt_) {
        if (dockMenuFor_.rfind("dock:", 0) == 0) {
            openDockMenu(dockMenuFor_);
            redrawAll();
        } else if (dockMenuFor_.rfind("status:", 0) == 0) {
            openStatusMenu(dockMenuFor_);
        }
    }
    if (menuOpen_ >= 0 && dpy_.altHeld() != menuAlt_) {
        menuAlt_ = dpy_.altHeld();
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
        drawDynamicAtmosphere(r, W_, H_);
        if (!wallpaperOnly_) drawDesktopWidgets(r, W_, H_);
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
            drawNotchOverlay();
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
            drawDynamicAtmosphere(r, W_, H_);
            r.readSceneBand(std::max(0, (int)std::floor(H_) - 220), 220, wallBandW_, wallBandH_, wallBandPy0_,
                            wallBand_);
            drawDesktopWidgets(r, W_, H_);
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
            drawNotchOverlay();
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
            if (menuOpen_ >= 0 || !dockMenuFor_.empty() || ccOpen_ || ncOpen_ || alert_.open || auth_.open ||
                share_.open || !asks_.empty() || spOpen_ || cbOpen_ || dlOpen_)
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
                std::vector<Rect> rs =
                    {{0, 0, W_, d.y}, {0, d.y, d.x, H_ - d.y}, {d.x + d.w, d.y, W_ - d.x - d.w, H_ - d.y}};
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

bool Shell::doNotDisturb() const {
    return settings_.flag("focus") || !sys::gsBool("org.gnome.desktop.notifications", "show-banners", true);
}
bool Shell::readBattery() {
    batReadAt_ = now();
    int p = sysinfo::batteryPercent();
    bool c = p >= 0 && sysinfo::batteryCharging();
    bool s = sys::power().profile == "power-saver";   // Low Power Mode turned on or off elsewhere: the charge's colour
    if (p == batPct_ && c == batChg_ && s == batSaver_) return false;
    if (batPct_ >= 0 && c != batChg_) {
        (c ? batPlugAt_ : batUnplugAt_) = now();
        if (c) playSystemSound("charge");
    }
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
    // the microphone's and the camera's indicators: an open menu of theirs follows (or closes when it ends)
    if (privacy_.changed()) {
        if (dockMenuFor_ == "status:mic" || dockMenuFor_ == "status:camera") {
            std::string h = dockMenuFor_;
            if ((h == "status:mic" ? privacy_.mic() : privacy_.camera()).empty()) dockMenuFor_.clear();
            else openStatusMenu(h);
        }
        redrawAll();
    }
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
                all += e.separator ? std::string(" |")
                    : " " + std::string(e.header ? "#" : "") + e.label + (e.disabled ? "(-)" : "") +
                    (e.checked ? "(v)" : "") + (e.shortcut.empty() ? "" : "[" + e.shortcut + "]");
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
            if (std::string why = screenCastProblem(); !why.empty())
                notify(tr("Screen Sharing Isn't Set Up"), why, 101, "");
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
    if ((now() - statusChecked_ > 3 && (!moving || now() - statusChecked_ > 10)) ||
        (waiting && now() - statusChecked_ > 1)) {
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
        sendNightShift();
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
    if (lastNetRef_ < -50.f) {
        sys::refreshNetwork();
        sys::refreshBluetooth();
        sys::refreshPower();
        lastNetRef_ = lastBtRef_ = lastPwrRef_ = now();
    }
    if (!pendingRefresh_.empty() && now() >= pendingRefreshAt_) {
        std::string target = std::move(pendingRefresh_);
        pendingRefreshAt_ = -1.f;
        if (target == "status:control" && ccOpen_) {
            if (now() - lastPwrRef_ > 3.f) { sys::refreshPower(); lastPwrRef_ = now(); }
            if (now() - lastMediaRef_ > 1.2f || (ccMedia_.checkAt >= 0 && now() >= ccMedia_.checkAt)) { ccMedia_.checkAt = -1; if (refreshMedia()) redrawAll(); lastMediaRef_ = now(); }
            redrawAll();
        } else if (dockMenuFor_ == target) {
            openStatusMenu(target, true);
            redrawAll();
        }
    }
    float mediaInterval = (ccMedia_.playing || ccOpen_ || notchOpen_) ? 1.5f : 4.0f;
    if (now() - lastMediaRef_ > mediaInterval || (ccMedia_.checkAt >= 0 && now() >= ccMedia_.checkAt)) {
        ccMedia_.checkAt = -1;
        lastMediaRef_ = now();
        if (refreshMedia()) redrawAll();
    }
    if (clockText_ != clock) {
        clockText_ = clock;
        if (View& v = views_[single_ ? PWall : PBar]; v.surf) v.surf->requestRedraw();
        if (!single_ && views_[PWall].surf) views_[PWall].surf->requestRedraw();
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

} // namespace shell
