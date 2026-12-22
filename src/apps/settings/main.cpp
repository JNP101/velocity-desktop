// velocity-settings: System Settings. Every pane reads and changes the real
// machine through sphere/system.h (NetworkManager, BlueZ, UPower, logind,
// PulseAudio/PipeWire, systemd, AccountsService, GSettings...); the shell's
// own options (dock, menu bar) live in ~/.config/velocityos/settings.conf.
// Layout: a page is a list of groups of
// rows (value, switch, pop-up menu, slider, link, button), and links push
// sub-pages with a back button.
//   velocity-settings [wifi | bluetooth | network | battery | general | about | storage | datetime | login | language |
//                    accessibility | appearance | controlcenter | dock | displays | wallpaper | notifications |
//                    sound | focus | lock | privacy | users | keyboard | mouse | trackpad | printers |
//                    softwareupdate | mirrors]
//   velocity-settings privacy camera | microphone | location | screenshot | background | speakers |
//                   notification | disks     (what was allowed in the "Allow … ?" dialogs)
//   velocity-settings settings://PANE[/SUB...]   the same as a link (settings://privacy/camera,
//                   settings://general/about); xdg-open settings://... comes here too
// One window: launched again while open, it shows the page in the window that is open and ends.
#include "settings.h"
#include "zram.h"

