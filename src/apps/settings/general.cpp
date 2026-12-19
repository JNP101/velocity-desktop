// System Settings: General (About, Software Update, Download Server, Storage, Login Items, Default Apps, Sharing)
#include "settings.h"

#include <fcntl.h>
#include <fstream>
#include <unistd.h>

namespace settings {

// ------------------------------------------------------- Experimental Features
// velocity-compositor's control fifo, as velocity-shell writes it (Control Center's Lineup); "" without one
static std::string compositorCtl() {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    if (!rt || !*rt || !wd || !*wd || wd[0] == '/') return "";
    std::string p = std::string(rt) + "/velocity-compositor-" + wd + ".ctl";
    return access(p.c_str(), W_OK) == 0 ? p : "";
}
static bool sendCompositor(const std::string& line) {
    std::string p = compositorCtl();
    if (p.empty()) return false;
    int fd = open(p.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    std::string l = line + "\n";
    bool ok = write(fd, l.data(), l.size()) == (ssize_t)l.size();
    close(fd);
    return ok;
}
// Tiling as the compositor keeps it (~/.config/velocityos/tiling); just switched: as asked, for the moment
// the compositor takes to write it
static int gTilingWant = -1;
static time_t gTilingAt = 0;
static bool tilingIsOn() {
    if (gTilingWant >= 0 && time(nullptr) - gTilingAt < 3) return gTilingWant == 1;
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    std::ifstream f(base + "/velocityos/tiling");
    std::string w;
    f >> w;
    return w == "on";
}

// ------------------------------------------------------------- General
Page SystemSettings::generalPage() {
    Page p;
    p.heroTitle = tr("General");
    p.heroText =
        tr("Manage your overall setup and preferences for this computer, such as storage, login items and the date.");
    p.heroIcon = "gearshape.fill";
    p.heroTile = cGray;
    Group a, b, c;
    a.rows.push_back(withIcon(link(tr("About"), [this] { push(N_("About"), [this] { return about(); }); }),
                              "desktopcomputer", cGray));
    {
        const upd::Status& u = upd::status();
        std::string v = u.state == upd::State::Ready && !u.pkgs.empty() ? trf("%1 available", u.pkgs.size())
                      : u.state == upd::State::Installing ? tr("Installing…") : "";
        if (sysimage::present())
            a.rows.push_back(withIcon(link(tr("Software Update"), [this] { openSystemUpdate(); },
                                           sysimage::status().busy ? tr("Installing…") : ""), "gearshape.fill", cGray));
        else if (upd::detect() != upd::Pm::None)
            a.rows.push_back(withIcon(link(tr("Software Update"), [this] {
                push(N_("Software Update"), [this] { return softwareUpdate(); });
                if (upd::status().state == upd::State::Idle) upd::check(false);
            }, v), "gearshape.fill", cGray));
    }
    a.rows.push_back(withIcon(link(tr("Storage"), [this] { push(N_("Storage"), [this] { return storage(); }); }),
                              "internaldrive.fill", cGray));
    b.rows.push_back(withIcon(link(tr("Login Items"),
                                   [this] { push(N_("Login Items"), [this] { return loginItems(); }); }), "list.bullet",
                              cGray));
    b.rows.push_back(withIcon(link(tr("Default Apps"),
                                   [this] { push(N_("Default Apps"), [this] { return defaultApps(); }); }), "app",
                              cBlue));
    b.rows.push_back(withIcon(link(tr("Language & Region"),
                                   [this] { push(N_("Language & Region"), [this] { return language(); }); }), "globe",
                              cBlue));
    b.rows.push_back(withIcon(link(tr("Date & Time"),
                                   [this] { push(N_("Date & Time"), [this] { return dateTime(); }); }),
                              "calendar.badge.clock", cBlue));
    c.rows.push_back(withIcon(link(tr("Sharing"), [this] { push(N_("Sharing"), [this] { return sharing(); }); }),
                              "square.and.arrow.up.fill", cGray));
    Group adv{tr("Advanced")};
    adv.rows.push_back(withIcon(link(tr("Boot Manager"), [this] { openBootManager(); }), "power", cGray));
    adv.rows.push_back(withIcon(link(tr("Memory Compression"), [this] {
        push(N_("Memory Compression"), [this] { return memoryCompression(); });
    }), "square.stack.3d.up", cPurple));
    adv.rows.push_back(withIcon(link(tr("Hosts File"), [this] {
        withToken([](std::string token) { launch("hosts", {}, token); });
    }), "network", cBlue));
    // features still being made: they may change, or not stay
    Group exp{tr("Experimental Features"),
              tr("Features still being made. They may change or go away, and may not always work as they should.")};
    {
        bool can = !compositorCtl().empty();
        Row t = toggle(tr("Tiling Window Manager"), tilingIsOn(), [this](bool v) {
            if (sendCompositor(v ? "tiling on" : "tiling off")) {
                gTilingWant = v ? 1 : 0;
                gTilingAt = time(nullptr);
            }
            redraw();
        }, can ? tr("Full system: every window on every screen and desktop, side by side")
               : tr("Needs the Velocity OS window manager (velocity-compositor)."));
        t.enabled = can;
        exp.rows.push_back(withIcon(t, "rectangle.split.3x1", cPurple));
        // its keys (also while it is off: Ctrl+Super+T turns it on)
        if (can) {
            exp.rows.push_back(value(tr("Turn Tiling On or Off"), "Ctrl+Super+T"));
            exp.rows.push_back(value(tr("Float or Tile a Window"), "Super+Shift+F"));
            exp.rows.push_back(value(tr("Make It the Main Window"), "Super+Return"));
            exp.rows.push_back(value(tr("Swap With the Window Beside It"), "Super+← / →"));
        }
    }
    p.groups = {a, b, c, adv, exp};
    return p;
}

void SystemSettings::rename() {
    const S::Machine& m = S::machine();
    ask(tr("Computer name"), tr("Other computers on your local network see this computer by this name."), tr("Rename"),
        false,
        [this](const std::string& s) {
            if (s.empty()) return;
            S::setHostname(s, [this](bool ok, const std::string& e) {
                if (!ok) alert(tr("Couldn't rename this computer"), e);
                redraw();
            });
        },
        m.prettyName.empty() ? m.hostname : m.prettyName);
}

// ------------------------------------------------------- Software Update
static std::string whenText(time_t t) {
    if (!t) return trc("last checked", "never");
    time_t now = time(nullptr);
    tm a{}, b{};
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    std::string hm = clockTime(a);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) return trf("Today at %1", hm);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday - 1) return trf("Yesterday at %1", hm);
    return i18n::strftime(tr("%b %-d, %Y"), a);
}

