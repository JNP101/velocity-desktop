// the Dock: drawing it, its apps, their menus; the search fields' and the desktop's menus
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

// ================================================================== dock
void Shell::drawDock() {
    if (recovery_) return;   // (Recovery has no Dock)
    auto& L = *layout_;
    // a new size: the icons grow or shrink to it over a moment (not while a divider is dragged: that follows the hand)
    {
        float want = settings_.num("dock.size");
        if (dockTile_ <= 0 || dockResizing_) dockTile_ = want;
        float k = 1 - std::exp(-frameDt_ * 14.f);
        dockTile_ += (want - dockTile_) * k;
        if (std::fabs(want - dockTile_) > 0.05f) animating_ = true;
        else {
            dockTile_ = want;
            // the glide is over: the surface's own size again
            if (dockSurfaceBig_ && !dockResizing_ && !single_ && views_[PDock].surf) {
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
        // Force Quit and About This Computer are windows of the system's
        if (c.appId.empty() || c.appId == "forcequit" || c.appId == "about") continue;
        bool listed = std::any_of(dock_.begin(), dock_.end(), [&](auto& d) { return d.appId == c.appId; }) ||
                      std::any_of(slots.begin(), slots.end(), [&](auto& s) {
                          return s.kind == KRun && s.app == c.appId;
                      });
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
        it = std::any_of(slots.begin(), slots.end(), [&](auto& s) { return s.win == it->first; }) ? std::next(it)
            : minTiles_.erase(it);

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
        if (magnify && (mouseInDock_ || !wpFor_.empty() || dlOpen_) && dockMenuFor_.empty() && !dockDragging_ &&
            !dockResizing_ &&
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
                std::string app = sl.kind == KPin ? std::string(dock_[sl.pin].appId) : sl.kind == KRun ||
                    sl.kind == KForeign ? sl.app : "";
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
                    ts_.drawIn(r, Semibold, b * 0.17f, {body.x, body.y + b * 0.08f, b, b * 0.22f}, day,
                               Color{0.96f, 0.23f, 0.21f, 1}, 1);
                    ts_.drawIn(r, Regular, b * 0.56f, {body.x, body.y + b * 0.26f, b, b * 0.66f}, num,
                               Color{0.16f, 0.16f, 0.17f, 1}, 1);
                } else {
                    if (!themeIcon(it.file))
                        r.shadow(f.inset(f.w * 0.1f).offset(0, f.h * 0.05f), f.w * 0.2f, f.w * 0.10f,
                                 Color::black(0.30f));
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
                    symbolScaled(f.inset(f.w * 0.34f).offset(0, f.h * 0.06f), "arrow.down.circle.fill",
                                 Color::white(0.9f), 114);
                }
                break;
            case KTrash: {
                if (gfx::Texture t = themeIcon(trashFull_ ? "trashfull@2x" : "trashempty@2x"))
                    r.image(f.inset(-f.w * 0.06f), t.id, 0);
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
        int di = atoi(h.c_str() + 5); if (di < 0 || di >= (int)dock_.size()) return;
        const DockItem& it = dock_[di];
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
    // a pin standing for another app
    for (auto& t : foreignForPin(appId)) ids.push_back(appMenus_.info(t.appId).desktopId);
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
    if (h.size() > 5 && isdigit((unsigned char)h[5])) { int di = atoi(h.c_str() + 5); if (di >= 0 && di < (int)dock_.size()) appId = dock_[di].appId; }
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
        if (!hasAny || appId != "settings") add(!hasAny ? tr("Open") : tr("New Window"), [this, appId] {
            startApp(appId);
        });
        if (alt) {   // the app's program (Velocity's own) or its desktop entry, selected in Files
            std::string where = appFile(appId);
            add(tr("Show in Files"), where.empty() ? nullptr : std::function<void()>([this, where] {
                startApp("files", where);
            }));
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
            add(tr("Show in Files"), where.empty() ? nullptr : std::function<void()>([this, where] {
                startApp("files", where);
            }));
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
            add(tr("Empty Trash"), trashFull_ ? std::function<void()>([this] { shellAction(SEmptyTrash); }) : nullptr,
                !trashFull_);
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

} // namespace shell