namespace settings {

// =========================================================== navigation
void SystemSettings::started(const std::vector<std::string>& args) {
    S::refresh();
    if (linksFd_ >= 0) watchFd(linksFd_, [this] { linkArrived(); });
    go(args);
}

// another launch of Settings (the menu bar, the Dock, an app, xdg-open settings://...): its page, here
void SystemSettings::linkArrived() {
    int c = accept4(linksFd_, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) return;
    std::string line;
    pollfd pf{c, POLLIN, 0};
    char buf[4096];
    while (line.find('\n') == std::string::npos && poll(&pf, 1, 500) > 0) {
        ssize_t n = recv(c, buf, sizeof buf, 0);
        if (n <= 0) break;
        line.append(buf, (size_t)n);
    }
    if (auto nl = line.find('\n'); nl != std::string::npos) {
        Msg m = ipcDecode(line.substr(0, nl));
        if (m.size() >= 2 && m[0] == "open") {
            static const char ok[] = "ok\n";
            (void)!send(c, ok, sizeof ok - 1, MSG_NOSIGNAL);
            activateWith(m[1]);
            // a question open (a password, a warning): it stays, over the page it was asked on
            if (!sheet_.open && !mirApplying_) {
                popup_.open = false;
                searching_ = false;
                go(std::vector<std::string>(m.begin() + 2, m.end()));
            }
            redraw();
        }
    }
    close(c);
}

void SystemSettings::go(const std::vector<std::string>& words) {
    std::vector<std::string> args = linkWords(words);
    int p = paneIndex("general");
    std::string sub;
    if (!args.empty()) {
        static const char* subs[] = {"about", "storage", "datetime", "login", "defaultapps", "boot", "language",
                                     "sharing", "softwareupdate", "mirrors", "zram"};
        for (const char* s : subs)
            if (args[0] == s) sub = s;
        if (int i = paneIndex(args[0]); sub.empty() && i >= 0) p = i;
    }
    openPane(p);
    if (sub == "softwareupdate" && sysimage::present()) {
        openSystemUpdate();
    } else if (sub == "softwareupdate") {
        push(N_("Software Update"), [this] { return softwareUpdate(); });
        upd::check(false);
        // softwareupdate install: start installing (tests, faked)
        installWhenListed_ = args.size() > 1 && args[1] == "install";
    } else if (sub == "mirrors") {
        push(N_("Software Update"), [this] { return softwareUpdate(); });
        upd::check(false);
        openDownloadServer();
    } else if (!sub.empty()) {
        openSub(sub);
        if (sub == "boot" && args.size() > 1 && args[1] == "modules")   // boot modules [NAME]
            push(N_("Kernel Modules"), [this] { return bootModules(); });
        if (sub == "boot" && args.size() > 2 && args[1] == "modules") {
            std::string m = args[2];
            push(m, [this, m] { return moduleDetail(m); }, true);
        }
        if (sub == "boot" && args.size() > 1 && args[1] == "items")   // boot items
            push(N_("Boot Items"), [this] { return bootItems(); });
    } else if (!args.empty() && args[0] == "fonts") {   // Appearance > Advanced
        openPane(paneIndex("appearance"));
        push(N_("Advanced"), [this] { return advancedAppearance(); });
    } else if (args.size() > 1 && args[0] == "privacy") {   // privacy camera | microphone | ... | disks
        if (args[1] == "disks") push(N_("Disks"), [this] { return disksPage(); });
        for (const auto& k : appaccess::kinds())
            if (args[1] == k.id) push(k.label, [this, k] { return accessPage(k); });
    }
}

// a page inside General (or Privacy's Disks), over the pane already open
void SystemSettings::openSub(const std::string& sub) {
    if (sub == "about") push(N_("About"), [this] { return about(); });
    else if (sub == "storage") push(N_("Storage"), [this] { return storage(); });
    else if (sub == "datetime") push(N_("Date & Time"), [this] { return dateTime(); });
    else if (sub == "login") push(N_("Login Items"), [this] { return loginItems(); });
    else if (sub == "defaultapps") push(N_("Default Apps"), [this] { return defaultApps(); });
    else if (sub == "boot") openBootManager();
    else if (sub == "language") push(N_("Language & Region"), [this] { return language(); });
    else if (sub == "sharing") push(N_("Sharing"), [this] { return sharing(); });
    else if (sub == "disks") push(N_("Disks"), [this] { return disksPage(); });
    else if (sub == "zram") push(N_("Memory Compression"), [this] { return memoryCompression(); });
    else if (sub == "softwareupdate") {
        push(N_("Software Update"), [this] { return softwareUpdate(); });
        if (upd::status().state == upd::State::Idle) upd::check(false);
    }
}

void SystemSettings::search() {
    found_.clear();
    std::string q = query_.text;
    for (auto& c : q) c = (char)tolower((unsigned char)c);
    while (!q.empty() && q.back() == ' ') q.pop_back();
    while (!q.empty() && q.front() == ' ') q.erase(0, 1);
    if (q.empty()) return;
    auto has = [&](std::string s) {
        for (auto& c : s) c = (char)tolower((unsigned char)c);
        return s.find(q) != std::string::npos;
    };
    const auto& T = topics();
    for (size_t i = 0; i < T.size(); i++) {
        const Topic& t = T[i];
        int pi = paneIndex(t.pane);
        if (pi < 0) continue;
        bool hit = has(t.words) || has(tr(t.words));
        if (t.title) hit = hit || has(t.title) || has(tr(t.title));
        else hit = hit || has(panes()[pi].name) || has(tr(panes()[pi].name)) || has(t.pane);
        if (hit) found_.push_back((int)i);
    }
}

void SystemSettings::openTopic(int ti) {
    const auto& T = topics();
    if (ti < 0 || ti >= (int)T.size()) return;
    openPane(paneIndex(T[ti].pane));
    if (*T[ti].sub) openSub(T[ti].sub);
}

void SystemSettings::openPane(int i) {
    int bt = paneIndex("bluetooth");
    if (pane_ == bt && i != bt) S::setBluetoothDiscovering(false);
    pane_ = std::clamp(i, 0, (int)panes().size() - 1);
    stack_.clear();
    stack_.push_back({panes()[pane_].name, paneBuilder(pane_)});   // English: shown()
    forward_.clear();
    scroll_ = 0;
    popup_.open = false;
    refreshArea();
    std::string k = panes()[pane_].key;
    if (k == "wifi") { S::wifiScan(); lastScan_ = now(); }
    if (k == "wallpaper") rescanWallpapers();
    if (k == "printers") S::refreshPrinters();   // (lpstat: not at start, it takes a second)
    if (k == "firewall") {   // the rules: through the helper (no password for the person at the computer)
        fwListenAt_ = -100;
        sphere::fw::refresh([this] { redraw(); });
    }
    if (k == "bluetooth" && S::bluetooth().powered) S::setBluetoothDiscovering(true);
    setTitle(tr(panes()[pane_].name));
    redraw();
}
void SystemSettings::push(const std::string& title, Builder b, bool raw) {
    stack_.back().scroll = scroll_;
    stack_.push_back({title, std::move(b), 0, raw});
    forward_.clear();
    scroll_ = 0;
    setTitle(shown(stack_.back()));
    redraw();
}
void SystemSettings::back() {
    if (stack_.size() < 2) return;
    forward_.push_back(stack_.back());
    stack_.pop_back();
    scroll_ = stack_.back().scroll;
    setTitle(shown(stack_.back()));
    redraw();
}
void SystemSettings::fwd() {
    if (forward_.empty()) return;
    stack_.back().scroll = scroll_;
    stack_.push_back(forward_.back());
    forward_.pop_back();
    scroll_ = 0;
    setTitle(shown(stack_.back()));
    redraw();
}
Row* SystemSettings::findRow(const std::string& id) {
    int g = -1, r = -1;
    if (sscanf(id.c_str(), "%d:%d", &g, &r) != 2) return nullptr;
    cached_ = current();
    if (g < 0 || g >= (int)cached_.groups.size() || r < 0 || r >= (int)cached_.groups[g].rows.size()) return nullptr;
    return &cached_.groups[g].rows[r];
}
void SystemSettings::setOveramplify(bool on) {
    settings().setFlag("sound.overamplify", on);
    saveSettings();   // the shell's Control Center and volume keys follow
    S::gsSetBool(SOUND, "allow-volume-above-100-percent", on);   // GNOME apps' own volume controls
    if (!on && S::audio().ok && S::audio().volume > 1.f) S::setVolume(1.f);   // back within 100%
    redraw();
}

void SystemSettings::refreshArea() {
    std::string k = panes()[pane_].key;
    if (k == "wifi" || k == "network") S::refreshNetwork();
    else if (k == "bluetooth") S::refreshBluetooth();
    else if (k == "battery") S::refreshPower();
    else if (k == "firewall") sphere::fw::refreshQuick();
    else if (k == "sound") S::refreshAudio();
    else if (k == "general") S::refreshMachine();
    else if (k == "displays") S::refreshMonitors();
    else if (k == "users" && !usersBusy_) S::refreshUsers();
    lastRefresh_ = now();
}

// =============================================================== builders
Builder SystemSettings::paneBuilder(int i) {
    using F = Page (SystemSettings::*)();
    static const std::map<std::string, F> m = {
        {"wifi", &SystemSettings::wifiPage}, {"bluetooth", &SystemSettings::bluetoothPage},
        {"network", &SystemSettings::networkPage}, {"battery", &SystemSettings::batteryPage},
        {"firewall", &SystemSettings::firewallPage},
        {"general", &SystemSettings::generalPage}, {"accessibility", &SystemSettings::accessibility},
        {"appearance", &SystemSettings::appearance}, {"controlcenter", &SystemSettings::controlCenter},
        {"dock", &SystemSettings::dock}, {"displays", &SystemSettings::displays},
        {"wallpaper", &SystemSettings::wallpaper}, {"notifications", &SystemSettings::notifications},
        {"sound", &SystemSettings::sound}, {"focus", &SystemSettings::focus}, {"lock", &SystemSettings::lockScreen},
        {"privacy", &SystemSettings::privacy}, {"users", &SystemSettings::usersPage},
        {"keyboard", &SystemSettings::keyboard}, {"mouse", &SystemSettings::mouse},
        {"trackpad", &SystemSettings::trackpad}, {"printers", &SystemSettings::printersPage}};
    F f = m.at(panes()[i].key);
    return [this, f] { return (this->*f)(); };
}

// ================================================================ input
void SystemSettings::click(const std::string& part, bool) {
    if (sheet_.open) {
        if (part == "sheet:ok") {
            auto done = sheet_.done;
            sheet_.open = false;
            if (done) done();
        } else if (part == "sheet:cancel") {
            sheet_.open = false;
        }
        redraw();
        return;
    }
    if (popup_.open) {
        if (part.rfind("opt:", 0) == 0) {
            int i = std::stoi(part.substr(4));
            if (Row* r = findRow(popup_.row); r && r->choose) r->choose(i);
            refreshArea();
        }
        popup_.open = false;
        redraw();
        return;
    }
    if (part == "side:search") {   // the sidebar's Search field
        searching_ = true;
        caretT0_ = now();
        redraw();
        return;
    }
    if (part == "side:clear") {
        query_ = {};
        search();
        searching_ = false;
        redraw();
        return;
    }
    if (part != "side" && part.rfind("rclick:", 0) != 0) searching_ = false;
    if (part.rfind("topic:", 0) == 0) {
        openTopic(std::stoi(part.substr(6)));
    } else if (part.rfind("set:", 0) == 0) {
        openPane(std::stoi(part.substr(4)));
    } else if (part == "nav:back") {
        back();
    } else if (part == "nav:fwd") {
        fwd();
    } else if (part.rfind("tog:", 0) == 0) {
        if (Row* r = findRow(part.substr(4)); r && r->toggle && r->enabled) {
            auto f = r->toggle;
            f(!r->on);
            refreshArea();
        }
    } else if (part.rfind("pop:", 0) == 0) {
        std::string id = part.substr(4);
        if (Row* r = findRow(id); r && r->enabled) {
            popup_ = {true, id, r->options, r->sel, controlRects_[id]};
            popupScroll_ = -1;   // placed on first build
        }
    } else if (part.rfind("sld:", 0) == 0) {
        if (Row* r = findRow(part.substr(4)); r && r->enabled) {
            drag_ = part.substr(4);
            drag(mouseX(), mouseY());
        }
    } else if (part.rfind("act:", 0) == 0) {
        if (Row* r = findRow(part.substr(4)); r && r->act && r->enabled) {
            auto f = r->act;
            f();
            if (!stack_.empty()) refreshArea();
        }
    } else if (part.rfind("batt:range:", 0) == 0) {
        battRange_ = part.back() == '1';
    } else if (part.rfind("scheme:", 0) == 0) {   // Appearance: light, dark or auto
        setAppearance(settings(), atoi(part.c_str() + 7));
        saveSettings();       // the shell keeps Auto's hour and tells the compositor and GTK apps
        followAppearance();   // this window now, fading
        refreshArea();
    } else if (part.rfind("accent:", 0) == 0) {
        std::string name = part.substr(7);
        settings().setStr("accent", name);   // "auto": wallpaper-adaptive; "velocity": ours
        if (name == "auto") {
            Color wc = wallpaperAccent(resolveWallpaper(settings()).path);
            S::gsSetString(IFACE, "accent-color", nearestGnomeAccent(wc));
        } else {
            S::gsSetString(IFACE, "accent-color", name == "velocity" ? "blue" : name);
        }
        saveSettings();           // the shell and the other apps take the accent again
        applyGlass(settings());   // this window too, now
    } else if (part.rfind("glass:", 0) == 0) {   // Appearance: the glass's style
        settings().set("glass.style", (float)atoi(part.c_str() + 6));
        saveSettings();
        applyGlass(settings());   // this window too, now
    } else if (part == "arr" || part == "arrw") {   // the screens' arrangement
        const ArrScreen* hitScreen = nullptr;
        for (auto& a : arrShown_)
            if (a.r.contains(mouseX(), mouseY())) hitScreen = &a;
        if (part == "arrw") {   // Wallpaper: which screen
            wallScreen_ = hitScreen ? hitScreen->connector : "";
        } else if (hitScreen && S::canConfigureDisplays()) {
            for (auto& m : S::monitors())
                if (m.connector == hitScreen->connector) {
                    drag_ = "arr";
                    arrDrag_ = m.connector;
                    arrX_ = arrDownX_ = (float)m.x;
                    arrY_ = arrDownY_ = (float)m.y;
                    arrGrabX_ = (mouseX() - arrOX_) / arrK_ - m.x;
                    arrGrabY_ = (mouseY() - arrOY_) / arrK_ - m.y;
                    arrMoved_ = false;
                }
        }
    } else if (part.rfind("wall:", 0) == 0) {
        size_t i = std::stoul(part.substr(5));
        if (i < wallpapers().size()) {
            useWallpaper(wallpapers()[i]);
        } else if (!wallScreen_.empty()) {
            settings().setStr(wallpaperKey(wallScreen_), "procedural");
        } else {
            settings().setStr("wallpaper", "procedural");
            for (auto& m : S::monitors()) settings().setStr(wallpaperKey(m.connector), "");
        }
        saveSettings();
    }
    redraw();
}

void SystemSettings::drag(float x, float y) {
    if (drag_.empty()) return;
    if (drag_ == "arr") {   // a screen in Displays' arrangement
        arrX_ = (x - arrOX_) / arrK_ - arrGrabX_;
        arrY_ = (y - arrOY_) / arrK_ - arrGrabY_;
        arrMoved_ |= std::hypot(arrX_ - arrDownX_, arrY_ - arrDownY_) * arrK_ > 3;
        redraw();
        return;
    }
    auto it = sliderRects_.find(drag_);
    if (it == sliderRects_.end() || it->second.w <= 0) return;
    float v = std::clamp((x - it->second.x - 11) / std::max(1.f, it->second.w - 22), 0.f, 1.f);
    if (Row* r = findRow(drag_); r && r->slide) r->slide(v);
    if (panes()[pane_].key == std::string("sound")) S::refreshAudio();
    redraw();
}

bool SystemSettings::key(const platform::InputEvent& e) {
    if (sheet_.open) {
        if (e.keysym == XKB_KEY_Escape) sheet_.open = false;
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter)
            click(sheet_.risky ? "sheet:cancel" : "sheet:ok", false);
        redraw();
        return true;
    }
    if (popup_.open && e.keysym == XKB_KEY_Escape) { popup_.open = false; redraw(); return true; }
    bool cmd = e.ctrl || e.super;
    if (cmd && (e.keysym == XKB_KEY_f || e.keysym == XKB_KEY_F)) {   // ⌘F: to the Search field
        searching_ = true;
        query_.set(query_.text, 0, query_.text.size());
        caretT0_ = now();
        redraw();
        return true;
    }
    if (searching_) {
        if (e.keysym == XKB_KEY_Escape) {   // gone: all the panes again
            query_ = {};
            search();
            searching_ = false;
            redraw();
            return true;
        }
        if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {   // the first result
            if (!found_.empty()) openTopic(found_[0]);
            searching_ = false;
            redraw();
            return true;
        }
        if (textKey(query_, e, [this] { search(); redraw(); })) {
            search();
            sideScroll_ = 0;
            caretT0_ = now();
            redraw();
            return true;
        }
    }
    if ((cmd && e.keysym == XKB_KEY_bracketleft) || (e.alt && e.keysym == XKB_KEY_Left)) { back(); return true; }
    if ((cmd && e.keysym == XKB_KEY_bracketright) || (e.alt && e.keysym == XKB_KEY_Right)) { fwd(); return true; }
    if (!cmd && (e.keysym == XKB_KEY_Up || e.keysym == XKB_KEY_Down)) {
        int n = (int)panes().size();
        openPane((pane_ + (e.keysym == XKB_KEY_Down ? 1 : n - 1)) % n);
        return true;
    }
    return false;
}

