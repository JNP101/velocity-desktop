// the shell's input: pointer and keys on its surfaces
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

static size_t safeStoul(const std::string& s, size_t fallback = SIZE_MAX) {
    try {
        size_t pos = 0;
        size_t v = std::stoul(s, &pos);
        return pos == s.size() ? v : fallback;
    } catch (...) {
        return fallback;
    }
}
static int safeStoi(const std::string& s, int def = -1) {
    char* end = nullptr;
    long v = strtol(s.c_str(), &end, 10);
    return (end != s.c_str() && *end == 0) ? (int)v : def;
}

using namespace text;
using namespace sphere;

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
                int pin = safeStoi(dockPressHit_.substr(5));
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
            menuOpen_ = safeStoi(h.substr(8));
            setActiveScreen(pointerScreen_);   // onto another screen's menu bar: the menu follows
        }
        hover_ = h;
        updateWindowPicker();
        break;
    }

    case EventType::Button: {
        pointerDown_ = e.pressed;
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
            size_t i = h == "winpick:bg" ? SIZE_MAX : safeStoul(h.substr(8));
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
                size_t i = safeStoul(h.substr(9));
                auto fn = i < dockMenuFns_.size() ? dockMenuFns_[i] : nullptr;
                bool keep = i < dockMenu_.size() && dockMenu_[i].keepOpen;
                std::string menu = dockMenuFor_;
                if (!keep) dockMenuFor_.clear();
                if (fn) fn();
                // shows it working
                if (keep && dockMenuFor_ == menu && menu.rfind("status:", 0) == 0) openStatusMenu(menu);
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
        if (h == "notch:hud" || (!notchOpen_ && notchAppear_ > 0.5f && e.y >= 0.f && e.y <= kMenuBarH && std::abs(e.x - W_ * 0.5f) <= notchW_ * 0.5f)) {
            notchBounceAt_ = now();
            notchOpen_ = !notchOpen_;
            animating_ = true;
            redrawAll();
            break;
        }
        if (h == "notch:prev" || h == "notch:play" || h == "notch:next") {
            mediaControl(h == "notch:play" ? "PlayPause" : h == "notch:prev" ? "Previous" : "Next");
            ccMedia_.checkAt = now() + 0.35f;
            animating_ = true;
            redrawAll();
            break;
        }
        if (h == "notch:stoprec") {
            compositorCtl("record stop");
            notchOpen_ = false;
            animating_ = true;
            redrawAll();
            break;
        }
        if (h == "notch:card") break;
        if (notchOpen_) {
            notchOpen_ = false;
            animating_ = true;
            redrawAll();
            break;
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
            if (h.rfind("menuitem:", 0) == 0 && h != "menuitem:bg") {
                int i = safeStoi(h.substr(9));
                int menu = menuOpen_;
                const auto items = withOption(menu == 0 ? sphereMenu() : openMenus_[menu - 1].items, menuAlt_);
                menuOpen_ = -1;
                if (i >= 0 && i < (int)items.size()) menuAction(menu, items[i]);
            } else if (h.rfind("menubar:", 0) == 0) {
                int i = safeStoi(h.substr(8));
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
            menuOpen_ = safeStoi(h.substr(8));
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

} // namespace shell
