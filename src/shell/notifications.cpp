// notifications: the banner, VPN and battery notes, the level HUD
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

using gfx::GlassStyle;

using namespace text;
using namespace sphere;

namespace {
// menu / Control Center text: follows the appearance (sphere::setDark)
Color menuInk() { return isDark() ? Color::white(0.92f) : Color::black(0.85f); }

} // namespace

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
    playSystemSound("notify");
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
                g_dbus_connection_emit_signal(notifyBus_, to, path, iface, "ActivationToken",
                                              g_variant_new("(us)", did, token.c_str()), nullptr);
            g_dbus_connection_emit_signal(notifyBus_, to, path, iface, "ActionInvoked",
                                          g_variant_new("(us)", did, "default"), nullptr);
            g_dbus_connection_emit_signal(notifyBus_, to, path, iface, "NotificationClosed",
                                          g_variant_new("(uu)", did, 2u), nullptr);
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
        if (st == 0 && was == 1)
            notify(trf("Couldn't connect to “%1”", v.name), tr("The VPN server didn't accept the connection."), 101,
                   "");
        else if (st == 0 && was == 2)
            notify(tr("VPN disconnected"), trf("“%1” is no longer connected.", v.name), 101, "");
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
            notify(tr("Battery Fully Charged"), tr("You can unplug the power adapter."), kBatteryIcon, "battery:100",
                   "battery");
        }
        if (p.full || pct >= 100) batteryLowest_ = pct;
        return;
    }
    batteryFullSaid_ = false;
    int level = pct <= 5 ? 5 : pct <= 10 ? 10 : pct <= 20 ? 20 : 0;
    if (!level || level >= batteryWarned_) return;
    batteryWarned_ = level;   // a lower level only from now on (starting at 8%: the 10% warning, not 20% as well)
    std::string body = level == 5
        ? trf("%1%% battery left. Your computer will turn off soon unless you plug it in.", pct)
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
    if (now() - hud_.at > kHudHold + 0.4f || hud_.kind != kind) {
        hud_.shown = -1;   // a new one starts from its level
        hud_.openAt = now();
    }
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
    float tIn = now() - hud_.openAt;
    float in = motion::spring(tIn / motion::slow(), 0.36f, 0.72f);
    float out = t > kHudHold ? motion::easeIn(std::min(1.f, (t - kHudHold) / 0.4f)) : 0.f;
    float a = std::min(1.f, tIn / (0.12f * motion::slow())) * (1 - out);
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
    ts_.draw(R(), Semibold, 13.5f, f.x + textX, f.y + 15, ts_.ellipsize(Semibold, 13.5f, noteTitle_, titleW),
             menuInk());
    if (ex <= 0.001f || lines.empty()) {
        ts_.draw(R(), Regular, 12.5f, f.x + textX, f.y + 35, ts_.ellipsize(Regular, 12.5f, noteBody_, bodyW),
                 fg(0.62f));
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
        history_.erase(std::remove_if(history_.begin(), history_.end(), [&](const Note& n) {
            return n.groupKey() == key;
        }),
                       history_.end());
        ncGroupsOpen_.erase(key);
    }
    redrawAll();
}

} // namespace shell