void SystemSettings::tick() {
    S::pump();
    if (r().takeDecoded()) redraw();   // wallpaper thumbnails
    if (upd::poll()) redraw();
    if (sysimage::poll()) redraw();
    if (installWhenListed_ && upd::status().state == upd::State::Ready) {
        installWhenListed_ = false;
        upd::install();
    }
    if (mir::poll()) redraw();
    if (mirApplying_ && !mir::busy()) {   // Apply finished: its outcome shows on the page
        mirApplying_ = false;
        closeProgress();
    }
    if (upd::busy() || mir::busy() || !zram::busy().empty()) animate();        // the spinner
    if (!pickResult_.empty() && access(pickResult_.c_str(), F_OK) == 0) {
        std::ifstream f(pickResult_);
        std::string line;
        std::getline(f, line);
        unlink(pickResult_.c_str());
        pickResult_.clear();
        auto take = std::move(pickTake_);
        if (take) take(line.empty() ? std::vector<std::string>{} : std::vector<std::string>{line});
    }
    float t = now();
    if (searching_) {   // caret blink
        bool phase = std::fmod(t - caretT0_, 1.f) < 0.55f;
        if (phase != caretPhase_) { caretPhase_ = phase; redraw(); }
    }
    if (graphicsAt_ > 0 && t >= graphicsAt_) {
        graphicsAt_ = -1;
        redraw();
    }
    if (graphicsAt_ > 0) animate();
    std::string k = panes()[pane_].key;
    // (while Wi-Fi looks for networks: often, so the list fills and the spinner stops when it is done)
    float every = k == "sound" ? 1.f : k == "wifi" && S::wifiScanning() ? 0.7f : k == "wifi" || k == "bluetooth" ? 2.5f
        : 5.f;
    if (drag_.empty() && !popup_.open && t - lastRefresh_ > every) {
        refreshArea();
        redraw();
    }
    if (k == "wifi" && t - lastScan_ > 20) {
        S::wifiScan();
        lastScan_ = t;
    }
    // a VPN that was asked to connect: NetworkManager answers at once, and gives up later (a wrong password,
    // no answer from the server): then say so
    if (!vpnWatch_.empty() && k == "network") {
        const S::Vpn* v = nullptr;
        for (auto& x : S::vpns())
            if (x.path == vpnWatch_) v = &x;
        if (!v || v->active) vpnWatch_.clear();
        else if (v->connecting) vpnWatchSeen_ = true;
        else if (vpnWatchSeen_ || t - vpnWatchT_ > 20) {
            std::string name = v->name;
            vpnWatch_.clear();
            alert(trf("Couldn't connect to “%1”", name),
                  tr("The VPN server didn't accept the connection. Check the server address, your user name and password, "
                     "and that the network allows VPNs."));
        }
    }
}

} // namespace settings

