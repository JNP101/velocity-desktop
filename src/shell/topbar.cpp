// The menu bar made real: the Velocity menu (Sleep / Restart / Shut Down / Lock /
// Log Out through GNOME's session manager or logind, Recent Items, Force Quit,
// Software Update in System Settings), the desktop's menus (Empty Trash...), the
// status-item menus (Wi-Fi networks, Bluetooth devices, battery and energy
// mode, Focus), Notification Center under the clock (calendar + the
// notifications received) and the alerts that confirm destructive commands.
#include "shell/shell.h"
#include "sphere/appindex.h"
#include "sphere/keyboard.h"
#include "sphere/sysinfo.h"
#include "sphere/system.h"

#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <cmath>
#include <csignal>
#include <ctime>
#include <unistd.h>

namespace shell {

using namespace text;
using namespace sphere;

namespace {
// panel text (calendar, notifications, alerts): follows the appearance
Color panelInk() { return isDark() ? Color::white(0.92f) : Color::black(0.85f); }


} // namespace

// the keys System Settings > Keyboard set for switching layouts (an xkb grp: option), as menus show keys
static std::string switchShortcut() {
    std::string o = kbd::switchOption();
    if (o.empty() || o == "grp:win_space_toggle") return "\u2318Space";
    if (o == "grp:alt_shift_toggle") return "\u2325\u21E7";
    if (o == "grp:ctrl_shift_toggle") return "\u2303\u21E7";
    if (o == "grp:ctrl_space_toggle") return "\u2303Space";
    if (o == "grp:alt_space_toggle") return "\u2325Space";
    if (o == "grp:caps_toggle") return "\u21EA";
    return "";
}

// a codepoint that sticks to the one before it (Thai vowel / tone marks, other combining marks)
static bool attached(uint32_t c) {
    return (c >= 0x0300 && c <= 0x036F) || c == 0x0E31 || (c >= 0x0E34 && c <= 0x0E3A) ||
        (c >= 0x0E47 && c <= 0x0E4E) ||
           c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F);
}

std::vector<std::string> wrapLines(TextSystem& ts, Font f, float size, const std::string& s, float maxW) {
    std::vector<std::string> out;
    std::string line, word;
    // a word wider than a line goes by characters (Thai and CJK have no spaces between words)
    auto breakWord = [&] {
        size_t i = 0;
        std::string chunk;
        while (i < word.size()) {
            // one cluster: a codepoint and the marks attached to it
            size_t j = i;
            do {
                unsigned char c0 = (unsigned char)word[j];
                size_t len = c0 < 0x80 ? 1 : c0 < 0xE0 ? 2 : c0 < 0xF0 ? 3 : 4;
                j = std::min(word.size(), j + len);
                if (j >= word.size()) break;
                unsigned char n0 = (unsigned char)word[j];
                uint32_t cp = n0 < 0x80 ? n0 : n0 < 0xE0 ? ((n0 & 0x1F) << 6) | (word[j + 1] & 0x3F)
                            : n0 < 0xF0 && j + 2 < word.size()
                                ? ((n0 & 0x0F) << 12) | ((word[j + 1] & 0x3F) << 6) | (word[j + 2] & 0x3F)
                            : 0;
                if (!attached(cp)) break;
            } while (true);
            std::string cl = word.substr(i, j - i);
            std::string t = line.empty() ? chunk + cl : line + chunk + cl;
            if (!(line.empty() && chunk.empty()) && ts.measure(f, size, t) > maxW) {
                std::string done = line + chunk;
                while (!done.empty() && done.back() == ' ') done.pop_back();
                out.push_back(done);
                line.clear();
                chunk = cl;
            } else chunk += cl;
            i = j;
        }
        line += chunk;
        word.clear();
    };
    auto flushWord = [&] {
        if (word.empty()) return;
        std::string t = line.empty() ? word : line + " " + word;
        if (ts.measure(f, size, t) <= maxW) line = t;
        else if (ts.measure(f, size, word) <= maxW) { out.push_back(line); line = word; }
        else {
            if (!line.empty()) line += " ";
            breakWord();
            return;
        }
        word.clear();
    };
    for (char c : s) {
        if (c == ' ') flushWord();
        else if (c == '\n') { flushWord(); out.push_back(line); line.clear(); }
        else word += c;
    }
    flushWord();
    if (!line.empty()) out.push_back(line);
    return out;
}

// ================================================================== menus
std::vector<MenuEntry> Shell::sphereMenu() const {
    auto sep = separator();
    if (recovery_)
        return {{tr("Startup Disk…"), "", SStartupDisk}, sep,
                {tr("Restart…"), "", SRestart}, optionItem({tr("Restart"), "", SRestartNow}),
                {tr("Shut Down…"), "", SShutDown}, optionItem({tr("Shut Down"), "", SShutDownNow})};
    // made each time the menu is drawn: follows the language
    // ⌥ items (optionItem) take the place of the one before them while ⌥ is held: the whole story instead
    // of the small window, and no question before restarting, shutting down or logging out
    static std::vector<MenuEntry> cached;
    static double cachedAt = -10.0;
    double tNow = motion::now();
    if (!cached.empty() && tNow - cachedAt < 2.0) return cached;
    std::vector<MenuEntry> m = {{tr("About This Computer"), "", SAbout},
                                optionItem({tr("System Information…"), "", SSystemInfo}), sep,
                                {tr("System Settings…"), "", SSettings}};
    m.push_back({tr("Software Update…"), "", SSoftwareUpdate});   // System Settings ▸ General ▸ Software Update
    m.push_back(sep);
    // Recent Items: the apps opened last (Launchpad / Dock)
    auto rec = apps::recent();
    MenuEntry hdr{tr("Recent Items")};
    hdr.header = true;
    m.push_back(hdr);
    int n = 0;
    for (const auto& id : rec) {
        if (n >= 5) break;
        for (const auto& a : apps::all())
            if (a.id == id) { m.push_back({a.displayName(), "", SRecent0 + n}); n++; break; }
    }
    if (n == 0) m.push_back({tr("No Recent Items"), "", 0, false, true});
    m.push_back(sep);
    m.push_back({tr("Force Quit…"), "⌥⌘Esc", SForceQuit});   // (the fonts have no ⎋)
    m.push_back(sep);
    m.push_back({tr("Sleep"), "", SSleep});
    m.push_back({tr("Restart…"), "", SRestart});
    m.push_back(optionItem({tr("Restart"), "", SRestartNow}));
    m.push_back({tr("Shut Down…"), "", SShutDown});
    m.push_back(optionItem({tr("Shut Down"), "", SShutDownNow}));
    m.push_back(sep);
    m.push_back({tr("Lock Screen"), "⌃⌘Q", SLock});
    const char* user = getenv("USER");
    m.push_back({trf("Log Out %1…", user ? user : ""), "⇧⌘Q", SLogOut});
    m.push_back(optionItem({trf("Log Out %1", user ? user : ""), "⌥⇧⌘Q", SLogOutNow}));
    cached = m;
    cachedAt = tNow;
    return m;
}

// What the menu bar shows when no app is focused (the desktop "is" Files).
std::vector<Menu> Shell::desktopMenus() const {
    auto sep = separator();
    if (recovery_)
        return {{tr("Recovery"), {{tr("Show Recovery Options"), "", SRecoveryShow}}},
                {tr("Utilities"), {{tr("Disk Utility"), "", SDiskUtility}, {tr("Terminal"), "", SNewTerminal},
                                   {tr("Logs"), "", SLogs}, sep, {tr("Startup Disk…"), "", SStartupDisk}}}};
    MenuEntry empty{tr("Empty Trash…"), "⇧⌘⌫", SEmptyTrash};
    empty.disabled = !trashFull_;
    MenuEntry emptyNow = optionItem({tr("Empty Trash"), "⌥⇧⌘⌫", SEmptyTrashNow});   // without asking
    emptyNow.disabled = !trashFull_;
    // made again whenever the bar is drawn or a menu opens (nothing compares these labels): follows the language
    return {
        {tr("Files"), {{trf("About %1", "Velocity OS"), "", SAbout}, sep, {tr("Settings…"), "⌘,", SSettings}, sep,
                       empty, emptyNow, sep,
                       {trf("Quit %1", "Velocity Shell"), "⌘Q", SQuitShell}}},
        {tr("File"), {{tr("New Files Window"), "⌘N", SNewFiles}, {tr("New Terminal"), "⌘T", SNewTerminal}}},
        {tr("Edit"), {{tr("Undo"), "⌘Z", 0, false, true}, {tr("Copy"), "⌘C", 0, false, true},
                      {tr("Paste"), "⌘V", 0, false, true}}},
        {trc("menu", "View"), {{tr("as Icons"), "⌘1", 0, false, true}, {tr("as List"), "⌘2", 0, false, true}}},
        {tr("Go"), {{tr("Home"), "⇧⌘H", SGoHome}, {tr("Desktop"), "⇧⌘D", SGoDesktop},
                    {tr("Documents"), "⇧⌘O", SGoDocuments},
                    {tr("Downloads"), "⌥⌘L", SGoDownloads}, {tr("Applications"), "⇧⌘A", SLaunchpad},
                    optionItem({tr("Library"), "⇧⌘L", SGoLibrary}, MenuEntry::OptOnly)}},
        {tr("Window"), {{tr("Minimize"), "⌘M", 0, false, true}, {tr("Zoom"), "", 0, false, true}, sep,
                        {"Mission Control", "F3", SMissionControl}}},
        {tr("Help"), {{trf("%1 Help", "Velocity"), "", SHelp}}},
    };
}

