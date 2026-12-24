// velocity-compositor: seat, keyboards, pointer, interactive move / resize, key bindings.
// Bindings file (--keys), one per line, labwc-style key names:
//   W-t      exec velocity-terminal        (W Super, A Alt, C Ctrl, S Shift)
//   Super_L  release exec velocity-shell --send launchpad   ("release": runs when the key alone is let go)
//   A-Tab    switcher         actions: exec CMD, close, minimize, maximize, unmaximize, fullscreen,
//                                      snap-left, snap-right, switcher, switcher-back (the Alt-Tab
//                                      panel), mission-control, next-window, prev-window, exit,
//                                      screenshot [screen|area|window] (none: the bar),
//                                      space-next, space-prev, space N (1-based), space-move-next,
//                                      space-move-prev, space-new (desktops: spaces.cpp)
#include "server.h"
#include "../sphere/motion.h"
#include <filesystem>
#include <fstream>
#include <filesystem>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <fstream>
#include <sstream>

namespace sc {

constexpr int kBorder = 6;   // invisible resize border around windows with a Velocity OS frame

// ================================================================== hit testing
Tagged* tagAt(Server* s, double lx, double ly, wlr_surface** surface, double* sx, double* sy,
              wlr_scene_node** nodeOut) {
    *surface = nullptr;
    wlr_scene_node* node = wlr_scene_node_at(&s->scene->tree.node, lx, ly, sx, sy);
    if (nodeOut) *nodeOut = node;
    if (!node) return nullptr;
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        wlr_scene_buffer* b = wlr_scene_buffer_from_node(node);
        if (wlr_scene_surface* ss = wlr_scene_surface_try_from_buffer(b)) *surface = ss->surface;
    }
    for (wlr_scene_node* n = node; n; n = n->parent ? &n->parent->node : nullptr)
        if (n->data) return static_cast<Tagged*>(n->data);
    return nullptr;
}

// the resize edges of a framed window whose border is at (lx, ly)
static uint32_t borderEdges(View* v, double lx, double ly) {
    if (!v->ssd || v->maximized || v->fullscreen || !v->mapped || v->minimized) return 0;
    wlr_box f = v->frameBox();
    if (lx < f.x - kBorder || ly < f.y - kBorder || lx > f.x + f.width + kBorder || ly > f.y + f.height + kBorder)
        return 0;
    uint32_t e = 0;
    if (lx < f.x) e |= WLR_EDGE_LEFT;
    if (lx >= f.x + f.width) e |= WLR_EDGE_RIGHT;
    if (ly < f.y) e |= WLR_EDGE_TOP;
    if (ly >= f.y + f.height) e |= WLR_EDGE_BOTTOM;
    // corners are a little larger than the border
    const int c = 14;
    if (e && (e & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) == 0) {
        if (lx < f.x + c) e |= WLR_EDGE_LEFT;
        else if (lx > f.x + f.width - c) e |= WLR_EDGE_RIGHT;
    } else if (e && (e & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) == 0) {
        if (ly > f.y + f.height - c) e |= WLR_EDGE_BOTTOM;
    }
    return e;
}

static const char* edgeCursor(uint32_t e) {
    switch (e) {
    case WLR_EDGE_TOP: return "n-resize";
    case WLR_EDGE_BOTTOM: return "s-resize";
    case WLR_EDGE_LEFT: return "w-resize";
    case WLR_EDGE_RIGHT: return "e-resize";
    case WLR_EDGE_TOP | WLR_EDGE_LEFT: return "nw-resize";
    case WLR_EDGE_TOP | WLR_EDGE_RIGHT: return "ne-resize";
    case WLR_EDGE_BOTTOM | WLR_EDGE_LEFT: return "sw-resize";
    case WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT: return "se-resize";
    default: return "default";
    }
}

// a window border under the pointer, unless something above that window covers the point
static View* borderAt(Server* s, double lx, double ly, Tagged* hit, uint32_t* edges) {
    if (hit && hit->kind == Kind::Layer) {
        auto* l = static_cast<LayerSurf*>(hit);
        if (l->ls->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP) return nullptr;
    }
    if (hit && hit->kind == Kind::Unmanaged) return nullptr;
    View* owner = nullptr;
    if (hit && hit->kind == Kind::View) owner = static_cast<View*>(hit);
    if (hit && hit->kind == Kind::Deco) owner = static_cast<Deco*>(hit)->v;
    for (View* v : s->views) {
        if (v == owner) return nullptr;
        if (uint32_t e = borderEdges(v, lx, ly)) {
            *edges = e;
            return v;
        }
    }
    return nullptr;
}

void Server::setCursor(const char* name) {
    if (cursorHidden) return;
    if (cursorName == name) return;
    cursorName = name;
    if (bootHandoff) return;   // hidden over the boot splash (bootHandoffDone puts it up)
    wlr_cursor_set_xcursor(cursor, xcursor, name);
    cursorImageSet(name, nullptr, 0, 0);
}

// what the pointer looks like now, for the mirrored screens (screenmode.cpp)
void Server::cursorImageSet(const char* shape, wlr_surface* surf, int32_t hx, int32_t hy) {
    cursorXName = shape ? shape : "";
    cursorSurf = surf;
    cursorHotX = hx;
    cursorHotY = hy;
    if (surf) cursorSurfGone.on(&surf->events.destroy, [this](void*) {
        cursorSurfGone.off();
        cursorSurf = nullptr;
        cursorXName = "default";
    });
    else cursorSurfGone.off();
    if (mirrorOn) mirrorCursors();
}

// ================================================================== pointer
void Server::processMotion(uint32_t timeMs) {
    wlr_idle_notifier_v1_notify_activity(idle, seat);
    noteActivity();
    if (mirrorOn) mirrorCursors();
    if (locked) {   // only the lock screen is there
        lockMotion(timeMs);
        return;
    }
    if (chooserMotion()) return;
    if (zoomMenuMotion()) return;
    if (tileMenuMotion()) return;
    checkHotCorners(cursor->x, cursor->y);
    if (dragIcon)
        wlr_scene_node_set_position(&dragIcon->node, (int)std::lround(cursor->x), (int)std::lround(cursor->y));
    if (mode == CursorMode::Move && grabView) {
        View* v = grabView;
        int nx = (int)std::lround(cursor->x - grabX), ny = (int)std::lround(cursor->y - grabY);
        // the titlebar never goes under the menu bar
        if (Output* o = outputAt(cursor->x, cursor->y)) ny = std::max(ny, o->usable.y);
        v->moveTo(nx, ny);
        return;
    }
    if (mode == CursorMode::Resize && grabView) {
        View* v = grabView;
        if (tilingResize(v)) return;
        double dx = cursor->x - grabX, dy = cursor->y - grabY;
        wlr_box b = grabBox;   // content box when the drag began
        int left = b.x, right = b.x + b.width, top = b.y, bottom = b.y + b.height;
        if (resizeEdges & WLR_EDGE_LEFT) left = std::min((int)(b.x + dx), right - 100);
        if (resizeEdges & WLR_EDGE_RIGHT) right = std::max((int)(b.x + b.width + dx), left + 100);
        if (resizeEdges & WLR_EDGE_TOP) top = std::min((int)(b.y + dy), bottom - 60);
        if (resizeEdges & WLR_EDGE_BOTTOM) bottom = std::max((int)(b.y + b.height + dy), top + 60);
        if (v->xdg) wlr_xdg_toplevel_set_size(v->xdg, right - left, bottom - top);   // position follows in commit
        else v->setContent({left, top, right - left, bottom - top});
        return;
    }
    if (shotMotion()) return;
    if (overviewMotion()) return;
    if (lineupMotion()) return;
    wlr_surface* surf;
    double sx, sy;
    Tagged* hit = tagAt(this, cursor->x, cursor->y, &surf, &sx, &sy, nullptr);
    if (fullBarMotion(hit)) {
        wlr_seat_pointer_clear_focus(seat);
        setCursor("default");
        return;
    }
    // the traffic lights light up while the pointer is over them
    for (View* v : views) {
        int want = -1;
        if (hit == &v->deco) {
            int b = v->deco.buttonAt(cursor->x - v->x, cursor->y - v->y);
            want = b >= 0 ? 3 : -1;
            double lx, ly;   // resting on the green one: where the window goes (a popover, in a moment)
            if (b == 2 && mode == CursorMode::Passthrough && v->deco.lightCentre(2, &lx, &ly))
                zoomHover(v, v->x + lx, v->y + ly);
        }
        if (mode == CursorMode::DecoButton && grabView == v) want = 3;
        if (v->deco.hover != want) {
            v->deco.hover = want;
            v->deco.update();
        }
    }
    if (mode == CursorMode::DecoButton) return;
    uint32_t edges = 0;
    if (View* bv = borderAt(this, cursor->x, cursor->y, hit, &edges)) {
        (void)bv;
        wlr_seat_pointer_clear_focus(seat);
        setCursor(edgeCursor(edges));
        return;
    }
    if (surf) {
        if (seat->pointer_state.focused_surface != surf) cursorName.clear();   // the client sets its own
        wlr_seat_pointer_notify_enter(seat, surf, sx, sy);
        wlr_seat_pointer_notify_motion(seat, timeMs, sx, sy);
    } else {
        wlr_seat_pointer_clear_focus(seat);
        setCursor("default");
    }
}

void Server::pointerRefocus() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    processMotion((uint32_t)(now.tv_sec * 1000 + now.tv_nsec / 1000000));
}

void Server::pointerRefocusSoon() {
    if (refocusIdle) return;
    refocusIdle = wl_event_loop_add_idle(loop, [](void* d) {
        auto* s = static_cast<Server*>(d);
        s->refocusIdle = nullptr;
        if (s->mode == CursorMode::Passthrough) s->pointerRefocus();
    }, this);
}

void Server::beginMove(View* v) {
    if (!v || v->fullscreen) return;
    if (v->maximized) {
        // drag a zoomed window out of its zoom: it shrinks back under the pointer
        double rel = (cursor->x - v->x) / std::max(1, v->geo().width);
        v->setMaximized(false);
        v->moveTo((int)(cursor->x - rel * v->restore.width), v->y);
    }
    mode = CursorMode::Move;
    grabView = v;
    grabX = cursor->x - v->x;
    grabY = cursor->y - v->y;
    wlr_seat_pointer_clear_focus(seat);
    setCursor("grabbing");
}

void Server::beginResize(View* v, uint32_t edges) {
    if (!v || v->fullscreen || !edges) return;
    if (v->maximized) v->setMaximized(false);
    v->tilePlaced = false;   // a size of its own now: nothing to return to
    mode = CursorMode::Resize;
    grabView = v;
    grabX = cursor->x;
    grabY = cursor->y;
    grabBox = v->contentBox();
    resizeEdges = edges;
    if (v->xdg) wlr_xdg_toplevel_set_resizing(v->xdg, true);
    wlr_seat_pointer_clear_focus(seat);
    setCursor(edgeCursor(edges));
}