Page SystemSettings::systemUpdate() {
    const sysimage::Status& s = sysimage::status();
    const S::Machine& m = S::machine();
    Page p;
    p.heroTitle = m.os.empty() ? "Velocity OS" : m.os;
    p.heroText = tr("Kept apart from your files and settings, and replaced whole: a new version starts at the next restart, and the one before stays a restart away.");
    p.heroIcon = "gearshape.fill";
    p.heroTile = cGray;
    auto slotName = [](const std::string& sl) { return sl == "b" ? tr("System B") : tr("System A"); };

    if (s.busy) {
        Group b;
        std::string what = s.stage.empty() ? tr("Working…") : tr(s.stage.c_str());
        Row r = value(what, s.progress >= 0 ? std::to_string(s.progress) + "%" : "");
        r.busy = true;
        b.rows.push_back(r);
        p.groups.push_back(b);
    } else if (!s.error.empty()) {
        Group e;
        Row r = value(s.op == "recovery" ? tr("Recovery couldn't be chosen") : s.op == "switch"
                          ? tr("The other version couldn't be chosen") : tr("The update couldn't be installed"), "");
        r.detail = tr(s.error.c_str());
        e.rows.push_back(withIcon(r, "exclamationmark.triangle.fill", cOrange));
        p.groups.push_back(e);
    }

    Group sys{tr("System")};
    if (!s.read) sys.rows.push_back(value(tr("Reading…"), ""));
    else {
        Row run = value(trf("%1 · running", slotName(s.slot)), s.running);
        sys.rows.push_back(withIcon(run, "checkmark.shield.fill", cGreen));
        std::string other = s.slot == "b" ? "a" : "b";
        Row o = value(slotName(other), s.other.empty() ? tr("Empty") : s.other);
        if (s.next == other) o.detail = tr("Starts at the next restart");
        sys.rows.push_back(withIcon(o, "internaldrive", cGray));
        if (!s.next.empty() && s.next != s.slot) {
            Row r = button(tr("Restart to start the new version"), tr("Restart…"), [this] {
                confirm(tr("Restart now?"), tr("Save your work first: apps that are open close."), tr("Restart"),
                        [] { sys::sessionAction(sys::SessionAction::Restart, nullptr); });
            });
            sys.rows.push_back(r);
        }
    }
    p.groups.push_back(sys);

    Group up{tr("Updates"),
             tr("A Velocity OS update is a .system file (with its .sha256 beside it, checked when there is one).")};
    Row f = button(tr("Install an update from a file"), tr("Choose…"), [this] {
        std::string home = getenv("HOME") ? getenv("HOME") : "/";
        std::string dl = home + "/Downloads";
        if (!openFile(tr("Choose a Velocity OS update"), {}, access(dl.c_str(), F_OK) == 0 ? dl : home,
                      tr("Velocity OS update") + " | *.system", [this](std::vector<std::string> files) {
                          if (files.empty()) return;
                          sysimage::update(files.front());
                          redraw();
                      }))
            alert(tr("No file chooser"),
                  tr("Install one (xdg-desktop-portal or zenity), or run: sudo velocity-system update FILE"));
    });
    f.enabled = !s.busy && s.read;
    up.rows.push_back(f);
    std::string other = s.slot == "b" ? "a" : "b";
    if (!s.other.empty()) {
        Row sw = button(trf("Start %1 at the next restart", s.other), tr("Use…"), [this] {
            confirm(tr("Start the other version?"),
                    tr("At the next restart the computer starts the other version. If it doesn't start, restart again for this one."),
                    tr("Use It"), [this] {
                        sysimage::switchOther();
                        redraw();
                    });
        });
        sw.enabled = !s.busy && s.read && s.next != other;
        up.rows.push_back(sw);
    }
    p.groups.push_back(up);

    if (s.read && s.dataSize > 0) {
        Group d{tr("Your Data"),
                tr("Home folders, accounts, settings and Flatpak apps: they stay when the system is replaced.")};
        char used[32], size[32];
        auto gb = [](char* out, size_t n, long long b) { snprintf(out, n, "%.1f GB", b / 1e9); };
        gb(used, sizeof used, s.dataSize - s.dataFree);
        gb(size, sizeof size, s.dataSize);
        d.rows.push_back(value(tr("Used"), trf("%1 of %2", used, size)));
        d.rows.push_back(value(tr("Encrypted"), s.encrypted ? tr("Yes") : tr("No")));
        p.groups.push_back(d);
    }

    // Velocity OS Recovery (os/debian/recovery): its own system, beside this one
    if (s.read && s.recovery) {
        Group rc{tr("Recovery"),
                 tr("Reinstall Velocity OS, go back to the version before, reset a password or erase this computer. "
                    "Pressing Esc as the computer starts, then R, opens it too.")};
        Row r = button(tr("Restart into Recovery"), tr("Restart…"), [this] {
            confirm(tr("Restart into Recovery?"), tr("Save your work first: apps that are open close."), tr("Restart"),
                    [this] {
                        sysimage::restartIntoRecovery(
                            [] { sys::sessionAction(sys::SessionAction::Restart, nullptr); });
                        redraw();
                    });
        });
        r.enabled = !s.busy;
        rc.rows.push_back(withIcon(r, "stethoscope", cGray));
        p.groups.push_back(rc);
    }
    return p;
}