void Shell::shellAction(int action) {
    std::string home = sysinfo::homeDir();
    auto failed = [this](const std::string& what) {
        return [this, what](bool ok, const std::string& err) {
            if (!ok && err.find("NotAuthorized") == std::string::npos && err.find("Cancel") == std::string::npos)
                notify(what, err.empty() ? tr("The request failed.") : err, 8, "Settings");
        };
    };
    if (action >= SRecent0 && action < SRecent0 + 5) {
        auto rec = apps::recent();
        int k = action - SRecent0, n = 0;
        for (const auto& id : rec)
            for (const auto& a : apps::all())
                if (a.id == id) {
                    if (n++ == k) { launchApp(a); return; }
                    break;
                }
        return;
    }
    switch (action) {
    case SAbout: openAbout(); break;
    case SSystemInfo: startApp("systeminfo"); break;
    case SGoLibrary: startApp("files", home + "/.local/share"); break;
    case SRestartNow: sys::sessionAction(sys::SessionAction::Restart, failed(tr("Restart"))); break;
    case SShutDownNow: sys::sessionAction(sys::SessionAction::ShutDown, failed(tr("Shut Down"))); break;
    case SLogOutNow: sys::sessionAction(sys::SessionAction::LogOut, failed(tr("Log Out"))); break;
    case SEmptyTrashNow:
        if (sys::trashCount()) {
            sys::emptyTrash();
            trashChecked_ = -10;
        }
        break;
    case SSettings: startApp("settings"); break;
    case SRecoveryShow: startApp("recovery"); break;
    case SStartupDisk: startApp("recovery", "startup"); break;
    case SDiskUtility: startApp("diskutil"); break;
    case SLogs: startApp("recovery", "logs"); break;
    case SNewFiles: startApp("files"); break;
    case SNewTerminal: startApp("terminal"); break;
    case SGoHome: startApp("files", home); break;
    case SGoDesktop: startApp("files", home + "/Desktop"); break;
    case SGoDocuments: startApp("files", home + "/Documents"); break;
    case SGoDownloads: startApp("files", home + "/Downloads"); break;
    case SGoApps: startApp("files", "/usr/share/applications"); break;
    case SLaunchpad: openLaunchpad(); break;
    case SMissionControl: openMissionControl(); break;
    case SSoftwareUpdate: startApp("settings", "softwareupdate"); break;
    case SForceQuit: openForceQuit(); break;
    case SSleep: sys::sessionAction(sys::SessionAction::Sleep, failed(tr("Sleep"))); break;
    case SLock:   // through logind (which tells everyone; its Lock signal starts the lock screen), else directly
        if (hasLoginSession_)
            sys::sessionAction(sys::SessionAction::Lock, [this](bool ok, const std::string&) { if (!ok) lockScreen(); });
        else
            lockScreen();
        break;
    case SRestart:
    case SShutDown:
    case SLogOut: {
        auto act = action == SRestart ? sys::SessionAction::Restart
                 : action == SShutDown ? sys::SessionAction::ShutDown : sys::SessionAction::LogOut;
        const std::string& what = action == SRestart ? tr("Restart") : action == SShutDown ? tr("Shut Down")
            : tr("Log Out");
        if (sys::hasSessionManager()) {   // GNOME shows its own confirmation (and a 60 s countdown)
            sys::sessionAction(act, failed(what));
        } else {
            const std::string& q = action == SRestart ? tr("Are you sure you want to restart your computer now?")
                                 : action == SShutDown ? tr("Are you sure you want to shut down your computer now?")
                                 : tr("Are you sure you want to quit all applications and log out now?");
            showAlert(q, tr("Applications that are open will be closed."), what, true,
                      [act, f = failed(what)] { sys::sessionAction(act, f); });
        }
        break;
    }
    case SEmptyTrash: {
        size_t n = sys::trashCount();
        if (!n) break;
        showAlert(trn("Are you sure you want to permanently erase the %1 item in the Trash?",
                      "Are you sure you want to permanently erase the %1 items in the Trash?", (long long)n),
                  tr("You can't undo this action."), tr("Empty Trash"), true, [this] {
                      sys::emptyTrash();
                      trashChecked_ = -10;   // the Dock icon follows on the next tick
                  });
        break;
    }
    case SQuitShell: dpy_.quit(); break;
    case SHelp: {
        char exe[4096];
        ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
        std::string dir = k > 0 ? std::string(exe, (size_t)k) : "";
        dir = dir.substr(0, dir.rfind('/'));
        for (std::string p : {dir + "/../README.md", dir + "/README.md", dir + "/../share/doc/sphere/README.md"})
            if (access(p.c_str(), R_OK) == 0) {
                char* real = realpath(p.c_str(), nullptr);
                std::string uri = "file://" + std::string(real ? real : p.c_str());
                free(real);
                platform::Surface* from = views_[single_ ? PWall : PBar].surf;
                dpy_.activationToken(from, "org.velocityos.help", [uri](std::string token) {
                    apps::openUri(uri, token);
                });
                return;
            }
        notify(trf("%1 Help", "Velocity"), tr("The README wasn't found next to velocity-shell."), 8, "Settings");
        break;
    }
    case SUnavailable: notify(tr("Not in this preview"), tr("That command isn't implemented yet."), 8, "Settings");
        break;
    }
}

// --------------------------------------------------------- status menus
void Shell::statusClick(const std::string& h) {
    if (h == "status:control") {
        ccOpen_ = !ccOpen_;
        ccDetail_.clear();   // opens on the grid
        if (ccOpen_ && (now() - lastPwrRef_ > 8.f || now() - lastMediaRef_ > 8.f)) {
            pendingRefresh_ = "status:control";
            pendingRefreshAt_ = now() + 0.35f;
        }
    }
    else if (h == "status:clock") ncOpen_ = !ncOpen_;
    else if (h == "status:search") openSpotlight();
    else if (h == "status:record") compositorCtl("record stop");   // (the shell hears back when it is saved)
    else if (h.rfind("status:tray:", 0) == 0) openTrayMenu(h);
    else openStatusMenu(h);
}

// A tray icon: its menu, on a click; one without a menu is activated
// (shows its window). The menu comes over D-Bus, so it opens when the answer is back.
void Shell::openTrayMenu(const std::string& h) {
    std::string key = h.substr(12);
    menuOpen_ = -1;
    ccOpen_ = false;
    ncOpen_ = false;
    Rect at = hitRect(h);
    auto activate = [this, key, at] { tray_.activate(key, (int)at.cx(), (int)at.bottom()); };
    tray_.menu(key, [this, h, key, activate](std::vector<TrayEntry> es) {
        if (es.empty()) {
            activate();
            return;
        }
        if (menuOpen_ >= 0 || !dockMenuFor_.empty() || ccOpen_ || ncOpen_) return;   // something else opened meanwhile
        dockMenu_.clear();
        dockMenuFns_.clear();
        for (const auto& e : es) {
            if (e.separator) {
                dockMenu_.push_back(separator());
                dockMenuFns_.push_back(nullptr);
                continue;
            }
            MenuEntry m{e.label, "", e.enabled ? 1 : 0, false, !e.enabled};
            m.header = e.header;
            m.checked = e.checked;
            dockMenu_.push_back(m);
            int id = e.id;
            dockMenuFns_.push_back(e.header || !e.enabled ? std::function<void()>() : [this, key, id] {
                tray_.menuEvent(key, id);
            });
        }
        dockMenuFor_ = h;
        redrawAll();
    });
}

// a Bluetooth device's symbol from the icon name BlueZ gives it (freedesktop names)
static std::string btSymbol(const std::string& icon) {
    if (icon.find("headset") != std::string::npos || icon.find("headphones") != std::string::npos) return "headphones";
    if (icon.find("audio") != std::string::npos) return "hifispeaker.fill";
    if (icon.find("keyboard") != std::string::npos) return "keyboard.fill";
    if (icon.find("mouse") != std::string::npos || icon.find("tablet") != std::string::npos)
        return "computermouse.fill";
    if (icon.find("gaming") != std::string::npos || icon.find("joystick") != std::string::npos)
        return "gamecontroller.fill";
    if (icon.find("phone") != std::string::npos) return "smartphone";
    if (icon.find("computer") != std::string::npos) return "desktopcomputer";
    if (icon.find("printer") != std::string::npos) return "printer.fill";
    if (icon.find("camera") != std::string::npos) return "camera.fill";
    return "bluetooth";
}

// Joins a Wi-Fi network from a menu: NetworkManager answers at once and connects after that, so
// how it goes is watched (checkWifiJoin) - the bar's Wi-Fi icon goes through its tiers meanwhile.
void Shell::joinWifi(const std::string& ssid) {
    wifiJoining_ = ssid;
    wifiJoinAt_ = now();
    sys::wifiConnect(ssid, "", [this, ssid](bool ok, const std::string& err) {
        if (!ok && wifiJoining_ == ssid) {
            wifiJoining_.clear();
            notify(trf("Couldn't join “%1”", ssid), err.empty() ? tr("The request failed.") : err, 101, "");
        }
        statusChecked_ = -10;
        redrawAll();
    });
    statusChecked_ = -10;
    redrawAll();
}