static void endGrab(Server* s) {
    if (s->mode == CursorMode::Resize && s->grabView && s->grabView->xdg)
        wlr_xdg_toplevel_set_resizing(s->grabView->xdg, false);
    if (s->grabView && s->mode == CursorMode::Move) s->grabView->updateOutput();
    View* moved = s->mode == CursorMode::Move ? s->grabView : nullptr;
    s->mode = CursorMode::Passthrough;
    s->grabView = nullptr;
    if (moved) s->tilingMoved(moved);
    s->cursorName.clear();
    s->pointerRefocus();
}

static void onButton(Server* s, wlr_pointer_button_event* ev) {
    wlr_idle_notifier_v1_notify_activity(s->idle, s->seat);
    s->noteActivity();
    s->superAlone = false;
    bool press = ev->state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (s->locked) {   // the lock screen's, or nobody's
        if (s->lockOwns(s->seat->pointer_state.focused_surface)) {
            if (press && s->seat->keyboard_state.focused_surface != s->seat->pointer_state.focused_surface)
                s->lockFocus();   // (a click on another screen's lock surface: the keyboard goes along)
            wlr_seat_pointer_notify_button(s->seat, ev->time_msec, ev->button, ev->state);
        }
        return;
    }
    if (s->shotButton(press)) return;
    if (s->chooserButton(press)) return;
    if (s->zoomMenuButton(press)) return;
    if (s->mode == CursorMode::Passthrough && s->overviewButton(press)) return;
    if (s->mode == CursorMode::Passthrough && s->fullBarButton(press)) return;
    if (s->mode == CursorMode::Passthrough && s->lineupButton(press)) return;
    if (!press) {
        if (s->mode == CursorMode::DecoButton && s->grabView) {
            View* v = s->grabView;
            int b = v->deco.buttonAt(s->cursor->x - v->x, s->cursor->y - v->y);
            int pressed = v->deco.pressed;
            v->deco.pressed = -1;
            v->deco.update();
            s->mode = CursorMode::Passthrough;
            s->grabView = nullptr;
            if (b == pressed) {
                if (b == 0) v->close();
                else if (b == 1) v->setMinimized(true);
                else if (b == 2) {
                    // Option-click zooms; a plain click goes full screen
                    wlr_keyboard* kb = wlr_seat_get_keyboard(s->seat);
                    bool alt = kb && (wlr_keyboard_get_modifiers(kb) & WLR_MODIFIER_ALT);
                    if (alt && v->xdg) v->setFullscreen(!v->fullscreen);
                    else v->setMaximized(!v->maximized);
                }
            }
            s->pointerRefocus();
            return;
        }
        if (s->mode != CursorMode::Passthrough) {
            endGrab(s);
            return;
        }
        wlr_seat_pointer_notify_button(s->seat, ev->time_msec, ev->button, ev->state);
        return;
    }

    wlr_surface* surf;
    double sx, sy;
    Tagged* hit = tagAt(s, s->cursor->x, s->cursor->y, &surf, &sx, &sy, nullptr);
    uint32_t edges = 0;
    if (View* bv = borderAt(s, s->cursor->x, s->cursor->y, hit, &edges)) {
        s->focusView(bv);
        s->beginResize(bv, edges);
        return;
    }
    View* view = nullptr;
    if (hit && hit->kind == Kind::View) view = static_cast<View*>(hit);
    if (hit && hit->kind == Kind::Deco) view = static_cast<Deco*>(hit)->v;
    if (!view && surf) view = s->viewFor(surf);   // popups
    if (view) s->focusView(view);
    if (hit && hit->kind == Kind::Layer) {
        auto* l = static_cast<LayerSurf*>(hit);
        if (l->ls->current.keyboard_interactive != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) s->focusLayer(l);
    }
    if (s->tileMenuOpen()) { s->tileMenuButton(ev->state == WL_POINTER_BUTTON_STATE_PRESSED); return; }
    // Green button Move & Resize is handled by upstream winMenu (hover/touch hold).
    if (ev->state == WL_POINTER_BUTTON_STATE_PRESSED)
        s->hintModifiers(hit && hit->kind == Kind::Layer && surf ? wl_resource_get_client(surf->resource) : nullptr);

    // Super-drag moves any window
    wlr_keyboard* kb = wlr_seat_get_keyboard(s->seat);
    uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
    if (view && (mods & WLR_MODIFIER_LOGO) && ev->button == 0x110 /*BTN_LEFT*/) {
        s->beginMove(view);
        return;
    }
    if (hit && hit->kind == Kind::Deco && ev->button == 0x110) {
        View* v = view;
        int b = v->deco.buttonAt(s->cursor->x - v->x, s->cursor->y - v->y);
        if (b >= 0) {
            v->deco.pressed = b;
            v->deco.update();
            s->mode = CursorMode::DecoButton;
            s->grabView = v;
            return;
        }
        // double-click on the titlebar (action-double-click-titlebar: minimize, toggle-maximize, none)
        if (s->lastClickView == v && ev->time_msec - s->lastClickMs < s->dblClickMs) {
            s->lastClickView = nullptr;
            if (s->titlebarDblAction == "minimize") v->setMinimized(true);
            else if (s->titlebarDblAction == "toggle-maximize") v->setMaximized(!v->maximized);
            return;
        }
        s->lastClickView = v;
        s->lastClickMs = ev->time_msec;
        s->beginMove(v);
        return;
    }
    if (hit && hit->kind == Kind::Deco) return;
    wlr_seat_pointer_notify_button(s->seat, ev->time_msec, ev->button, ev->state);
}

// ================================================================== touch
static uint32_t nowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

// the client has bound wl_touch (GTK, Qt, Firefox, Velocity OS's apps): it gets the touches themselves
static bool wantsTouch(Server* s, wlr_surface* surf) {
    if (!surf || !surf->resource) return false;
    wlr_seat_client* sc = wlr_seat_client_for_wl_client(s->seat, wl_resource_get_client(surf->resource));
    return sc && !wl_list_empty(&sc->touches);
}

static void emulateButton(Server* s, bool press, uint32_t t, uint32_t btn = 0x110) {
    wlr_pointer_button_event ev{};
    ev.time_msec = t;
    ev.button = btn;
    ev.state = press ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED;
    onButton(s, &ev);
    wlr_seat_pointer_notify_frame(s->seat);
}



static std::string findBacklightName() {
    namespace fs = std::filesystem;
    std::error_code ec;
    for (auto& e : fs::directory_iterator("/sys/class/backlight", ec)) {
        return e.path().filename().string();
    }
    return "";
}

static int readBacklight(const std::string& name) {
    if (name.empty()) return -1;
    std::ifstream f("/sys/class/backlight/" + name + "/brightness");
    int v = -1;
    if (f) f >> v;
    return v;
}

static void setBacklight(const std::string& name, int val) {
    if (name.empty() || val < 0) return;
    {
        std::ofstream f("/sys/class/backlight/" + name + "/brightness");
        if (f && (f << val).good()) return;   // instant direct sysfs write (< 0.1ms)
    }
    std::string vs = std::to_string(val);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        execlp("gdbus", "gdbus", "call", "--system",
               "-d", "org.freedesktop.login1",
               "-o", "/org/freedesktop/login1/session/auto",
               "-m", "org.freedesktop.login1.Session.SetBrightness",
               "backlight", name.c_str(), vs.c_str(), nullptr);
        _exit(127);
    }
}

static bool isMediaRepeat(xkb_keysym_t sym) {
    return sym == XKB_KEY_XF86AudioRaiseVolume || sym == XKB_KEY_XF86AudioLowerVolume ||
           sym == XKB_KEY_XF86MonBrightnessUp || sym == XKB_KEY_XF86MonBrightnessDown;
}

void Server::stopKeyRepeat() {
    if (keyRepeatTimer) wl_event_source_timer_update(keyRepeatTimer, 0);
    repeatKeycode = 0;
    repeatAction.clear();
    repeatArg.clear();
}

void Server::setIdlePrefs(const char* args) {
    int s = 0, sl = 0, lk = 0;
    if (args && sscanf(args, "%d %d %d", &s, &sl, &lk) >= 2) {
        idleScreenSec = std::max(0, s);
        idleSleepSec = std::max(0, sl);
        idleLock = lk != 0;
    }
}

void Server::startBlankFade(bool blank, bool thenSleep) {
    if (blank) {
        if (!blankCurtain) {
            const float blk[4] = {0, 0, 0, blankAlpha};
            blankCurtain = wlr_scene_rect_create(lOverlay, 40000, 40000, blk);
            wlr_scene_node_set_position(&blankCurtain->node, -10000, -10000);
        }
        screenBlanked = true;
        blankOffDone = false;
        blankPendingSleep = thenSleep;
    } else {
        screenBlanked = false;
        blankPendingSleep = false;
    blankOffAt = -1.0;
        if (!blankCurtain) return;
    }
    blankFadeFrom = blankAlpha;
    blankTarget = blank ? 1.f : 0.f;
    blankFadeT0 = blank ? sphere::motion::now() : 0.0;
    for (Output* o : outputs)
        if (o->out) wlr_output_schedule_frame(o->out);
}

void Server::tickIdleFade() {
    if (!blankCurtain || blankFadeT0 < 0) return;
    namespace mo = sphere::motion;
    constexpr double kFadeOut = 0.36, kFadeIn = 0.20;
    bool darkening = blankTarget > blankFadeFrom;
    double dur = mo::reduceMotion() ? 0.01 : (darkening ? kFadeOut : kFadeIn) * mo::slow();
    if (blankFadeT0 == 0.0) blankFadeT0 = mo::now();
    float t = mo::clamp01((float)((mo::now() - blankFadeT0) / std::max(0.01, dur)));
    float e = darkening ? mo::easeInOut(t) : mo::easeOut(t);
    blankAlpha = blankFadeFrom + (blankTarget - blankFadeFrom) * e;
    const float blk[4] = {0, 0, 0, blankAlpha};
    wlr_scene_rect_set_color(blankCurtain, blk);
    if (t < 1.f) {
        for (Output* o : outputs)
            if (o->out) wlr_output_schedule_frame(o->out);
        return;
    }
    blankFadeT0 = -1.0;
    if (blankTarget >= 1.f) {
        if (!blankOffDone) {
            blankOffDone = true;
            blankOffAt = mo::now();
            std::string bl = findBacklightName();
            savedBacklight = readBacklight(bl);
            if (savedBacklight > 0) setBacklight(bl, 0);
            if (idleLock && !locked) {
                pid_t pid = fork();
                if (pid == 0) { setsid(); execlp("loginctl", "loginctl", "lock-session", nullptr); _exit(127); }
            }
            if (blankPendingSleep) {
                blankPendingSleep = false;
                sleepFired = true;
                lastWallSec = time(nullptr);
                pid_t pid = fork();
                if (pid == 0) { setsid(); execlp("systemctl", "systemctl", "suspend", nullptr); _exit(127); }
            }
        }
    } else {
        wlr_scene_node_destroy(&blankCurtain->node);
        blankCurtain = nullptr;
        blankAlpha = 0.f;
    }
}