Page SystemSettings::softwareUpdate() {
    using upd::State;
    const upd::Status& u = upd::status();
    const S::Machine& m = S::machine();
    Page p;
    int security = 0;
    for (auto& k : u.pkgs) security += k.security;
    const int n = (int)u.pkgs.size();
    std::string title, sub;
    switch (u.state) {
    case State::Idle:
    case State::Checking: title = tr("Checking for updates…"); break;
    case State::Ready:
        title = n ? trn("%1 update is available", "%1 updates are available", n) : tr("Your system is up to date");
        break;
    case State::Installing: title = tr("Installing updates…"); break;
    case State::Done:
        title = u.rebootRequired ? tr("Restart to finish installing updates")
                                 : trn("%1 update installed", "%1 updates installed", u.installed);
        break;
    case State::Failed: title = tr("Couldn't update the system"); break;
    }
    std::string os = m.os.empty() ? "Velocity OS" : m.os;
    sub = os + " · " + upd::pmName(u.pm);
    if (u.state == State::Installing) sub = u.stage.empty() ? tr("Preparing…") : u.stage.str();
    else if (u.state == State::Failed) sub = u.error.str();
    else if (u.state == State::Ready && n && security)
        sub = trn("%1 security update", "%1 security updates", security) + " · " + sub;

    Group g;
    Row hero;
    hero.kind = Kind::Custom;
    hero.height = u.state == State::Installing ? 104 : 84;
    const bool spin = u.state == State::Checking || u.state == State::Idle ||
        (u.state == State::Installing && u.progress < 0);
    const bool bar = u.state == State::Installing;
    const float prog = u.progress;
    const State st = u.state;
    hero.custom = [this, title, sub, spin, bar, prog, st](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().align(YGAlignCenter).pad(14, 12).gap(14);
        ui::Node& ic = L.box().size(52, 52).shrink(0);
        ic.onPaint([this, &R, st](const Rect& f) {
            Color c = st == State::Failed ? cRed : st == State::Done ? cGreen : cGray;
            tile(f, 12, c, st == State::Failed ? "exclamationmark.triangle.fill" : st == State::Done ? "checkmark"
                 : "gearshape.fill", 0.2f);
        });
        n.add(ic);
        ui::Node& col = L.box().column().grow().shrink(1).gap(4);
        col.add(L.label(title, Semibold, 15, kInk));
        col.add(L.label(ts().ellipsize(Regular, 12, sub, 460), Regular, 12, kInk2));
        if (bar) {
            ui::Node& b = L.box().h(6).margin(YGEdgeTop, 8);
            float t = now();
            b.onPaint([&R, prog, t](const Rect& f) {
                R.rect(f, 3, fg(0.12f));
                if (prog >= 0) {
                    R.rect({f.x, f.y, std::max(6.f, f.w * std::clamp(prog, 0.f, 1.f)), f.h}, 3, kAccent);
                } else {   // not known yet: a segment sweeping across
                    float w = f.w * 0.25f, x = f.x + std::fmod(t * 0.6f, 1.25f) * f.w - w;
                    R.pushClip(f);
                    R.rect({x, f.y, w, f.h}, 3, kAccent);
                    R.popClip();
                }
            });
            col.add(b);
        }
        n.add(col);
        if (spin) {
            ui::Node& sp = L.box().size(20, 20).shrink(0);
            sp.onPaint([this](const Rect& f) { spinner(f, fg(0.7f)); });
            n.add(sp);
        }
    };
    g.rows.push_back(hero);
    if (st == State::Ready && n) {
        Row b = button(tr("Install all updates now"), tr("Update Now"), [] { upd::install(); });
        b.primary = true;
        b.detail = tr("You'll be asked for your password.");
        g.rows.push_back(b);
    }
    if (st == State::Done && u.rebootRequired) {
        Row b = button(tr("Some updates need a restart"), tr("Restart Now"), [this] {
            sheet_ = Sheet{true, tr("Restart now?"), tr("Open apps will be closed."), tr("Restart"),
                           [] { S::sessionAction(S::SessionAction::Restart); }};
            redraw();
        });
        b.primary = true;
        g.rows.push_back(b);
    }
    if (st == State::Failed) g.rows.push_back(button(tr("Try again"), tr("Try Again"), [] { upd::check(false); }));
    if (st == State::Ready || st == State::Done || st == State::Failed) {
        Row c = button(trf("Last checked: %1", whenText(u.lastCheck)), tr("Check Now"), [] { upd::check(true); });
        c.enabled = u.refreshable;
        if (u.refreshAsks && u.pm == upd::Pm::Pacman)
            c.detail = tr("Checking asks for your password. Install pacman-contrib to check without it.");
        g.rows.push_back(c);
    }
    p.groups.push_back(g);

    if (st != State::Installing) {
        const mir::State& ms = mir::state();
        std::string where;
        if (ms.pm == upd::Pm::Apt) where = mir::host(ms.primary);
        else if (ms.pm == upd::Pm::Pacman) {
            auto use = mir::pacInUse();
            if (!use.empty())
                where = mir::host(ms.pac[(size_t)use[0]].url) +
                (use.size() > 1 ? " +" + std::to_string(use.size() - 1) : "");
        }
        Group sv;
        sv.rows.push_back(withIcon(link(tr("Download Server"), [this] { openDownloadServer(); }, where), "globe",
                                   cBlue));
        p.groups.push_back(sv);
    }

    if (!u.pkgs.empty()) {
        // the first five (security first); the rest on their own page
        constexpr int kShown = 5;
        Group l{trn("%1 Update", "%1 Updates", n)};
        for (int i = 0; i < std::min(n, kShown); i++) l.rows.push_back(updateRow(u.pkgs[(size_t)i]));
        if (n > kShown)
            l.rows.push_back(link(tr("See More"), [this] { push(N_("All Updates"), [this] { return allUpdates(); }); },
                                  trf("%1 more", n - kShown)));
        p.groups.push_back(l);
    }
    if (!u.log.empty() && st != State::Checking) {
        Group d;
        d.rows.push_back(link(tr("Show Details"), [this] { push(N_("Details"), [this] { return updateLog(); }); }));
        p.groups.push_back(d);
    }
    return p;
}

// ------------------------------------------------------- Download Server (mirrors)
void SystemSettings::openDownloadServer() {
    if (!mir::busy()) mir::load();
    push(N_("Download Server"), [this] { return downloadServer(); });
}

