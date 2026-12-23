// talking to the apps (the shell socket) and to velocity-compositor (layouts, desktops)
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
    clients_.erase(std::remove_if(clients_.begin(), clients_.end(), [&](auto& c) { return c.fd == fd; }),
                   clients_.end());
    if (menuClientFd_ == fd && menuOpen_ > 0) menuOpen_ = -1;
    if (auth_.open && auth_.ownerFd == fd) {   // sudo gave up waiting
        auth_.cancel = nullptr;
        closeAuth();
    }
    if (share_.open && share_.ownerFd == fd) share_.open = false;   // the portal gave up asking
    // an app's dialog whose app closed it (or quit): taken down unanswered
    alertQueue_.erase(std::remove_if(alertQueue_.begin(), alertQueue_.end(), [fd](const Alert& a) {
        return a.ownerFd == fd;
    }),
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
            auto png = std::make_shared<std::vector<unsigned char>>((std::istreambuf_iterator<char>(in)),
                                                                    std::istreambuf_iterator<char>());
            if (png->size() > 8) {
                clips_.copyPng(png);
                copied = true;
            }
        }
        flashTime_ = now();
        uint64_t nid = notify(tr("Screenshot"),
                              copied ? tr("Saved and copied to the clipboard") : tr("Saved to Pictures ▸ Screenshots"),
                              107, m[1]);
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
                uint64_t nid = notify(tr("Screen Recording"), tr("Saved to Videos ▸ Screen Recordings"), kRecordingIcon,
                                      m[2]);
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
    // tests / scripting: velocity-shell --send menu-item View "Always on top"
    } else if (v == "menu-item" && m.size() >= 3) {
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
    // media keys (velocity-compositor's key bindings)
    } else if (v == "volume-up" || v == "volume-down" || v == "volume-mute") {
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
    if (sys::gsHas(T, "natural-scroll"))
        l += std::string(" touchpad.natural=") + b(sys::gsBool(T, "natural-scroll", true));
    if (sys::gsHas(T, "speed")) {
        snprintf(num, sizeof num, "%.3f", sys::gsDouble(T, "speed"));
        l += std::string(" touchpad.speed=") + num;
    }
    if (sys::gsHas(T, "click-method")) l += " touchpad.click=" + sys::gsString(T, "click-method", "default");
    if (sys::gsHas(T, "disable-while-typing"))
        l += std::string(" touchpad.dwt=") + b(sys::gsBool(T, "disable-while-typing", true));
    if (sys::gsHas(T, "two-finger-scrolling-enabled")) {
        bool two = sys::gsBool(T, "two-finger-scrolling-enabled", true),
            edge = sys::gsBool(T, "edge-scrolling-enabled");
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

void Shell::sendIdlePrefs() {
    int screenSec = std::max(0, sys::gsInt("org.gnome.desktop.session", "idle-delay", 300));
    bool lockOn = sys::gsBool("org.gnome.desktop.screensaver", "lock-enabled", false);
    bool onAC = sys::power().onAC || batChg_;
    const char* P = "org.gnome.settings-daemon.plugins.power";
    std::string stype = sys::gsString(P, onAC ? "sleep-inactive-ac-type" : "sleep-inactive-battery-type", onAC ? "nothing" : "suspend");
    int sleepSec = (stype == "suspend") ? std::max(0, sys::gsInt(P, onAC ? "sleep-inactive-ac-timeout" : "sleep-inactive-battery-timeout", 900)) : 0;
    std::string cmd = "idle " + std::to_string(screenSec) + " " + std::to_string(sleepSec) + " " + (lockOn ? "1" : "0");
    if (cmd == lastIdleCmd_) return;
    lastIdleCmd_ = cmd;
    compositorCtl(cmd);
}

void Shell::sendHotCorners() {
    auto hc = [&](const char* k) { std::string v = settings_.str(k); return v.empty() ? std::string("none") : v; };
    compositorCtl("hot-corners " + hc("hc.tl") + " " + hc("hc.tr") + " " + hc("hc.bl") + " " + hc("hc.br"));
}

void Shell::sendNightShift() {
    const char* C = "org.gnome.settings-daemon.plugins.color";
    bool on = sys::gsBool(C, "night-light-enabled", false);
    bool automatic = sys::gsBool(C, "night-light-schedule-automatic", true);
    int temp = std::clamp(sys::gsInt(C, "night-light-temperature", 2700), 1700, 4700);
    time_t nowt = time(nullptr);
    struct tm lt{};
    localtime_r(&nowt, &lt);
    bool night = lt.tm_hour >= 19 || lt.tm_hour < 6;
    int target = (on && (!automatic || night)) ? temp : 6500;
    if (target == lastNightTemp_) return;
    lastNightTemp_ = target;
    compositorCtl("night-shift " + std::to_string(target));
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
    {
        std::string cur = sys::gsString("org.gnome.desktop.interface", "icon-theme");
        std::string want = cur;
        if (isDark() && cur.size() > 6 && cur.rfind("-light") == cur.size() - 6)
            want = cur.substr(0, cur.size() - 6) + "-dark";
        else if (!isDark() && cur.size() > 5 && cur.rfind("-dark") == cur.size() - 5)
            want = cur.substr(0, cur.size() - 5) + "-light";
        if (!want.empty() && want != cur) {
            sys::gsSetString("org.gnome.desktop.interface", "icon-theme", want);
        }
    }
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
        sendNightShift();
        sendHotCorners();
        sendIdlePrefs();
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
    for (auto& l : inputLayouts_)
        nameW = std::max(nameW, ts_.measure(Medium, 14, l.second.empty() ? l.first : l.second));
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
    float yFrom = f.y + pad + std::clamp(from - first, -1, shown) * rowH,
        yTo = f.y + pad + (layoutHud_.to - first) * rowH;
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