void Server::noteActivity() {
    lastActivity = sphere::motion::now();
    sleepFired = false;
    blankPendingSleep = false;
    if (screenBlanked) {
        wakeAt = sphere::motion::now();
        if (savedBacklight > 0) {
            setBacklight(findBacklightName(), savedBacklight);
            savedBacklight = -1;
        }
        startBlankFade(false);
    }
}

void Server::checkIdle() {
    if (idleTimer) wl_event_source_timer_update(idleTimer, screenBlanked ? 200 : 1000);
    time_t nowWall = time(nullptr);
    if (screenBlanked && sleepFired && lastWallSec > 0 && (nowWall - lastWallSec >= 2)) {
        lastWallSec = nowWall;
    if (screenBlanked && blankOffDone && !sleepFired && blankOffAt > 0 &&
        (sphere::motion::now() - blankOffAt >= 15.0)) {
        sleepFired = true;
        lastWallSec = nowWall;
        pid_t pid = fork();
        if (pid == 0) { setsid(); execlp("systemctl", "systemctl", "suspend", nullptr); _exit(127); }
        return;
    }
        noteActivity();
        return;
    }
    lastWallSec = nowWall;
    if (inhibitors > 0) {
        lastActivity = sphere::motion::now();
        return;
    }
    double idleFor = sphere::motion::now() - lastActivity;
    if (idleScreenSec > 0 && !screenBlanked && idleFor >= idleScreenSec) {
        startBlankFade(true, false);
    }
    if (idleSleepSec > 0 && !sleepFired && idleFor >= idleSleepSec) {
        if (!screenBlanked) {
            startBlankFade(true, true);
        } else if (blankOffDone) {
            sleepFired = true;
            if (idleLock && !locked) {
                pid_t pid = fork();
                if (pid == 0) { setsid(); execlp("loginctl", "loginctl", "lock-session", nullptr); _exit(127); }
            }
            pid_t pid = fork();
            if (pid == 0) { setsid(); execlp("systemctl", "systemctl", "suspend", nullptr); _exit(127); }
        }
    }
}

void Server::setHotCorners(const char* args) {
    std::string t[4];
    std::istringstream ss(args ? args : "");
    for (int i = 0; i < 4; i++) {
        if (ss >> t[i]) hotCorner[i] = (t[i] == "none" || t[i] == "-") ? "" : t[i];
    }
}

void Server::fireHotCorner(int c) {
    if (c < 0 || c > 3 || locked) return;
    const std::string& a = hotCorner[c];
    if (a.empty()) return;
    if (a == "mission-control") missionControl(-1);
    else if (a == "lineup") setLineup(-1);
    else if (a == "desktop") {
        bool anyShown = false;
        for (View* v : views) if (v->mapped && v->onSpace() && !v->minimized) { anyShown = true; break; }
        for (View* v : views) {
            if (!v->mapped || !v->onSpace()) continue;
            if (anyShown && !v->minimized) v->setMinimized(true);
            else if (!anyShown && v->minimized) v->setMinimized(false);
        }
    } else if (a == "lock") {
        pid_t pid = fork();
        if (pid == 0) { setsid(); execlp("loginctl", "loginctl", "lock-session", nullptr); _exit(127); }
    } else if (a == "launchpad") {
        pid_t pid = fork();
        if (pid == 0) { setsid(); execlp("/opt/velocityos/bin/velocity-shell", "velocity-shell", "--send", "launchpad", nullptr); _exit(127); }
    }
}

void Server::checkHotCorners(double lx, double ly) {
    if (!hotCornerTimer) return;
    if (locked || mode != CursorMode::Passthrough) {
        hotCornerArmed = -1;
        wl_event_source_timer_update(hotCornerTimer, 0);
        return;
    }
    Output* o = outputAt(lx, ly);
    if (!o) {
        hotCornerArmed = -1;
        wl_event_source_timer_update(hotCornerTimer, 0);
        return;
    }
    const wlr_box& f = o->full;
    int hit = -1;
    if (lx <= f.x + 6 && ly <= f.y + 6) hit = 0;
    else if (lx >= f.x + f.width - 6 && ly <= f.y + 6) hit = 1;
    else if (lx <= f.x + 6 && ly >= f.y + f.height - 6) hit = 2;
    else if (lx >= f.x + f.width - 6 && ly >= f.y + f.height - 6) hit = 3;
    if (hit >= 0 && !hotCorner[hit].empty()) {
        if (hotCornerArmed != hit) {
            hotCornerArmed = hit;
            wl_event_source_timer_update(hotCornerTimer, 250);
        }
    } else {
        hotCornerArmed = -1;
        wl_event_source_timer_update(hotCornerTimer, 0);
    }
}

void Server::updateOsk(bool want) {
    (void)want;
    return;   // Disabled: wvkbd-mobintl OSK removed for now
    if (want && !hasRealKeyboard) {
        if (system("pgrep -x wvkbd-mobintl >/dev/null 2>&1") != 0) {
            pid_t pid = fork();
            if (pid == 0) {
                setsid();
                execlp("wvkbd-mobintl", "wvkbd-mobintl", "-L", "280", "-H", "280",
                       "--bg", "1c1c24", "--fg", "2c2c38", "--fg-sp", "3a3a48",
                       "--text", "ffffff", "--text-sp", "cdd6f4", nullptr);
                _exit(127);
            }
        }
    } else {
        if (system("pgrep -x wvkbd-mobintl >/dev/null 2>&1") == 0) {
            (void)system("pkill -x wvkbd-mobintl >/dev/null 2>&1");
        }
    }
}

void Server::textInputFocus(wlr_surface* surf) {
    wl_client* target = (surf && surf->resource) ? wl_resource_get_client(surf->resource) : nullptr;
    for (auto& item : textInputs) {
        wlr_text_input_v3* ti = item->ti;
        if (!ti) continue;
        if (ti->focused_surface && ti->focused_surface != surf) {
            wlr_text_input_v3_send_leave(ti);
        }
        if (surf && target && ti->resource && wl_resource_get_client(ti->resource) == target &&
            ti->focused_surface != surf) {
            wlr_text_input_v3_send_enter(ti, surf);
        }
    }
}

static Server::TouchPt* findTouch(Server* s, int32_t id) {
    for (auto& p : s->touches)
        if (p.id == id) return &p;
    return nullptr;
}

void Server::touchDown(int32_t id, double lx, double ly, uint32_t t) {
    lastInputTouch = true;
    wlr_idle_notifier_v1_notify_activity(idle, seat);
    noteActivity();
    // Allow touch on lock screen via pointer emulation (handled below via !locked)
    superAlone = false;
    if (findTouch(this, id)) touchUp(id, t);
    if (!cursorHidden) {
        cursorHidden = true;
        wlr_cursor_unset_image(cursor);
        cursorName = "(hidden)";
        cursorImageSet("", nullptr, 0, 0);
    }
    TouchPt p;
    p.id = id;
    p.lx = lx;
    p.ly = ly;
    // a second finger: to the first one's app (pinch, two-finger gestures), never a second click
    for (auto& q : touches)
        if (q.surf && !q.emulated) {
            p.surf = q.surf;
            p.ox = q.ox;
            p.oy = q.oy;
            break;
        }
    bool first = touches.empty();
    if (first && !locked && shot) {
        wlr_cursor_warp_closest(cursor, nullptr, lx, ly);
        shotButton(true);
        p.emulated = true;
        touches.push_back(p);
        return;
    }
    if (first && !locked && tileMenuOpen()) {
        wlr_cursor_warp_closest(cursor, nullptr, lx, ly);
        tileMenuButton(true);
        p.emulated = true;
        touches.push_back(p);
        return;
    }
    if (first && !locked && mode == CursorMode::Passthrough && lu) {
        wlr_cursor_warp_closest(cursor, nullptr, lx, ly);
        if (lineupButton(true)) {
            p.emulated = true;
            touches.push_back(p);
            return;
        }
    }
    if (first && mode == CursorMode::Passthrough && !shot && !ov && !chooser && !locked) {
        wlr_surface* surf;
        double sx, sy;
        uint32_t edges = 0;
        Tagged* hit = tagAt(this, lx, ly, &surf, &sx, &sy, nullptr);
        if (hit && hit->kind != Kind::Deco && surf && wantsTouch(this, surf) && !borderAt(this, lx, ly, hit, &edges)) {
            View* view = hit->kind == Kind::View ? static_cast<View*>(hit) : viewFor(surf);
            if (view) focusView(view);
            if (hit->kind == Kind::Layer) {
                auto* l = static_cast<LayerSurf*>(hit);
                if (l->ls->current.keyboard_interactive != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE)
                    focusLayer(l);
            }
            p.surf = surf;
            p.ox = lx - sx;
            p.oy = ly - sy;
        }
    }
    if (p.surf) {
        if (!cursorHidden && mode == CursorMode::Passthrough) {
            cursorHidden = true;
            wlr_cursor_unset_image(cursor);
            cursorName = "(hidden)";
            cursorImageSet("", nullptr, 0, 0);
        }
        wlr_seat_touch_notify_down(seat, p.surf, t, id, lx - p.ox, ly - p.oy);
    } else if (first) {   // the pointer, under the finger, pressed
        p.emulated = true;
        wlr_cursor_warp_closest(cursor, nullptr, lx, ly);
        processMotion(t);
        emulateButton(this, true, t);
    } else {
        return;   // more fingers while one drives the pointer: nothing to give them to
    }
    touches.push_back(p);
    if (touches.size() == 1 && touchLongTimer) {
        touchDownX = lx;
        touchDownY = ly;
        touchLongFired = false;
        wl_event_source_timer_update(touchLongTimer, 550);
    } else if (touchLongTimer) {
        wl_event_source_timer_update(touchLongTimer, 0);
    }
    if (touches.size() == 3) {
        touch3StartX = (touches[0].lx + touches[1].lx + touches[2].lx) / 3.0;
        touch3StartY = (touches[0].ly + touches[1].ly + touches[2].ly) / 3.0;
        touch3Fired = false;
    }
}