// a country of the mirror list as shown: its English name, but the two made-up groups in words
static std::string countryName(const std::string& c) {
    if (c == "Other") return trc("mirror country", "Other");
    if (c == "Added") return trc("mirror country", "Added");
    return c;
}

static std::string msText(int ms) {
    return ms == -2 ? "" : ms < 0 ? tr("No answer") : std::to_string(ms) + " ms";
}

Page SystemSettings::downloadServer() {
    const mir::State& m = mir::state();
    const bool busy = mir::busy();
    Page p;
    auto ordinal = [](int i) {
        int n = i + 1;
        if (n == 1) return tr("First");
        if (i18n::lang() != i18n::Lang::En) return trf("No. %1", n);   // ลำดับที่ 2, 第 2 ...
        static const char* sfx[] = {"th", "st", "nd", "rd"};
        int k = n % 100 >= 11 && n % 100 <= 13 ? 0 : n % 10 <= 3 ? n % 10 : 0;
        return std::to_string(n) + sfx[k];
    };

    if (m.pm == upd::Pm::Apt) {
        // ---- where the distribution's own software comes from
        auto presets = mir::aptPresets();
        std::vector<std::string> opts;
        int sel = -1;
        for (size_t i = 0; i < presets.size(); i++) {
            opts.push_back(presets[i].label);
            std::string a = presets[i].uri, b = m.primary;
            while (!a.empty() && a.back() == '/') a.pop_back();
            if (a == b) sel = (int)i;
        }
        opts.push_back(tr("Other…"));
        std::string distro = m.distro == "ubuntu" ? "Ubuntu" : m.distro == "debian" ? "Debian" : m.distro;
        Group g{tr("Download From"), trf("Where %1's software and updates are downloaded from.", distro)};
        Row srv = popup(tr("Server"), opts, sel, [this, presets](int i) {
            if (i < (int)presets.size()) { mir::setPrimary(presets[(size_t)i].uri); return; }
            ask(tr("Use a Different Server"),
                trf("Enter the address of a mirror, for example %1", "https://mirror.example.org/ubuntu"),
                tr("Use"), false, [](const std::string& s) { mir::setPrimary(s); }, mir::state().primary);
        });
        srv.detail = m.primary.empty() ? tr("No server found in the software sources") : m.primary;
        srv.enabled = !busy;
        g.rows.push_back(withIcon(srv, "globe", cBlue));

        // ---- speed test
        Row t = button(m.running == mir::Op::Probe ? tr("Testing servers…") : tr("Find the fastest server"),
                       tr("Test Speed"),
                       [] { mir::probe(); });
        t.enabled = !busy;
        t.busy = m.running == mir::Op::Probe;
        t.detail = tr("Times the servers near you; this takes a few seconds.");
        g.rows.push_back(t);
        int shown = 0;
        for (auto& pr : m.probes) {
            if (shown++ >= 10) break;
            std::string url = pr.url;
            Row c = check(mir::host(url), url == m.primary, [url] { mir::setPrimary(url); });
            c.detail = msText(pr.ms) + (pr.ms >= 0 ? " · " + url : "");
            c.enabled = !busy && pr.ms >= 0;
            g.rows.push_back(c);
        }
        p.groups.push_back(g);

        // ---- components
        const std::map<std::string, const char*> what = {
            {"main", m.distro == "ubuntu" ? N_("Free software supported by Canonical") : N_("Free software")},
            {"restricted", N_("Proprietary drivers for devices")},
            {"universe", N_("Free software maintained by the community")},
            {"multiverse", N_("Software restricted by copyright or legal issues")},
            {"contrib", N_("Free software that depends on non-free software")},
            {"non-free", N_("Software with restrictive licenses")},
            {"non-free-firmware", N_("Firmware for devices")}};
        Group c{trf("Software from %1", distro)};
        for (auto& comp : mir::aptComponents()) {
            auto it = what.find(comp);
            Row r = toggle(comp, mir::compOn(comp), [comp](bool on) { mir::setComp(comp, on); },
                           it == what.end() ? "" : tr(it->second));
            r.enabled = !busy && !(comp == "main");
            c.rows.push_back(r);
        }
        p.groups.push_back(c);

        // ---- everything else: PPAs, vendors
        Group o{tr("Other Software")};
        for (int i = 0; i < (int)m.entries.size(); i++) {
            const mir::AptEntry& e = m.entries[(size_t)i];
            if (mir::isPrimary(e) || e.uris.empty()) continue;
            std::string file = m.files[(size_t)e.file].path;
            file = file.substr(file.rfind('/') + 1);
            std::string suite = e.suites.empty() ? "" : e.suites[0];
            Row r = toggle(mir::host(e.uris[0]) + (suite.empty() || suite == "/" || suite == "./" ? "" : "  " + suite),
                           e.enabled,
                           [i](bool on) { mir::setEntryEnabled(i, on); });
            std::string types;
            bool binaryOnly = true;
            for (auto& ty : e.types) {
                types += (types.empty() ? "" : ", ") + (ty == "deb-src" ? tr("Source") : tr("Binary"));
                binaryOnly = binaryOnly && ty != "deb-src";
            }
            std::string comps;
            for (auto& x : e.comps) comps += (comps.empty() ? "" : " ") + x;
            r.detail = file + (comps.empty() ? "" : " · " + comps) +
                (binaryOnly && e.types.size() == 1 ? "" : " · " + types);
            r.enabled = !busy;
            o.rows.push_back(r);
        }
        if (o.rows.empty()) o.rows.push_back(value(tr("No other software sources"), ""));
        p.groups.push_back(o);
    } else if (m.pm == upd::Pm::Pacman) {
        // ---- in use, in order
        auto use = mir::pacInUse();
        Group g{tr("Mirrors in Use"), tr("pacman tries them in this order and moves on when one fails.")};
        std::vector<std::string> order;
        for (size_t i = 0; i < use.size(); i++) order.push_back(ordinal((int)i));
        order.push_back(tr("Don't Use"));
        for (size_t i = 0; i < use.size(); i++) {
            const mir::PacMirror& pm = m.pac[(size_t)use[i]];
            std::string url = pm.url;
            int n = (int)use.size();
            Row r = popup(mir::host(url), order, (int)i, [url, n](int k) {
                if (k >= n) mir::setMirrorEnabled(url, false);
                else mir::moveTo(url, k);
            });
            std::string ms = msText(mir::probeMs(url));
            r.detail = countryName(pm.country) + (ms.empty() ? "" : " · " + ms);
            r.enabled = !busy && !(n == 1);
            g.rows.push_back(r);
        }
        if (use.empty()) g.rows.push_back(value(tr("No mirror is in use"), tr("pacman can't download anything")));
        Row add = button(tr("Add a mirror by its address"), tr("Add…"), [this] {
            ask(tr("Add a Mirror"), trf("Enter the mirror's address, for example %1",
                                        "https://mirror.example.org/archlinux"), tr("Add"), false,
                [](const std::string& s) { mir::addMirror(s); });
        });
        add.enabled = !busy;
        g.rows.push_back(add);
        p.groups.push_back(g);

        // ---- the others, by country
        Group c{tr("More Mirrors")};
        int sel = -1;
        std::vector<std::string> countries;
        for (size_t i = 0; i < m.countries.size(); i++) {
            countries.push_back(countryName(m.countries[i]));
            if (m.countries[i] == m.country) sel = (int)i;
        }
        Row cr = popup(tr("Country"), countries, sel, [](int i) {
            const auto& cs = mir::state().countries;
            if (i >= 0 && i < (int)cs.size()) mir::setCountry(cs[(size_t)i]);
        });
        cr.enabled = !busy;
        c.rows.push_back(withIcon(cr, "globe", cBlue));
        Row f = button(m.running == mir::Op::Fetch ? tr("Downloading the mirror list…")
                       : tr("Latest mirrors from archlinux.org"),
                       tr("Update List"), [] { mir::fetchCountry(); });
        f.enabled = !busy;
        f.busy = m.running == mir::Op::Fetch;
        c.rows.push_back(f);
        Row t = button(m.running == mir::Op::Probe ? tr("Testing mirrors…")
                       : trf("Test the mirrors in use and in %1", countryName(m.country)),
                       tr("Test Speed"), [] { mir::probe(); });
        t.enabled = !busy;
        t.busy = m.running == mir::Op::Probe;
        c.rows.push_back(t);
        int ok = 0;
        for (auto& pr : m.probes) ok += pr.ms >= 0;
        if (ok) {
            Row u = button(trf("Use the %1 fastest, in order", std::min(ok, 3)), tr("Use Fastest"), [] {
                mir::useFastest(3);
            });
            u.enabled = !busy;
            c.rows.push_back(u);
        }
        std::vector<const mir::PacMirror*> rest;
        for (auto& pm : m.pac)
            if (!pm.enabled && pm.country == m.country) rest.push_back(&pm);
        // tested ones first, fastest first
        std::stable_sort(rest.begin(), rest.end(), [](auto* a, auto* b) {
            int x = mir::probeMs(a->url), y = mir::probeMs(b->url);
            auto key = [](int v) { return v >= 0 ? v : v == -2 ? 1000000 : 2000000; };
            return key(x) < key(y);
        });
        for (auto* pm : rest) {
            std::string url = pm->url;
            Row r = toggle(mir::host(url), false, [url](bool on) { if (on) mir::setMirrorEnabled(url, true); });
            std::string ms = msText(mir::probeMs(url));
            r.detail = url.rfind("https", 0) == 0 ? "HTTPS" : "HTTP";
            if (!ms.empty()) r.detail += " · " + ms;
            r.enabled = !busy;
            c.rows.push_back(r);
        }
        if (rest.empty())
            c.rows.push_back(value(m.country.empty() ? tr("No other mirrors in this list")
                                   : trf("No other mirrors in %1", countryName(m.country)), ""));
        p.groups.push_back(c);
    } else {
        Group g;
        g.rows.push_back(value(tr("No supported package manager"), tr("apt or pacman")));
        p.groups.push_back(g);
        return p;
    }

    // ---- saving
    Group s;
    if (!m.error.empty())
        s.rows.push_back(withIcon(value(m.error.str(), ""), "exclamationmark.triangle.fill", cOrange));
    else if (!m.info.empty() && !busy) s.rows.push_back(withIcon(value(m.info.str(), ""), "checkmark", cGreen));
    const bool dirty = mir::dirty();
    if (m.running == mir::Op::Apply) {
        s.rows.push_back(value(tr("Saving and reloading the package lists…"), ""));
        s.rows.back().busy = true;
    } else {
        Row rv = button(dirty ? tr("You have changes that aren't saved yet") : tr("No changes"), tr("Revert"), [] {
            mir::load();
        });
        rv.enabled = dirty && !busy;
        s.rows.push_back(rv);
        Row ap = button(tr("Save the changes and reload the package lists"), tr("Apply"), [this] {
            mir::apply();
            if (!mir::busy()) return;
            mirApplying_ = true;
            showProgress(tr("Saving and reloading the package lists…"),
                         tr("The package manager downloads the lists from the new servers. This can take a minute."));
        });
        ap.primary = true;
        ap.enabled = dirty && !busy;
        ap.detail = trf("You'll be asked for your password. A copy of each file is kept as %1.", ".velocity-bak");
        s.rows.push_back(ap);
    }
    p.groups.push_back(s);
    return p;
}