// One Settings window: a launch while one is open hands it the page (and the activation token, so it
// comes to the front) through this socket and ends; the first one listens on it.
static std::string linksPath() {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    return std::string(rt ? rt : "/tmp") + "/velocity-settings-" + (wd ? wd : "wayland-0") + ".sock";
}

static bool linksAddr(sockaddr_un& a) {
    std::string p = linksPath();
    if (p.size() >= sizeof a.sun_path) return false;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, p.c_str(), p.size() + 1);
    return true;
}

// true: the Settings already open took it (it said "ok")
static bool handToOpen(const std::vector<std::string>& words) {
    sockaddr_un a;
    if (!linksAddr(a)) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    bool ok = false;
    if (connect(fd, (sockaddr*)&a, sizeof a) == 0) {
        const char* tok = getenv("XDG_ACTIVATION_TOKEN");
        Msg m{"open", tok ? tok : ""};
        m.insert(m.end(), words.begin(), words.end());
        std::string s = ipcEncode(m);
        if (send(fd, s.data(), s.size(), MSG_NOSIGNAL) == (ssize_t)s.size()) {
            pollfd pf{fd, POLLIN, 0};
            char buf[8] = {};
            ok = poll(&pf, 1, 2000) > 0 && recv(fd, buf, sizeof buf - 1, 0) > 0 && !strncmp(buf, "ok", 2);
        }
    }
    close(fd);
    return ok;
}