// (after each status refresh while joining) joined, or given up on
void Shell::checkWifiJoin() {
    if (wifiJoining_.empty()) return;
    float t = now() - wifiJoinAt_;
    // joined: the active connection's name is the network's (a profile may be named otherwise: then
    // the network list says which one is up)
    auto joined = [&] {
        const sys::Wifi& w = sys::wifi();
        if (w.current == wifiJoining_) return true;
        if (w.connecting || w.current.empty() || t < 1.5f) return false;
        sys::refreshNetwork();
        for (const auto& n : sys::wifi().nets)
            if (n.active && n.ssid == wifiJoining_) return true;
        return false;
    };
    const sys::Wifi& w = sys::wifi();
    if (joined()) {
        wifiJoining_.clear();
        redrawAll();
    } else if ((t > 4 && !w.connecting) || t > 45 || !w.enabled) {
        std::string ssid = wifiJoining_;
        wifiJoining_.clear();
        if (w.enabled)
            notify(trf("Couldn't join “%1”", ssid), tr("The network didn't accept the connection."), 101, "");
        redrawAll();
    }
}

void Shell::openStatusMenu(const std::string& h, bool fromRefresh) {
    dockMenu_.clear();
    dockMenuFns_.clear();
    menuOpen_ = -1;
    ccOpen_ = false;
    ncOpen_ = false;
    // ⌥ held: the details too (the network's addresses, the devices', the battery's condition); made again as
    // ⌥ changes (Shell::draw)
    const bool alt = dpy_.altHeld();
    dockMenuAlt_ = alt;
    auto add = [&](const std::string& label, std::function<void()> fn, bool checked = false, const std::string& right =
                   "") {
        MenuEntry e{label, right, fn ? 1 : 0, false, !fn};
        e.checked = checked;
        dockMenu_.push_back(e);
        dockMenuFns_.push_back(std::move(fn));
    };
    // a Wi-Fi network row: round badge with the signal, lock when secured
    auto addNet = [&](const sys::WifiNet& n, std::function<void()> fn) {
        MenuEntry e{n.ssid, "", 1};
        e.icon = sys::wifiSymbol(n.strength);   // the symbol dims its own empty tiers
        e.iconOn = n.active;
        e.busy = n.ssid == wifiJoining_;        // joining it: a spinner where the lock is
        if (n.secure) e.trailing = "lock.fill";
        dockMenu_.push_back(e);
        dockMenuFns_.push_back(std::move(fn));
    };
    auto info = [&](const std::string& label) {   // grey, not clickable
        add(label, nullptr);
    };
    auto header = [&](const std::string& label, const std::string& right = "", bool busy = false) {
        MenuEntry e{label, right};
        e.header = true;
        e.busy = busy;   // a spinner at its end (looking for networks)
        dockMenu_.push_back(e);
        dockMenuFns_.push_back(nullptr);
    };
    auto sep = [&] { dockMenu_.push_back(separator()); dockMenuFns_.push_back(nullptr); };
    auto settingsPane = [this](const char* pane) { return [this, pane] { startApp("settings", pane); }; };
    auto detail = [&](const std::string& label, const std::string& value) {   // ⌥: grey, its value on the right
        if (!value.empty()) add(label, nullptr, false, value);
    };

    if (h == "status:wifi") {
        if (fromRefresh) {
            sys::refreshNetwork();
            lastNetRef_ = now();
        } else {
            sys::wifiScan();   // async D-Bus, non-blocking
            if (now() - lastNetRef_ > 8.f) {
                pendingRefresh_ = "status:wifi";
                pendingRefreshAt_ = now() + 0.35f;
            }
        }
        const sys::Wifi& w = sys::wifi();
        const bool scanning = w.enabled && sys::wifiScanning();
        if (!w.present) {
            header("Wi-Fi");
            info(tr("No Wi-Fi hardware found"));
        } else {
            header("Wi-Fi", w.enabled ? tr("On") : tr("Off"));
            if (alt) {
                detail(tr("Interface Name"), w.device);
                for (const auto& n : sys::netDevices())
                    if (n.iface == w.device) detail(tr("Address"), n.mac);
            }
            add(w.enabled ? tr("Turn Wi-Fi Off") : tr("Turn Wi-Fi On"), [this, on = !w.enabled] {
                sys::setWifiEnabled(on);
                statusChecked_ = -10;
            });
            if (w.enabled) {
                std::vector<sys::WifiNet> known, other;
                for (const auto& n : w.nets) (n.known || n.active ? known : other).push_back(n);
                auto net = [&](const sys::WifiNet& n) {
                    if (n.active) {
                        addNet(n, settingsPane("wifi"));
                        if (alt)
                            if (sys::WifiDetails d = sys::wifiDetails(); d.ok) {
                                detail(tr("IP Address"), d.ip);
                                detail(tr("Router"), d.router);
                                detail(tr("Security"), d.security == "None" ? tr("None") : d.security);
                                detail("BSSID", d.bssid);
                                if (d.channel)
                                    detail(tr("Channel"), trf("%1 (%2 GHz)", d.channel,
                                                              d.frequency >= 5925 ? "6" : d.frequency >= 4900 ? "5"
                                                              : "2.4"));
                                detail(tr("Signal"), std::to_string(d.strength) + "%");
                                if (d.txRate > 0) detail(tr("Transmit Rate"), trf("%1 Mb/s", d.txRate));
                            }
                    } else if (n.known || !n.secure) {
                        std::string ssid = n.ssid;
                        addNet(n, [this, ssid] { joinWifi(ssid); });
                    } else {   // needs a password: System Settings asks for it
                        addNet(n, settingsPane("wifi"));
                    }
                };
                if (!known.empty()) {
                    sep();
                    header(tr("Known Networks"), "", scanning && other.empty());
                    for (size_t i = 0; i < known.size() && i < 6; i++) net(known[i]);
                }
                if (!other.empty()) {
                    sep();
                    header(tr("Other Networks"), "", scanning);
                    for (size_t i = 0; i < other.size() && i < 6; i++) net(other[i]);
                }
                if (known.empty() && other.empty()) {
                    sep();
                    header(tr("Looking for networks…"), "", scanning);
                }
                if (!w.current.empty()) {
                    sep();
                    add(trf("Disconnect from %1", w.current), [] { sys::wifiDisconnect(); });
                }
            }
        }
        sep();
        add(tr("Wi-Fi Settings…"), settingsPane("wifi"));
    } else if (h == "status:vpn") {
        if (fromRefresh) { sys::refreshNetwork(); lastNetRef_ = now(); }
        else if (now() - lastNetRef_ > 8.f) { pendingRefresh_ = "status:vpn"; pendingRefreshAt_ = now() + 0.35f; }
        const auto& vs = sys::vpns();
        int up = 0;
        for (auto& v : vs) up += v.active;
        header(tr("VPN"), up ? tr("Connected") : tr("Not Connected"));
        for (auto& v : vs) {
            std::string path = v.path;
            bool on = v.active || v.connecting;
            add(v.connecting ? trf("%1 (Connecting…)", v.name) : v.name, [this, path, on] { vpnSwitch(path, !on); },
                v.active,
                v.kind);
        }
        sep();
        add(tr("VPN Settings…"), settingsPane("network"));
    } else if (h == "status:bt") {
        if (fromRefresh) { sys::refreshBluetooth(); lastBtRef_ = now(); }
        else if (now() - lastBtRef_ > 8.f) { pendingRefresh_ = "status:bt"; pendingRefreshAt_ = now() + 0.35f; }
        const sys::Bluetooth& b = sys::bluetooth();
        header(tr("Bluetooth"), b.present ? (b.powered ? tr("On") : tr("Off")) : "");
        if (!b.present) {
            info(tr("No Bluetooth hardware found"));
        } else {
            add(b.powered ? tr("Turn Bluetooth Off") : tr("Turn Bluetooth On"), [this, on = !b.powered] {
                sys::setBluetoothPowered(on);
                statusChecked_ = -10;
            });
            std::vector<sys::BtDev> paired;
            for (const auto& d : b.devices)
                if (d.paired) paired.push_back(d);
            if (b.powered && !paired.empty()) {
                sep();
                header(tr("Devices"));
                for (const auto& d : paired) {
                    std::string path = d.path, name = d.name;
                    bool conn = d.connected, busy = btBusy_.count(path) > 0;
                    // (busy shows on the badge only: words here would widen the menu and move it)
                    std::string right = d.battery >= 0 && !busy ? std::to_string(d.battery) + "%" : "";
                    // a badge with what it is, blue while connected, a spinner while it connects; the menu
                    // stays open and follows it (as Control Center's would)
                    MenuEntry e{d.name, right, 1};
                    e.icon = btSymbol(d.icon);
                    e.iconOn = conn;
                    e.busy = busy;
                    e.keepOpen = true;
                    dockMenu_.push_back(e);
                    std::string address = d.address;
                    dockMenuFns_.push_back([this, path, conn, name] {
                        if (btBusy_.count(path)) return;
                        btBusy_.insert(path);
                        sys::btConnect(path, !conn, [this, path, name](bool ok, const std::string& err) {
                            btBusy_.erase(path);
                            if (!ok) notify(trf("Couldn't connect to “%1”", name),
                                            err.empty() ? tr("The request failed.") : err, 121, "");
                            // how it went, in the open menu
                            if (dockMenuFor_ == "status:bt") openStatusMenu("status:bt");
                            redrawAll();
                        });
                        redrawAll();
                    });
                    if (alt) detail(tr("Address"), address);
                }
            }
        }
        sep();
        add(tr("Bluetooth Settings…"), settingsPane("bluetooth"));
    } else if (h == "status:battery") {
        if (fromRefresh) { sys::refreshPower(); lastPwrRef_ = now(); }
        else if (now() - lastPwrRef_ > 8.f) { pendingRefresh_ = "status:battery"; pendingRefreshAt_ = now() + 0.35f; }
        const sys::Power& p = sys::power();
        header(tr("Battery"), p.hasBattery ? std::to_string((int)std::lround(p.percent)) + "%" : "");
        if (p.hasBattery) {
            std::string state;
            if (p.full) state = tr("Fully Charged");
            else if (p.secondsLeft > 0) {
                int64_t m = p.secondsLeft / 60;
                char mm[8];
                snprintf(mm, sizeof mm, "%02lld", (long long)(m % 60));
                // %1:%2 is hours:minutes
                state = p.charging ? trf("%1:%2 until full", (long long)(m / 60), mm)
                    : trf("%1:%2 remaining", (long long)(m / 60), mm);
            } else state = p.charging ? tr("Charging") : tr("Calculating…");
            info(state);
            info(trf("Power Source: %1", p.onAC ? tr("Power Adapter") : tr("Battery")));
            if (alt) {   // its health, as UPower reads it from the battery
                if (p.health >= 0) {
                    detail(tr("Condition"), p.health >= 80 ? tr("Normal") : tr("Service Recommended"));
                    detail(tr("Maximum Capacity"), std::to_string((int)std::lround(p.health)) + "%");
                }
                if (p.cycles >= 0) detail(tr("Cycle Count"), std::to_string(p.cycles));
            }
        }
        if (!p.profiles.empty()) {
            sep();
            header(tr("Energy Mode"));
            auto mode = [&](const char* id, const std::string& label) {
                if (std::find(p.profiles.begin(), p.profiles.end(), id) == p.profiles.end()) return;
                std::string pid = id;
                add(label, [this, pid] { sys::setPowerProfile(pid); redrawAll(); }, p.profile == id);
            };
            mode("power-saver", tr("Low Power"));
            mode("balanced", tr("Automatic"));
            mode("performance", tr("High Power"));
        }
        sep();
        add(tr("Battery Settings…"), settingsPane("battery"));
    } else if (h == "status:share") {
        header(tr("Screen Sharing"));
        // screenshare.cpp keeps "An app" / "Your screen" (English) for what it doesn't know: translated here
        std::string app = tr(sharing_.app);
        bool whole = sharing_.what.empty() || sharing_.what == "Your screen";
        info(whole ? trf("%1 is sharing your screen", app) : trf("%1 is sharing “%2”", app, tr(sharing_.what)));
        sep();
        add(tr("Stop Sharing"), [this] { stopSharing(); });
    } else if (h == "status:mic" || h == "status:camera") {
        bool cam = h == "status:camera";
        const auto& users = cam ? privacy_.camera() : privacy_.mic();
        if (users.empty()) return;
        header(cam ? tr("Camera") : tr("Microphone"));
        // each app, and the device it uses on the right
        for (const auto& u : users) {
            std::string label = u.app;
            if (alt && u.pid > 0) label += "  (" + std::to_string(u.pid) + ")";
            add(label, nullptr, false, u.device);
        }
        sep();
        const char* link = cam ? "settings://privacy/camera" : "settings://privacy/microphone";
        add(tr("Privacy & Security Settings…"), [this, link] { startApp("settings", link); });
    } else if (h == "status:input") {
        header(tr("Input Sources"));
        for (int i = 0; i < (int)inputLayouts_.size(); i++) {
            const auto& l = inputLayouts_[i];
            add(l.second.empty() ? l.first : l.second, [this, i] { setInputLayout(i); }, i == inputLayout_,
                layoutBadge(i));
        }
        sep();
        add(tr("Next Input Source"), [this] {
            setInputLayout((inputLayout_ + 1) % std::max<int>(1, (int)inputLayouts_.size()));
        },
            false, switchShortcut());
        add(tr("Keyboard Settings…"), settingsPane("keyboard"));
    } else if (h == "status:desktops") {
        header(tr("Desktops"));
        for (int i = 0; i < (int)desktops_.size(); i++) {
            const DesktopInfo& d = desktops_[i];
            std::string right = d.windows == 0 ? tr("No Windows") : trn("%1 window", "%1 windows", d.windows);
            add(d.name, [i] { compositorCtl("space " + std::to_string(i)); }, i == desktop_, right);
        }
        add(tr("New Desktop"), [] { compositorCtl("space new go"); }, false, "");
        // the window in front, to another desktop (it goes along)
        if (activeForeign() || activeClient()) {
            sep();
            header(tr("Move Window To"));
            for (int i = 0; i < (int)desktops_.size(); i++)
                if (i != desktop_) add(desktops_[i].name, [i] { compositorCtl("space move " + std::to_string(i)); });
            add(tr("New Desktop"), [n = (int)desktops_.size()] { compositorCtl("space move " + std::to_string(n)); });
            add(tr("All Desktops"), [] { compositorCtl("space all"); }, desktopAll_);   // it stays as desktops change
        }
        sep();
        add(tr("Mission Control"), [this] { openMissionControl(); }, false, "");
    } else if (h == "status:focus") {
        header(tr("Focus"));
        add(tr("Do Not Disturb"), [this] { ccToggle("focus"); }, doNotDisturb());
        sep();
        add(tr("Focus Settings…"), settingsPane("focus"));
    } else {
        return;
    }
    dockMenuFor_ = h;
    redrawAll();
}