Row SystemSettings::updateRow(const upd::Pkg& k) {
    Row r = value(k.name, k.from.empty() ? k.to : k.from + "  →  " + k.to);
    if (k.security) r.detail = trf("Security · %1", k.repo);
    else if (!k.repo.empty()) r.detail = k.repo;
    if (k.security) r.trail = {"lock.fill"};
    return r;
}

Page SystemSettings::allUpdates() {
    const auto& pkgs = upd::status().pkgs;
    const int n = (int)pkgs.size();
    Page p;
    Group sec{tr("Security Updates")}, other{tr("Other Updates")};
    for (auto& k : pkgs) (k.security ? sec : other).rows.push_back(updateRow(k));
    if (sec.rows.empty()) other.title = trn("%1 Update", "%1 Updates", n);
    if (!sec.rows.empty()) p.groups.push_back(sec);
    if (!other.rows.empty()) p.groups.push_back(other);
    if (n == 0) {   // installed meanwhile
        Group g;
        g.rows.push_back(value(tr("No updates"), ""));
        p.groups.push_back(g);
    }
    return p;
}

Page SystemSettings::updateLog() {
    const auto& log = upd::status().log;
    Page p;
    Group g{tr("Package manager output")};
    Row out;
    out.kind = Kind::Custom;
    size_t first = log.size() > 200 ? log.size() - 200 : 0;
    std::vector<std::string> lines(log.begin() + (long)first, log.end());
    out.height = 20 + 15 * (float)lines.size();
    out.custom = [this, lines](ui::Node& n) {
        auto& R = r();
        ui::Node& b = layout().box().grow().h(15 * (float)lines.size());
        b.onPaint([this, &R, lines](const Rect& f) {
            float y = f.y;
            for (auto& l : lines) {
                ts().draw(R, Mono, 11, f.x, y, ts().ellipsize(Mono, 11, l, f.w), kInk2);
                y += 15;
            }
        });
        n.pad(12, 10).add(b);
    };
    g.rows.push_back(out);
    p.groups.push_back(g);
    return p;
}