static int listenForLinks() {
    sockaddr_un a;
    if (!linksAddr(a)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    if (bind(fd, (sockaddr*)&a, sizeof a) != 0) {   // left by one that ended (or doesn't answer): ours now
        unlink(a.sun_path);
        if (bind(fd, (sockaddr*)&a, sizeof a) != 0) { close(fd); return -1; }
    }
    if (listen(fd, 8) != 0) { close(fd); return -1; }
    return fd;
}

int main(int argc, char** argv) {
    // the words (a page, a settings:// link) without the options App::run reads; scripted and
    // screenshot runs (tests) always get a window of their own
    std::vector<std::string> words;
    bool own = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--screenshot" || a == "--script") own = true;
        if (a == "--scale" || a == "--screenshot" || a == "--frames" || a == "--script" || a == "--icons" ||
            a == "--blur") i++;
        else if (a.rfind("--", 0) != 0) words.push_back(a);
    }
    int links = -1;
    if (!own) {
        if (handToOpen(words)) return 0;
        links = listenForLinks();
    }
    settings::SystemSettings app;
    app.takeLinks(links);
    int r = app.run(argc, argv);
    if (links >= 0) {   // closed: the next launch opens a window of its own
        sockaddr_un a;
        if (linksAddr(a)) unlink(a.sun_path);
        close(links);
    }
    return r;
}
