// velocity-compositor: the trackpad. Its settings (and the mouse's), and its gestures.
//
// Settings: libinput's, per device - tap to click, natural scrolling, tracking speed, secondary
// click, scrolling method, disable while typing, off with an external mouse; for mice the speed,
// natural scrolling, acceleration and the primary button. At login from the session's environment
// (VELOCITY_TAP, VELOCITY_NATURAL_SCROLL), then from the shell, which reads System Settings'
// choices and sends them on the control fifo whenever they change:
//   pointer touchpad.tap=1 touchpad.natural=1 touchpad.speed=0.2 touchpad.click=fingers|areas|default
//           touchpad.scroll=twofinger|edge|both|none touchpad.dwt=1
//           touchpad.events=enabled|disabled|external mouse.natural=0 mouse.speed=0 mouse.left=0
//           mouse.accel=default|flat|adaptive gesture.mission=1 gesture.apps=1 gesture.launchpad=1
// Keys left out keep their value.
//
// Gestures with three or more fingers are the desktop's (each can be turned off; then the app gets it):
//   swipe up       Mission Control; the windows follow the fingers and it opens if they went far
//                  enough (or fast enough), else everything goes back
//   swipe down     leave Mission Control
//   swipe left / right   three fingers: the window switcher, a step for each stretch; lifting picks the
//                  window. Four: the desktop before / after slides in with them (spaces.cpp)
//   pinch in       Launchpad, spread out: leave it
// Two fingers (pinch to zoom, swipes, holds) go to the app under the pointer (pointer-gestures-v1).
// Tests: "gesture swipe|pinch begin FINGERS", "gesture swipe update DX DY",
// "gesture pinch update SCALE", "gesture swipe|pinch end [cancel]" on the control fifo.
#include "server.h"
#include <algorithm>
#include <cmath>
#include <ctime>
#include <cstring>
#include <unistd.h>

namespace sc {

namespace {

// libinput's swipe deltas are pointer-like (about px on a 1x screen); the distance for "all the way"
constexpr double kMissionDist = 260;   // fingers up this far: Mission Control fully open
constexpr double kDecide = 18;         // moved this far: up/down or sideways is decided
constexpr double kAppStep = 180;       // sideways this far: the switcher steps once more
constexpr double kFlick = 0.9;         // px per ms upward at the end: open, however short

struct Prefs {
    bool tap = true, natural = true, dwt = true;
    double speed = 0;
    std::string click = "default", scroll = "twofinger", events = "enabled";
    bool mouseNatural = false, leftHanded = false;
    double mouseSpeed = 0;
    std::string accel = "default";
    bool gMission = true, gApps = true, gLaunchpad = true, gSpaces = true;
};

bool envOn(const char* var, bool def) {
    const char* v = getenv(var);
    return v ? (!strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "yes")) : def;
}

uint32_t nowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

std::string shellPath() {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return "velocity-shell";
    exe[n] = 0;
    std::string d = exe;
    return d.substr(0, d.rfind('/')) + "/velocity-shell";
}

} // namespace

struct Gestures {
    Prefs prefs;
    std::vector<wlr_input_device*> devices;   // libinput's pointers (mice, trackpads)
    std::vector<std::unique_ptr<Hook>> gone;
    Hook swipeBegin, swipeUpdate, swipeEnd, pinchBegin, pinchUpdate, pinchEnd, holdBegin, holdEnd;

    // the gesture now
    enum Kind { None, Client, Mission, MissionBack, Apps, Spaces, Undecided, Pinch } kind = None;
    uint32_t fingers = 0;
    double speedX = 0;         // sideways px / ms, smoothed
    bool swipe = false;
    double dx = 0, dy = 0;     // since it began
    double scale = 1;
    int steps = 0;             // the switcher's steps taken: + to the right, - to the left
    uint32_t lastT = 0;
    double lastDy = 0, speed = 0;   // upward px / ms, smoothed
};