Page SystemSettings::about() {
    const S::Machine& m = S::machine();
    Page p;
    // Velocity OS's logo on Velocity OS; with Velocity Shell Desktop on another distribution, that one's
    // logo where we have it (Ubuntu, Arch and their derivatives), else Velocity OS's
    static const std::string distro = sysinfo::distroFamily();
    p.heroIcon = !sysinfo::isVelocityOS() && (distro == "ubuntu" || distro == "arch") ? "logo." + distro : "velocity";
    p.heroTitle = !m.model.empty() ? m.model : "Velocity OS";
    // the release: its city and number (src/sphere/version.h); Velocity Shell Desktop on another distribution
    const char* product = sysinfo::isVelocityOS() ? "Velocity OS" : "Velocity Shell Desktop";
    p.heroText = *version::name() ? trf("%1 %2 · Version %3", product, version::name(), version::number())
                                  : trf("%1 · Version %2", product, version::number());
    // read once per language (the CPU line is translated: "(8 threads)")
    static i18n::Lang cachedFor = (i18n::Lang)-1;
    static std::string cpu, mem;
    if (cachedFor != i18n::lang()) cachedFor = i18n::lang(), cpu = sysinfo::cpuModel(), mem = sysinfo::memoryTotal();
    static const std::string gpu = r().glRendererName();
    Group g;
    g.rows.push_back(link(tr("Name"), [this] { rename(); }, m.prettyName.empty() ? m.hostname : m.prettyName));
    if (!m.vendor.empty()) g.rows.push_back(value(tr("Manufacturer"), m.vendor));
    if (!m.chassis.empty()) g.rows.push_back(value(tr("Chassis"), chassisName(m.chassis)));
    g.rows.push_back(value(tr("Processor"), cpu));
    g.rows.push_back(value(tr("Memory"), mem));
    g.rows.push_back(value(tr("Graphics"), gpu));
    p.groups.push_back(g);
    Group os{tr("Operating System")};
    os.rows.push_back(value(product, version::full()));
    if (!m.os.empty() && !sysinfo::isVelocityOS()) os.rows.push_back(value(tr("Distribution"), m.os));
    os.rows.push_back(value(tr("Kernel"), m.kernel));
    const char* wd = getenv("WAYLAND_DISPLAY");
    const char* cur = getenv("XDG_CURRENT_DESKTOP");
    os.rows.push_back(value(tr("Session"),
                            std::string(cur && *cur ? cur : "Wayland")
                            .substr(0, std::string(cur && *cur ? cur : "Wayland").find(':')) + " · " +
                            (wd ? wd : "wayland-0")));
    p.groups.push_back(os);
    Group d{tr("Displays")};
    for (auto& mo : S::monitors()) {
        char s[96];
        snprintf(s, sizeof s, "%d × %d · %.0f Hz", mo.width, mo.height, mo.refresh);
        d.rows.push_back(withIcon(value(mo.builtin ? tr("Built-in Display") : mo.product, s), "display", cBlue));
    }
    if (!d.rows.empty()) p.groups.push_back(d);
    Group st{tr("Storage")};
    for (auto& v : S::volumes())
        st.rows.push_back(withIcon(value(v.mount == "/" ? "Velocity HD" : v.mount.substr(v.mount.rfind('/') + 1),
                                         trf("%1 available of %2", bytes(v.free), bytes(v.total))),
                                             "internaldrive.fill", cGray));
    st.rows.push_back(link(tr("Storage Settings…"), [this] { push(N_("Storage"), [this] { return storage(); }); }));
    p.groups.push_back(st);
    // everything else: System Information (velocity-systeminfo)
    Group more;
    more.rows.push_back(link(tr("System Report…"), [this] {
        withToken([](std::string token) { launch("systeminfo", {}, token); });
    }));
    p.groups.push_back(more);
    return p;
}

Page SystemSettings::storage() {
    Page p;
    for (auto& v : S::volumes()) {
        Group g;
        g.title = v.mount == "/" ? "Velocity HD" : v.mount.substr(v.mount.rfind('/') + 1);
        Row bar;
        bar.kind = Kind::Custom;
        bar.height = 70;
        uint64_t used = v.total - v.free;
        float frac = v.total ? (float)used / v.total : 0;
        std::string txt = trf("%1 of %2 used", bytes(used), bytes(v.total));
        bar.custom = [this, frac, txt](ui::Node& n) {
            auto& L = layout();
            auto& R = r();
            n.column().align(YGAlignStretch).justify(YGJustifyCenter).pad(14, 0).gap(9);
            n.add(L.label(txt, Semibold, 13, kInk));
            ui::Node& b = L.box().h(16);
            b.onPaint([&R, frac](const Rect& f) {
                R.rect(f, 5, fg(0.10f));
                R.pushClip({f.x, f.y, std::max(10.f, f.w * frac), f.h});
                R.rectGradient(f, 5, frac > 0.9f ? cRed : Color::rgb(80, 160, 255), frac > 0.9f ? cRed : cBlue);
                R.popClip();
            });
            n.add(b);
        };
        g.rows.push_back(bar);
        g.rows.push_back(value(tr("Device"), v.device));
        g.rows.push_back(value(tr("Format"), v.fs));
        g.rows.push_back(value(tr("Available"), bytes(v.free)));
        p.groups.push_back(g);
    }
    Group t{tr("Recommendations")};
    t.rows.push_back(gsToggle(tr("Empty Trash automatically"), PRIV, "remove-old-trash-files", false,
                              tr("Delete items that have been in the Trash for a while")));
    t.rows.push_back(gsToggle(tr("Remove old temporary files"), PRIV, "remove-old-temp-files"));
    p.groups.push_back(t);
    return p;
}