void Server::touchMotion(int32_t id, double lx, double ly, uint32_t t) {
    TouchPt* p = findTouch(this, id);
    if (!p) return;
    wlr_idle_notifier_v1_notify_activity(idle, seat);
    noteActivity();
    p->lx = lx;
    p->ly = ly;
    if (touches.size() == 1 && touchLongTimer && !touchLongFired) {
        if (std::hypot(lx - touchDownX, ly - touchDownY) > 14.0)
            wl_event_source_timer_update(touchLongTimer, 0);
    }
    if (touches.size() == 3 && !touch3Fired) {
        double avgX = (touches[0].lx + touches[1].lx + touches[2].lx) / 3.0;
        double avgY = (touches[0].ly + touches[1].ly + touches[2].ly) / 3.0;
        double dx = avgX - touch3StartX;
        double dy = avgY - touch3StartY;
        if (std::abs(dx) > std::abs(dy) && std::abs(dx) > 80.0) {
            touch3Fired = true;
            switchSpace(dx < 0 ? space + 1 : space - 1, true);
        } else if (dy < -70.0) {
            touch3Fired = true;
            missionControl(1);
        } else if (dy > 70.0) {
            touch3Fired = true;
            missionControl(0);
        }
    }
    if (p->emulated || id == touchGrabId) {
        wlr_cursor_warp_closest(cursor, nullptr, lx, ly);
        processMotion(t);
        return;
    }
    if (id == touchDragId && seat->drag) {   // a drag and drop: to whatever is under the finger
        wlr_surface* surf;
        double sx = 0, sy = 0;
        tagAt(this, lx, ly, &surf, &sx, &sy, nullptr);
        if (surf) wlr_seat_touch_point_focus(seat, surf, t, id, sx, sy);
        else wlr_seat_touch_point_clear_focus(seat, t, id);
        wlr_seat_touch_notify_motion(seat, t, id, sx, sy);
        if (dragIcon) wlr_scene_node_set_position(&dragIcon->node, (int)std::lround(lx), (int)std::lround(ly));
        return;
    }
    if (p->surf) wlr_seat_touch_notify_motion(seat, t, id, lx - p->ox, ly - p->oy);
}

void Server::touchUp(int32_t id, uint32_t t) {
    if (touchLongTimer) wl_event_source_timer_update(touchLongTimer, 0);
    zoomMenuCancelPending();
    TouchPt* found = findTouch(this, id);
    if (!found) return;
    if (touchLongFired && found->emulated) {
        touchLongFired = false;
        touches.erase(touches.begin() + (found - touches.data()));
        return;
    }
    TouchPt p = *found;
    touches.erase(touches.begin() + (found - touches.data()));
    if (id == touchDragId) touchDragId = -1;
    // Tablet edge gesture: swipe up from bottom edge -> Mission Control overview
    if (Output* o = outputAt(touchDownX, touchDownY)) {
        if (touchDownY > o->usable.y + o->usable.height - 24 && (p.ly - touchDownY) < -60) {
            missionControl(-1);
        }
    }
    if (id == touchGrabId) {   // the window an app was moving by touch: put down
        touchGrabId = -1;
        if (mode != CursorMode::Passthrough) endGrab(this);
        wlr_seat_touch_notify_up(seat, t, id);
        return;
    }
    if (p.emulated && zoomMenuOpen()) return;
    if (p.emulated) emulateButton(this, false, t);
    else if (p.surf) wlr_seat_touch_notify_up(seat, t, id);
}

void Server::touchCancel(int32_t id, uint32_t t) {
    TouchPt* p = findTouch(this, id);
    if (!p) return;
    if (p->emulated || id == touchGrabId) {
        touchUp(id, t);
        return;
    }
    if (p->surf && p->surf->resource)
        if (wlr_seat_client* sc = wlr_seat_client_for_wl_client(seat, wl_resource_get_client(p->surf->resource)))
            wlr_seat_touch_notify_cancel(seat, sc);
    touches.erase(touches.begin() + (p - touches.data()));
}

// the mouse moved after a finger: its arrow again, and the client under it sets its own (a fresh enter)
void Server::showCursorAgain() {
    if (!cursorHidden) return;
    cursorHidden = false;
    cursorName.clear();
    wlr_seat_pointer_clear_focus(seat);
    setCursor("default");
}

bool Server::touchGrab(wlr_surface* origin, uint32_t serial) {
    wlr_touch_point* pt = nullptr;
    if (!wlr_seat_validate_touch_grab_serial(seat, origin, serial, &pt) || !pt) return false;
    TouchPt* p = findTouch(this, pt->touch_id);
    if (!p) return false;
    touchGrabId = p->id;
    wlr_cursor_warp_closest(cursor, nullptr, p->lx, p->ly);
    // the app has its touch no more: the window follows it now
    if (origin && origin->resource)
        if (wlr_seat_client* sc = wlr_seat_client_for_wl_client(seat, wl_resource_get_client(origin->resource)))
            wlr_seat_touch_notify_cancel(seat, sc);
    return true;
}

// ================================================================== keyboard
static uint32_t parseMods(const std::string& key, std::string* rest) {
    uint32_t m = 0;
    size_t i = 0;
    while (i + 1 < key.size() && key[i + 1] == '-') {
        switch (key[i]) {
        case 'W': m |= WLR_MODIFIER_LOGO; break;
        case 'A': m |= WLR_MODIFIER_ALT; break;
        case 'C': m |= WLR_MODIFIER_CTRL; break;
        case 'S': m |= WLR_MODIFIER_SHIFT; break;
        default: break;
        }
        i += 2;
    }
    *rest = key.substr(i);
    return m;
}

void Server::loadBindings(const std::string& path) {
    bindings.clear();
    if (path.empty()) {
        // a few defaults when the session gives none
        for (const char* l : {"A-Tab switcher", "A-S-Tab switcher-back", "W-Tab mission-control", "A-F4 close",
                              "W-w close", "W-m minimize",
                              "W-Up maximize", "W-Down unmaximize", "W-Left snap-left", "W-Right snap-right",
                              "W-f fullscreen",
                              "Print screenshot screen", "W-S-3 screenshot screen", "C-W-S-3 screenshot screen",
                              "W-S-4 screenshot area", "C-W-S-4 screenshot area", "W-S-5 screenshot",
                              "C-W-Escape record stop",
                              "W-S-Left display-left", "W-S-Right display-right", "W-S-Up display-up",
                              "W-S-Down display-down", "C-W-S-Right display-next", "W-p screen-mode", "C-W-l lineup",
                              "C-W-t tiling", "W-S-f tile-float", "W-Return tile-main",
                              "C-A-Left space-prev", "C-A-Right space-next", "C-W-Left space-prev",
                              "C-W-Right space-next",
                              "C-A-S-Left space-move-prev", "C-A-S-Right space-move-next",
                              "C-W-1 space 1", "C-W-2 space 2", "C-W-3 space 3", "C-W-4 space 4", "C-W-5 space 5",
                              "C-W-6 space 6", "C-W-7 space 7", "C-W-8 space 8", "C-W-9 space 9"}) {
            std::istringstream is(l);
            std::string k, a;
            is >> k >> a;
            Binding b;
            std::string name;
            b.mods = parseMods(k, &name);
            b.sym = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
            b.action = a;
            is >> b.arg;
            bindings.push_back(b);
        }
        return;
    }
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream is(line);
        std::string key, action;
        is >> key >> action;
        Binding b;
        if (action == "release") {
            b.onRelease = true;
            is >> action;
        }
        std::string name;
        b.mods = parseMods(key, &name);
        b.sym = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_NO_FLAGS);
        if (b.sym == XKB_KEY_NoSymbol) b.sym = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
        if (b.sym == XKB_KEY_NoSymbol) {
            fprintf(stderr, "[compositor] keys: unknown key %s\n", key.c_str());
            continue;
        }
        b.action = action;
        std::getline(is, b.arg);
        size_t p = b.arg.find_first_not_of(' ');
        b.arg = p == std::string::npos ? "" : b.arg.substr(p);
        bindings.push_back(b);
    }
    fprintf(stderr, "[compositor] %zu key bindings from %s\n", bindings.size(), path.c_str());
}

void Server::runAction(const std::string& a, const std::string& arg) {
    View* v = focused && focused->mapped ? focused : nullptr;
    if (a == "exec") spawn(arg);
    else if (a == "close") { if (v) v->close(); }
    else if (a == "minimize") { if (v) v->setMinimized(true); }
    else if (a == "maximize") { if (v) v->setMaximized(!v->maximized); }
    else if (a == "unmaximize") { if (v && v->maximized) v->setMaximized(false); }
    else if (a == "fullscreen") { if (v) v->setFullscreen(!v->fullscreen); }
    else if (a == "switcher") switcher(false);
    else if (a == "switcher-back") switcher(true);
    else if (a == "mission-control") missionControl(-1);
    else if (a == "screen-mode") screenModeChooser();
    else if (a == "lineup") setLineup(-1);
    else if (a == "tiling") setTiling(-1);
    else if (tilingAction(a, v)) {}   // tile-float, tile-main; the snaps move a tiled window among the tiles
    else if (a == "screenshot") screenshot(arg);
    else if (a == "record") recordLine(arg.c_str());
    else if (a == "next-window") cycle(false);
    else if (a == "prev-window") cycle(true);
    else if (a.rfind("place-", 0) == 0 && v) placeView(v, a.substr(6));   // place-left, place-top-right...
    else if ((a == "snap-left" || a == "snap-right") && v) {
        Output* o = v->lastOutput ? v->lastOutput : primaryOutput();
        if (!o) return;
        if (!v->maximized && !v->fullscreen) v->restore = v->contentBox();
        if (v->maximized) {
            endAnims(v, true);
            v->setMaximized(false);
            endAnims(v, true);   // one glide, from where it is now
        }
        wlr_box before = v->frameBox();
        wlr_box u = o->usable;
        int w = u.width / 2, th = v->titleH();
        v->setContent({a == "snap-left" ? u.x : u.x + u.width - w, u.y + th, w, u.height - th});
        animZoom(v, before, {v->x, v->y, w, u.height});
    } else if (a.rfind("display-", 0) == 0 && v) {
        // to the screen on that side (display-left / right / up / down) or the next one (display-next)
        static const char* dirs[] = {"display-left", "display-right", "display-up", "display-down", "display-next"};
        for (int d = 0; d < 5; d++)
            if (a == dirs[d]) {
                Output* from = v->lastOutput ? v->lastOutput : outputAt(v->x + 10, v->y + 10);
                if (Output* to = outputNear(from, d)) {
                    v->home.clear();   // sent there: it stays when its old screen comes back
                    moveToOutput(v, to);
                    // the pointer goes along, so the window stays under it
                    if (!wlr_output_layout_contains_point(layout, to->out, cursor->x, cursor->y)) {
                        wlr_box f = v->frameBox();
                        wlr_cursor_warp(cursor, nullptr, f.x + f.width / 2.0, f.y + std::min(14, f.height / 2));
                        pointerRefocus();
                    }
                }
            }
    } else if (a == "space-next") spaceStep(1);
    else if (a == "space-prev") spaceStep(-1);
    else if (a == "space") switchSpace(atoi(arg.c_str()) - 1);
    else if (a == "space-move-next") { if (v && space + 1 < spaceCount()) moveToSpace(v, space + 1, true); }
    else if (a == "space-move-prev") { if (v && space > 0) moveToSpace(v, space - 1, true); }
    else if (a == "space-new") { if (int i = addSpace(); i >= 0) switchSpace(i); }
    else if (a == "exit") wl_display_terminate(dpy);
}

