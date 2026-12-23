#include "sphere/app.h"
#include "sphere/fonts.h"
#include "sphere/motion.h"
#include "sphere/sysinfo.h"
#include "sphere/system.h"

#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <linux/input-event-codes.h>
#include <sys/wait.h>
#include <unistd.h>

namespace sphere {

// ================================================================ registry
const std::vector<AppDesc>& knownApps() {
    static const std::vector<AppDesc> apps = {
        // names in English (shown through tr())
        {"files", N_("Files"), 0, "Files"},   // data/appicons (art/icons/files.blend)
        {"terminal", N_("Terminal"), 5, "Terminal"},
        {"settings", N_("System Settings"), 8, "Settings"},
        {"activity", N_("Activity Monitor"), 12, "Activity Monitor"},
        {"preview", N_("Preview"), 4, "Preview"},
        {"calculator", N_("Calculator"), 11, "Calculator"},
        {"camera", N_("Camera"), 13, "Camera"},
        {"diskutil", N_("Disk Utility"), 14, "Disk Utility"},   // data/appicons (art/icons/DESIGN.md)
        {"forcequit", N_("Force Quit Applications"), 12, ""},   // ⌥⌘⎋, the Velocity menu: not in Launchpad
        {"about", N_("About This Computer"), 8, ""},             // the Velocity menu: not in Launchpad
        {"systeminfo", N_("System Information"), 12, "computer"},   // ⌥ in the Velocity menu, Settings > About
        {"hosts", N_("Hosts"), 14, "network"},                       // /etc/hosts; Settings > General > Advanced
        // the live medium's (os/archiso); no icon of its own yet
        {"installer", N_("Install Velocity OS"), 14, "Installer"},
        {"setup", N_("Setup Assistant"), 8, "Setup Assistant"},     // a new account's first login
        {"packages", N_("Package Installer"), 14, "file package"},   // opens .deb files: not in Launchpad
        {"nearby", N_("Nearby"), 8, "Nearby"},   // files to computers close by (src/apps/nearby)
        {"fonts", N_("Fonts"), 14, "file font"},              // the installed fonts (src/apps/fonts)
        {"media", N_("Media Player"), 4, "file video"},       // music and movies (src/apps/media)
        {"openwith", N_("Choose an App"), 14, ""},            // "How do you want to open this?": not in Launchpad
        {"notepad", N_("Notepad"), 14, "Notepad"},            // plain text files (src/apps/notepad)
        {"logs", N_("Logs"), 12, "Logs"},                     // the system journal (src/apps/logs)
        {"mediadevices", N_("Media Device Manager"), 12, "Media Devices"},   // sound cards, MIDI, cameras (src/apps/mediadevices)
        {"recovery", N_("Velocity OS Recovery"), 14, "Installer"},   // Recovery's own window: not in Launchpad
    };
    return apps;
}

const AppDesc* findApp(const std::string& id) {
    for (auto& a : knownApps())
        if (id == a.id) return &a;
    return nullptr;
}

bool launch(const std::string& id, const std::vector<std::string>& args, const std::string& token) {
    std::string exe = "velocity-" + id;
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    std::string path = exe;
    if (!ec && access((self.parent_path() / exe).c_str(), X_OK) == 0) path = (self.parent_path() / exe).string();
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        // double fork: the app is reparented to init, no zombie for us to reap
        if (fork() != 0) _exit(0);
        setsid();
        if (!token.empty()) setenv("XDG_ACTIVATION_TOKEN", token.c_str(), 1);
        else unsetenv("XDG_ACTIVATION_TOKEN");
        std::vector<char*> argv{(char*)path.c_str()};
        for (auto& a : args) argv.push_back((char*)a.c_str());
        argv.push_back(nullptr);
        execvp(path.c_str(), argv.data());
        fprintf(stderr, "[launch] can't run %s\n", path.c_str());
        _exit(127);
    }
    int st;
    waitpid(pid, &st, 0);
    return true;
}

// =================================================================== menus
std::vector<MenuEntry> withOption(const std::vector<MenuEntry>& items, bool alt) {
    std::vector<MenuEntry> out;
    for (auto& e : items) {
        if (e.option == MenuEntry::OptOnly) {
            if (alt) out.push_back(e);
        } else if (e.option == MenuEntry::OptAlternate) {
            if (alt && !out.empty()) out.back() = e;
        } else {
            out.push_back(e);
        }
    }
    for (auto& e : out) e.option = MenuEntry::OptNone;
    return out;
}

Msg encodeMenus(const std::vector<Menu>& menus) {
    Msg m{"menus"};
    for (auto& menu : menus) {
        m.push_back(menu.title);
        m.push_back(std::to_string(menu.items.size()));
        for (auto& e : menu.items) {
            std::string flags = std::string(e.separator ? "s" : "") + (e.disabled ? "d" : "") + (e.checked ? "c" : "");
            m.push_back(e.label + '\x1f' + e.shortcut + '\x1f' + std::to_string(e.action) + '\x1f' + flags);
        }
    }
    return m;
}

std::vector<Menu> decodeMenus(const Msg& m, size_t i) {
    std::vector<Menu> out;
    while (i + 1 < m.size()) {
        Menu menu{m[i], {}};
        size_t n = (size_t)atoi(m[i + 1].c_str());
        i += 2;
        for (size_t k = 0; k < n && i < m.size(); k++, i++) {
            std::vector<std::string> f(1);
            for (char c : m[i]) {
                if (c == '\x1f') f.emplace_back();
                else f.back() += c;
            }
            f.resize(4);
            MenuEntry e{f[0], f[1], atoi(f[2].c_str())};
            e.separator = f[3].find('s') != std::string::npos;
            e.disabled = f[3].find('d') != std::string::npos;
            e.checked = f[3].find('c') != std::string::npos;
            menu.items.push_back(e);
        }
        out.push_back(std::move(menu));
    }
    return out;
}