Page SystemSettings::loginItems() {
    Page p;
    Group g{tr("Open at Login"), tr("These items open automatically when you log in.")};
    for (auto& li : S::loginItems()) {
        std::string id = li.id;
        Row r = toggle(li.name, li.enabled, [id](bool v) { S::setLoginItemEnabled(id, v); });
        r.detail = li.exec.size() > 60 ? li.exec.substr(0, 57) + "…" : li.exec;
        g.rows.push_back(r);
    }
    if (g.rows.empty()) g.rows.push_back(value(tr("No login items"), ""));
    p.groups.push_back(g);
    return p;
}

// ---------------------------------------------------------- Default Apps
// What opens links and each kind of file: the same choice Files' Open With and every other app follow
// (GIO's defaults, kept in ~/.config/mimeapps.list).
struct DefaultKind {
    const char* name;                 // English (tr)
    const char* sym;
    Color tile;
    std::vector<const char*> types;   // the first one decides what is listed and what is shown as chosen
};
static const std::vector<DefaultKind>& defaultKinds() {
    static const std::vector<DefaultKind> k = {
        {N_("Web Browser"), "globe", cBlue,
         {"x-scheme-handler/https", "x-scheme-handler/http", "text/html", "application/xhtml+xml"}},
        {N_("Email"), "envelope", cTeal, {"x-scheme-handler/mailto"}},
        {N_("Folders"), "folder.fill", cBlue, {"inode/directory"}},
        {N_("Text"), "text.document", cGray, {"text/plain", "text/markdown", "text/x-log"}},
        {N_("PDF Documents"), "document", cRed, {"application/pdf"}},
        {N_("Pictures"), "photo", cOrange,
         {"image/jpeg", "image/png", "image/gif", "image/webp", "image/bmp", "image/tiff", "image/avif", "image/heif",
          "image/svg+xml"}},
        {N_("Music"), "music.note", cPink,
         {"audio/mpeg", "audio/flac", "audio/x-flac", "audio/ogg", "audio/x-vorbis+ogg", "audio/opus", "audio/x-wav",
          "audio/wav",
          "audio/mp4", "audio/x-m4a", "audio/aac"}},
        {N_("Videos"), "film", cPurple,
         {"video/mp4", "video/x-matroska", "video/webm", "video/quicktime", "video/x-msvideo", "video/mpeg",
          "video/ogg"}},
        {N_("Fonts"), "textformat.size", cGray,
         {"font/ttf", "font/otf", "font/collection", "font/woff", "font/woff2", "application/x-font-ttf",
          "application/x-font-otf"}},
    };
    return k;
}

// an app's name as the rest of the system shows it (Launchpad's, in the user's language)
static std::string appName(GAppInfo* a) {
    std::string id = g_app_info_get_id(a) ? g_app_info_get_id(a) : "";
    for (auto& app : sphere::apps::all()) {
        bool ours = app.sphere && id == "org.velocityos." + app.sphereAppId + ".desktop";
        if (app.id == id || ours) return app.displayName();
    }
    return g_app_info_get_display_name(a);
}

static bool supports(GAppInfo* a, const char* type) {
    if (const char** t = g_app_info_get_supported_types(a))
        for (; *t; t++)
            if (g_content_type_equals(*t, type)) return true;
    return false;
}

Page SystemSettings::defaultApps() {
    Page p;
    p.heroTitle = tr("Default Apps");
    p.heroText = tr("Choose the app that opens links, email addresses and each kind of file when you open them.");
    p.heroIcon = "app";
    p.heroTile = cBlue;
    Group g;
    for (const auto& k : defaultKinds()) {
        const char* main = k.types[0];
        std::vector<std::string> ids, names;
        int sel = -1;
        GAppInfo* cur = g_app_info_get_default_for_type(main, FALSE);
        std::string curId = cur && g_app_info_get_id(cur) ? g_app_info_get_id(cur) : "";
        GList* all = g_app_info_get_all_for_type(main);
        for (GList* l = all; l; l = l->next) {
            GAppInfo* a = G_APP_INFO(l->data);
            std::string id = g_app_info_get_id(a) ? g_app_info_get_id(a) : "";
            if (id.empty() || std::find(ids.begin(), ids.end(), id) != ids.end()) continue;
            if (!g_app_info_should_show(a) && id != curId) continue;   // helpers that are not apps
            ids.push_back(id);
            names.push_back(appName(a));
        }
        g_list_free_full(all, g_object_unref);
        if (cur) g_object_unref(cur);
        // by name, the same name twice told apart by its id
        std::vector<size_t> order(ids.size());
        for (size_t i = 0; i < order.size(); i++) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return names[a] < names[b]; });
        std::vector<std::string> sortedIds, opts;
        for (size_t i : order) {
            sortedIds.push_back(ids[i]);
            int same = (int)std::count(names.begin(), names.end(), names[i]);
            opts.push_back(same > 1 ? names[i] + " (" + ids[i].substr(0, ids[i].size() - 8) + ")" : names[i]);
            if (ids[i] == curId) sel = (int)opts.size() - 1;
        }
        Row r;
        if (opts.empty()) {
            r = value(tr(k.name), tr("No app installed"));
        } else {
            std::vector<const char*> types = k.types;
            r = popup(tr(k.name), opts, sel, [this, sortedIds, types](int i) {
                if (i < 0 || i >= (int)sortedIds.size()) return;
                GDesktopAppInfo* d = g_desktop_app_info_new(sortedIds[i].c_str());
                if (!d) return;
                GAppInfo* a = G_APP_INFO(d);
                std::string err;
                for (size_t t = 0; t < types.size(); t++) {
                    // the first type always (it is what the user chose for); the rest only where the app opens them
                    if (t > 0 && !supports(a, types[t])) continue;
                    GError* e = nullptr;
                    if (!g_app_info_set_as_default_for_type(a, types[t], &e) && e) {
                        if (err.empty()) err = e->message;
                        g_error_free(e);
                    }
                }
                g_object_unref(d);
                if (!err.empty()) alert(tr("The default app couldn't be changed."), err);
                redraw();
            });
            if (sel < 0) r.detail = tr("Not chosen: apps ask which one to use");
        }
        g.rows.push_back(withIcon(r, k.sym, k.tile));
    }
    p.groups.push_back(g);
    Group reset;
    reset.rows.push_back(button(tr("Use the apps that came with the system"), tr("Reset…"), [this] {
        confirm(tr("Use the apps that came with the system?"),
                tr("The defaults chosen here go back to the ones your system was set up with."), tr("Reset"), [this] {
                    for (const auto& k : defaultKinds())
                        for (const char* t : k.types) g_app_info_reset_type_associations(t);
                    redraw();
                });
    }));
    p.groups.push_back(reset);
    return p;
}