bool Server::runBinding(uint32_t mods, xkb_keysym_t sym, bool release, bool overAll) {
    xkb_keysym_t lower = xkb_keysym_to_lower(sym);
    for (const Binding& b : bindings) {
        if (b.onRelease != release || b.mods != mods) continue;
        if (b.sym != sym && xkb_keysym_to_lower(b.sym) != lower) continue;
        // over Mission Control, the switcher and Super+P: screenshots, recordings and the media keys
        // (volume, brightness, play...) only
        if (overAll && b.action != "screenshot" && b.action != "record" &&
            !(b.sym >= 0x1008FF00 && b.sym <= 0x1008FFFF)) continue;
        runAction(b.action, b.arg);
        if (!release && isMediaRepeat(b.sym) && keyRepeatTimer) {
            repeatAction = b.action;
            repeatArg = b.arg;
            wl_event_source_timer_update(keyRepeatTimer, 300);
        }
        return true;
    }
    return false;
}

static void onKey(Keyboard* k, wlr_keyboard_key_event* ev) {
    Server* s = k->s;
    if (ev->keycode == 116) {   // KEY_POWER: smooth fade-out -> suspend / wake -> fade-in
        if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            if (s->blankFadeT0 >= 0) return;
            if (s->screenBlanked) s->noteActivity();
            else if (sphere::motion::now() - s->wakeAt > 0.6) s->startBlankFade(true, false);
        }
        return;
    }
    if (!k->kb->xkb_state || !k->kb->keymap) return;   // a virtual keyboard before its keymap
    wlr_idle_notifier_v1_notify_activity(s->idle, s->seat);
    s->noteActivity();
    uint32_t code = ev->keycode + 8;
    const xkb_keysym_t* syms;
    int n = xkb_state_key_get_syms(k->kb->xkb_state, code, &syms);
    // the key without Shift & co. too, so "W-S-3" matches Super+Shift+3 (numbersign)
    const xkb_keysym_t* raw;
    xkb_layout_index_t lay = xkb_state_key_get_layout(k->kb->xkb_state, code);
    int nr = xkb_keymap_key_get_syms_by_level(k->kb->keymap, code, lay, 0, &raw);
    // and as on the first layout (usually US): shortcuts work the same while typing Thai
    const xkb_keysym_t* base;
    int nb = lay == 0 ? 0 : xkb_keymap_key_get_syms_by_level(k->kb->keymap, code, 0, 0, &base);
    uint32_t mods = wlr_keyboard_get_modifiers(k->kb) & (WLR_MODIFIER_LOGO | WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL |
                                                         WLR_MODIFIER_SHIFT);
    bool handled = false;

    if (k->own && ev->state == WL_KEYBOARD_KEY_STATE_PRESSED &&
        ev->keycode != 116 && ev->keycode != 114 && ev->keycode != 115) {
        if (!s->hasRealKeyboard) {
            s->hasRealKeyboard = true;
            s->updateOsk(false);
        }
    }
    if (s->locked) {   // only the lock screen gets keys; switching VTs and the media keys still work
        if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED)
            for (int i = 0; i < n; i++) {
                if (syms[i] >= XKB_KEY_XF86Switch_VT_1 && syms[i] <= XKB_KEY_XF86Switch_VT_12) {
                    if (s->session && s->vtSwitch)
                        wlr_session_change_vt(s->session, syms[i] - XKB_KEY_XF86Switch_VT_1 + 1);
                    return;
                }
                // volume, brightness, play... (the XF86 media range)
                if (syms[i] >= 0x1008FF00 && syms[i] <= 0x1008FFFF && s->runBinding(mods, syms[i], false, true)) return;
            }
        s->superAlone = false;
        s->lockFocus();
        wlr_seat_set_keyboard(s->seat, k->kb);
        wlr_seat_keyboard_notify_key(s->seat, ev->time_msec, ev->keycode, ev->state);
        return;
    }

    if (ev->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        bool superKey = false;
        for (int i = 0; i < n; i++) {
            xkb_keysym_t sym = syms[i];
            if (sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R) superKey = true;
            // switching VTs always works (where there are VTs to see: vtSwitch); the keys never reach apps
            if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
                if (s->session && s->vtSwitch) wlr_session_change_vt(s->session, sym - XKB_KEY_XF86Switch_VT_1 + 1);
                return;
            }
        }
        s->superAlone = superKey && mods == 0;
        if (!superKey) s->superAlone = false;
        // picking what to screenshot: the keys are its own
        for (int i = 0; i < n; i++) {
            if (syms[i] == XKB_KEY_XF86AudioRaiseVolume) s->volUpHeld = true;
            if (syms[i] == XKB_KEY_XF86AudioLowerVolume) s->volDownHeld = true;
        }
        if (s->volUpHeld && s->volDownHeld) {
            s->stopKeyRepeat();
            s->screenshot("screen");
            return;
        }
        s->stopKeyRepeat();
        if (s->shot && n > 0 && s->shotKey(mods, syms[0], true)) return;
        // screenshots, recordings and the media keys work over Mission Control, the switcher and Super+P
        // too (they took every key, so Super-Shift-3 / 4 / 5 did nothing there)
        if ((s->ov || s->chooser) && !s->shot) {
            for (int i = 0; i < n && !handled; i++) handled = s->runBinding(mods, syms[i], false, true);
            for (int i = 0; i < nr && !handled; i++) handled = s->runBinding(mods, raw[i], false, true);
            for (int i = 0; i < nb && !handled; i++) handled = s->runBinding(mods, base[i], false, true);
            if (handled) return;
        }
        // the screen-mode chooser (Super+P) too
        if (s->chooser && n > 0 && s->chooserKey(mods, nr > 0 ? raw[0] : syms[0], true)) return;
        if (n > 0 && s->zoomMenuKey(syms[0])) return;   // Escape closes the green light's popover
        // Mission Control / the switcher take the keys while they are up
        if (s->ov && (n > 0 || nr > 0) && s->overviewKey(mods, n > 0 ? syms[0] : raw[0], true)) return;
        for (int i = 0; i < n && !handled; i++) handled = s->runBinding(mods, syms[i], false);
        for (int i = 0; i < nr && !handled; i++) handled = s->runBinding(mods, raw[i], false);
        for (int i = 0; i < nb && !handled; i++) handled = s->runBinding(mods, base[i], false);
        if (handled && !s->repeatAction.empty()) s->repeatKeycode = ev->keycode;
    } else {
        for (int i = 0; i < n; i++) {
            if (syms[i] == XKB_KEY_XF86AudioRaiseVolume) s->volUpHeld = false;
            if (syms[i] == XKB_KEY_XF86AudioLowerVolume) s->volDownHeld = false;
        }
        if (ev->keycode == s->repeatKeycode) s->stopKeyRepeat();
        if (s->chooser && n > 0) s->chooserKey(mods, syms[0], false);   // Super up: a choice made by repeating P
        if (s->ov && n > 0) s->overviewKey(mods, syms[0], false);   // Alt up: the switcher picks
        for (int i = 0; i < n; i++)
            if ((syms[i] == XKB_KEY_Super_L || syms[i] == XKB_KEY_Super_R) && s->superAlone) {
                s->superAlone = false;
                s->runBinding(0, syms[i], true);
            }
    }
    if (handled) return;
    wlr_seat_set_keyboard(s->seat, k->kb);
    wlr_seat_keyboard_notify_key(s->seat, ev->time_msec, ev->keycode, ev->state);
}

static Keyboard* addKeyboard(Server* s, wlr_input_device* dev);