// ==================================================== notification center
void Shell::drawNotificationCenter() {
    ncAppear_ = tweenTo(ncTw_, ncOpen_, motion::kMove, motion::kQuick);
    if (ncAppear_ <= 0) {   // shut: the next opening starts afresh
        ncGhosts_.clear();
        ncY_.clear();
        ncFade_.clear();
        return;
    }
    float e = ncAppear_;
    BlurFx fx{this, 1 - e};   // blurs in as it appears, out as it goes
    const float PW = 344, y0 = kMenuBarH + 8;
    const float x0 = W_ - PW - 10 + (1 - e) * (ncOpen_ ? 0 : 60);   // going: slides off to the right
    auto& hits = cur_->hits;
    float y = y0;
    // coming in: the widget, the heading and each card in turn, sliding in from the right
    const float tOpen = ncOpen_ ? (float)(motion::now() - ncTw_.t0) / motion::slow() : 9.f;
    int el = 0;
    auto enter = [&](float fade = 1.f) -> float {   // this element's x offset; sets its opacity
        float k = motion::outCubic((tOpen - 0.035f * std::min(el++, 8)) / 0.34f);
        float s = motion::spring(std::max(0.f, tOpen - 0.035f * std::min(el - 1, 8)), 0.45f, 0.8f);
        if (k < 1 || s < 0.999f) animating_ = true;
        R().setOpacity(e * k * fade);
        return (1 - s) * 70;
    };
    const float kGlide = 1 - std::exp(-frameDt_ * 16);
    std::set<std::string> seen;
    // a card's drawn y: glides to `target`; a new one starts at `from` (a stack opening) and fades in
    auto glide = [&](const std::string& key, float target, float from) -> float {
        seen.insert(key);
        auto it = ncY_.find(key);
        bool settled = tOpen > 0.6f;   // a card new while the panel was already up
        if (it == ncY_.end()) {
            it = ncY_.emplace(key, settled ? from : target).first;
            ncFade_[key] = settled ? 0.f : 1.f;
        }
        it->second += (target - it->second) * kGlide;
        if (std::fabs(target - it->second) < 0.3f) it->second = target;
        else animating_ = true;
        float& fd = ncFade_[key];
        fd = std::min(1.f, fd + frameDt_ / std::max(0.05f, 0.22f * motion::slow()));
        if (fd < 1) animating_ = true;
        return it->second;
    };

    // ---- calendar widget
    time_t now = time(nullptr);
    tm lt{};
    localtime_r(&now, &lt);
    tm first = lt;
    first.tm_mday = 1;
    mktime(&first);
    int lead = first.tm_wday;   // Sunday first, as in en_US
    tm nextm = first;
    nextm.tm_mon += 1;
    mktime(&nextm);
    int days = (int)std::lround(difftime(mktime(&nextm), mktime(&first)) / 86400.0);
    int rows = (lead + days + 6) / 7;
    const float cell = (PW - 32) / 7, rowH = 24;
    float ch = 16 + 20 + 20 + rows * rowH + 12;
    float cdx = enter();
    Rect card{x0 + cdx, y, PW, ch};
    fx.r = {x0 - 4, y0 - 4, PW + 8, H_ - y0};
    R().shadow(card.offset(0, 10), 24, 26, Color::black(isDark() ? 0.35f : 0.18f));
    R().glass(card, 24, menuGlass());
    popoverBorder(R(), card, 24);
    hits.push_back({"nc:card", card});
    // month and year in the language (Thai: the Buddhist-era year)
    std::string month = i18n::monthName(lt.tm_mon), year = std::to_string(i18n::year(lt.tm_year + 1900));
    float mw = ts_.measure(Bold, 15, month);
    const float cx0 = card.x;
    ts_.drawIn(R(), Bold, 15, {cx0 + 16, y + 14, mw + 2, 20}, month, Color::rgb(255, 69, 58), 0);
    ts_.drawIn(R(), Bold, 15, {cx0 + 16 + mw + 6, y + 14, 120, 20}, year, panelInk(), 0);
    float gy = y + 16 + 22;
    for (int i = 0; i < 7; i++)
        ts_.drawIn(R(), Semibold, 10.5f, {cx0 + 16 + i * cell, gy, cell, 16}, i18n::weekdayInitial(i), fg(0.45f), 1);
    gy += 20;
    for (int d = 1; d <= days; d++) {
        int k = lead + d - 1;
        Rect c{cx0 + 16 + (k % 7) * cell, gy + (k / 7) * rowH, cell, rowH};
        bool today = d == lt.tm_mday;
        if (today) R().rect({c.cx() - 11, c.cy() - 11, 22, 22}, 11, Color::rgb(255, 69, 58));
        bool weekend = k % 7 == 0 || k % 7 == 6;
        ts_.drawIn(R(), today ? Bold : Medium, 12, c, std::to_string(d),
                   today ? Color::white() : weekend ? fg(0.55f) : panelInk(), 1);
    }
    y += ch + 10;

    // ---- notifications
    float hdx = enter();
    ts_.drawIn(R(), Bold, 13, {x0 + hdx + 6, y, 200, 22}, tr("Notifications"), fg(0.95f), 0);
    if (!history_.empty()) {
        const std::string& clear = tr("Clear");
        float cw = std::max(64.f, ts_.measure(Semibold, 11.5f, clear) + 24);
        Rect clr{x0 + hdx + PW - cw, y, cw, 22};
        bool hot = hover_ == "nc:clear";
        R().rect(clr, 11, fg(hot ? 0.22f : 0.12f));
        ts_.drawIn(R(), Semibold, 11.5f, clr, clear, panelInk(), 1);
        hits.push_back({"nc:clear", clr});
    }
    y += 30;
    if (history_.empty()) {
        float edx = enter(ncGhosts_.empty() ? 1.f : 0.f);   // after the last card has gone
        if (!ncGhosts_.empty()) ncFade_.erase("empty");
        float& ef = ncFade_["empty"];
        if (ncGhosts_.empty()) ef = std::min(1.f, ef + frameDt_ / std::max(0.05f, 0.2f * motion::slow()));
        if (ef < 1) animating_ = true;
        R().setOpacity(e * ef * std::min(1.f, motion::outCubic((tOpen - 0.07f) / 0.34f)));
        Rect empty{x0 + edx, y, PW, 56};
        R().glass(empty, 20, menuGlass());
        popoverBorder(R(), empty, 20);
        ts_.drawIn(R(), Medium, 12.5f, empty, tr("No Notifications"), fg(0.50f), 1);
        hits.push_back({"nc:card", empty});
    }
    float maxY = H_ - dockRect_.h - 30;
    // groups (one app's notifications), the most recent first; their notes newest first
    std::vector<std::pair<std::string, std::vector<const Note*>>> groups;
    for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
        std::string key = it->groupKey();
        auto g = std::find_if(groups.begin(), groups.end(), [&](auto& x) { return x.first == key; });
        if (g == groups.end()) groups.push_back({key, {&*it}});
        else g->second.push_back(&*it);
    }
    const float textX = 56, textW = PW - textX - 14;
    auto bodyLines = [&](const Note& n, bool all) {
        auto lines = wrapLines(ts_, Regular, 12, n.body, textW - 26);
        size_t cap = all ? 14 : 2;
        if (lines.size() > cap) {
            lines.resize(cap);
            lines[cap - 1] = ts_.ellipsize(Regular, 12, lines[cap - 1] + "…", textW - 26);
        }
        return lines;
    };
    auto cardH = [&](const Note& n, bool all) { return 14 + 17 + bodyLines(n, all).size() * 16 + 12.f; };
    // hovered: the card itself or one of its buttons (ids end in ":<note id>")
    auto hotFor = [&](const std::string& suffix) {
        return hover_.rfind("nc:", 0) == 0 && hover_.size() > suffix.size() &&
               hover_.compare(hover_.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    auto xButton = [&](const Rect& card, const std::string& id) {
        Rect xr{card.x - 7, card.y - 7, 22, 22};
        R().shadow(xr.offset(0, 2), 11, 6, Color::black(0.25f));
        R().glass(xr, 11, menuGlass());
        popoverBorder(R(), xr, 11);
        symbol(xr.inset(6.5f), "xmark", hover_ == id ? panelInk() : fg(0.7f), -1);
        hits.push_back({id, xr});
    };
    // one card; `stackKey` set: the top of a closed stack (a click opens it, ✕ clears the group)
    auto drawCard = [&](const Note& n, float cy, const std::string& stackKey, size_t stackCount, float dx = 0,
                        bool ghost = false) {
        bool all = stackKey.empty() && ncMore_.count(n.id);
        auto lines = bodyLines(n, all);
        bool longer = stackKey.empty() && bodyLines(n, true).size() > 2;
        float h = 14 + 17 + lines.size() * 16 + 12;
        Rect f{x0 + dx, cy, PW, h};
        std::string sfx = stackKey.empty() ? ":" + std::to_string(n.id) : ":" + stackKey;
        bool hot = !ghost && (stackKey.empty() ? hotFor(sfx)
                              : (hover_ == "nc:grp:" + stackKey || hover_ == "nc:gx:" + stackKey));
        size_t hits0 = hits.size();
        if (!ghost) ncLast_[stackKey.empty() ? "n:" + std::to_string(n.id) : "g:" + stackKey] = f;
        R().shadow(f.offset(0, 6), 20, 16, Color::black(0.25f));
        R().glass(f, 20, menuGlass());
        popoverBorder(R(), f, 20);
        if (n.icon != 107 || !pictureThumb({f.x + 10, f.y + 10, 38, 38}, n.file))   // a screenshot: its picture
            appIcon({f.x + 12, f.y + 12, 34, 34}, n.icon, n.file);
        char tm_[16];
        tm when{};
        localtime_r(&n.when, &when);
        strftime(tm_, sizeof tm_, "%H:%M", &when);
        float right = 70;
        if (stackCount > 1) {   // how many are in the stack
            std::string c = std::to_string(stackCount);
            float cw = std::max(20.f, ts_.measure(Semibold, 11, c) + 12);
            Rect badge{f.x + f.w - 14 - cw, f.y + 11, cw, 18};
            R().rect(badge, 9, fg(0.16f));
            ts_.drawIn(R(), Semibold, 11, badge, c, panelInk(), 1);
            ts_.drawIn(R(), Regular, 11, {badge.x - 60, f.y + 12, 54, 16}, tm_, fg(0.45f), 2);
            right = 14 + cw + 60;
        } else {
            ts_.drawIn(R(), Regular, 11, {f.x + f.w - 70, f.y + 12, 56, 16}, tm_, fg(0.45f), 2);
        }
        ts_.drawIn(R(), Semibold, 13, {f.x + textX, f.y + 12, f.w - textX - right, 17},
                   ts_.ellipsize(Semibold, 13, n.title, f.w - textX - right), panelInk(), 0);
        float ly = f.y + 12 + 18;
        for (auto& l : lines) {
            ts_.drawIn(R(), Regular, 12, {f.x + textX, ly, textW, 16}, l, fg(0.78f), 0);
            ly += 16;
        }
        if (stackKey.empty()) {
            hits.push_back({"nc:card" + sfx, f});
            if (longer && hot) {   // open up to the whole text / back to two lines
                Rect cr{f.x + f.w - 34, f.y + f.h - 30, 22, 22};
                R().rect(cr, 11, fg(hover_ == "nc:more" + sfx ? 0.24f : 0.13f));
                symbol(cr.inset(6.5f), all ? "chevron.up" : "chevron.down", panelInk(), -1);
                hits.push_back({"nc:more" + sfx, cr});
            }
            if (hot) xButton(f, "nc:x" + sfx);
        } else {
            hits.push_back({"nc:grp:" + stackKey, f});
            if (hot) xButton(f, "nc:gx:" + stackKey);
        }
        if (ghost) hits.resize(hits0);
        return h;
    };
    // the cards on their way out: slide off to the right as they fade
    const float tNow = Shell::now();
    for (auto it = ncGhosts_.begin(); it != ncGhosts_.end();) {
        float p = (tNow - it->t0) / (0.28f * motion::slow());
        if (p >= 1) { it = ncGhosts_.erase(it); continue; }
        animating_ = true;
        if (p > 0) {
            float k = motion::easeIn(p);
            R().setOpacity(e * (1 - k));
            drawCard(it->n, it->r.y, it->stack, it->count, it->r.x - x0 + k * (PW * 0.8f), true);
        } else {   // waiting its turn (Clear: one after another)
            R().setOpacity(e);
            drawCard(it->n, it->r.y, it->stack, it->count, it->r.x - x0, true);
        }
        ++it;
    }
    for (auto& [key, notes] : groups) {
        if (y + 66 >= maxY) break;
        bool open = notes.size() > 1 && ncGroupsOpen_.count(key);
        if (notes.size() == 1) {
            std::string ck = "n:" + std::to_string(notes[0]->id);
            float cy = glide(ck, y, y), dx = enter(ncFade_[ck]);
            y += drawCard(*notes[0], cy, "", 1, dx) + 8;
            continue;
        }
        if (!open) {   // a stack: the newest on top, the edges of two more under it
            float h = cardH(*notes[0], false);
            int under = (int)std::min<size_t>(2, notes.size() - 1);
            float sy = glide("g:" + key, y, y), dx = enter(ncFade_["g:" + key]);
            for (int k = under; k >= 1; k--) {
                Rect e{x0 + dx + 10.f * k, sy + h - 20 + 8.f * k, PW - 20.f * k, 20};
                R().glass(e, 14, menuGlass());
                popoverBorder(R(), e, 14);
                R().rect(e, 14, Color::black(isDark() ? 0.12f * k : 0.04f * k));
                hits.push_back({"nc:grp:" + key, e});
            }
            drawCard(*notes[0], sy, key, notes.size(), dx);
            y += h + 8 * under + 8;
            continue;
        }
        // an open group: its name, Show Less and ✕, then every card (fanning out of where the stack was)
        std::string name = notes[0]->app.empty() ? notes[0]->title : notes[0]->app;
        float from = ncY_.count("g:" + key) ? ncY_["g:" + key] : y;
        float hy = glide("h:" + key, y, from), hdx2 = enter(ncFade_["h:" + key]);
        Rect hdr{x0 + hdx2, hy, PW, 24};
        ts_.drawIn(R(), Semibold, 12.5f, {hdr.x + 6, hdr.y, PW - 150, 24},
                   ts_.ellipsize(Semibold, 12.5f, name, PW - 150),
                   fg(0.9f), 0);
        Rect gx{hdr.x + PW - 24, hdr.y + 1, 22, 22};
        R().rect(gx, 11, fg(hover_ == "nc:gx:" + key ? 0.24f : 0.12f));
        symbol(gx.inset(6.5f), "xmark", panelInk(), -1);
        hits.push_back({"nc:gx:" + key, gx});
        const std::string& showLess = tr("Show Less");
        float lw = ts_.measure(Semibold, 11.5f, showLess) + 22;
        Rect less{gx.x - 6 - lw, hdr.y + 1, lw, 22};
        R().rect(less, 11, fg(hover_ == "nc:less:" + key ? 0.24f : 0.12f));
        ts_.drawIn(R(), Semibold, 11.5f, less, showLess, panelInk(), 1);
        hits.push_back({"nc:less:" + key, less});
        hits.push_back({"nc:card", {hdr.x, hdr.y, less.x - hdr.x, hdr.h}});
        y += 30;
        for (const Note* n : notes) {
            if (y + 66 >= maxY) break;
            std::string ck = "n:" + std::to_string(n->id);
            float cy = glide(ck, y, from), dx = enter(ncFade_.count(ck) ? ncFade_[ck] : 0.f);
            y += drawCard(*n, cy, "", 1, dx) + 8;
        }
    }
    for (auto it = ncY_.begin(); it != ncY_.end();)   // gone: forget, so it comes in afresh
        if (seen.count(it->first)) ++it;
        else {
            ncFade_.erase(it->first);
            it = ncY_.erase(it);
        }
    R().setOpacity(1);
}

// cards leaving Notification Center slide out from where they were drawn, one after another
void Shell::ncLeave(const std::function<bool(const Note&)>& which) {
    if (!ncOpen_) return;
    std::vector<NcGhost> out;
    std::set<std::string> stacks;
    for (const Note& n : history_) {
        if (!which(n)) continue;
        auto it = ncLast_.find("n:" + std::to_string(n.id));
        if (it != ncLast_.end() && ncY_.count(it->first)) {
            out.push_back({n, it->second, 0.f, "", 1});
            continue;
        }
        std::string g = n.groupKey();   // the top of a closed stack
        auto gs = ncLast_.find("g:" + g);
        if (gs != ncLast_.end() && ncY_.count(gs->first) && stacks.insert(g).second) {
            size_t count = std::count_if(history_.begin(), history_.end(), [&](const Note& x) {
                return x.groupKey() == g;
            });
            const Note* top = nullptr;
            for (const Note& x : history_)
                if (x.groupKey() == g) top = &x;   // the newest
            out.push_back({top ? *top : n, gs->second, 0.f, g, count});
        }
    }
    std::sort(out.begin(), out.end(), [](const NcGhost& a, const NcGhost& b) { return a.r.y < b.r.y; });
    float t = now();
    for (size_t i = 0; i < out.size(); i++) {
        out[i].t0 = t + std::min<size_t>(i, 8) * 0.04f * motion::slow();
        ncGhosts_.push_back(out[i]);
    }
    animating_ = true;
}

// ================================================================ alerts
void Shell::showAlert(const std::string& title, const std::string& message, const std::string& ok, bool destructive,
                      std::function<void()> fn) {
    if (alert_.open && alert_.ownerFd >= 0) alertQueue_.push_front(alert_);   // an app's: after this one
    alert_ = Alert{};
    alert_.open = true;
    alert_.title = title;
    alert_.message = message;
    alert_.ok = ok;
    alert_.destructive = destructive;
    alert_.fn = std::move(fn);
    menuOpen_ = -1;
    dockMenuFor_.clear();
    ccOpen_ = false;
    ncOpen_ = false;
    redrawAll();
}

void Shell::alertClick(const std::string& h) {
    if (!alert_.buttons.empty()) {   // an app's dialog: one of its buttons, Return (its default), Esc
        if (h.rfind("alert:btn:", 0) == 0) answerDialog(std::stoi(h.substr(10)));
        else if (h == "alert:ok" && (alert_.def >= 0 || alert_.buttons.size() == 1))
            answerDialog(std::max(0, alert_.def));
        else if (h == "alert:cancel") answerDialog(alert_.cancel);   // none: closed (GTK's delete-event)
        redrawAll();
        return;
    }
    if (h == "alert:ok") {
        auto fn = alert_.fn;
        alert_.open = false;
        if (fn) fn();
    } else if (h == "alert:cancel") {
        alert_.open = false;
    }
    nextAlert();
    redrawAll();
}

// ---- other apps' dialogs: ask-dialog <app id> <name> <kind> <title> <message> <default> <cancel> <button>...
void Shell::askDialog(Client& c, const sphere::Msg& m) {
    Alert a;
    a.open = true;
    a.ownerFd = c.fd;
    a.kind = m[3];
    a.title = m[4];
    a.message = m[5];
    a.buttons.assign(m.begin() + 8, m.end());
    int n = (int)a.buttons.size();
    a.def = std::clamp(atoi(m[6].c_str()), -1, n - 1);
    a.cancel = std::clamp(atoi(m[7].c_str()), -1, n - 1);
    // the app's icon: by its program name, else the window in front (the dialog's parent)
    AppMenus::Info in = appMenus_.info(m[1]);
    if (in.icon.empty())
        if (const platform::ForeignToplevel* ft = activeForeign()) in = appMenus_.info(ft->appId);
    a.icon = in.icon;
    if (a.title.empty()) a.title = !m[2].empty() ? m[2] : in.name;
    fprintf(stderr, "[shell] dialog from %s: %s (%d buttons)\n", m[1].c_str(), a.title.c_str(), n);
    if (alert_.open) {
        alertQueue_.push_back(std::move(a));
        return;
    }
    alert_ = std::move(a);
    menuOpen_ = -1;
    dockMenuFor_.clear();
    ccOpen_ = false;
    ncOpen_ = false;
    closeSpotlight();
    redrawAll();
}

void Shell::answerDialog(int index) {
    int fd = alert_.ownerFd;
    alert_.open = false;
    for (auto& x : clients_)
        if (x.fd == fd) x.conn->send({"ask-dialog", std::to_string(index)});
    nextAlert();
}

void Shell::nextAlert() {
    if (alert_.open || alertQueue_.empty()) return;
    alert_ = std::move(alertQueue_.front());
    alertQueue_.pop_front();
    alert_.open = true;
}

// alert: a glass card with the icon on top, bold title, the
// message, and two capsule buttons side by side.
void Shell::drawAlert() {
    alertAppear_ = tweenTo(alertTw_, alert_.open, motion::kQuick, motion::kFast);
    if (alertAppear_ <= 0) return;
    float e = alertAppear_;
    BlurFx fx{this, 1 - e};   // blurs in as it appears, out as it goes
    const float AW = 272, pad = 18, bh = 30, bgap = 8;
    auto title = wrapLines(ts_, Bold, 13, alert_.title, AW - 2 * pad);
    auto msg = wrapLines(ts_, Regular, 11.5f, alert_.message, AW - 2 * pad);
    if (msg.size() > 14) {
        msg.resize(14);
        msg[13] = ts_.ellipsize(Regular, 11.5f, msg[13] + "…", AW - 2 * pad);
    }

    // the buttons: [label, hit id, filled (the default)], in the order drawn
    struct Btn { std::string label, id; bool main; };
    std::vector<Btn> btns;
    const bool app = !alert_.buttons.empty();
    if (app) {
        int n = (int)alert_.buttons.size();
        for (int i = 0; i < n; i++)
            btns.push_back({alert_.buttons[i], "alert:btn:" + std::to_string(i), i == alert_.def});
        if (n == 1 && alert_.def < 0) btns[0].main = true;   // the only answer
    } else {
        btns = {{tr("Cancel"), "alert:cancel", false}, {alert_.ok, "alert:ok", true}};
    }
    const float halfW = (AW - 2 * pad - 10) / 2;
    bool side = btns.size() <= 2;
    for (auto& b : btns) side = side && ts_.measure(Semibold, 13, b.label) <= halfW - 16;
    // default on the right
    if (side && btns.size() == 2 && btns[0].main && !btns[1].main) std::swap(btns[0], btns[1]);
    if (!side) {   // stacked: the default on top, the rest as the app ordered them
        std::stable_partition(btns.begin(), btns.end(), [](const Btn& b) { return b.main; });
        if (alert_.cancel >= 0) {   // Cancel last
            std::string cid = "alert:btn:" + std::to_string(alert_.cancel);
            std::stable_partition(btns.begin(), btns.end(), [&](const Btn& b) { return b.id != cid; });
        }
    }
    float btnH = side ? bh : btns.size() * bh + (btns.size() - 1) * bgap;

    float h = pad + 60 + 10 + title.size() * 17 + (msg.empty() ? 0 : 6 + msg.size() * 15) + 16 + btnH + pad;
    Rect P{std::round((W_ - AW) / 2), std::round(H_ * 0.30f - (1 - e) * 8), AW, h};
    auto& hits = cur_->hits;
    hits.push_back({"alert:bg", {0, 0, W_, H_}});
    fx.r = P;
    fx.rad = 26;
    R().setOpacity(e);
    R().rect({0, 0, W_, H_}, 0, Color::black(0.18f));
    R().shadow(P.offset(0, 18), 26, 40, Color::black(0.45f));
    R().glass(P, 26, menuGlass());
    popoverBorder(R(), P, 26);
    hits.push_back({"alert:panel", P});
    Rect ic{P.cx() - 30, P.y + pad, 60, 60};
    if (app) {
        if (!alert_.icon.empty()) appIcon(ic, 8, alert_.icon);
        else symbol(ic.inset(6), "exclamationmark.bubble.fill", panelInk(), -1);
        if (alert_.kind == "warning" || alert_.kind == "error") {   // a caution badge on the app's icon
            Rect bd{ic.right() - 26, ic.bottom() - 26, 28, 28};
            R().shadow(bd.offset(0, 1), 6, 4, Color::black(0.25f));
            symbol(bd, "exclamationmark.triangle.fill",
                   alert_.kind == "error" ? Color::rgb(255, 69, 58) : Color::rgb(255, 204, 0), -1);
        }
    } else {
        appIcon(ic, 8, "Settings");
    }
    float y = P.y + pad + 70;
    for (auto& l : title) { ts_.drawIn(R(), Bold, 13, {P.x + pad, y, AW - 2 * pad, 17}, l, panelInk(), 1); y += 17; }
    if (!msg.empty()) y += 6;
    for (auto& l : msg) { ts_.drawIn(R(), Regular, 11.5f, {P.x + pad, y, AW - 2 * pad, 15}, l, fg(0.80f), 1); y += 15; }
    y += 16;
    for (size_t i = 0; i < btns.size(); i++) {
        const Btn& b = btns[i];
        Rect r = side ? (btns.size() == 1 ? Rect{P.x + pad, y, AW - 2 * pad, bh}
                         : Rect{P.x + pad + i * (halfW + 10), y, halfW, bh})
                      : Rect{P.x + pad, y + i * (bh + bgap), AW - 2 * pad, bh};
        bool hot = hover_ == b.id;
        if (b.main) {
            R().rect(r, 15, !app && alert_.destructive ? Color::rgb(235, 64, 52) : kMenuAccent);
            if (hot) R().rect(r, 15, Color::white(0.10f));
            ts_.drawIn(R(), Semibold, 13, r.inset(8, 0), ts_.ellipsize(Semibold, 13, b.label, r.w - 16), Color::white(),
                       1);
        } else {
            R().rect(r, 15, fg(hot ? 0.22f : 0.14f));
            ts_.drawIn(R(), Medium, 13, r.inset(8, 0), ts_.ellipsize(Medium, 13, b.label, r.w - 16), panelInk(), 1);
        }
        hits.push_back({b.id, r});
    }
    R().setOpacity(1);
}

// ============================================================ password prompt
void Shell::drawAuth() {
    authAppear_ = tweenTo(authTw_, auth_.open, motion::kQuick, motion::kFast);
    if (authAppear_ <= 0) return;
    float e = authAppear_;
    BlurFx fx{this, 1 - e};   // blurs in as it appears, out as it goes
    const float AW = 300, pad = 20, fieldH = 28;
    auto title = wrapLines(ts_, Bold, 13, auth_.title, AW - 2 * pad);
    auto msg = wrapLines(ts_, Regular, 11.5f, auth_.message, AW - 2 * pad);
    auto err = wrapLines(ts_, Regular, 11.5f, auth_.error, AW - 2 * pad);
    float h = pad + 56 + 12 + title.size() * 17 + 4 + msg.size() * 15 + 14 + fieldH * 2 + 8 +
              (err.empty() ? 0 : 8 + err.size() * 15) + 16 + 30 + pad;
    float dx = 0;
    if (auth_.shake >= 0) {   // wrong password: the panel shakes its head
        auth_.shake += frameDt_;
        dx = std::sin(auth_.shake * 45) * 9 * std::max(0.f, 1 - auth_.shake / 0.45f);
        if (auth_.shake > 0.45f) auth_.shake = -1;
        animating_ = true;
    }
    Rect P{std::round((W_ - AW) / 2 + dx), std::round(H_ * 0.26f - (1 - e) * 8), AW, h};
    auto& hits = cur_->hits;
    hits.push_back({"auth:bg", {0, 0, W_, H_}});
    fx.r = P;
    fx.rad = 26;
    gfx::Renderer& r = R();
    r.setOpacity(e);
    r.rect({0, 0, W_, H_}, 0, Color::black(0.25f));
    r.shadow(P.offset(0, 18), 26, 40, Color::black(0.45f));
    r.glass(P, 26, menuGlass());
    popoverBorder(r, P, 26);
    hits.push_back({"auth:panel", P});

    // the asking app's icon (or Settings) with a lock badge
    Rect ic{P.cx() - 28, P.y + pad, 56, 56};
    appIcon(ic, 8, auth_.icon.empty() ? "Settings" : auth_.icon);
    Rect badge{ic.right() - 22, ic.bottom() - 22, 26, 26};
    r.rect(badge, 13, Color{0.98f, 0.80f, 0.20f, 1});
    symbol(badge.inset(6), "lock.fill", Color::black(0.75f), 0);
    float y = ic.bottom() + 12;
    for (auto& l : title) { ts_.drawIn(r, Bold, 13, {P.x + pad, y, AW - 2 * pad, 17}, l, panelInk(), 1); y += 17; }
    y += 4;
    for (auto& l : msg) { ts_.drawIn(r, Regular, 11.5f, {P.x + pad, y, AW - 2 * pad, 15}, l, fg(0.78f), 1); y += 15; }
    y += 14;

    // User Name (fixed) and Password
    Rect uf{P.x + pad, y, AW - 2 * pad, fieldH}, pf{P.x + pad, y + fieldH + 8, AW - 2 * pad, fieldH};
    r.rect(uf, 8, fg(0.06f));
    ts_.drawIn(r, Regular, 13, uf.inset(10, 0), auth_.user, fg(0.55f), 0);
    r.rect(pf, 8, fg(0.10f));
    r.rect(pf.inset(-2), 10, Color{0.04f, 0.52f, 1.f, 0.55f * (auth_.busy ? 0.4f : 1.f)});   // focus ring
    r.rect(pf, 8, isDark() ? Color{0.17f, 0.17f, 0.18f, 1} : Color::white());
    Rect text = pf.inset(10, 0);
    if (auth_.password.empty()) {
        ts_.drawIn(r, Regular, 13, text, tr("Password"), fg(0.35f), 0);
    } else {   // one dot per character
        size_t n = 0;
        for (unsigned char c : auth_.password) n += (c & 0xC0) != 0x80;
        float x = text.x + 4;
        for (size_t i = 0; i < n && x < text.right() - 6; i++, x += 10)
            r.rect({x - 3.5f, text.cy() - 3.5f, 7, 7}, 3.5f, fg(0.9f));
        text.x = x - 6;
    }
    if (!auth_.busy && std::fmod(now(), 1.0f) < 0.55f)   // caret
        r.rect({auth_.password.empty() ? text.x : text.x + 2, pf.cy() - 8, 1.5f, 16}, 0, fg(0.9f));
    animating_ = animating_ || auth_.open;   // caret blink
    y = pf.bottom() + 8;
    if (!err.empty()) {
        y += 8;
        for (auto& l : err) {
            ts_.drawIn(r, Regular, 11.5f, {P.x + pad, y, AW - 2 * pad, 15}, l, Color::rgb(255, 105, 97), 1);
            y += 15;
        }
    }
    y += 16;
    float bw = (AW - 2 * pad - 10) / 2;
    Rect cancel{P.x + pad, y, bw, 30}, ok{P.x + pad + bw + 10, y, bw, 30};
    r.rect(cancel, 15, fg(hover_ == "auth:cancel" ? 0.22f : 0.14f));
    ts_.drawIn(r, Medium, 13, cancel, tr("Cancel"), panelInk(), 1);
    bool canOk = !auth_.password.empty() && !auth_.busy;
    r.rect(ok, 15, canOk ? kMenuAccent : fg(0.10f));
    if (canOk && hover_ == "auth:ok") r.rect(ok, 15, Color::white(0.10f));
    ts_.drawIn(r, Semibold, 13, ok, auth_.busy ? tr("Checking…") : tr("OK"), canOk ? Color::white() : fg(0.40f), 1);
    hits.push_back({"auth:cancel", cancel});
    hits.push_back({"auth:ok", ok});
    r.setOpacity(1);
}

// ============================================================ screen sharing
// "Choose what to share": the asking app, the screens as tiles, windows as rows (screenshare.cpp)
void Shell::drawSharePicker() {
    shareAppear_ = tweenTo(shareTw_, share_.open, motion::kQuick, motion::kFast);
    if (shareAppear_ <= 0) return;
    float e = shareAppear_;
    BlurFx fx{this, 1 - e};
    gfx::Renderer& r = R();
    const float AW = 520, pad = 22, iconS = 48;
    std::vector<int> screens, windows;
    for (int i = 0; i < (int)share_.sources.size(); i++) (share_.sources[i].window ? windows : screens).push_back(i);

    std::string app = share_.app.empty() ? tr("An app") : share_.app;
    float textW = AW - 2 * pad - iconS - 14;
    auto title = wrapLines(ts_, Bold, 13, trf("“%1” wants to share your screen", app), textW);
    auto msg = wrapLines(ts_, Regular, 11.5f,
                         trf("Choose what %1 can see. It sees everything shown there until you stop sharing.", app),
                             textW);
    float headH = std::max(iconS, title.size() * 17.f + 4 + msg.size() * 15.f);

    // one tile per screen, with that screen's picture
    std::vector<gfx::Texture> shots(share_.sources.size());
    float aspect = 0;
    if (share_.thumbReady && !share_.thumb.empty())
        for (int i : screens)
            if ((shots[i] = r.loadImage(share_.thumb + share_.sources[i].name + ".png", 640, 400, true)))
                aspect = std::max(aspect, (float)shots[i].h / std::max(1, shots[i].w));
    if (aspect <= 0) aspect = 0.5625f;
    int cols = screens.size() <= 1 ? 1 : 2;
    float tileW = cols == 1 ? 300 : (AW - 2 * pad - 18) / 2;
    float tileH = std::round(tileW * aspect);
    int rows = ((int)screens.size() + cols - 1) / cols;
    float screensH = screens.empty() ? 0 : 22 + rows * (tileH + 8 + 30);
    float windowsH = windows.empty() ? 0 : 26 + std::min<size_t>(windows.size(), 6) * 30;
    float h = pad + headH + 18 + screensH + windowsH + 14 + 30 + pad;

    Rect P{std::round((W_ - AW) / 2), std::round(std::max(40.f, H_ * 0.22f - (1 - e) * 8)), AW, h};
    auto& hits = cur_->hits;
    hits.push_back({"share:bg", {0, 0, W_, H_}});
    fx.r = P;
    fx.rad = 26;
    r.setOpacity(e);
    r.rect({0, 0, W_, H_}, 0, Color::black(0.25f));
    r.shadow(P.offset(0, 18), 26, 40, Color::black(0.45f));
    r.glass(P, 26, menuGlass());
    popoverBorder(r, P, 26);
    hits.push_back({"share:panel", P});

    // who asks, with a screen badge
    Rect ic{P.x + pad, P.y + pad, iconS, iconS};
    appIcon(ic, 8, share_.icon);
    Rect badge{ic.right() - 20, ic.bottom() - 20, 24, 24};
    r.rect(badge, 12, Color::rgb(142, 68, 230));
    symbol(badge.inset(5.5f), "rectangle.on.rectangle", Color::white(), 0);
    float tx = ic.right() + 14, y = P.y + pad +
        std::max(0.f, (iconS - (title.size() * 17.f + 4 + msg.size() * 15.f)) / 2);
    for (auto& l : title) { ts_.drawIn(r, Bold, 13, {tx, y, textW, 17}, l, panelInk(), 0); y += 17; }
    y += 4;
    for (auto& l : msg) { ts_.drawIn(r, Regular, 11.5f, {tx, y, textW, 15}, l, fg(0.70f), 0); y += 15; }
    y = P.y + pad + headH + 18;

    Color accent = kMenuAccent;
    if (!screens.empty()) {
        ts_.drawIn(r, Semibold, 11.5f, {P.x + pad, y, AW - 2 * pad, 16},
                   screens.size() == 1 ? tr("Entire Screen") : tr("Entire Screens"),
                   fg(0.55f), 0);
        y += 22;
        float gridW = cols * tileW + (cols - 1) * 18;
        float gx = P.x + (AW - gridW) / 2;
        for (int k = 0; k < (int)screens.size(); k++) {
            int i = screens[k];
            const auto& src = share_.sources[i];
            Rect t{gx + (k % cols) * (tileW + 18), y + (k / cols) * (tileH + 38), tileW, tileH};
            bool sel = i == share_.sel, hov = hover_ == "share:src:" + std::to_string(i);
            r.rect(t, 8, Color::black(0.35f));
            const gfx::Texture& shot = shots[i];
            if (shot) {   // contained: a screen of another shape sits in the middle
                float k2 = std::min(t.w / shot.w, t.h / shot.h);
                Rect im{t.cx() - shot.w * k2 / 2, t.cy() - shot.h * k2 / 2, shot.w * k2, shot.h * k2};
                r.image(im, shot.id, 6);
            } else if (share_.thumbReady) {
                symbol(Rect{t.cx() - 22, t.cy() - 18, 44, 36}, "display", fg(0.45f), 0);
            } else {
                symbol(Rect{t.cx() - 22, t.cy() - 18, 44, 36}, "display", fg(0.45f), 0);
                animating_ = true;   // the picture is on its way
            }
            if (sel) r.rectBorder(t.inset(-4), 12, Color::black(0), 3, accent);   // a ring: the picture stays as it is
            else if (hov) r.rectBorder(t.inset(-4), 12, Color::black(0), 3, fg(0.25f));
            Rect cap{t.x - 10, t.bottom() + 8, t.w + 20, 22};
            const std::string& caption = tr(src.caption);   // a screen: "Built-in Display" (screenshare.cpp)
            float cw = std::min(cap.w, ts_.measure(Medium, 12, caption) + 18);
            Rect pill{cap.cx() - cw / 2, cap.y, cw, cap.h};
            if (sel) r.rect(pill, 11, accent);
            ts_.drawIn(r, Medium, 12, pill, ts_.ellipsize(Medium, 12, caption, cw - 12),
                       sel ? Color::white() : panelInk(), 1);
            hits.push_back({"share:src:" + std::to_string(i), {t.x - 4, t.y - 4, t.w + 8, t.h + 38}});
        }
        y += screensH - 22;
    }
    if (!windows.empty()) {
        ts_.drawIn(r, Semibold, 11.5f, {P.x + pad, y + 4, AW - 2 * pad, 16}, tr("Window"), fg(0.55f), 0);
        y += 26;
        for (size_t k = 0; k < windows.size() && k < 6; k++) {
            int i = windows[k];
            Rect row{P.x + pad - 6, y, AW - 2 * pad + 12, 28};
            bool sel = i == share_.sel, hov = hover_ == "share:src:" + std::to_string(i);
            if (sel) r.rect(row, 7, accent);
            else if (hov) r.rect(row, 7, fg(0.10f));
            Color ink = sel ? Color::white() : panelInk();
            symbol({row.x + 10, row.cy() - 7, 18, 14}, "window", ink, 0);
            ts_.drawIn(r, Regular, 13, {row.x + 36, row.y, row.w - 46, row.h}, share_.sources[i].caption, ink, 0);
            hits.push_back({"share:src:" + std::to_string(i), row});
            y += 30;
        }
    }

    float by = P.bottom() - pad - 30;
    Rect ok{P.right() - pad - 96, by, 96, 30}, cancel{ok.x - 10 - 96, by, 96, 30};
    r.rect(cancel, 15, fg(hover_ == "share:cancel" ? 0.22f : 0.14f));
    ts_.drawIn(r, Medium, 13, cancel, tr("Cancel"), panelInk(), 1);
    r.rect(ok, 15, accent);
    if (hover_ == "share:ok") r.rect(ok, 15, Color::white(0.10f));
    ts_.drawIn(r, Semibold, 13, ok, tr("Share"), Color::white(), 1);
    hits.push_back({"share:cancel", cancel});
    hits.push_back({"share:ok", ok});
    r.setOpacity(1);
}

} // namespace shell