Page SystemSettings::sharing() {
    Page p;
    Group g;
    g.rows.push_back(withIcon(link(tr("Local hostname"), [this] { rename(); }, S::machine().hostname + ".local"),
                              "desktopcomputer", cGray));
    p.groups.push_back(g);
    {   // Nearby (src/apps/nearby): this computer found by others close by, and their files taken in after asking
        Group n{tr("Nearby"), tr("Phones and computers on this network can find this one and offer it files. You are asked before anything is saved in Downloads.")};
        n.rows.push_back(withIcon(toggle(tr("Let others find this computer"), !settings().flag("nearby.off"),
                                         [this](bool on) {
            settings().setFlag("nearby.off", !on);
            saveSettings();
            refreshArea();
        }), "dot.radiowaves.left.and.right", cBlue));
        n.rows.push_back(link(tr("Send Files Nearby…"), [this] { openApp("nearby"); }));
        p.groups.push_back(n);
    }
    // each service by its unit names (Arch first, then Debian / Ubuntu), its symbol and tile
    struct Svc { const char* label; std::vector<std::string> units; const char* sym; Color tile; };
    static const Svc svcs[] = {
        {N_("Remote Login (SSH)"), {"sshd.service", "ssh.service"}, "terminal.fill", Color::rgb(44, 44, 46)},
        {N_("File Sharing (Samba)"), {"smb.service", "smbd.service"}, "folder.fill", cBlue},
        {N_("Printer Sharing (CUPS)"), {"cups.service"}, "printer.fill", cGray},
        {N_("Local Network Discovery (Avahi)"), {"avahi-daemon.service"}, "network", cBlue},
        {N_("Remote Desktop"), {"gnome-remote-desktop.service"}, "display", cGray}};
    if (now() - servicesAt_ > 2) {
        std::vector<std::vector<std::string>> names;
        for (auto& v : svcs) names.push_back(v.units);
        services_ = S::services(names);
        servicesAt_ = now();
    }
    if (!sharingAsked_) {   // still unlocked from a moment ago (polkit keeps it a few minutes)?
        sharingAsked_ = true;
        S::authorize("org.freedesktop.systemd1.manage-unit-files", false, [this](bool ok) {
            if (ok != sharingUnlocked_) {
                sharingUnlocked_ = ok;
                redraw();
            }
        });
    }
    Group s{tr("Services"), sharingUnlocked_
            ? tr("Running system services (systemd). Turn them on or off; they stay so after a restart.")
                                            : tr("Running system services (systemd). Unlock with an administrator's password to turn them on or off.")};
    {   // the lock
        Row l = withIcon(button(sharingUnlocked_ ? tr("Unlocked") : tr("Locked"),
                                sharingUnlocked_ ? tr("Lock") : tr("Unlock…"),
                                [this] { unlockSharing(!sharingUnlocked_); }),
                         sharingUnlocked_ ? "lock.open.fill" : "lock.fill", sharingUnlocked_ ? cOrange : cGray);
        l.detail = sharingUnlocked_ ? tr("Changes need no password for a few minutes.")
            : tr("Administrator rights are needed to make changes.");
        l.primary = !sharingUnlocked_;
        l.enabled = !sharingBusy_;
        s.rows.push_back(l);
    }
    for (size_t i = 0; i < std::size(svcs) && i < services_.size(); i++) {
        const S::Service sv = services_[i];
        Row r;
        if (!sv.installed) {
            r = value(tr(svcs[i].label), tr("Not installed"));
        } else {
            r = toggle(tr(svcs[i].label), sv.active, [this, sv](bool on) {
                sharingBusy_ = true;
                S::setService(sv, on, [this, sv, on](bool ok, const std::string& e) {
                    sharingBusy_ = false;
                    servicesAt_ = -100;   // read them again
                    if (!ok) {
                        S::authorize("org.freedesktop.systemd1.manage-unit-files", false, [this](bool still) {
                            sharingUnlocked_ = still;
                            redraw();
                        });
                        alert(on ? tr("Couldn't turn the service on") : tr("Couldn't turn the service off"), e);
                    }
                    redraw();
                });
            });
            r.enabled = sharingUnlocked_ && !sharingBusy_;
            if (sv.active && !sv.enabled) r.detail = tr("On until the next restart");
            else if (!sv.active && sv.enabled) r.detail = tr("Starts at the next restart");
        }
        s.rows.push_back(withIcon(r, svcs[i].sym, svcs[i].tile));
    }
    p.groups.push_back(s);
    return p;
}

void SystemSettings::unlockSharing(bool on) {
    if (!on) {
        S::revokeAuthorizations();
        sharingUnlocked_ = false;
        redraw();
        return;
    }
    sharingBusy_ = true;
    redraw();
    // systemd's "manage unit files" includes starting and stopping them: one password for both
    S::authorize("org.freedesktop.systemd1.manage-unit-files", true, [this](bool ok) {
        sharingBusy_ = false;
        sharingUnlocked_ = ok;
        redraw();
    });
}

} // namespace settings