static void newKeyboard(Server* s, wlr_input_device* dev) {
    Keyboard* k = addKeyboard(s, dev);
    k->own = true;
    xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    // XKB_DEFAULT_* from the session
    xkb_keymap* km = xkb_keymap_new_from_names(ctx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km) {
        xkb_rule_names us{};
        us.layout = "us";
        km = xkb_keymap_new_from_names(ctx, &us, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    wlr_keyboard_set_keymap(k->kb, km);
    xkb_keymap_unref(km);
    xkb_context_unref(ctx);
    int rate = getenv("VELOCITY_KEY_RATE") ? atoi(getenv("VELOCITY_KEY_RATE")) : 30;
    int delay = getenv("VELOCITY_KEY_DELAY") ? atoi(getenv("VELOCITY_KEY_DELAY")) : 500;
    wlr_keyboard_set_repeat_info(k->kb, rate, delay);
}

void Server::hintModifiers(wl_client* to) {
    if (modsHint == to) {
        sendModsHint();
        return;
    }
    if (modsHint) wl_list_remove(&modsHintGone.link);
    modsHint = to;
    if (!to) return;
    modsHintGone.notify = [](wl_listener* l, void*) {
        Server* s = wl_container_of(l, s, modsHintGone);
        wl_list_remove(&l->link);
        s->modsHint = nullptr;
    };
    wl_client_add_destroy_listener(to, &modsHintGone);
    sendModsHint();
}

void Server::sendModsHint() {
    wlr_keyboard* kb = wlr_seat_get_keyboard(seat);
    if (!modsHint || !kb) return;
    wlr_seat_client* focused = seat->keyboard_state.focused_client;
    if (focused && focused->client == modsHint) return;   // it has the keyboard: told the usual way
    wlr_seat_client* sc = wlr_seat_client_for_wl_client(seat, modsHint);
    if (!sc) return;
    uint32_t serial = wl_display_next_serial(dpy);
    wl_resource* r;
    wl_resource_for_each(r, &sc->keyboards) {
        wl_keyboard_send_modifiers(r, serial, kb->modifiers.depressed, kb->modifiers.latched, kb->modifiers.locked,
                                   kb->modifiers.group);
    }
}

static Keyboard* addKeyboard(Server* s, wlr_input_device* dev) {
    auto* k = new Keyboard{s, wlr_keyboard_from_input_device(dev), {}, {}, {}};
    k->modifiers.on(&k->kb->events.modifiers, [k](void*) {
        wlr_seat_set_keyboard(k->s->seat, k->kb);
        wlr_seat_keyboard_notify_modifiers(k->s->seat, &k->kb->modifiers);
        k->s->layoutChanged(k->kb);
        k->s->overviewModifiers(wlr_keyboard_get_modifiers(k->kb));
        k->s->dragModifiers(wlr_keyboard_get_modifiers(k->kb));
        k->s->sendModsHint();
    });
    k->key.on(&k->kb->events.key, [k](void* d) { onKey(k, static_cast<wlr_keyboard_key_event*>(d)); });
    k->destroy.on(&dev->events.destroy, [k](void*) {
        k->s->keyboards.remove(k);
        delete k;
    });
    wlr_seat_set_keyboard(s->seat, k->kb);
    s->keyboards.push_back(k);
    return k;
}

static void newPointer(Server* s, wlr_input_device* dev) {
    s->addPointer(dev);   // gesture.cpp: tap to click, scrolling, speed... as set
    wlr_cursor_attach_input_device(s->cursor, dev);
}

void Server::setupInput() {
    cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(cursor, layout);
    const char* theme = getenv("XCURSOR_THEME");
    int size = getenv("XCURSOR_SIZE") ? atoi(getenv("XCURSOR_SIZE")) : 24;
    xcursor = wlr_xcursor_manager_create(theme, size > 0 ? size : 24);
    seat = wlr_seat_create(dpy, "seat0");
    relPointer = wlr_relative_pointer_manager_v1_create(dpy);
    setupGestures();   // (before any device comes: they take its settings)

    // tests (the control FIFO's "touch" lines): a touch screen without one
    static const bool fakeTouch = getenv("VELOCITY_FAKE_TOUCH") != nullptr;
    newInput.on(&backend->events.new_input, [this](void* d) {
        auto* dev = static_cast<wlr_input_device*>(d);
        if (dev->type == WLR_INPUT_DEVICE_KEYBOARD) newKeyboard(this, dev);
        else if (dev->type == WLR_INPUT_DEVICE_POINTER) newPointer(this, dev);
        else if (dev->type == WLR_INPUT_DEVICE_TABLET) {
            wlr_cursor_attach_input_device(cursor, dev);
            for (Output* o : outputs)
                if (o->builtin) { wlr_cursor_map_input_to_output(cursor, dev, o->out); break; }
            if (tabletMgr) tabletV2 = wlr_tablet_create(tabletMgr, seat, dev);
        } else if (dev->type == WLR_INPUT_DEVICE_TOUCH) {
            wlr_cursor_attach_input_device(cursor, dev);
            // on its own screen: the one it names, else the laptop's panel (not the whole desktop)
            wlr_touch* tch = wlr_touch_from_input_device(dev);
            Output* to = nullptr;
            for (Output* o : outputs)
                if (tch && tch->output_name && !strcmp(o->out->name, tch->output_name)) to = o;
            if (!to)
                for (Output* o : outputs)
                    if (o->builtin) to = o;
            if (to) wlr_cursor_map_input_to_output(cursor, dev, to->out);
            touchDevices++;
            touchGone.push_back(std::make_unique<Hook>());
            touchGone.back()->on(&dev->events.destroy, [this](void*) { touchDevices = std::max(0, touchDevices - 1); });
        }
        uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
        if (!keyboards.empty()) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
        if (touchDevices > 0 || fakeTouch) caps |= WL_SEAT_CAPABILITY_TOUCH;
        wlr_seat_set_capabilities(seat, caps);
    });
    // headless / no devices: still a keyboard capability, so clients behave as usual
    wlr_seat_set_capabilities(seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD |
                                        (fakeTouch ? WL_SEAT_CAPABILITY_TOUCH : 0));
    auto touchXY = [this](wlr_touch* t, double x, double y, double* lx, double* ly) {
        for (Output* o : outputs)
            if (o->builtin) { wlr_cursor_map_input_to_output(cursor, &t->base, o->out); break; }
        wlr_cursor_absolute_to_layout_coords(cursor, &t->base, x, y, lx, ly);
    };
    touchDownH.on(&cursor->events.touch_down, [this, touchXY](void* d) {
        auto* ev = static_cast<wlr_touch_down_event*>(d);
        double lx, ly;
        touchXY(ev->touch, ev->x, ev->y, &lx, &ly);
        touchDown(ev->touch_id, lx, ly, ev->time_msec);
    });
    touchMotionH.on(&cursor->events.touch_motion, [this, touchXY](void* d) {
        auto* ev = static_cast<wlr_touch_motion_event*>(d);
        double lx, ly;
        touchXY(ev->touch, ev->x, ev->y, &lx, &ly);
        touchMotion(ev->touch_id, lx, ly, ev->time_msec);
    });
    touchUpH.on(&cursor->events.touch_up, [this](void* d) {
        auto* ev = static_cast<wlr_touch_up_event*>(d);
        touchUp(ev->touch_id, ev->time_msec);
    });
    touchCancelH.on(&cursor->events.touch_cancel, [this](void* d) {
        auto* ev = static_cast<wlr_touch_cancel_event*>(d);
        touchCancel(ev->touch_id, ev->time_msec);
    });
    touchFrameH.on(&cursor->events.touch_frame, [this](void*) { wlr_seat_touch_notify_frame(seat); });

    cursorMotion.on(&cursor->events.motion, [this](void* d) {
        auto* ev = static_cast<wlr_pointer_motion_event*>(d);
        showCursorAgain();
        wlr_cursor_move(cursor, &ev->pointer->base, ev->delta_x, ev->delta_y);
        wlr_relative_pointer_manager_v1_send_relative_motion(relPointer, seat, (uint64_t)ev->time_msec * 1000,
                                                             ev->delta_x,
                                                             ev->delta_y, ev->unaccel_dx, ev->unaccel_dy);
        processMotion(ev->time_msec);
    });
    cursorMotionAbs.on(&cursor->events.motion_absolute, [this](void* d) {
        auto* ev = static_cast<wlr_pointer_motion_absolute_event*>(d);
        showCursorAgain();
        wlr_cursor_warp_absolute(cursor, &ev->pointer->base, ev->x, ev->y);
        processMotion(ev->time_msec);
    });
    cursorButton.on(&cursor->events.button, [this](void* d) {
        onButton(this, static_cast<wlr_pointer_button_event*>(d));
    });
    cursorAxis.on(&cursor->events.axis, [this](void* d) {
        auto* ev = static_cast<wlr_pointer_axis_event*>(d);
        wlr_idle_notifier_v1_notify_activity(idle, seat);
    noteActivity();
        if (locked && !lockOwns(seat->pointer_state.focused_surface)) return;
        wlr_seat_pointer_notify_axis(seat, ev->time_msec, ev->orientation, ev->delta, ev->delta_discrete, ev->source,
                                     ev->relative_direction);
    });
    cursorFrame.on(&cursor->events.frame, [this](void*) { wlr_seat_pointer_notify_frame(seat); });

    // virtual input (wtype, wlrctl, tests: tools/headless): keyboards bring their own keymap
    lastActivity = sphere::motion::now();
    keyRepeatTimer = wl_event_loop_add_timer(loop, [](void* d) -> int {
        auto* s = static_cast<Server*>(d);
        if (!s->repeatAction.empty()) {
            s->runAction(s->repeatAction, s->repeatArg);
            wl_event_source_timer_update(s->keyRepeatTimer, 75);
        }
        return 0;
    }, this);
    idleTimer = wl_event_loop_add_timer(loop, [](void* d) -> int {
        static_cast<Server*>(d)->checkIdle();
        return 0;
    }, this);
    wl_event_source_timer_update(idleTimer, 1000);
    hotCornerTimer = wl_event_loop_add_timer(loop, [](void* d) -> int {
        auto* s = static_cast<Server*>(d);
        if (s->hotCornerArmed >= 0) s->fireHotCorner(s->hotCornerArmed);
        return 0;
    }, this);
    // Long-press right-click timer (550ms)
    touchLongTimer = wl_event_loop_add_timer(loop, [](void* d) -> int {
        auto* s = static_cast<Server*>(d);
        if (s->zoomMenuOpen()) return 0;
        if (s->touches.size() == 1 && !s->locked) {
            s->touchLongFired = true;
            uint32_t t = nowMs();
            if (s->touches[0].emulated) emulateButton(s, false, t, 0x110);
            wlr_cursor_warp_closest(s->cursor, nullptr, s->touchDownX, s->touchDownY);
            s->processMotion(t);
            emulateButton(s, true, t, 0x111);
            emulateButton(s, false, t, 0x111);
        }
        return 0;
    }, this);

    // Auto On-Screen Keyboard via text-input-v3
    textInputMgr = wlr_text_input_manager_v3_create(dpy);
    newTextInputH.on(&textInputMgr->events.text_input, [this](void* d) {
        auto* ti = static_cast<wlr_text_input_v3*>(d);
        auto item = std::make_unique<TextInputItem>();
        item->ti = ti;
        TextInputItem* raw = item.get();
        item->enable.on(&ti->events.enable, [this](void*) { updateOsk(true); });
        item->disable.on(&ti->events.disable, [this](void*) { updateOsk(false); });
        item->destroy.on(&ti->events.destroy, [this, raw](void*) {
            updateOsk(false);
            textInputs.erase(std::remove_if(textInputs.begin(), textInputs.end(),
                [raw](const std::unique_ptr<TextInputItem>& x) { return x.get() == raw; }), textInputs.end());
        });
        textInputs.push_back(std::move(item));
        if (seat->keyboard_state.focused_surface) textInputFocus(seat->keyboard_state.focused_surface);
    });

    // Stylus / Pen support via tablet-v2 (with seamless pointer fallback on non-tablet surfaces)
    tabletMgr = wlr_tablet_v2_create(dpy);
    auto penMapXY = [this](wlr_tablet* tab, double x, double y, bool hasX, bool hasY) {
        for (Output* o : outputs)
            if (o->builtin) { wlr_cursor_map_input_to_output(cursor, &tab->base, o->out); break; }
        double lx = cursor->x, ly = cursor->y;
        wlr_cursor_absolute_to_layout_coords(cursor, &tab->base, hasX ? x : NAN, hasY ? y : NAN, &lx, &ly);
        wlr_cursor_warp_closest(cursor, nullptr, lx, ly);
    };
    auto penTool = [this](wlr_tablet_tool* t) -> wlr_tablet_v2_tablet_tool* {
        if (!tabletToolV2 && tabletMgr && t)
            tabletToolV2 = wlr_tablet_tool_create(tabletMgr, seat, t);
        return tabletToolV2;
    };
    tabletProxH.on(&cursor->events.tablet_tool_proximity, [this, penMapXY, penTool](void* d) {
        auto* ev = static_cast<wlr_tablet_tool_proximity_event*>(d);
        wlr_idle_notifier_v1_notify_activity(idle, seat);
    noteActivity();
        penMapXY(ev->tablet, ev->x, ev->y, true, true);
        auto* tool = penTool(ev->tool);
        if (ev->state == WLR_TABLET_TOOL_PROXIMITY_OUT) {
            if (tool && tabletSurf) {
                wlr_send_tablet_v2_tablet_tool_proximity_out(tool);
                tabletSurf = nullptr;
            }
            if (tabletEmulatedDown) {
                emulateButton(this, false, ev->time_msec, 0x110);
                tabletEmulatedDown = false;
            }
            return;
        }
        wlr_surface* surf = nullptr; double sx = 0, sy = 0;
        tagAt(this, cursor->x, cursor->y, &surf, &sx, &sy, nullptr);
        if (surf && tool && tabletV2 && wlr_surface_accepts_tablet_v2(surf, tabletV2)) {
            tabletSurf = surf;
            wlr_send_tablet_v2_tablet_tool_proximity_in(tool, tabletV2, surf);
            wlr_send_tablet_v2_tablet_tool_motion(tool, sx, sy);
        } else {
            processMotion(ev->time_msec);
        }
    });
    tabletAxisH.on(&cursor->events.tablet_tool_axis, [this, penMapXY, penTool](void* d) {
        auto* ev = static_cast<wlr_tablet_tool_axis_event*>(d);
        wlr_idle_notifier_v1_notify_activity(idle, seat);
    noteActivity();
        penMapXY(ev->tablet, ev->x, ev->y, ev->updated_axes & WLR_TABLET_TOOL_AXIS_X, ev->updated_axes & WLR_TABLET_TOOL_AXIS_Y);
        auto* tool = penTool(ev->tool);
        wlr_surface* surf = nullptr; double sx = 0, sy = 0;
        tagAt(this, cursor->x, cursor->y, &surf, &sx, &sy, nullptr);
        if (surf && tool && tabletV2 && wlr_surface_accepts_tablet_v2(surf, tabletV2)) {
            if (tabletSurf != surf) {
                if (tabletSurf) wlr_send_tablet_v2_tablet_tool_proximity_out(tool);
                tabletSurf = surf;
                wlr_send_tablet_v2_tablet_tool_proximity_in(tool, tabletV2, surf);
            }
            wlr_send_tablet_v2_tablet_tool_motion(tool, sx, sy);
            if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_PRESSURE)
                wlr_send_tablet_v2_tablet_tool_pressure(tool, ev->pressure);
            if (ev->updated_axes & (WLR_TABLET_TOOL_AXIS_TILT_X | WLR_TABLET_TOOL_AXIS_TILT_Y))
                wlr_send_tablet_v2_tablet_tool_tilt(tool, ev->tilt_x, ev->tilt_y);
        } else {
            if (tool && tabletSurf) {
                wlr_send_tablet_v2_tablet_tool_proximity_out(tool);
                tabletSurf = nullptr;
            }
            processMotion(ev->time_msec);
        }
    });
    tabletTipH.on(&cursor->events.tablet_tool_tip, [this, penMapXY, penTool](void* d) {
        auto* ev = static_cast<wlr_tablet_tool_tip_event*>(d);
        wlr_idle_notifier_v1_notify_activity(idle, seat);
    noteActivity();
        penMapXY(ev->tablet, ev->x, ev->y, true, true);
        auto* tool = penTool(ev->tool);
        bool down = ev->state == WLR_TABLET_TOOL_TIP_DOWN;
        if (tabletSurf && tool && tabletV2) {
            if (down) wlr_send_tablet_v2_tablet_tool_down(tool);
            else wlr_send_tablet_v2_tablet_tool_up(tool);
        } else {
            tabletEmulatedDown = down;
            emulateButton(this, down, ev->time_msec, 0x110);
        }
    });
    tabletBtnH.on(&cursor->events.tablet_tool_button, [this, penTool](void* d) {
        auto* ev = static_cast<wlr_tablet_tool_button_event*>(d);
        auto* tool = penTool(ev->tool);
        if (tabletSurf && tool && tabletV2) {
            wlr_send_tablet_v2_tablet_tool_button(tool, ev->button,
                ev->state == WLR_BUTTON_PRESSED ? ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED : ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED);
        }
    });

    wlr_virtual_keyboard_manager_v1* vkb = wlr_virtual_keyboard_manager_v1_create(dpy);
    newVKeyboard.on(&vkb->events.new_virtual_keyboard, [this](void* d) {
        auto* vk = static_cast<wlr_virtual_keyboard_v1*>(d);
        addKeyboard(this, &vk->keyboard.base);
    });
    wlr_virtual_pointer_manager_v1* vptr = wlr_virtual_pointer_manager_v1_create(dpy);
    newVPointer.on(&vptr->events.new_virtual_pointer, [this](void* d) {
        auto* ev = static_cast<wlr_virtual_pointer_v1_new_pointer_event*>(d);
        wlr_cursor_attach_input_device(cursor, &ev->new_pointer->pointer.base);
    });

    reqCursor.on(&seat->events.request_set_cursor, [this](void* d) {
        auto* ev = static_cast<wlr_seat_pointer_request_set_cursor_event*>(d);
        if (mode != CursorMode::Passthrough) return;
        if (bootHandoff) return;
        if (seat->pointer_state.focused_client == ev->seat_client) {
            if (!cursorHidden) wlr_cursor_set_surface(cursor, ev->surface, ev->hotspot_x, ev->hotspot_y);
            cursorName = "(client)";
            cursorImageSet("", ev->surface, ev->hotspot_x, ev->hotspot_y);
        }
    });
    cursorShape = wlr_cursor_shape_manager_v1_create(dpy, 1);
    reqShape.on(&cursorShape->events.request_set_shape, [this](void* d) {
        auto* ev = static_cast<wlr_cursor_shape_manager_v1_request_set_shape_event*>(d);
        if (mode != CursorMode::Passthrough) return;
        if (seat->pointer_state.focused_client == ev->seat_client) {
            wlr_cursor_set_xcursor(cursor, xcursor, wlr_cursor_shape_v1_name(ev->shape));
            cursorName = "(client)";
            cursorImageSet(wlr_cursor_shape_v1_name(ev->shape), nullptr, 0, 0);
        }
    });
    reqSetSel.on(&seat->events.request_set_selection, [this](void* d) {
        auto* ev = static_cast<wlr_seat_request_set_selection_event*>(d);
        wlr_seat_set_selection(seat, ev->source, ev->serial);
    });
    reqSetPrimary.on(&seat->events.request_set_primary_selection, [this](void* d) {
        auto* ev = static_cast<wlr_seat_request_set_primary_selection_event*>(d);
        wlr_seat_set_primary_selection(seat, ev->source, ev->serial);
    });
    reqStartDrag.on(&seat->events.request_start_drag, [this](void* d) {
        auto* ev = static_cast<wlr_seat_request_start_drag_event*>(d);
        wlr_touch_point* pt = nullptr;
        if (wlr_seat_validate_pointer_grab_serial(seat, ev->origin, ev->serial))
            wlr_seat_start_pointer_drag(seat, ev->drag, ev->serial);
        else if (wlr_seat_validate_touch_grab_serial(seat, ev->origin, ev->serial, &pt) && pt) {
            touchDragId = pt->touch_id;   // dragged with a finger
            wlr_seat_start_touch_drag(seat, ev->drag, ev->serial, pt);
        } else wlr_data_source_destroy(ev->drag->source);
    });
    startDrag.on(&seat->events.start_drag, [this](void* d) {
        auto* drag = static_cast<wlr_drag*>(d);
        wlr_keyboard* kb = wlr_seat_get_keyboard(seat);
        dragModifiers(kb ? wlr_keyboard_get_modifiers(kb) : 0);
        if (!drag->icon) return;
        // the icon follows the pointer (processMotion), whatever moves it
        dragIcon = wlr_scene_drag_icon_create(lDrag, drag->icon);
        double ix = cursor->x, iy = cursor->y;
        if (TouchPt* tp = touchDragId >= 0 ? findTouch(this, touchDragId) : nullptr) {
            ix = tp->lx;
            iy = tp->ly;
        }
        wlr_scene_node_set_position(&dragIcon->node, (int)std::lround(ix), (int)std::lround(iy));
        dragIconGone.on(&drag->icon->events.destroy, [this](void*) {
            dragIcon = nullptr;   // wlr_scene_drag_icon removes its own nodes
            dragIconGone.off();
        });
    });
}

// Modifier keys while dragging pick what the drop does (the client underneath gets no keys during
// a drag): Option or Ctrl copies, Shift or ⌘ moves; none leaves it to the drop target.
void Server::dragModifiers(uint32_t mods) {
    if (!seat->drag || !seat->drag->source) return;
    uint32_t want = (mods & (WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL))    ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY
                    : (mods & (WLR_MODIFIER_SHIFT | WLR_MODIFIER_LOGO)) ? WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE
                                                                       : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
    if (seat->drag->source->compositor_action == want) return;
    seat->drag->source->compositor_action = want;
    // a motion event: the target answers with its actions again, and the choice is made anew
    pointerRefocus();
}


// ------------------------------------------------------------- keyboard layouts

void Server::setupControl(const char* socket) {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    std::string base = std::string(rt && *rt ? rt : "/tmp") + "/velocity-compositor-" + socket;
    layoutFile = base + ".layout";
    ctlPath = base + ".ctl";
    appmenuFile = base + ".appmenus";
    graphicsFile = base + ".graphics";
    minimizedDir = base + ".minimized";   // this session's own: other compositors (tests) keep theirs
    {
        std::error_code ec;
        std::filesystem::remove_all(minimizedDir, ec);
        std::filesystem::create_directories(minimizedDir, ec);
    }
    unlink(ctlPath.c_str());
    if (mkfifo(ctlPath.c_str(), 0600) != 0) return;
    ctlFd = open(ctlPath.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);   // RDWR: never sees EOF
    if (ctlFd < 0) return;
    wl_event_loop_add_fd(loop, ctlFd, WL_EVENT_READABLE, [](int fd, uint32_t, void* d) {
        auto* s = static_cast<Server*>(d);
        char buf[512];
        ssize_t n = read(fd, buf, sizeof buf - 1);
        if (n <= 0) return 0;
        buf[n] = 0;
        if (getenv("VELOCITY_CTL_DEBUG")) fprintf(stderr, "[compositor] ctl: %s", buf);
        char* save = nullptr;
        for (char* line = strtok_r(buf, "\n", &save); line; line = strtok_r(nullptr, "\n", &save)) {
            // locked: only settings (keyboard layouts, appearance, the pointer's...), nothing that acts on
            // the desktop under the cover or sends keys
            if (s->locked) {
                static const char* const settings[] = {"keymap ", "layout ", "graphics ", "appearance ", "blur-scale ",
                                                       "pointer ", "titlebar-dbl ", "double-click ", "night-shift ", "hot-corners ", "idle ", "wake"};
                bool ok = false;
                for (const char* p : settings) ok |= !strncmp(line, p, strlen(p));
                if (!ok) continue;
            }
            if (!strncmp(line, "keymap ", 7)) {
                std::string rest = line + 7, f[3];
                for (int i = 0; i < 3; i++) {
                    size_t t = rest.find('\t');
                    f[i] = rest.substr(0, t);
                    rest = t == std::string::npos ? "" : rest.substr(t + 1);
                }
                s->setKeymap(f[0], f[1], f[2]);
            } else if (!strncmp(line, "layout ", 7)) s->setLayout(!strcmp(line + 7, "next") ? -1 : atoi(line + 7));
            else if (!strncmp(line, "key ", 4)) s->sendShortcut(line + 4);
            else if (!strncmp(line, "touch ", 6)) {   // tests: "touch down|move|up ID [X Y]" (layout coordinates)
                char what[8] = {};
                int id = 0;
                double x = 0, y = 0;
                if (sscanf(line + 6, "%7s %d %lf %lf", what, &id, &x, &y) >= 2) {
                    uint32_t t = nowMs();
                    if (!strcmp(what, "down")) s->touchDown(id, x, y, t);
                    else if (!strcmp(what, "move")) s->touchMotion(id, x, y, t);
                    else if (!strcmp(what, "up")) s->touchUp(id, t);
                    wlr_seat_touch_notify_frame(s->seat);
                }
            }
            else if (!strncmp(line, "graphics ", 9)) s->setGraphics(line + 9);
            else if (!strncmp(line, "appearance ", 11)) s->setDark(!strcmp(line + 11, "dark"));   // light / dark
            else if (!strncmp(line, "blur-scale ", 11)) s->setBlurScale((float)atof(line + 11));   // Appearance's glass
            else if (!strncmp(line, "night-shift ", 12)) s->setNightShift(atoi(line + 12));
            else if (!strncmp(line, "hot-corners ", 12)) s->setHotCorners(line + 12);
            else if (!strncmp(line, "idle ", 5)) s->setIdlePrefs(line + 5);
            else if (!strcmp(line, "blank")) s->startBlankFade(true, false);
            else if (!strcmp(line, "wake")) { s->wakeAt = sphere::motion::now(); s->noteActivity(); }
            else if (!strncmp(line, "tile ", 5)) { if (s->focused) s->focused->snapTile(line + 5); }
            // the shell: System Settings' choices
            else if (!strncmp(line, "pointer ", 8)) s->setPointerPrefs(line + 8);
            else if (!strncmp(line, "titlebar-dbl ", 13)) s->titlebarDblAction = line + 13;
            else if (!strncmp(line, "double-click ", 13)) {
                int ms = atoi(line + 13);
                if (ms >= 100 && ms <= 1000) s->dblClickMs = (uint32_t)ms;
            }
            else if (!strncmp(line, "gesture ", 8)) s->gestureLine(line + 8);     // tests
            else if (!strcmp(line, "mission-control")) s->missionControl(-1);   // the shell's Mission Control
            else if (!strncmp(line, "space ", 6)) s->spaceLine(line + 6);       // desktops (spaces.cpp)
            else if (!strcmp(line, "switcher")) s->switcher(false);
            else if (!strncmp(line, "screen-mode", 11)) s->screenModeLine(line + 11);   // Super+P, or a mode
            else if (!strncmp(line, "lineup", 6)) s->lineupLine(line + 6);   // Lineup (Control Center)
            else if (!strncmp(line, "tiling", 6)) s->tilingLine(line + 6);   // Tiling (System Settings)
            else if (!strcmp(line, "screenshot")) s->screenshot("");   // the shell: Spotlight, menus
            else if (!strncmp(line, "screenshot ", 11)) s->screenshot(line + 11);
            else if (!strncmp(line, "record", 6)) s->recordLine(line + 6);   // the shell's stop button, tests
            else if (!strncmp(line, "zoom-hover ", 11)) s->zoomMenuLine(line + 11);   // an app's green light
            else if (!strncmp(line, "place ", 6)) {   // the window in front: "place left", "place top-right"...
                if (s->focused && s->focused->mapped) s->placeView(s->focused, line + 6);
            }
        }
        return 0;
    }, this);
    publishLayout(0);
    publishGraphics();
    setupAppmenu();
    setupSpaces();
}

void Server::layoutChanged(wlr_keyboard* from) {
    if (!from || !from->keymap || !from->xkb_state) return;
    bool own = false;
    for (Keyboard* k : keyboards) own |= k->kb == from && k->own;
    if (!own) return;   // virtual keyboards (input tools) bring their own keymaps
    int group = (int)xkb_state_serialize_layout(from->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
    // every real keyboard types in the same layout (the laptop's and a USB one)
    for (Keyboard* k : keyboards)
        if (k->own && k->kb != from && k->kb->keymap && k->kb->modifiers.group != (xkb_layout_index_t)group &&
            xkb_keymap_num_layouts(k->kb->keymap) > (xkb_layout_index_t)group)
            wlr_keyboard_notify_modifiers(k->kb, k->kb->modifiers.depressed, k->kb->modifiers.latched,
                                          k->kb->modifiers.locked, group);
    publishLayout(group);
}

void Server::publishLayout(int group) {
    if (group == layoutShown || layoutFile.empty()) return;
    layoutShown = group;
    static xkb_keymap* km = nullptr;   // the session's layouts (XKB_DEFAULT_*), for their names
    static std::string kmFor = "\x01";
    if (const char* l = getenv("XKB_DEFAULT_LAYOUT"); kmFor != std::string(l ? l : "") + "|" +
        (getenv("XKB_DEFAULT_VARIANT") ?: "")) {
        kmFor = std::string(l ? l : "") + "|" + (getenv("XKB_DEFAULT_VARIANT") ?: "");   // setKeymap changed them
        if (km) xkb_keymap_unref(km);
        xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        km = xkb_keymap_new_from_names(ctx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
        xkb_context_unref(ctx);
    }
    if (!km) return;
    if (group >= (int)xkb_keymap_num_layouts(km)) group = layoutShown = 0;
    std::vector<std::string> codes;
    if (const char* l = getenv("XKB_DEFAULT_LAYOUT")) {
        std::string all = l;
        size_t p = 0;
        while (p <= all.size()) {
            size_t q = all.find(',', p);
            if (q == std::string::npos) q = all.size();
            codes.push_back(all.substr(p, q - p));
            p = q + 1;
        }
    }
    std::string out = std::to_string(group) + "\n";
    xkb_layout_index_t n = xkb_keymap_num_layouts(km);
    for (xkb_layout_index_t i = 0; i < n; i++) {
        const char* name = xkb_keymap_layout_get_name(km, i);
        out += (i < codes.size() && !codes[i].empty() ? codes[i] : std::string("us")) + "\t" + (name ? name : "") +
            "\n";
    }
    std::string tmp = layoutFile + ".part";
    if (FILE* f = fopen(tmp.c_str(), "w")) {
        fputs(out.c_str(), f);
        fclose(f);
        rename(tmp.c_str(), layoutFile.c_str());
    }
}

void Server::setKeymap(const std::string& layouts, const std::string& variants, const std::string& options) {
    if (layouts.empty()) return;
    // new keyboards (and publishLayout's names) take them from the environment, as at startup
    setenv("XKB_DEFAULT_LAYOUT", layouts.c_str(), 1);
    if (variants.find_first_not_of(',') != std::string::npos) setenv("XKB_DEFAULT_VARIANT", variants.c_str(), 1);
    else unsetenv("XKB_DEFAULT_VARIANT");
    if (!options.empty()) setenv("XKB_DEFAULT_OPTIONS", options.c_str(), 1);
    else unsetenv("XKB_DEFAULT_OPTIONS");
    xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_keymap* km = xkb_keymap_new_from_names(ctx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(ctx);
    if (!km) {
        fprintf(stderr, "[compositor] keymap %s / %s / %s: not compiled\n", layouts.c_str(), variants.c_str(),
                options.c_str());
        return;
    }
    fprintf(stderr, "[compositor] keymap %s / %s / %s\n", layouts.c_str(), variants.c_str(), options.c_str());
    for (Keyboard* k : keyboards)
        if (k->own) wlr_keyboard_set_keymap(k->kb, km);   // back to the first layout
    xkb_keymap_unref(km);
    layoutShown = -1;   // publish the new list
    publishLayout(0);
}

void Server::setLayout(int index) {
    wlr_keyboard* kb = nullptr;
    for (Keyboard* k : keyboards)
        if (k->own && (!kb || k->kb == wlr_seat_get_keyboard(seat))) kb = k->kb;
    if (!kb) {   // no keyboard (headless): only the menu bar follows
        publishLayout(index < 0 ? layoutShown + 1 : index);
        return;
    }
    if (!kb->keymap) return;
    int n = (int)xkb_keymap_num_layouts(kb->keymap);
    if (n <= 0) return;
    int cur = (int)kb->modifiers.group;
    int g = index < 0 ? (cur + 1) % n : std::clamp(index, 0, n - 1);
    wlr_keyboard_notify_modifiers(kb, kb->modifiers.depressed, kb->modifiers.latched, kb->modifiers.locked, g);
}

void Server::sendShortcut(const std::string& combo) {
    wlr_keyboard* kb = wlr_seat_get_keyboard(seat);
    if (!kb)
        for (Keyboard* k : keyboards)
            if (k->own) kb = k->kb;
    if (!kb || !kb->keymap || !seat->keyboard_state.focused_surface) return;
    wlr_seat_set_keyboard(seat, kb);
    xkb_keymap* km = kb->keymap;
    // ctrl+shift+z: modifiers, then the key, named as an xkb keysym (c, z, equal, minus, 0, F5...)
    xkb_mod_mask_t mask = 0;
    std::string key;
    size_t p = 0;
    while (p <= combo.size()) {
        size_t q = combo.find('+', p);
        if (q == std::string::npos) q = combo.size();
        std::string t = combo.substr(p, q - p);
        p = q + 1;
        if (t.empty()) { if (q < combo.size()) key = "plus"; continue; }
        const char* mod = t == "ctrl" || t == "control" ? XKB_MOD_NAME_CTRL : t == "shift" ? XKB_MOD_NAME_SHIFT
                        : t == "alt" ? XKB_MOD_NAME_ALT : t == "super" || t == "logo" ? XKB_MOD_NAME_LOGO : nullptr;
        if (mod && q < combo.size()) {
            xkb_mod_index_t i = xkb_keymap_mod_get_index(km, mod);
            if (i != XKB_MOD_INVALID) mask |= 1u << i;
        } else key = t;
    }
    xkb_keysym_t sym = xkb_keysym_from_name(key.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
    if (sym == XKB_KEY_NoSymbol) return;
    // the key that types it on the first layout (US), level 1
    xkb_keycode_t code = 0;
    for (xkb_keycode_t kc = xkb_keymap_min_keycode(km); kc <= xkb_keymap_max_keycode(km) && !code; kc++) {
        const xkb_keysym_t* syms;
        int n = xkb_keymap_key_get_syms_by_level(km, kc, 0, 0, &syms);
        for (int i = 0; i < n; i++)
            if (syms[i] == sym || xkb_keysym_to_lower(syms[i]) == xkb_keysym_to_lower(sym)) code = kc;
    }
    if (!code || code < 8) return;
    wlr_keyboard_modifiers saved = kb->modifiers, m = saved;
    m.depressed = mask;
    m.latched = 0;
    m.group = 0;   // read on the first layout, so Ctrl+C is Ctrl+C while typing Thai
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t ms = (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    wlr_seat_keyboard_notify_modifiers(seat, &m);
    wlr_seat_keyboard_notify_key(seat, ms, code - 8, WL_KEYBOARD_KEY_STATE_PRESSED);
    wlr_seat_keyboard_notify_key(seat, ms + 1, code - 8, WL_KEYBOARD_KEY_STATE_RELEASED);
    wlr_seat_keyboard_notify_modifiers(seat, &saved);
}

} // namespace sc