// ===================================================================== App
App::App(const AppDesc& desc, int width, int height) : desc_(desc), initW_(width), initH_(height), layout_(ts_) {}

float App::now() const {
    return std::chrono::duration<float>(std::chrono::steady_clock::now() - t0_).count();
}

// VELOCITY_TEST_FOCUS=1: act as the focused window (headless compositors
// without a keyboard never activate anything)
// The window's blur region: its rounded rectangle as whole-pixel rows (a plain rect would let the
// blurred backdrop show as square corners outside the rounded ones).
static std::vector<Rect> roundedRegion(const Rect& r, float radius) {
    std::vector<Rect> out;
    float rad = std::min(radius, std::min(r.w, r.h) / 2);
    int rows = (int)std::ceil(rad);
    auto inset = [&](float d) {   // how far the curve is in from the side, d px from the top / bottom
        float k = rad - d;
        return d >= rad ? 0.f : rad - std::sqrt(std::max(0.f, rad * rad - k * k));
    };
    for (int i = 0; i < rows; i++) {
        float dx = std::ceil(inset(i + 0.5f));
        out.push_back({r.x + dx, r.y + i, r.w - 2 * dx, 1});
        out.push_back({r.x + dx, r.y + r.h - i - 1, r.w - 2 * dx, 1});
    }
    out.push_back({r.x, r.y + rows, r.w, r.h - 2 * rows});
    return out;
}

static bool testFocus() {
    static const bool v = getenv("VELOCITY_TEST_FOCUS") != nullptr;
    return v;
}

bool App::focused() const { return (surf_ && surf_->activated()) || shotFrames_ >= 0 || testFocus(); }
void App::redraw() { if (surf_) surf_->requestRedraw(); }
void App::quit() { dpy_.quit(); }

void App::setTitle(const std::string& t) {
    titleIsName_ = t == tr(desc_.name);
    if (t == title_) return;
    title_ = t;
    if (surf_) surf_->setTitle(t);
    shell_.send({"title", t});
}

void App::notify(const std::string& title, const std::string& body) {
    if (shell_.connected()) shell_.send({"notify", title, body, desc_.iconFile});
    else fprintf(stderr, "[%s] %s: %s\n", desc_.id, title.c_str(), body.c_str());
}

void App::openApp(const std::string& id, const std::string& arg) {
    if (shell_.connected()) {
        shell_.send({"open", id, arg});
        return;
    }
    std::vector<std::string> args;
    if (!arg.empty()) args.push_back(arg);
    dpy_.activationToken(surf_, "org.velocityos." + id, [id, args](std::string token) { launch(id, args, token); });
}

void App::openSettings() { openApp("settings"); }
void App::activateWith(const std::string& token) {
    if (surf_ && !token.empty()) surf_->activate(token);
}

void App::withToken(std::function<void(std::string)> done) { dpy_.activationToken(surf_, "", std::move(done)); }
void App::watchFd(int fd, std::function<void()> cb) { dpy_.watch(fd, std::move(cb)); }
void App::unwatchFd(int fd) { dpy_.unwatch(fd); }

void App::saveSettings() {
    settings_.save();
    shell_.send({"settings"});
}

static void usage(const char* exe) {
    printf("usage: %s [options] [args]\n"
           "  --scale N            buffer scale (default: what the compositor prefers)\n"
           "  --screenshot FILE    render, write a PNG of the window and exit\n"
           "  --frames N           minimum frames before the screenshot (default 3)\n"
           "  --bare               screenshot without the desktop behind the window\n"
           "  --script \"CMDS\"      scripted input, window coordinates, ';'-separated:\n"
           "                       move X Y | click X Y | dblclick X Y | rclick X Y | type TEXT | enter | wait N\n",
           exe);
}