// ------------------------------------------------------------------ settings

static bool isTouchpad(libinput_device* li) { return libinput_device_config_tap_get_finger_count(li) > 0; }

static void applyPrefs(Server* s, wlr_input_device* dev) {
    if (!wlr_input_device_is_libinput(dev)) return;
    libinput_device* li = wlr_libinput_get_device_handle(dev);
    if (!li) return;
    const Prefs& p = s->gest->prefs;
    bool pad = isTouchpad(li);
    if (pad) {
        libinput_device_config_tap_set_enabled(li, p.tap ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
        libinput_device_config_tap_set_drag_enabled(li, LIBINPUT_CONFIG_DRAG_ENABLED);
        if (libinput_device_config_dwt_is_available(li))
            libinput_device_config_dwt_set_enabled(li,
                                                   p.dwt ? LIBINPUT_CONFIG_DWT_ENABLED : LIBINPUT_CONFIG_DWT_DISABLED);
        uint32_t methods = libinput_device_config_click_get_methods(li);
        libinput_config_click_method cm = libinput_device_config_click_get_default_method(li);
        if (p.click == "fingers" && (methods & LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER))
            cm = LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER;
        else if (p.click == "areas" && (methods & LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS))
            cm = LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
        if (methods) libinput_device_config_click_set_method(li, cm);
        uint32_t sm = libinput_device_config_scroll_get_methods(li);
        libinput_config_scroll_method want = LIBINPUT_CONFIG_SCROLL_NO_SCROLL;
        if ((p.scroll == "twofinger" || p.scroll == "both") && (sm & LIBINPUT_CONFIG_SCROLL_2FG))
            want = LIBINPUT_CONFIG_SCROLL_2FG;
        else if ((p.scroll == "edge" || p.scroll == "both") && (sm & LIBINPUT_CONFIG_SCROLL_EDGE))
            want = LIBINPUT_CONFIG_SCROLL_EDGE;
        if (sm) libinput_device_config_scroll_set_method(li, want);
        uint32_t ev = libinput_device_config_send_events_get_modes(li);
        libinput_config_send_events_mode mode = LIBINPUT_CONFIG_SEND_EVENTS_ENABLED;
        if (p.events == "disabled" && (ev & LIBINPUT_CONFIG_SEND_EVENTS_DISABLED))
            mode = LIBINPUT_CONFIG_SEND_EVENTS_DISABLED;
        else if (p.events == "external" && (ev & LIBINPUT_CONFIG_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE))
            mode = LIBINPUT_CONFIG_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE;
        libinput_device_config_send_events_set_mode(li, mode);
    }
    if (libinput_device_config_scroll_has_natural_scroll(li))
        libinput_device_config_scroll_set_natural_scroll_enabled(li, pad ? p.natural : p.mouseNatural);
    if (libinput_device_config_accel_is_available(li)) {
        libinput_device_config_accel_set_speed(li, std::clamp(pad ? p.speed : p.mouseSpeed, -1.0, 1.0));
        if (!pad) {
            uint32_t profs = libinput_device_config_accel_get_profiles(li);
            libinput_config_accel_profile ap = libinput_device_config_accel_get_default_profile(li);
            if (p.accel == "flat" && (profs & LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT))
                ap = LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT;
            else if (p.accel == "adaptive" && (profs & LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE))
                ap = LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE;
            libinput_device_config_accel_set_profile(li, ap);
        }
    }
    if (libinput_device_config_left_handed_is_available(li)) libinput_device_config_left_handed_set(li, p.leftHanded);
}

void Server::addPointer(wlr_input_device* dev) {
    if (!wlr_input_device_is_libinput(dev)) return;
    gest->devices.push_back(dev);
    gest->gone.push_back(std::make_unique<Hook>());
    Hook* h = gest->gone.back().get();
    h->on(&dev->events.destroy, [this, dev, h](void*) {
        auto& d = gest->devices;
        d.erase(std::remove(d.begin(), d.end(), dev), d.end());
        auto& g = gest->gone;
        for (auto it = g.begin(); it != g.end(); ++it)
            if (it->get() == h) {
                std::unique_ptr<Hook> keep = std::move(*it);   // (this hook is running: freed after)
                g.erase(it);
                h->off();
                wl_event_loop_add_idle(loop, [](void* p) { delete static_cast<Hook*>(p); }, keep.release());
                break;
            }
    });
    applyPrefs(this, dev);
}

void Server::setPointerPrefs(const char* line) {
    Prefs& p = gest->prefs;
    std::string all = line;
    size_t i = 0;
    while (i < all.size()) {
        size_t sp = all.find(' ', i);
        if (sp == std::string::npos) sp = all.size();
        std::string kv = all.substr(i, sp - i);
        i = sp + 1;
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
        bool on = v == "1" || v == "true";
        if (k == "touchpad.tap") p.tap = on;
        else if (k == "touchpad.natural") p.natural = on;
        else if (k == "touchpad.speed") p.speed = atof(v.c_str());
        else if (k == "touchpad.click") p.click = v;
        else if (k == "touchpad.scroll") p.scroll = v;
        else if (k == "touchpad.dwt") p.dwt = on;
        else if (k == "touchpad.events") p.events = v;
        else if (k == "mouse.natural") p.mouseNatural = on;
        else if (k == "mouse.speed") p.mouseSpeed = atof(v.c_str());
        else if (k == "mouse.left") p.leftHanded = on;
        else if (k == "mouse.accel") p.accel = v;
        else if (k == "gesture.mission") p.gMission = on;
        else if (k == "gesture.apps") p.gApps = on;
        else if (k == "gesture.launchpad") p.gLaunchpad = on;
        else if (k == "gesture.spaces") p.gSpaces = on;
    }
    for (wlr_input_device* d : gest->devices) applyPrefs(this, d);
    if (getenv("VELOCITY_CTL_DEBUG"))
        fprintf(stderr, "[compositor] pointer: tap %d natural %d speed %.2f click %s scroll %s dwt %d events %s | mouse natural %d "
                        "speed %.2f left %d accel %s | gestures mission %d apps %d launchpad %d | %zu devices\n",
                p.tap, p.natural, p.speed, p.click.c_str(), p.scroll.c_str(), p.dwt, p.events.c_str(), p.mouseNatural,
                    p.mouseSpeed,
                p.leftHanded, p.accel.c_str(), p.gMission, p.gApps, p.gLaunchpad, gest->devices.size());
}

// ------------------------------------------------------------------ gestures

// the desktop takes gestures only when nothing else holds the pointer
// (locked: no gestures of the desktop's; the lock screen gets them as an app would)
static bool desktopFree(Server* s) {
    return !s->locked && !s->shot && !s->seat->drag && s->mode == CursorMode::Passthrough;
}

static void launchpad(Server* s, bool open) {
    s->spawn(shellPath() + " --send launchpad " + (open ? "open" : "close"));
}

void Server::gestureSwipeBegin(uint32_t t, uint32_t fingers) {
    Gestures* g = gest;
    g->swipe = true;
    g->dx = g->dy = 0;
    g->steps = 0;
    g->lastT = t;
    g->lastDy = 0;
    g->speed = 0;
    g->speedX = 0;
    g->fingers = fingers;
    const Prefs& p = g->prefs;
    if (fingers >= 3 && (p.gMission || p.gApps || p.gSpaces) && desktopFree(this)) {
        g->kind = Gestures::Undecided;
        return;
    }
    g->kind = Gestures::Client;
    wlr_pointer_gestures_v1_send_swipe_begin(pointerGestures, seat, t, fingers);
}

void Server::gestureSwipeUpdate(uint32_t t, uint32_t fingers, double dx, double dy) {
    Gestures* g = gest;
    if (!g->swipe) return;
    if (g->kind == Gestures::Client) {
        wlr_pointer_gestures_v1_send_swipe_update(pointerGestures, seat, t, dx, dy);
        return;
    }
    wlr_idle_notifier_v1_notify_activity(idle, seat);
    g->dx += dx;
    g->dy += dy;
    if (t > g->lastT) {   // upward speed, for a quick flick
        double v = -dy / (double)(t - g->lastT);
        g->speed = g->speed * 0.5 + v * 0.5;
        g->speedX = g->speedX * 0.5 + std::fabs(dx) / (double)(t - g->lastT) * 0.5;
        g->lastT = t;
    }
    const Prefs& p = g->prefs;
    if (g->kind == Gestures::Undecided) {
        if (std::hypot(g->dx, g->dy) < kDecide) return;
        bool vertical = std::fabs(g->dy) > std::fabs(g->dx);
        if (vertical && p.gMission) {
            if (g->dy < 0) g->kind = missionFollowBegin() ? Gestures::Mission : Gestures::None;
            else {
                missionControl(0);   // down: leave it (nothing to leave: nothing happens)
                g->kind = Gestures::MissionBack;
            }
        } else if (!vertical && g->fingers >= 4 && p.gSpaces) {
            g->kind = spaceFollowBegin() ? Gestures::Spaces : Gestures::None;
        } else if (!vertical && p.gApps) {
            g->kind = Gestures::Apps;
            g->steps = g->dx < 0 ? -1 : 1;
            switcher(g->dx < 0, true);
        } else {
            g->kind = Gestures::None;
        }
        (void)fingers;
    }
    if (g->kind == Gestures::Mission) missionFollow((float)(-g->dy / kMissionDist));
    else if (g->kind == Gestures::Spaces) spaceFollow(g->dx);
    else if (g->kind == Gestures::Apps) {   // one step per stretch, back again if the fingers turn back
        int n = 1 + (int)(std::fabs(g->dx) / kAppStep);
        int want = g->dx < 0 ? -n : n;
        if (std::fabs(g->dx) < kDecide) want = g->steps;   // (around where it began: as it is)
        for (; g->steps < want; g->steps++) switcher(false, true);   // (open already: a step)
        for (; g->steps > want; g->steps--) switcher(true, true);
    }
}

void Server::gestureSwipeEnd(uint32_t t, bool cancelled) {
    Gestures* g = gest;
    if (!g->swipe) return;
    g->swipe = false;
    switch (g->kind) {
    case Gestures::Client: wlr_pointer_gestures_v1_send_swipe_end(pointerGestures, seat, t, cancelled); break;
    case Gestures::Mission: missionFollowEnd(!cancelled && (-g->dy > kMissionDist * 0.3 || g->speed > kFlick)); break;
    case Gestures::Apps: switcherDone(!cancelled); break;
    case Gestures::Spaces: spaceFollowEnd(cancelled, g->speedX); break;
    default: break;
    }
    g->kind = Gestures::None;
}

void Server::gesturePinchBegin(uint32_t t, uint32_t fingers) {
    Gestures* g = gest;
    g->swipe = false;
    g->scale = 1;
    if (fingers >= 3 && g->prefs.gLaunchpad && desktopFree(this)) {
        g->kind = Gestures::Pinch;
        return;
    }
    g->kind = Gestures::Client;
    wlr_pointer_gestures_v1_send_pinch_begin(pointerGestures, seat, t, fingers);
}

void Server::gesturePinchUpdate(uint32_t t, double dx, double dy, double scale, double rotation) {
    Gestures* g = gest;
    if (g->kind == Gestures::Client)
        wlr_pointer_gestures_v1_send_pinch_update(pointerGestures, seat, t, dx, dy, scale, rotation);
    else if (g->kind == Gestures::Pinch) g->scale = scale;
}

void Server::gesturePinchEnd(uint32_t t, bool cancelled) {
    Gestures* g = gest;
    if (g->kind == Gestures::Client) wlr_pointer_gestures_v1_send_pinch_end(pointerGestures, seat, t, cancelled);
    else if (g->kind == Gestures::Pinch && !cancelled) {
        if (g->scale < 0.72) launchpad(this, true);         // fingers together
        else if (g->scale > 1.4) launchpad(this, false);    // spread out
    }
    g->kind = Gestures::None;
}

void Server::setupGestures() {
    gest = new Gestures;
    gest->prefs.tap = envOn("VELOCITY_TAP", true);
    gest->prefs.natural = envOn("VELOCITY_NATURAL_SCROLL", true);
    pointerGestures = wlr_pointer_gestures_v1_create(dpy);
    Gestures* g = gest;
    g->swipeBegin.on(&cursor->events.swipe_begin, [this](void* d) {
        auto* e = static_cast<wlr_pointer_swipe_begin_event*>(d);
        gestureSwipeBegin(e->time_msec, e->fingers);
    });
    g->swipeUpdate.on(&cursor->events.swipe_update, [this](void* d) {
        auto* e = static_cast<wlr_pointer_swipe_update_event*>(d);
        gestureSwipeUpdate(e->time_msec, e->fingers, e->dx, e->dy);
    });
    g->swipeEnd.on(&cursor->events.swipe_end, [this](void* d) {
        auto* e = static_cast<wlr_pointer_swipe_end_event*>(d);
        gestureSwipeEnd(e->time_msec, e->cancelled);
    });
    g->pinchBegin.on(&cursor->events.pinch_begin, [this](void* d) {
        auto* e = static_cast<wlr_pointer_pinch_begin_event*>(d);
        gesturePinchBegin(e->time_msec, e->fingers);
    });
    g->pinchUpdate.on(&cursor->events.pinch_update, [this](void* d) {
        auto* e = static_cast<wlr_pointer_pinch_update_event*>(d);
        gesturePinchUpdate(e->time_msec, e->dx, e->dy, e->scale, e->rotation);
    });
    g->pinchEnd.on(&cursor->events.pinch_end, [this](void* d) {
        auto* e = static_cast<wlr_pointer_pinch_end_event*>(d);
        gesturePinchEnd(e->time_msec, e->cancelled);
    });
    // a finger resting (stops a kinetic scroll in GTK apps): always the app's
    g->holdBegin.on(&cursor->events.hold_begin, [this](void* d) {
        auto* e = static_cast<wlr_pointer_hold_begin_event*>(d);
        wlr_pointer_gestures_v1_send_hold_begin(pointerGestures, seat, e->time_msec, e->fingers);
    });
    g->holdEnd.on(&cursor->events.hold_end, [this](void* d) {
        auto* e = static_cast<wlr_pointer_hold_end_event*>(d);
        wlr_pointer_gestures_v1_send_hold_end(pointerGestures, seat, e->time_msec, e->cancelled);
    });
}

// tests: "swipe begin 3", "swipe update DX DY", "pinch update SCALE", "swipe end [cancel]"
void Server::gestureLine(const char* line) {
    char kind[8] = {}, what[8] = {};
    double a = 0, b = 0;
    int n = sscanf(line, "%7s %7s %lf %lf", kind, what, &a, &b);
    if (n < 2) return;
    uint32_t t = nowMs();
    bool swipe = !strcmp(kind, "swipe");
    bool cancel = strstr(line, "cancel") != nullptr;
    if (!strcmp(what, "begin"))
        swipe ? gestureSwipeBegin(t, n >= 3 ? (uint32_t)a : 3) : gesturePinchBegin(t, n >= 3 ? (uint32_t)a : 4);
    else if (!strcmp(what, "update")) swipe ? gestureSwipeUpdate(t, 3, a, b) : gesturePinchUpdate(t, 0, 0, a, 0);
    else if (!strcmp(what, "end")) swipe ? gestureSwipeEnd(t, cancel) : gesturePinchEnd(t, cancel);
}

} // namespace sc