int App::run(int argc, char** argv) {
    int scale = 0, frames = 3;
    float blur = 1;
    std::string script;
    std::vector<std::string> args;
    for (int i = 1; i < argc; i++) {
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (!strcmp(argv[i], "--scale")) scale = std::max(1, atoi(next()));
        else if (!strcmp(argv[i], "--screenshot")) shotPath_ = next();
        else if (!strcmp(argv[i], "--frames")) frames = std::max(1, atoi(next()));
        else if (!strcmp(argv[i], "--script")) script = next();
        else if (!strcmp(argv[i], "--icons")) next();          // gone: kept so old scripts still run
        else if (!strcmp(argv[i], "--no-icons")) {}
        else if (!strcmp(argv[i], "--bare")) shotOnDesktop_ = false;
        else if (!strcmp(argv[i], "--blur")) blur = std::clamp((float)atof(next()), 0.25f, 2.0f);
        else if (!strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else if (argv[i][0] == '-' && argv[i][1] == '-') { usage(argv[0]); return 1; }
        else args.push_back(argv[i]);
    }
    if (!shotPath_.empty()) shotFrames_ = frames;
    settings_.load();
    if (!dpy_.connect(scale)) return 1;

    platform::SurfaceConfig cfg;
    cfg.role = platform::Role::Toplevel;
    cfg.title = title_ = tr(desc_.name);
    cfg.appId = std::string("org.velocityos.") + desc_.id;
    cfg.width = initW_;
    cfg.height = initH_;
    // a small screen: the window starts no bigger than fits under the menu bar and above the Dock
    for (const auto& o : dpy_.outputs()) {
        int lw = o.lw > 0 ? o.lw : o.width / std::max(1, o.scale),
            lh = o.lh > 0 ? o.lh : o.height / std::max(1, o.scale);
        if (lw <= 0 || lh <= 0) continue;
        cfg.width = std::max(std::min(cfg.width, lw - 40), std::min(minW_, lw));
        cfg.height = std::max(std::min(cfg.height, lh - (int)kMenuBarH - 110), std::min(minH_, lh));
        break;
    }
    cfg.minW = minW_;
    cfg.minH = minH_;
    cfg.fullscreen = startsFullscreen(args);
    // room for the shadow: blur 50 px, 22 px down
    cfg.marginL = cfg.marginR = 50;
    cfg.marginT = 30;
    cfg.marginB = 74;
    surf_ = dpy_.create(cfg);
    if (!dpy_.waitConfigured(surf_)) return 1;

    if (!r_.init()) {
        fprintf(stderr, "[%s] renderer init failed\n", desc_.id);
        return 1;
    }
    r_.setBlurScale(blur);
    int sc = surf_->scale();
    r_.resize(surf_->width() * sc, surf_->height() * sc, (float)sc);
    fonts::useHere(fonts::load(settings_));   // the fonts chosen in Appearance > Advanced
    if (!ts_.init((float)sc)) {
        fprintf(stderr, "[%s] no usable font found (fontconfig)\n", desc_.id);
        return 1;
    }
    setDark(wantDark());
    applyGlass(settings_);
    seeThrough_ = dpy_.canBlur();
    if (seeThrough_) surf_->setBlurRegion(roundedRegion(surf_->content(), kWinR));
    fprintf(stderr, "[%s] %dx%d @%dx, compositor blur: %s\n", desc_.id, (int)surf_->content().w,
            (int)surf_->content().h, sc, seeThrough_ ? "yes" : "no");

    if (const char* tok = getenv("XDG_ACTIVATION_TOKEN")) {
        surf_->activate(tok);
        unsetenv("XDG_ACTIVATION_TOKEN");
    }

    surf_->onRender = [this] { render(); };
    surf_->onResize = [this](int w, int h) {
        int s = surf_->scale();
        if (s != (int)r_.scale()) ts_.setScale((float)s);
        r_.resize(w * s, h * s, (float)s);
        if (seeThrough_) {
            bool square = surf_->maximized() || surf_->fullscreen();
            surf_->setBlurRegion(square ? std::vector<Rect>{surf_->content()} : roundedRegion(surf_->content(), kWinR));
        }
        redraw();
    };
    surf_->onInput = [this](const platform::InputEvent& e) { input(e); };
    surf_->onTouchPan = [this](float x, float y, float dx, float dy) {
        if (tm_.open || edgeAt(x, y)) return false;
        std::string h = hitAt(x, y);
        if (h == "title" || h == "close" || h == "min" || h == "zoom") return false;
        return touchScrolls(h, dx, dy);
    };
    surf_->onDragOver = [this](const platform::DragOffer& o) {
        platform::DropAnswer a = dragOver(o);
        redraw();
        return a;
    };
    surf_->onDragLeave = [this] {
        dragLeave();
        redraw();
    };
    surf_->onDrop = [this](float x, float y, uint32_t action, const std::string& mime, const std::string& data) {
        drop(x, y, action, mime, data);
        redraw();
    };
    surf_->onClose = [this] {
        closing(CloseWindow);
        quit();
    };
    surf_->onActivated = [this](bool) { syncShell(); redraw(); };
    r_.setLite(dpy_.lite());
    // velocity-compositor found this GPU too slow for blur: flat panels from now on
    dpy_.onGraphicsChanged = [this] {
        seeThrough_ = dpy_.canBlur();
        r_.setLite(dpy_.lite());
        if (seeThrough_) surf_->setBlurRegion(roundedRegion(surf_->content(), kWinR));
        else surf_->setBlurRegion({});
        redraw();
    };

    connectShell();
    if (!script.empty()) loadScript(script);
    started(args);
    dpy_.run([this] {
        // light / dark: dconf reads see a new value without a main loop
        if (now() - lastAppearance_ > 1) {
            lastAppearance_ = now();
            followAppearance();
        }
        tick();
        dialogBlink();
        if (!shell_.connected() && now() - lastConnectTry_ > 3) connectShell();
    });
    return 0;
}

void App::followAppearance() {
    bool d = wantDark();
    if (d == isDark()) return;
    // the old look, kept, fades out over the new one (render; a fade, so with Reduce Motion too)
    r_.keepFrame();
    themeFadeT0_ = now();
    setDark(d);
    applyGlass(settings_);
    settingsChanged();
    redraw();
}

// -------------------------------------------------------------------- shell
bool App::sendShell(const Msg& m) {
    if (!shell_.connected()) return false;
    syncShell();   // hello first
    shell_.send(m);
    return true;
}

void App::connectShell() {
    lastConnectTry_ = now();
    if (!shell_.connect(ipcPath())) return;
    helloSent_ = false;
    sentMenus_.clear();
    dpy_.watch(shell_.fd(), [this] {
        int fd = shell_.fd();
        if (!shell_.read([this](const Msg& m) { shellMessage(m); })) dpy_.unwatch(fd);
    });
    syncShell();
}

void App::shellMessage(const Msg& m) {
    if (m.empty()) return;
    const std::string& v = m[0];
    if (v == "action" && m.size() > 1) {
        int id = atoi(m[1].c_str());
        if (id >= 1000) baseAction(id);
        else action(id);
    } else if (v == "activate" && m.size() > 1) {
        surf_->activate(m[1]);
    } else if (v == "snapshot" && m.size() > 1) {
        snapPath_ = m[1];
    } else if (v == "hide") {
        surf_->minimize();
    } else if (v == "quit") {
        closing(QuitTold);
        quit();
    } else if (v != "settings") {
        shellOther(m);
    } else {
        settings_.load();
        applyGlass(settings_);
        if (fonts::useHere(fonts::load(settings_))) ts_.reloadFonts();   // other fonts chosen: from now on
        if (i18n::reload()) {
            if (titleIsName_) setTitle(tr(desc_.name));
            languageChanged();
        }
        settingsChanged();
    }
    redraw();
}

void App::syncShell() {
    if (!shell_.connected()) return;
    if (!helloSent_) {
        shell_.send({"hello", desc_.id, desc_.name, std::to_string(getpid())});
        shell_.send({"title", title_});
        helloSent_ = true;
        sentFocus_ = !focused();
    }
    bool f = (surf_ && surf_->activated()) || testFocus();
    if (f != sentFocus_) {
        shell_.send({"focus", f ? "1" : "0"});
        sentFocus_ = f;
    }
    std::string name = tr(desc_.name);
    std::vector<Menu> all;
    all.push_back({name, {{trf("About %1", name), "", ActAbout}, separator(), {tr("Settings…"), "⌘,", ActSettings},
                          separator(),
                          {trf("Hide %1", name), "⌘H", ActHide}, {trf("Quit %1", name), "⌘Q", ActQuit}}});
    bool alt = optionHeld();
    for (auto& m : menus()) all.push_back({m.title, withOption(m.items, alt)});
    all.push_back({tr("Window"), {{tr("Minimize"), "⌘M", ActMinimize}, {tr("Zoom"), "", ActZoom, false, !resizable()},
                                  {surf_->fullscreen() ? tr("Exit Full Screen") : tr("Enter Full Screen"), "",
                                   ActFullscreen, false, !resizable()},
                                  separator(), {tr("Close Window"), "⌘W", ActClose}}});
    all.push_back({tr("Help"), {{trf("%1 Help", name), "", 0, false, true}}});
    Msg msg = encodeMenus(all);
    std::string enc = ipcEncode(msg);
    if (enc != sentMenus_) {
        shell_.send(msg);
        sentMenus_ = enc;
    }
}

void App::setMinSize(int w, int h) {
    minW_ = w;
    minH_ = h;
    if (surf_) surf_->setMinSize(w, h);
}

void App::resizeWindow(int w, int h, bool animated) {
    if (!surf_ || surf_->maximized() || surf_->fullscreen()) return;
    Rect c = surf_->content();
    if (!animated || motion::reduceMotion()) {
        resizing_.t0 = -1;
        surf_->setContentSize(w, h);
        return;
    }
    resizing_ = {c.w, c.h, (float)w, (float)h, now()};
    animate();
}

void App::baseAction(int id) {
    switch (id) {
    case ActAbout: openApp("settings", "about"); break;
    case ActSettings: openSettings(); break;
    case ActHide:
    case ActMinimize: surf_->minimize(); break;
    case ActZoom:
        if (resizable()) surf_->toggleMaximize();
        break;
    case ActFullscreen:
        if (resizable()) surf_->toggleFullscreen();
        break;
    case ActQuit:
        if (!mayClose(QuitApp)) break;
        closing(QuitApp);
        quit();
        break;
    case ActClose:
        if (!mayClose(CloseWindow)) break;
        closing(CloseWindow);
        quit();
        break;
    }
}

// ------------------------------------------------------------------- render
// 14 pt buttons, 23 pt between centres; a toolbar window's sit lower and further in
constexpr float kLightD = 14, kLightPitch = 23;

float App::titleX() const { return (toolbarWindow() ? 26 : 20) + 2 * kLightPitch + kLightD / 2 + 12; }

// The pointer came onto the green light: velocity-compositor shows where the window can go (a popover
// of halves, quarters, fill...) if it stays there a moment. Its control fifo: "zoom-hover PID X Y", the
// light's centre in the window's coordinates. Nothing with another compositor (no fifo).
static void tellZoomHover(float x, float y) {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    if (!rt || !*rt || !wd || !*wd || wd[0] == '/') return;
    std::string path = std::string(rt) + "/velocity-compositor-" + wd + ".ctl";
    int fd = open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    char line[96];
    int n = snprintf(line, sizeof line, "zoom-hover %d %.1f %.1f\n", (int)getpid(), x, y);
    if (write(fd, line, (size_t)n) != n) {}
    close(fd);
}

void App::trafficLights(ui::Node& root, bool focused) {
    const float d = kLightD, pitch = kLightPitch;
    bool tool = toolbarWindow();
    float cx = tool ? 26 : 20, cy = tool ? 26 : titleBarH() / 2;
    bool groupHot = hover_ == "close" || hover_ == "min" || hover_ == "zoom";
    const char* parts[3] = {"close", "min", "zoom"};
    for (int i = 0; i < 3; i++) {
        bool off = i == 2 && !resizable();   // a window of one size: zoom greyed, as in the back
        ui::Node& b = layout_.box().absolute(cx + i * pitch - d / 2, cy - d / 2).size(d, d);
        if (!off) b.hit(parts[i]);
        b.onPaint([this, i, off, focused, groupHot](const Rect& f) {
            r_.trafficLight(f, (focused || groupHot) && !off ? i : isDark() ? 4 : 3, groupHot && !off);
        });
        root.add(b);
    }
}

App::Presence App::presence(const std::string& key, bool open, float fromZoom) {
    // A fade that always continues from where it is (reopened while closing, it turns back
    // rather than starting over), timed from the frame after its first: that frame draws it
    // barely visible, which rasterises its text, so a slow first frame doesn't skip the start.
    auto it = shown_.find(key);
    if (it == shown_.end()) {
        if (!open) return {};
        it = shown_.emplace(key, Shown{}).first;
        it->second.open = true;
        it->second.tw.snap(0);
        animating_ = true;
        return {true, true, 0.01f, fromZoom};
    }
    Shown& sh = it->second;
    if (!sh.started || sh.open != open) {
        sh.started = true;
        sh.open = open;
        sh.tw.go(open ? 1.f : 0.f, 0.2f, 0.16f);
    }
    float v = motion::reduceMotion() ? (open ? 1.f : 0.f) : sh.tw.value();
    Presence p;
    p.open = open;
    p.alpha = open ? std::max(v, 0.01f) : v;
    p.zoom = motion::lerp(fromZoom, 1.f, v);
    p.visible = open || v > 0.003f;
    if (sh.tw.running()) animating_ = true;
    if (!p.visible) shown_.erase(it);
    return p;
}

void App::spinner(const Rect& f, Color c) {
    sphere::spinner(r_, f, c, motion::now());
    animating_ = true;
}

void App::render() {
    // one scripted input event per frame (headless testing), in window coords
    if (!script_.empty()) {
        platform::InputEvent ev = script_.front();
        script_.erase(script_.begin());
        if (ev.type == platform::EventType::Motion || ev.type == platform::EventType::Button) {
            ev.x += win_.x;
            ev.y += win_.y;
        }
        input(ev);
    }
    animating_ = false;
    if (resizing_.t0 >= 0) {   // resizeWindow: a new size every frame until it is there
        const float dur = 0.3f * motion::slow();
        float k = motion::clamp01((now() - resizing_.t0) / dur);
        float e = motion::easeInOut(k);
        surf_->setContentSize((int)std::lround(motion::lerp(resizing_.x0, resizing_.x1, e)),
                              (int)std::lround(motion::lerp(resizing_.y0, resizing_.y1, e)));
        if (k >= 1 || surf_->maximized() || surf_->fullscreen()) resizing_.t0 = -1;
        else animating_ = true;
    }
    bool shot = shotFrames_ >= 0;
    win_ = surf_->content();
    bool fs = surf_->fullscreen(), max = surf_->maximized();
    bool foc = focused();

    r_.beginFrame(!(shot && shotOnDesktop_));
    if (shot && shotOnDesktop_) r_.drawWallpaper();
    if (!fs && !max) windowShadow(r_, win_, foc);
    static const bool frameDebug = getenv("VELOCITY_FRAME_DEBUG") != nullptr;
    double tf0 = frameDebug ? motion::now() : 0;
    layout_.reset();
    hits_.clear();
    ui::Node& root = layout_.box().size(win_.w, win_.h).hit("body");
    build(root, foc);
    double tf1 = frameDebug ? motion::now() : 0;
    if (!fs) trafficLights(root, foc);
    if (Presence dp = presence("sphere:dialog", dlg_.open); dp.visible) buildDialog(root, dp);
    if (tm_.open && tm_.t) buildTextMenu(root);
    layout_.compute(root, win_.w, win_.h, win_.x, win_.y);
    double tf2 = frameDebug ? motion::now() : 0;
    layout_.paint(r_, root, &hits_);
    if (layout_.animating()) animating_ = true;
    if (!fs) {
        // the window's rounded corners hold whatever was drawn (a square toolbar, a panel to the edge):
        // outside the curve is cleared, and the shadow drawn there again
        r_.clipCorners(win_, kWinR, [&] {
            if (!max) windowShadow(r_, win_, foc, true);
        });
        windowFrame(r_, win_, foc);
    }
    if (themeFadeT0_ >= 0) {   // light / dark switched: the old look fades away over the new
        float k = motion::clamp01((now() - themeFadeT0_) / (0.45f * motion::slow()));
        if (k < 1) {
            r_.drawKeptFrame(1 - motion::easeInOut(k));
            animating_ = true;
        } else {
            themeFadeT0_ = -1;
            r_.dropKeptFrame();
        }
    }
    double tf3 = frameDebug ? motion::now() : 0;
    r_.endFrame();
    if (frameDebug) {   // VELOCITY_FRAME_DEBUG: where each frame's time goes (ms), and the gap since the last
        static double last = 0;
        double t4 = motion::now();
        fprintf(stderr, "[frame] gap %.1f build %.1f layout %.1f paint %.1f end %.1f\n", last ? (tf0 - last) * 1000 : 0,
                (tf1 - tf0) * 1000, (tf2 - tf1) * 1000, (tf3 - tf2) * 1000, (t4 - tf3) * 1000);
        last = tf0;
    }

    // input only over the window (+ a resize border), not its shadow
    static Rect lastRegion;
    Rect region = (fs || max) ? win_ : win_.inset(-8);
    if (region.x != lastRegion.x || region.y != lastRegion.y || region.w != lastRegion.w || region.h != lastRegion.h) {
        surf_->setInputRegion({region});
        lastRegion = region;
    }

    lastHits_ = hits_;
    std::string h = hitAt(mx_, my_);
    if (h != hover_) {
        hover_ = h;
        animating_ = true;
    }
    bool onZoom = hover_ == "zoom" && !fs && resizable();
    if (onZoom && !zoomHover_) {
        bool tool = toolbarWindow();
        tellZoomHover((tool ? 26 : 20) + 2 * kLightPitch, tool ? 26 : titleBarH() / 2);
    }
    zoomHover_ = onZoom;
    syncShell();
    if (!snapPath_.empty()) {   // after this frame: the window as it looks now
        bool ok = shell_.connected() && r_.snapshot(snapPath_, win_, 1400);
        if (shell_.connected())
            shell_.send({"snapshot", snapPath_, ok ? "1" : "0", std::to_string((int)win_.w),
                         std::to_string((int)win_.h)});
        snapPath_.clear();
    }
    frameCount_++;
    bool settled = !animating_ && script_.empty();
    if (shot && frameCount_ >= shotFrames_ && (settled || frameCount_ > 600)) {
        bool ok = r_.screenshot(shotPath_);
        fprintf(stderr, "[%s] screenshot %s -> %s\n", desc_.id, ok ? "written" : "FAILED", shotPath_.c_str());
        shotFrames_ = -1;
        quit();
    }
    if (animating_ || !script_.empty() || shotFrames_ >= 0) redraw();
}

std::string App::hitAt(float x, float y) const {
    for (auto it = lastHits_.rbegin(); it != lastHits_.rend(); ++it)
        if (it->rect.contains(x, y)) return it->id;
    return {};
}

uint32_t App::edgeAt(float x, float y) const {
    if (!surf_ || surf_->maximized() || surf_->fullscreen() || !resizable()) return platform::EdgeNone;
    const Rect& c = win_;
    if (c.contains(x, y)) {
        // the squircle corners: a little grab area just inside them too
        bool l = x < c.x + 10, r = x >= c.right() - 10, t = y < c.y + 10, b = y >= c.bottom() - 10;
        if ((l || r) && (t || b))
            return (t ? platform::EdgeTop : platform::EdgeBottom) | (l ? platform::EdgeLeft : platform::EdgeRight);
        return platform::EdgeNone;
    }
    uint32_t e = 0;
    if (x < c.x) e |= platform::EdgeLeft;
    if (x >= c.right()) e |= platform::EdgeRight;
    if (y < c.y) e |= platform::EdgeTop;
    if (y >= c.bottom()) e |= platform::EdgeBottom;
    return e;
}

static const char* edgeCursor(uint32_t e) {
    switch (e) {
    case platform::EdgeTop: return "top_side";
    case platform::EdgeBottom: return "bottom_side";
    case platform::EdgeLeft: return "left_side";
    case platform::EdgeRight: return "right_side";
    case platform::EdgeTopLeft: return "top_left_corner";
    case platform::EdgeTopRight: return "top_right_corner";
    case platform::EdgeBottomLeft: return "bottom_left_corner";
    case platform::EdgeBottomRight: return "bottom_right_corner";
    default: return "left_ptr";
    }
}

// -------------------------------------------------------------------- input
void App::copyText(const std::string& s) { dpy_.setClipboard(s); }
void App::pasteText(std::function<void(std::string)> done) { dpy_.readClipboard(std::move(done)); }
// ---------------------------------------------------------------- text fields
namespace {
enum TextMenuAct { TmCut, TmCopy, TmPaste, TmDelete, TmSelectAll };
}

bool App::textKey(TextEdit& t, const platform::InputEvent& e, std::function<void()> changed, bool secure) {
    bool cmd = e.super || e.ctrl;
    if (cmd && !e.alt) {
        uint32_t k = e.latin ? e.latin : e.keysym;
        if (k >= 'A' && k <= 'Z') k += 'a' - 'A';
        switch (k) {
        case 'a': t.selectAll(); return true;
        case 'c':
            if (t.hasSelection() && !secure) copyText(t.selection());
            return true;
        case 'x':
            if (t.hasSelection() && !secure) {
                copyText(t.selection());
                t.replace("");
                if (changed) changed();
            }
            return true;
        case 'v':
            pasteText([this, &t, changed](std::string s) {
                s = oneLine(s);
                if (s.empty()) return;
                t.replace(s);
                if (changed) changed();
                redraw();
            });
            return true;
        }
    }
    std::string before = t.text;
    if (!t.key(e)) return false;
    if (t.text != before && changed) changed();
    return true;
}

void App::textMenu(TextEdit& t, float x, float y, std::function<void()> changed, bool secure, bool multiline) {
    tm_.open = true;
    tm_.x = x;
    tm_.y = y;
    tm_.t = &t;
    tm_.changed = std::move(changed);
    tm_.secure = secure;
    tm_.multiline = multiline;
    hover_.clear();
    redraw();
}

void App::textMenuAction(int a) {
    tm_.open = false;
    TextEdit* t = tm_.t;
    if (!t) return;
    auto changed = tm_.changed;
    switch (a) {
    case TmCut:
        if (!t->hasSelection() || tm_.secure) break;
        copyText(t->selection());
        t->replace("");
        if (changed) changed();
        break;
    case TmCopy:
        if (t->hasSelection() && !tm_.secure) copyText(t->selection());
        break;
    case TmPaste:
        pasteText([this, t, changed, multi = tm_.multiline](std::string s) {
            if (!multi) s = oneLine(s);
            if (s.empty()) return;
            t->replace(s);
            if (changed) changed();
            redraw();
        });
        break;
    case TmDelete:
        if (!t->hasSelection()) break;
        t->replace("");
        if (changed) changed();
        break;
    case TmSelectAll: t->selectAll(); break;
    }
    redraw();
}

void App::buildTextMenu(ui::Node& root) {
    using text::Regular;
    const TextEdit& t = *tm_.t;
    bool sel = t.hasSelection(), copyable = sel && !tm_.secure;
    struct Item { std::string label, keys; int act; bool on; };
    std::vector<Item> items = {
        {tr("Cut"), "⌘X", TmCut, copyable},
        {tr("Copy"), "⌘C", TmCopy, copyable},
        {tr("Paste"), "⌘V", TmPaste, dpy_.hasClipboard()},
        {tr("Delete"), "", TmDelete, sel},
        {"", "", -1, false},
        {tr("Select All"), "⌘A", TmSelectAll, !t.text.empty() && !(t.a() == 0 && t.b() == t.text.size())},
    };
    const float itemH = 22, sepH = 11;
    float lw = 0, kw = 0, h = 2 * kMenuPad;
    for (auto& it : items) {
        if (it.act < 0) { h += sepH; continue; }
        lw = std::max(lw, ts_.measure(Regular, 13, it.label));
        kw = std::max(kw, ts_.measure(Regular, 13, it.keys));
        h += itemH;
    }
    float w = std::max(lw + kw + 24 + 28 + 2 * kMenuPad, 170.f);
    // everything else in the window: a click there closes the menu
    root.add(layout_.box().absolute(0, 0).size(win_.w, win_.h).hit("tm:dismiss"));
    float x = std::clamp(tm_.x - win_.x, 6.f, std::max(6.f, win_.w - w - 6));
    float y = tm_.y - win_.y + 2;
    if (y + h > win_.h - 6) y = std::max(6.f, y - h - 4);   // opens upwards near the bottom
    ui::Node& menu = layout_.box().absolute(x, y).size(w, h).column().pad(kMenuPad);
    menu.onPaint([this](const Rect& f) { popoverGlass(r_, f, kMenuR); });
    for (auto& it : items) {
        if (it.act < 0) {
            ui::Node& s = layout_.box().h(sepH);
            s.onPaint([this](const Rect& f) { r_.rect({f.x + 10, f.cy(), f.w - 20, 1}, 0, fg(0.12f)); });
            menu.add(s);
            continue;
        }
        std::string hid = it.on ? "tm:" + std::to_string(it.act) : "tm:none";
        bool hot = it.on && hover_ == hid;
        ui::Node& row = layout_.box().row().h(itemH).align(YGAlignCenter).pad(14, 0).hit(hid);
        row.onPaint([this, hot](const Rect& f) {
            if (hot) r_.rect(f, kMenuHiR, kMenuAccent);
        });
        Color col = !it.on ? fg(0.3f) : hot ? Color::white() : kInk;
        row.add(layout_.label(it.label, Regular, 13, col));
        row.add(layout_.box().grow(1));
        if (!it.keys.empty())
            row.add(layout_.label(it.keys, Regular, 13, !it.on ? fg(0.22f) : hot ? Color::white(0.85f) : fg(0.45f)));
        menu.add(row);
    }
    root.add(menu);
}

void App::drawTextField(const TextEdit& t, const Rect& f, float size, int align, float t0, bool active, bool secure) {
    using text::Regular;
    std::string shown = secure ? std::string() : t.text;
    size_t ca = t.a(), cb = t.b(), cc = t.caret;
    if (secure) {   // a dot per character
        auto dots = [&](size_t bytes) {
            size_t n = 0;
            for (size_t i = 0; i < bytes && i < t.text.size(); i++)
                if (((unsigned char)t.text[i] & 0xC0) != 0x80) n++;
            return n * 3;   // "•" is 3 bytes
        };
        for (size_t i = 0; i < t.text.size(); i++)
            if (((unsigned char)t.text[i] & 0xC0) != 0x80) shown += "•";
        ca = dots(ca), cb = dots(cb), cc = dots(cc);
    }
    r_.rect(f, 5, kField);
    r_.rectBorder(f, 5, Color::black(0), active ? 2.f : 1.f, active ? kAccent : fg(0.14f));
    float tw = ts_.measure(Regular, size, shown);
    float x = align == 1 ? f.cx() - tw / 2 : f.x + 6;
    // keep the caret in view in a long text
    if (active && align != 1) {
        float xc = ts_.measure(Regular, size, shown.substr(0, cc));
        float room = f.w - 14;
        if (xc > room) x -= xc - room;
    }
    r_.pushClip(f.inset(2));
    if (active) {
        float x0 = x + ts_.measure(Regular, size, shown.substr(0, ca));
        float x1 = x + ts_.measure(Regular, size, shown.substr(0, cb));
        if (x1 > x0) r_.rect({x0, f.y + 3, x1 - x0, f.h - 6}, 2, Color{kAccent.r, kAccent.g, kAccent.b, 0.55f});
    }
    ts_.drawIn(r_, Regular, size, {x, f.y, tw + 4, f.h}, shown, kInk, 0);
    if (active && !t.hasSelection()) {
        float xc = x + ts_.measure(Regular, size, shown.substr(0, cc));
        if (std::fmod(now() - t0, 1.f) < 0.55f) r_.rect({xc, f.y + 3, 1.5f, f.h - 6}, 0, kInk);
    }
    r_.popClip();
}

void App::setPointerCursor(const char* name) {
    if (surf_) surf_->setCursor(name);
}

bool App::startDrag(std::vector<std::pair<std::string, std::string>> data, uint32_t actions, float w, float h,
                    float hotX,
                    float hotY, const std::function<void(const Rect&)>& paint, std::function<void(uint32_t)> done) {
    platform::DragImage img;
    w = std::floor(w);
    h = std::floor(h);
    if (paint && w > 0 && h > 0) {
        int pw = 0, ph = 0;
        img.argb = r_.paintPixels(w, h, [&] { paint({0, 0, w, h}); }, pw, ph);
        img.width = pw;
        img.height = ph;
        img.scale = std::max(1, surf_->scale());
        img.hotX = (int)std::lround(hotX);
        img.hotY = (int)std::lround(hotY);
        redraw();   // that used the scene target
    }
    // the compositor holds the pointer until the drop: no button release comes here
    buttonDown_ = false;
    return dpy_.startDrag(surf_, std::move(data), actions, img.argb.empty() ? nullptr : &img, std::move(done));
}

bool App::touchScrolls(const std::string& hit, float dx, float dy) {
    (void)hit;
    return std::fabs(dy) > std::fabs(dx);
}

void App::input(const platform::InputEvent& e) {
    using platform::EventType;
    if (tm_.open) {   // the text-field menu is modal
        if (e.type == EventType::Button && e.pressed) {
            std::string h = hitAt(e.x, e.y);
            if (h.rfind("tm:", 0) == 0 && h.size() > 3 && isdigit((unsigned char)h[3])) {
                if (e.button == BTN_LEFT) textMenuAction(std::stoi(h.substr(3)));
                return;
            }
            if (h == "tm:none") return;
            tm_.open = false;
            redraw();
            if (e.button != BTN_RIGHT) return;   // a right-click elsewhere opens what is there
            mx_ = e.x;
            my_ = e.y;
            lastHits_.erase(std::remove_if(lastHits_.begin(), lastHits_.end(),
                                           [](const ui::Hit& x) { return x.id.rfind("tm:", 0) == 0; }),
                            lastHits_.end());
        } else if (e.type == EventType::Button) {
            return;   // the release of the right-click that opened it
        } else if (e.type == EventType::Key && e.pressed) {
            tm_.open = false;
            redraw();
            if (e.keysym == XKB_KEY_Escape) return;
        } else if (e.type == EventType::Motion) {
            mx_ = e.x;
            my_ = e.y;
            std::string h = hitAt(e.x, e.y);
            if (h != hover_) {
                hover_ = h;
                redraw();
            }
            return;
        } else if (e.type == EventType::Scroll) {
            return;
        }
    }
    if (dialogInput(e)) {   // a dialog is up: it takes the keys and clicks
        if (e.type == EventType::Button) {
            mx_ = e.x;
            my_ = e.y;
            buttonDown_ = false;
        }
        return;
    }
    if ((e.type == EventType::Motion || e.type == EventType::Button || e.type == EventType::Scroll) && pointer(e)) {
        mx_ = e.x;
        my_ = e.y;
        if (e.type == EventType::Button && !e.pressed) buttonDown_ = false;
        redraw();
        return;
    }
    switch (e.type) {
    case EventType::Leave:
        mx_ = my_ = -1;
        hover_.clear();
        break;
    case EventType::Motion: {
        mx_ = e.x;
        my_ = e.y;
        if (buttonDown_) {
            drag(e.x, e.y);
            break;
        }
        surf_->setCursor(edgeCursor(edgeAt(e.x, e.y)));
        std::string h = hitAt(mx_, my_);
        if (h == hover_) return;   // nothing changed: no redraw
        hover_ = h;
        break;
    }
    case EventType::Button: {
        mx_ = e.x;
        my_ = e.y;
        if (!e.pressed) {
            if (buttonDown_) release();
            buttonDown_ = false;
            break;
        }
        clickShift_ = e.shift;
        clickCmd_ = e.ctrl || e.super;
        if (e.button != BTN_LEFT) {
            if (e.button == BTN_RIGHT) click("rclick:" + hitAt(e.x, e.y), false);
            break;
        }
        if (uint32_t edge = edgeAt(e.x, e.y)) {
            surf_->resize(edge);
            break;
        }
        std::string h = hitAt(e.x, e.y);
        float t = now();
        float dblSec = std::clamp(sys::gsInt("org.gnome.desktop.peripherals.mouse", "double-click", 400), 100,
                                  1000) / 1000.f;
        bool dbl = h == lastClickId_ && t - lastClickTime_ < dblSec;
        lastClickId_ = h;
        lastClickTime_ = dbl ? -10 : t;
        if (h == "close") baseAction(ActClose);
        else if (h == "min") baseAction(ActMinimize);
        else if (h == "zoom") baseAction(e.alt ? ActFullscreen : ActZoom);   // tap zooms (keeps titlebar)
        else if (h == "title") {
            if (dbl) {
                std::string act = sys::gsString("org.gnome.desktop.wm.preferences", "action-double-click-titlebar",
                                                "minimize");
                if (act == "minimize") baseAction(ActMinimize);
                else if (act == "toggle-maximize" && resizable()) surf_->toggleMaximize();
            } else {
                surf_->move();
            }
        } else {
            buttonDown_ = true;
            click(h, dbl);
        }
        break;
    }
    case EventType::Scroll:
        scroll(hover_, e.scroll);
        break;
    case EventType::Key: {
        if (!e.pressed) return;
        // a modifier alone is no key to the app (an open menu stays open); its Option items may change
        if ((e.keysym >= XKB_KEY_Shift_L && e.keysym <= XKB_KEY_Hyper_R) || e.keysym == XKB_KEY_ISO_Level3_Shift ||
            e.keysym == XKB_KEY_Mode_switch)
            break;
        bool cmd = e.super || (e.ctrl && !wantsCtrlKeys());
        if (cmd && !e.shift) {
            if (wantsCtrlKeys() && key(e)) break;   // its own ⌘ shortcuts first (a terminal's ⌘W closes a tab)
            switch (e.keysym) {
            case XKB_KEY_q: case XKB_KEY_Q:
                if (e.alt && key(e)) break;   // ⌥⌘Q is the app's own when it wants it (Activity Monitor: Quit Process)
                baseAction(ActQuit);
                return;
            case XKB_KEY_w: case XKB_KEY_W: baseAction(ActClose); return;
            case XKB_KEY_m: case XKB_KEY_M: baseAction(ActMinimize); break;
            case XKB_KEY_h: case XKB_KEY_H: baseAction(ActHide); break;
            case XKB_KEY_comma: baseAction(ActSettings); break;
            default: if (!wantsCtrlKeys()) key(e); break;
            }
        } else {
            key(e);
        }
        break;
    }
    }
    redraw();
}

void App::loadScript(const std::string& script) {
    // let the first frames lay out the window before input arrives
    for (int i = 0; i < 2; i++) script_.push_back({platform::EventType::Key});
    size_t pos = 0;
    while (pos < script.size()) {
        size_t end = script.find(';', pos);
        if (end == std::string::npos) end = script.size();
        std::string cmd = script.substr(pos, end - pos);
        pos = end + 1;
        char verb[16] = {0};
        float x = 0, y = 0;
        char txt[256] = {0};
        if (sscanf(cmd.c_str(), " type %255[^\n]", txt) == 1) {
            for (char* c = txt; *c; c++) {
                platform::InputEvent k{platform::EventType::Key};
                k.pressed = true;
                k.utf32 = (unsigned char)*c;
                k.keysym = (unsigned char)*c;
                script_.push_back(k);
            }
            continue;
        }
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
        } else if (v == "scroll") {   // scroll x y dy (dy > 0 = down)
            float dy = 0;
            sscanf(cmd.c_str(), " %*s %*f %*f %f", &dy);
            script_.push_back({platform::EventType::Motion, x, y});
            platform::InputEvent s{platform::EventType::Scroll, x, y};
            s.scroll = dy;
            script_.push_back(s);
        } else if (v == "key") {      // key <keysym>: Escape = 65307, BackSpace = 65288
            platform::InputEvent k{platform::EventType::Key};
            k.pressed = true;
            k.keysym = (uint32_t)x;
            script_.push_back(k);
        } else if (v == "enter") {
            platform::InputEvent k{platform::EventType::Key};
            k.pressed = true;
            k.keysym = XKB_KEY_Return;
            script_.push_back(k);
        } else if (v == "wait") {
            for (int i = 0; i < (int)x; i++) script_.push_back({platform::EventType::Key});
        }
    }
}

} // namespace sphere
