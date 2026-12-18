#include "platform/wayland.h"
#include "ext-background-effect-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"
// the generated header names an argument "namespace"
#define namespace namespace_
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#undef namespace
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "weston-desktop-shell-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <wayland-egl.h>
#include <xkbcommon/xkbcommon.h>

#include <EGL/eglext.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <linux/input-event-codes.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

namespace platform {

static double nowSec() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

#define DPY(d) static_cast<Display*>(d)
#define SURF(d) static_cast<Surface*>(d)

// ================================================================ listeners
static void wm_ping(void*, xdg_wm_base* b, uint32_t serial) { xdg_wm_base_pong(b, serial); }
static const xdg_wm_base_listener kWmBase = {wm_ping};

static void xsurf_configure(void* d, xdg_surface*, uint32_t serial) { SURF(d)->handleAck(serial); }
static const xdg_surface_listener kXdgSurface = {xsurf_configure};

static void top_configure(void* d, xdg_toplevel*, int32_t w, int32_t h, wl_array* st) {
    SURF(d)->handleConfigure(w, h, (const uint32_t*)st->data, st->size / sizeof(uint32_t));
}
static void top_close(void* d, xdg_toplevel*) { SURF(d)->handleClosed(); }
static void top_bounds(void*, xdg_toplevel*, int32_t, int32_t) {}
static void top_caps(void*, xdg_toplevel*, wl_array*) {}
static const xdg_toplevel_listener kToplevel = {top_configure, top_close, top_bounds, top_caps};

static void layer_configure(void* d, zwlr_layer_surface_v1*, uint32_t serial, uint32_t w, uint32_t h) {
    SURF(d)->handleLayerConfigure(serial, (int)w, (int)h);
}
static void layer_closed(void* d, zwlr_layer_surface_v1*) { SURF(d)->handleClosed(); }
static const zwlr_layer_surface_v1_listener kLayer = {layer_configure, layer_closed};

static void lock_surf_configure(void* d, ext_session_lock_surface_v1*, uint32_t serial, uint32_t w, uint32_t h) {
    SURF(d)->handleLayerConfigure(serial, (int)w, (int)h);
}
static const ext_session_lock_surface_v1_listener kLockSurf = {lock_surf_configure};
static void lock_locked(void* d, ext_session_lock_v1*) { static_cast<platform::Display*>(d)->handleLocked(true); }
static void lock_finished(void* d, ext_session_lock_v1*) { static_cast<platform::Display*>(d)->handleLocked(false); }
static const ext_session_lock_v1_listener kLock = {lock_locked, lock_finished};

static void surf_enter(void* d, wl_surface*, wl_output* o) { SURF(d)->handleEnter(o, true); }
static void surf_leave(void* d, wl_surface*, wl_output* o) { SURF(d)->handleEnter(o, false); }
static void surf_scale(void* d, wl_surface*, int32_t s) { SURF(d)->handleScale(s); }
static void surf_transform(void*, wl_surface*, uint32_t) {}
static const wl_surface_listener kSurface = {surf_enter, surf_leave, surf_scale, surf_transform};

static void frame_done(void* d, wl_callback* cb, uint32_t) {
    wl_callback_destroy(cb);
    SURF(d)->handleFrameDone();
}
static const wl_callback_listener kFrame = {frame_done};

static void ptr_enter(void* d, wl_pointer*, uint32_t serial, wl_surface* s, wl_fixed_t x, wl_fixed_t y) {
    DPY(d)->pointerEnter(s, serial, wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void ptr_leave(void* d, wl_pointer*, uint32_t, wl_surface* s) { DPY(d)->pointerLeave(s); }
static void ptr_motion(void* d, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    DPY(d)->pointerMotion(wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void ptr_button(void* d, wl_pointer*, uint32_t serial, uint32_t, uint32_t button, uint32_t state) {
    DPY(d)->pointerButton(serial, button, state == WL_POINTER_BUTTON_STATE_PRESSED);
}
static void ptr_axis(void* d, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t v) {
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) DPY(d)->pointerAxis(wl_fixed_to_double(v));
}
static void ptr_frame(void*, wl_pointer*) {}
static void ptr_axis_source(void*, wl_pointer*, uint32_t) {}
static void ptr_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {}
static void ptr_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}
static void ptr_axis_v120(void*, wl_pointer*, uint32_t, int32_t) {}
static void ptr_axis_dir(void*, wl_pointer*, uint32_t, uint32_t) {}
static const wl_pointer_listener kPointer = {ptr_enter, ptr_leave, ptr_motion, ptr_button, ptr_axis,
                                             ptr_frame, ptr_axis_source, ptr_axis_stop,
                                             ptr_axis_discrete, ptr_axis_v120, ptr_axis_dir};

static void tch_down(void* d, wl_touch*, uint32_t serial, uint32_t, wl_surface* s, int32_t id, wl_fixed_t x,
                     wl_fixed_t y) {
    DPY(d)->touchDown(serial, s, id, wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void tch_up(void* d, wl_touch*, uint32_t serial, uint32_t, int32_t id) { DPY(d)->touchUp(serial, id); }
static void tch_motion(void* d, wl_touch*, uint32_t, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    DPY(d)->touchMotion(id, wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void tch_frame(void*, wl_touch*) {}
static void tch_cancel(void* d, wl_touch*) { DPY(d)->touchCancel(); }
static void tch_shape(void*, wl_touch*, int32_t, wl_fixed_t, wl_fixed_t) {}
static void tch_orientation(void*, wl_touch*, int32_t, wl_fixed_t) {}
static const wl_touch_listener kTouch =
    {tch_down, tch_up, tch_motion, tch_frame, tch_cancel, tch_shape, tch_orientation};

static void kb_keymap(void* d, wl_keyboard*, uint32_t fmt, int32_t fd, uint32_t size) {
    if (fmt == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) DPY(d)->keymap(fd, size);
    else close(fd);
}
static void kb_enter(void* d, wl_keyboard*, uint32_t serial, wl_surface* s, wl_array*) {
    DPY(d)->keyboardEnter(s, serial);
}
static void kb_leave(void* d, wl_keyboard*, uint32_t, wl_surface* s) { DPY(d)->keyboardLeave(s); }
static void kb_key(void* d, wl_keyboard*, uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
    DPY(d)->key(serial, key, state == WL_KEYBOARD_KEY_STATE_PRESSED);
}
static void kb_mods(void* d, wl_keyboard*, uint32_t, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
    DPY(d)->modifiers(dep, lat, lock, grp);
}
static void kb_repeat(void* d, wl_keyboard*, int32_t rate, int32_t delay) { DPY(d)->repeatInfo(rate, delay); }
static const wl_keyboard_listener kKeyboard = {kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_repeat};

static void seat_caps(void* d, wl_seat*, uint32_t caps) { DPY(d)->seatCaps(caps); }
static void seat_name(void*, wl_seat*, const char*) {}
static const wl_seat_listener kSeat = {seat_caps, seat_name};

static int gOutputScale = 1;
static void out_geometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*,
                         int32_t) {}
static void out_mode(void* d, wl_output* o, uint32_t flags, int32_t w, int32_t h, int32_t) {
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) return;
    if (platform::OutputInfo* i = DPY(d)->outputInfo(o)) i->width = w, i->height = h;
}
static void out_done(void* d, wl_output* o) { DPY(d)->outputDone(o); }
static void out_scale(void* d, wl_output* o, int32_t s) {
    gOutputScale = std::max(gOutputScale, (int)s);
    if (platform::OutputInfo* i = DPY(d)->outputInfo(o)) i->scale = std::max(1, (int)s);
}
static void out_name(void* d, wl_output* o, const char* n) {
    if (platform::OutputInfo* i = DPY(d)->outputInfo(o)) i->name = n ? n : "";
}
static void out_description(void* d, wl_output* o, const char* n) {
    if (platform::OutputInfo* i = DPY(d)->outputInfo(o)) i->description = n ? n : "";
}
static const wl_output_listener kOutput = {out_geometry, out_mode, out_done, out_scale, out_name, out_description};

// xdg-output: the screen's place in the layout (wl_output.geometry says 0,0 on wlroots)
static void xo_pos(void* d, zxdg_output_v1* x, int32_t px, int32_t py) {
    if (platform::OutputInfo* i = DPY(d)->outputInfoXdg(x)) i->x = px, i->y = py;
}
static void xo_size(void* d, zxdg_output_v1* x, int32_t w, int32_t h) {
    if (platform::OutputInfo* i = DPY(d)->outputInfoXdg(x)) i->lw = w, i->lh = h;
}
static void xo_done(void* d, zxdg_output_v1* x) {   // before version 3 (from 3 on, wl_output.done ends the batch)
    if (platform::OutputInfo* i = DPY(d)->outputInfoXdg(x)) DPY(d)->outputDone(i->output);
}
static void xo_name(void*, zxdg_output_v1*, const char*) {}
static void xo_description(void*, zxdg_output_v1*, const char*) {}
static const zxdg_output_v1_listener kXdgOutput = {xo_pos, xo_size, xo_done, xo_name, xo_description};

static void blur_caps(void* d, ext_background_effect_manager_v1*, uint32_t caps) { DPY(d)->blurCapabilities(caps); }
static const ext_background_effect_manager_v1_listener kBlurMgr = {blur_caps};

static void sc_buffer(void* d, zwlr_screencopy_frame_v1*, uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride) {
    DPY(d)->scBuffer(fmt, w, h, stride);
}
static void sc_flags(void* d, zwlr_screencopy_frame_v1*, uint32_t flags) { DPY(d)->scFlags(flags); }
static void sc_ready(void* d, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t) { DPY(d)->scReady(); }
static void sc_failed(void* d, zwlr_screencopy_frame_v1*) { DPY(d)->scFailed(); }
static void sc_damage(void*, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t, uint32_t) {}
static void sc_dmabuf(void*, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t) {}
static void sc_done(void* d, zwlr_screencopy_frame_v1*) { DPY(d)->scBufferDone(); }
static const zwlr_screencopy_frame_v1_listener kScFrame = {
    sc_buffer, sc_flags, sc_ready, sc_failed, sc_damage, sc_dmabuf, sc_done
};

static void ws_configure(void* d, weston_desktop_shell*, uint32_t, wl_surface* s, int32_t w, int32_t h) {
    DPY(d)->westonConfigure(s, w, h);
}
static void ws_lock(void* d, weston_desktop_shell*) { DPY(d)->westonLock(); }
static void ws_grab_cursor(void* d, weston_desktop_shell*, uint32_t c) { DPY(d)->westonGrabCursor(c); }
static const weston_desktop_shell_listener kWestonShell = {ws_configure, ws_lock, ws_grab_cursor};

static void reg_global(void* d, wl_registry* r, uint32_t name, const char* iface, uint32_t ver) {
    DPY(d)->bindGlobal(r, name, iface, ver);
}
static void reg_remove(void* d, wl_registry*, uint32_t name) { DPY(d)->globalRemove(name); }
static const wl_registry_listener kRegistry = {reg_global, reg_remove};

// ================================================================== Display
void Display::bindGlobal(wl_registry* r, uint32_t name, const char* iface, uint32_t ver) {
    if (!strcmp(iface, wl_compositor_interface.name)) {
        compositorVersion_ = std::min(ver, 6u);
        compositor_ = (wl_compositor*)wl_registry_bind(r, name, &wl_compositor_interface, compositorVersion_);
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        shm_ = (wl_shm*)wl_registry_bind(r, name, &wl_shm_interface, 1);
    } else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        wmBase_ = (xdg_wm_base*)wl_registry_bind(r, name, &xdg_wm_base_interface, std::min(ver, 5u));
        xdg_wm_base_add_listener(wmBase_, &kWmBase, this);
    } else if (!strcmp(iface, wl_seat_interface.name) && !seat_) {
        seat_ = (wl_seat*)wl_registry_bind(r, name, &wl_seat_interface, std::min(ver, 5u));
        wl_seat_add_listener(seat_, &kSeat, this);
        makeDataDevice();
    } else if (!strcmp(iface, wl_data_device_manager_interface.name)) {
        dataMgr_ = (wl_data_device_manager*)wl_registry_bind(r, name, &wl_data_device_manager_interface,
                                                             std::min(ver, 3u));
        makeDataDevice();
    } else if (!strcmp(iface, ext_session_lock_manager_v1_interface.name)) {
        lockMgr_ = (ext_session_lock_manager_v1*)wl_registry_bind(r, name, &ext_session_lock_manager_v1_interface, 1);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
        layerShell_ = (zwlr_layer_shell_v1*)wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface,
                                                             std::min(ver, 4u));
    } else if (!strcmp(iface, wl_subcompositor_interface.name)) {
        subcompositor_ = (wl_subcompositor*)wl_registry_bind(r, name, &wl_subcompositor_interface, 1);
    } else if (!strcmp(iface, weston_desktop_shell_interface.name) && wantWestonShell_) {
        // only the client Weston launched as its shell may bind this (others
        // get a protocol error), hence wantWestonShell_
        westonShell_ = (weston_desktop_shell*)wl_registry_bind(r, name, &weston_desktop_shell_interface, 1);
        weston_desktop_shell_add_listener(westonShell_, &kWestonShell, this);
    } else if (!strcmp(iface, xdg_activation_v1_interface.name)) {
        activation_ = (xdg_activation_v1*)wl_registry_bind(r, name, &xdg_activation_v1_interface, 1);
    } else if (!strcmp(iface, ext_background_effect_manager_v1_interface.name)) {
        blurMgr_ = (ext_background_effect_manager_v1*)wl_registry_bind(r, name,
                                                                       &ext_background_effect_manager_v1_interface, 1);
        ext_background_effect_manager_v1_add_listener(blurMgr_, &kBlurMgr, this);
    } else if (!strcmp(iface, "zwlr_foreign_toplevel_manager_v1")) {
        bindForeignToplevels(r, name, ver);
    } else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name) && !screencopy_) {
        screencopyVer_ = std::min(ver, 3u);
        screencopy_ = (zwlr_screencopy_manager_v1*)wl_registry_bind(
            r, name, &zwlr_screencopy_manager_v1_interface, screencopyVer_);
    } else if (!strcmp(iface, wl_output_interface.name)) {
        auto* o = (wl_output*)wl_registry_bind(r, name, &wl_output_interface, std::min(ver, 4u));
        OutputInfo info;
        info.global = name;
        info.output = o;
        outputs_.push_back(info);
        wl_output_add_listener(o, &kOutput, this);
        if (!output_) output_ = o;
        if (xdgOutputs_) watchXdgOutput(outputs_.back());
    } else if (!strcmp(iface, zxdg_output_manager_v1_interface.name)) {
        xdgOutputs_ = (zxdg_output_manager_v1*)wl_registry_bind(r, name, &zxdg_output_manager_v1_interface,
                                                                std::min(ver, 3u));
        for (auto& i : outputs_) watchXdgOutput(i);
    }
}

void Display::watchXdgOutput(OutputInfo& i) {
    if (i.xdg || !xdgOutputs_) return;
    i.xdg = zxdg_output_manager_v1_get_xdg_output(xdgOutputs_, i.output);
    zxdg_output_v1_add_listener(i.xdg, &kXdgOutput, this);
}

OutputInfo* Display::outputInfoXdg(zxdg_output_v1* x) {
    for (auto& i : outputs_)
        if (i.xdg == x) return &i;
    return nullptr;
}

OutputInfo* Display::outputInfo(wl_output* o) {
    for (auto& i : outputs_)
        if (i.output == o) return &i;
    return nullptr;
}

void Display::outputDone(wl_output* o) {
    if (OutputInfo* i = outputInfo(o)) {
        if (i->name.empty()) i->name = "output-" + std::to_string(i->global);   // wl_output before version 4
        if (!i->xdg || i->lw <= 0 || i->lh <= 0) {   // no xdg-output (yet): the mode at the integer scale
            i->lw = i->width / std::max(1, i->scale);
            i->lh = i->height / std::max(1, i->scale);
        }
        i->ready = true;
        outputsChanged_ = true;
    }
}

void Display::globalRemove(uint32_t name) {
    for (auto it = outputs_.begin(); it != outputs_.end(); ++it) {
        if (it->global != name) continue;
        wl_output* o = it->output;
        if (it->xdg) zxdg_output_v1_destroy(it->xdg);
        outputs_.erase(it);
        if (output_ == o) output_ = outputs_.empty() ? nullptr : outputs_.front().output;
        for (auto& sf : surfaces_) sf->on_.erase(std::remove(sf->on_.begin(), sf->on_.end(), o), sf->on_.end());
        outputsChanged_ = true;   // the shell drops what it had on it (the compositor closes those too)
        if (wl_output_get_version(o) >= 3) wl_output_release(o);
        else wl_output_destroy(o);
        return;
    }
}

void Display::blurCapabilities(uint32_t caps) {
    if (blurCapsKnown_ && caps != blurCaps_) graphicsChanged_ = true;
    blurCaps_ = caps;
    blurCapsKnown_ = true;
}

bool Display::lite() const {
    static const bool env = [] {
        const char* g = getenv("VELOCITY_GRAPHICS");
        return g && !strcmp(g, "lite");
    }();
    // the compositor says (and may change its mind: System Settings' Graphics); else what we were started with
    if (blurMgr_ && blurCapsKnown_) return blurCaps_ == 0;
    return env;
}

void Display::seatCaps(uint32_t caps) {
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer_) {
        pointer_ = wl_seat_get_pointer(seat_);
        wl_pointer_add_listener(pointer_, &kPointer, this);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard_) {
        keyboard_ = wl_seat_get_keyboard(seat_);
        wl_keyboard_add_listener(keyboard_, &kKeyboard, this);
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch_) {
        touch_ = wl_seat_get_touch(seat_);
        wl_touch_add_listener(touch_, &kTouch, this);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && touch_) {
        touchCancel();
        wl_touch_release(touch_);
        touch_ = nullptr;
    }
}

bool Display::connect(int scale) {
    forcedScale_ = scale;
    // Weston hands its shell client an already-open socket (WAYLAND_SOCKET,
    // consumed by wl_display_connect); nothing else of ours is started so
    wantWestonShell_ = getenv("WAYLAND_SOCKET") && !getenv("VELOCITY_NO_WESTON_SHELL");
    display_ = wl_display_connect(nullptr);
    if (!display_) {
        fprintf(stderr, "[wl] cannot connect to Wayland display (WAYLAND_DISPLAY=%s)\n",
                getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "unset");
        return false;
    }
    registry_ = wl_display_get_registry(display_);
    wl_registry_add_listener(registry_, &kRegistry, this);
    wl_display_roundtrip(display_);
    wl_display_roundtrip(display_);
    if (!compositor_ || !wmBase_) {
        fprintf(stderr, "[wl] compositor lacks wl_compositor or xdg_wm_base\n");
        return false;
    }
    outputScale_ = std::max(1, gOutputScale);
    if (westonShell_) {
        if (!subcompositor_ || !output_) {
            fprintf(stderr, "[wl] weston shell needs wl_subcompositor and an output\n");
            return false;
        }
        // Weston points the pointer at this surface during move/resize grabs
        grabSurface_ = wl_compositor_create_surface(compositor_);
        weston_desktop_shell_set_grab_surface(westonShell_, grabSurface_);
        weston_desktop_shell_set_panel_position(westonShell_, WESTON_DESKTOP_SHELL_PANEL_POSITION_TOP);
    }
    xkbCtx_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (shm_) cursorSurface_ = wl_compositor_create_surface(compositor_);

    eglDisplay_ = eglGetDisplay((EGLNativeDisplayType)display_);
    if (eglDisplay_ == EGL_NO_DISPLAY || !eglInitialize(eglDisplay_, nullptr, nullptr)) {
        fprintf(stderr, "[egl] eglInitialize failed\n");
        return false;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    // 8-bit alpha everywhere: windows have see-through shadow margins and
    // rounded corners, layer surfaces are mostly transparent.
    const EGLint cfgAttrs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                               EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                               EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                               EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(eglDisplay_, cfgAttrs, &eglConfig_, 1, &n) || n == 0) {
        fprintf(stderr, "[egl] no suitable config\n");
        return false;
    }
    const EGLint ctxAttrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    eglContext_ = eglCreateContext(eglDisplay_, eglConfig_, EGL_NO_CONTEXT, ctxAttrs);
    if (eglContext_ == EGL_NO_CONTEXT) {
        fprintf(stderr, "[egl] cannot create GLES3 context\n");
        return false;
    }
    // GL objects can be created before any surface exists
    eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, eglContext_);
    return true;
}

Display::~Display() {
    while (!surfaces_.empty()) destroy(surfaces_.back().get());
    if (eglDisplay_ != EGL_NO_DISPLAY) {
        eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (eglContext_ != EGL_NO_CONTEXT) eglDestroyContext(eglDisplay_, eglContext_);
        eglTerminate(eglDisplay_);
    }
    if (cursorSurface_) wl_surface_destroy(cursorSurface_);
    scCleanup();
    if (screencopy_) zwlr_screencopy_manager_v1_destroy(screencopy_);
    if (grabSurface_) wl_surface_destroy(grabSurface_);
    if (cursorTheme_) wl_cursor_theme_destroy(cursorTheme_);
    if (xkbState_) xkb_state_unref(xkbState_);
    if (xkbKeymap_) xkb_keymap_unref(xkbKeymap_);
    if (xkbCtx_) xkb_context_unref(xkbCtx_);
    if (display_) wl_display_disconnect(display_);
}

void Display::scCleanup() {
    if (sc_.frame) { zwlr_screencopy_frame_v1_destroy(sc_.frame); sc_.frame = nullptr; }
    if (sc_.buffer) { wl_buffer_destroy(sc_.buffer); sc_.buffer = nullptr; }
    if (sc_.data) { munmap(sc_.data, sc_.size); sc_.data = nullptr; }
    sc_.size = 0;
    sc_.fmt = sc_.w = sc_.h = sc_.stride = 0;
    sc_.yInvert = sc_.copied = false;
    sc_.inFlight = false;
}

bool Display::captureRow(int x, int y, int w, std::function<void(int, const unsigned char*)> done) {
    if (!hasScreencopy() || sc_.inFlight || w <= 0) return false;
    sc_.inFlight = true;
    sc_.fmt = sc_.w = sc_.h = sc_.stride = 0;
    sc_.yInvert = sc_.copied = false;
    sc_.cb = std::move(done);
    sc_.frame = zwlr_screencopy_manager_v1_capture_output_region(screencopy_, 0, output_, x, y, w, 1);
    if (!sc_.frame) {
        sc_.inFlight = false;
        sc_.cb = nullptr;
        return false;
    }
    zwlr_screencopy_frame_v1_add_listener(sc_.frame, &kScFrame, this);
    wl_display_flush(display_);
    return true;
}

void Display::scStartCopy() {
    if (!sc_.inFlight || sc_.copied || !sc_.frame || sc_.w == 0 || sc_.h == 0 || sc_.stride == 0) return;
    sc_.copied = true;
    sc_.size = (size_t)sc_.stride * sc_.h;
    int fd = memfd_create("velocity-dock-probe", MFD_CLOEXEC);
    if (fd < 0) { scFailed(); return; }
    if (ftruncate(fd, (off_t)sc_.size) < 0) { close(fd); scFailed(); return; }
    sc_.data = mmap(nullptr, sc_.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sc_.data == MAP_FAILED) { sc_.data = nullptr; close(fd); scFailed(); return; }
    wl_shm_pool* pool = wl_shm_create_pool(shm_, fd, (int32_t)sc_.size);
    sc_.buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)sc_.w, (int32_t)sc_.h, (int32_t)sc_.stride, sc_.fmt);
    wl_shm_pool_destroy(pool);
    close(fd);
    if (!sc_.buffer) { scFailed(); return; }
    zwlr_screencopy_frame_v1_copy(sc_.frame, sc_.buffer);
    wl_display_flush(display_);
}

void Display::scBuffer(uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride) {
    if (sc_.w) return;   // first shm offer
    sc_.fmt = fmt;
    sc_.w = w;
    sc_.h = h;
    sc_.stride = stride;
    if (screencopyVer_ < 3) scStartCopy();
}

void Display::scFlags(uint32_t flags) {
    sc_.yInvert = (flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
}

void Display::scBufferDone() {
    scStartCopy();
}

void Display::scReady() {
    std::vector<unsigned char> rgb;
    int w = (int)sc_.w;
    if (sc_.data && w > 0 && sc_.h > 0) {
        rgb.resize((size_t)w * 3);
        const unsigned char* row = (const unsigned char*)sc_.data;
        bool bgr = (sc_.fmt == WL_SHM_FORMAT_ARGB8888 || sc_.fmt == WL_SHM_FORMAT_XRGB8888);
        for (int x = 0; x < w; x++) {
            const unsigned char* p = row + x * 4;
            if (bgr) { rgb[x * 3] = p[2]; rgb[x * 3 + 1] = p[1]; rgb[x * 3 + 2] = p[0]; }
            else     { rgb[x * 3] = p[0]; rgb[x * 3 + 1] = p[1]; rgb[x * 3 + 2] = p[2]; }
        }
    }
    auto cb = std::move(sc_.cb);
    sc_.cb = nullptr;
    scCleanup();
    if (cb) cb(w, rgb.empty() ? nullptr : rgb.data());
}

void Display::scFailed() {
    auto cb = std::move(sc_.cb);
    sc_.cb = nullptr;
    scCleanup();
    if (cb) cb(0, nullptr);
}

Surface* Display::create(const SurfaceConfig& cfg) {
    auto s = std::make_unique<Surface>();
    s->d_ = this;
    s->cfg_ = cfg;
    s->scale_ = forcedScale_ > 0 ? forcedScale_ : outputScale_;
    s->surface_ = wl_compositor_create_surface(compositor_);
    wl_surface_add_listener(s->surface_, &kSurface, s.get());

    if (cfg.role == Role::Layer && westonShell_) {
        bool top = cfg.anchor & AnchorTop, bottom = cfg.anchor & AnchorBottom;
        if (cfg.layer == Layer::Background) {
            s->westonRole_ = 1;
            weston_desktop_shell_set_background(westonShell_, output_, s->surface_);
        } else if (!westonPanel_ && top && !bottom) {
            s->westonRole_ = 2;
            westonPanel_ = s.get();
            weston_desktop_shell_set_panel(westonShell_, output_, s->surface_);
        } else if (westonPanel_) {
            s->westonRole_ = 3;
            s->sub_ = wl_subcompositor_get_subsurface(subcompositor_, s->surface_, westonPanel_->surface_);
            wl_subsurface_set_desync(s->sub_);
            s->placeOnPanel();
        } else {
            fprintf(stderr, "[wl] weston shell: create the panel (top bar) before other layer surfaces\n");
        }
    } else if (cfg.role == Role::Lock) {
        if (lock_ && cfg.output) {
            s->lockSurf_ = ext_session_lock_v1_get_lock_surface(lock_, s->surface_, cfg.output);
            ext_session_lock_surface_v1_add_listener(s->lockSurf_, &kLockSurf, s.get());
        } else {
            fprintf(stderr, "[wl] a lock surface needs the lock (lockSession) and a screen\n");
            s->closed_ = true;
        }
    } else if (cfg.role == Role::Layer && layerShell_) {
        s->layer_ = zwlr_layer_shell_v1_get_layer_surface(layerShell_, s->surface_, cfg.output,
                                                          (uint32_t)cfg.layer, cfg.ns.c_str());
        zwlr_layer_surface_v1_add_listener(s->layer_, &kLayer, s.get());
        zwlr_layer_surface_v1_set_size(s->layer_, std::max(0, cfg.width), std::max(0, cfg.height));
        zwlr_layer_surface_v1_set_anchor(s->layer_, cfg.anchor);
        zwlr_layer_surface_v1_set_exclusive_zone(s->layer_, cfg.exclusive);
        zwlr_layer_surface_v1_set_keyboard_interactivity(s->layer_, (uint32_t)cfg.keyboard);
    } else {
        s->xdgSurface_ = xdg_wm_base_get_xdg_surface(wmBase_, s->surface_);
        xdg_surface_add_listener(s->xdgSurface_, &kXdgSurface, s.get());
        s->toplevel_ = xdg_surface_get_toplevel(s->xdgSurface_);
        xdg_toplevel_add_listener(s->toplevel_, &kToplevel, s.get());
        xdg_toplevel_set_title(s->toplevel_, cfg.title.c_str());
        xdg_toplevel_set_app_id(s->toplevel_, cfg.appId.c_str());
        if (cfg.role == Role::Fullscreen) {
            xdg_toplevel_set_fullscreen(s->toplevel_, nullptr);
        } else {
            if (cfg.minW > 0 || cfg.minH > 0) xdg_toplevel_set_min_size(s->toplevel_, cfg.minW, cfg.minH);
            if (cfg.fullscreen) xdg_toplevel_set_fullscreen(s->toplevel_, nullptr);
            s->width_ = (int)std::lround(cfg.width + cfg.marginL + cfg.marginR);
            s->height_ = (int)std::lround(cfg.height + cfg.marginT + cfg.marginB);
            s->applyGeometry();
        }
    }
    if (s->scale_ > 1) wl_surface_set_buffer_scale(s->surface_, s->scale_);
    // (a lock surface waits for its configure: committing it without a picture is a protocol error)
    if (!s->lockSurf_) wl_surface_commit(s->surface_);
    else wl_display_flush(display_);
    surfaces_.push_back(std::move(s));
    return surfaces_.back().get();
}

void Display::destroy(Surface* s) {
    auto it = std::find_if(surfaces_.begin(), surfaces_.end(), [&](auto& p) { return p.get() == s; });
    if (it == surfaces_.end()) return;
    if (pointerFocus_ == s) pointerFocus_ = nullptr;
    if (tch_.surf == s) {
        tch_.surf = nullptr;
        tch_.phase = TouchState::Idle;
        tch_.id = -1;
    }
    if (tch_.flingSurf == s) tch_.flingSurf = nullptr;
    if (keyboardFocus_ == s) keyboardFocus_ = nullptr;
    if (dndSurface_ == s) dndSurface_ = nullptr;
    if (s->eglSurface_ != EGL_NO_SURFACE) {
        eglMakeCurrent(eglDisplay_, EGL_NO_SURFACE, EGL_NO_SURFACE, eglContext_);
        eglDestroySurface(eglDisplay_, s->eglSurface_);
    }
    if (s->eglWindow_) wl_egl_window_destroy(s->eglWindow_);
    if (s->blur_) ext_background_effect_surface_v1_destroy(s->blur_);
    if (s->layer_) zwlr_layer_surface_v1_destroy(s->layer_);
    if (s->lockSurf_) ext_session_lock_surface_v1_destroy(s->lockSurf_);
    if (s->sub_) wl_subsurface_destroy(s->sub_);
    if (westonPanel_ == s) westonPanel_ = nullptr;
    if (s->toplevel_) xdg_toplevel_destroy(s->toplevel_);
    if (s->xdgSurface_) xdg_surface_destroy(s->xdgSurface_);
    if (s->surface_) wl_surface_destroy(s->surface_);
    surfaces_.erase(it);
    wl_display_flush(display_);
}

bool Display::lockSession() {
    if (!lockMgr_ || lock_) return false;
    lock_ = ext_session_lock_manager_v1_lock(lockMgr_);
    ext_session_lock_v1_add_listener(lock_, &kLock, this);
    lockState_ = LockState::Waiting;
    while (lockState_ == LockState::Waiting && wl_display_dispatch(display_) != -1) {}
    return lockState_ == LockState::Locked;
}

void Display::unlockSession() {
    if (!lock_) return;
    if (lockState_ == LockState::Locked) ext_session_lock_v1_unlock_and_destroy(lock_);
    else ext_session_lock_v1_destroy(lock_);
    lock_ = nullptr;
    lockState_ = LockState::None;
    wl_display_roundtrip(display_);
}

bool Display::waitConfigured(Surface* s) {
    while (!s->configured_ && !s->closed_ && wl_display_dispatch(display_) != -1) {}
    return s->configured_;
}

Surface* Display::find(wl_surface* ws) const {
    for (auto& s : surfaces_)
        if (s->surface_ == ws) return s.get();
    return nullptr;
}

// -------------------------------------------------------------------- input
void Display::setCursorImage(const char* name) {
    if (!pointer_ || !cursorSurface_ || !shm_) return;
    int sc = pointerFocus_ ? pointerFocus_->scale_ : outputScale_;
    if (!cursorTheme_ || cursorScale_ != sc) {
        if (cursorTheme_) wl_cursor_theme_destroy(cursorTheme_);
        const char* theme = getenv("XCURSOR_THEME");
        const char* sz = getenv("XCURSOR_SIZE");
        cursorTheme_ = wl_cursor_theme_load(theme, (sz ? atoi(sz) : 24) * sc, shm_);
        cursorScale_ = sc;
    }
    if (!cursorTheme_) return;
    wl_cursor* c = wl_cursor_theme_get_cursor(cursorTheme_, name);
    if (!c) c = wl_cursor_theme_get_cursor(cursorTheme_, "left_ptr");
    if (!c) c = wl_cursor_theme_get_cursor(cursorTheme_, "default");
    if (!c || c->image_count == 0) return;
    wl_cursor_image* img = c->images[0];
    wl_surface_set_buffer_scale(cursorSurface_, sc);
    wl_pointer_set_cursor(pointer_, pointerSerial_, cursorSurface_, img->hotspot_x / sc, img->hotspot_y / sc);
    wl_surface_attach(cursorSurface_, wl_cursor_image_get_buffer(img), 0, 0);
    wl_surface_damage(cursorSurface_, 0, 0, img->width, img->height);
    wl_surface_commit(cursorSurface_);
    cursorName_ = name;
}

void Display::pointerEnter(wl_surface* ws, uint32_t serial, float x, float y) {
    pointerFocus_ = find(ws);
    pointerSerial_ = serial;
    cursorName_.clear();
    setCursorImage(ws && ws == grabSurface_ ? grabCursor_ : "left_ptr");
    pointerMotion(x, y);
}

void Display::pointerLeave(wl_surface* ws) {
    Surface* s = find(ws);
    if (s && s->onInput) s->onInput({EventType::Leave, -1, -1});
    if (pointerFocus_ == s) pointerFocus_ = nullptr;
}

void Display::pointerMotion(float x, float y) {
    px_ = x;
    py_ = y;
    if (pointerFocus_ && pointerFocus_->onInput) pointerFocus_->onInput({EventType::Motion, x, y});
}

void Display::pointerButton(uint32_t serial, uint32_t button, bool pressed) {
    inputSerial_ = serial;
    if (pressed) pressSerial_ = serial;
    if (!pointerFocus_ || !pointerFocus_->onInput) return;
    InputEvent e{EventType::Button, px_, py_};
    e.button = button;
    e.pressed = pressed;
    if (xkbState_) {   // shift-click, ⌘-click
        e.ctrl = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
        e.alt = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
        e.shift = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
        e.super = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0;
    }
    pointerFocus_->onInput(e);
}

// ================================================================== touch
// One finger, as the pointer. It goes down: the pointer moves there (hover). It comes up without having
// moved: a click; held still for half a second: a right-click (the context menu). It moves more than a few
// pixels: the surface's onTouchPan says whether that scrolls (Scroll events, then a fling that slows down)
// or drags (the button pressed where it went down - a slider, a titlebar, a file - then Motion).
static constexpr float kTouchSlop = 9;            // px before a finger counts as moving
static constexpr double kLongPress = 0.55;        // s
static constexpr float kPxPerScroll = 2.5f;       // the apps' scroll(dy) moves dy * 2.5 px

void Display::touchEmit(InputEvent e) {
    Surface* s = tch_.surf;
    if (!s || !s->onInput) return;
    e.touch = true;
    s->onInput(e);
}

void Display::touchPress(uint32_t button) {
    inputSerial_ = pressSerial_ = tch_.serial;   // move / resize / drag and drop from this touch
    InputEvent e{EventType::Button, tch_.x0, tch_.y0};
    e.button = button;
    e.pressed = true;
    touchEmit(e);
}

void Display::touchDown(uint32_t serial, wl_surface* ws, int32_t id, float x, float y) {
    if (tch_.phase != TouchState::Idle && tch_.id != id) return;   // a second finger: not the pointer
    tch_.flingSurf = nullptr;                                        // a finger stops a fling
    tch_.phase = TouchState::Pending;
    tch_.id = id;
    tch_.surf = find(ws);
    tch_.serial = serial;
    inputSerial_ = serial;
    tch_.x0 = tch_.x = x;
    tch_.y0 = tch_.y = y;
    tch_.t0 = tch_.tLast = nowSec();
    tch_.vy = 0;
    touchEmit({EventType::Motion, x, y});
}

void Display::touchMotion(int32_t id, float x, float y) {
    if (id != tch_.id || tch_.phase == TouchState::Idle) return;
    double t = nowSec();
    float dy = y - tch_.y;
    if (t > tch_.tLast) {   // smoothed, for the fling
        float v = dy / (float)(t - tch_.tLast);
        tch_.vy = tch_.vy * 0.4f + v * 0.6f;
    }
    tch_.tLast = t;
    float px = tch_.x, py = tch_.y;
    tch_.x = x;
    tch_.y = y;
    switch (tch_.phase) {
    case TouchState::Pending: {
        float dx0 = x - tch_.x0, dy0 = y - tch_.y0;
        if (std::hypot(dx0, dy0) < kTouchSlop) return;
        Surface* s = tch_.surf;
        bool pan = s && s->onTouchPan ? s->onTouchPan(tch_.x0, tch_.y0, dx0, dy0) : std::fabs(dy0) > std::fabs(dx0);
        if (pan) {
            tch_.phase = TouchState::Pan;
            InputEvent e{EventType::Scroll, tch_.x0, tch_.y0};
            e.scroll = -dy0 / kPxPerScroll;
            touchEmit(e);
        } else {
            tch_.phase = TouchState::Drag;
            touchPress(BTN_LEFT);
            touchEmit({EventType::Motion, x, y});
        }
        return;
    }
    case TouchState::Pan: {
        (void)px;
        InputEvent e{EventType::Scroll, tch_.x0, tch_.y0};
        e.scroll = -(y - py) / kPxPerScroll;
        if (e.scroll != 0) touchEmit(e);
        return;
    }
    case TouchState::Drag:
        touchEmit({EventType::Motion, x, y});
        return;
    default:
        return;
    }
}

void Display::touchUp(uint32_t serial, int32_t id) {
    if (id != tch_.id) return;
    inputSerial_ = serial;
    auto phase = tch_.phase;
    tch_.phase = TouchState::Idle;
    tch_.id = -1;
    InputEvent rel{EventType::Button, tch_.x, tch_.y};
    rel.button = BTN_LEFT;
    switch (phase) {
    case TouchState::Pending:   // a tap
        touchPress(BTN_LEFT);
        rel.x = tch_.x0;
        rel.y = tch_.y0;
        touchEmit(rel);
        break;
    case TouchState::Drag:
        touchEmit(rel);
        break;
    case TouchState::Pan:
        // a flick keeps it going, slowing down; a finger that stopped first does not
        if (std::fabs(tch_.vy) > 250 && nowSec() - tch_.tLast < 0.08) {
            tch_.flingSurf = tch_.surf;
            tch_.flingV = std::clamp(tch_.vy, -6000.f, 6000.f);
            tch_.flingX = tch_.x0;
            tch_.flingY = tch_.y0;
            tch_.flingT = nowSec();
            return;   // the hover stays (what scrolls) until it stops
        }
        break;
    default:
        break;
    }
    touchEmit({EventType::Leave, -1, -1});   // no finger, no hover
}

void Display::touchCancel() {
    // the compositor took the touch (a window being moved by it): let go of what it was pressing
    if (tch_.phase == TouchState::Drag) {
        InputEvent rel{EventType::Button, tch_.x, tch_.y};
        rel.button = BTN_LEFT;
        touchEmit(rel);
    }
    if (tch_.phase != TouchState::Idle) touchEmit({EventType::Leave, -1, -1});
    tch_.phase = TouchState::Idle;
    tch_.id = -1;
}

// the run loop, while a finger is down or a fling is going: the long press, the fling's frames
void Display::touchFling() {
    double t = nowSec();
    if (tch_.phase == TouchState::Pending && t - tch_.t0 >= kLongPress) {
        tch_.phase = TouchState::Done;   // nothing more from this finger
        touchPress(BTN_RIGHT);
        InputEvent rel{EventType::Button, tch_.x0, tch_.y0};
        rel.button = BTN_RIGHT;
        touchEmit(rel);
    }
    if (!tch_.flingSurf) return;
    if (std::none_of(surfaces_.begin(), surfaces_.end(), [&](auto& p) { return p.get() == tch_.flingSurf; })) {
        tch_.flingSurf = nullptr;
        return;
    }
    double dt = std::min(0.05, t - tch_.flingT);
    tch_.flingT = t;
    Surface* s = tch_.flingSurf;
    if (s->onInput) {
        InputEvent e{EventType::Scroll, tch_.flingX, tch_.flingY};
        e.scroll = -tch_.flingV * (float)dt / kPxPerScroll;
        e.touch = true;
        if (e.scroll != 0) s->onInput(e);
    }
    tch_.flingV *= (float)std::exp(-dt * 3.2);
    if (std::fabs(tch_.flingV) < 40) {
        tch_.flingSurf = nullptr;
        if (s->onInput) {
            InputEvent e{EventType::Leave, -1, -1};
            e.touch = true;
            s->onInput(e);
        }
    }
}

void Display::pointerAxis(float v) {
    if (!pointerFocus_ || !pointerFocus_->onInput) return;
    InputEvent e{EventType::Scroll, px_, py_};
    e.scroll = v;
    if (xkbState_) {   // Ctrl+scroll zooms in Preview, etc.
        e.ctrl = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
        e.alt = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
        e.shift = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
        e.super = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0;
    }
    pointerFocus_->onInput(e);
}

void Display::keyboardEnter(wl_surface* ws, uint32_t serial) {
    keyboardFocus_ = find(ws);
    inputSerial_ = serial;
}

void Display::keyboardLeave(wl_surface* ws) {
    if (keyboardFocus_ && keyboardFocus_->surface_ == ws) keyboardFocus_ = nullptr;
    repeatKey_ = 0;
}

void Display::keymap(int fd, uint32_t size) {
    char* map = (char*)mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    if (xkbState_) xkb_state_unref(xkbState_);
    if (xkbKeymap_) xkb_keymap_unref(xkbKeymap_);
    xkbKeymap_ = xkb_keymap_new_from_string(xkbCtx_, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    xkbState_ = xkbKeymap_ ? xkb_state_new(xkbKeymap_) : nullptr;
}

bool Display::capsLock() const {
    return xkbState_ && xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0;
}

void Display::modifiers(uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
    bool alt = altHeld();
    if (xkbState_) xkb_state_update_mask(xkbState_, dep, lat, lock, 0, 0, group);
    // ⌥ pressed or let go alone: menus show (or hide) their Option items
    // (velocity-compositor also tells a layer surface clicked without the keyboard: the Dock's menus)
    if (altHeld() != alt) {
        if (keyboardFocus_) keyboardFocus_->requestRedraw();
        else if (pointerFocus_) pointerFocus_->requestRedraw();
    }
}

bool Display::altHeld() const {
    return xkbState_ && xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
}

void Display::emitKey(uint32_t key, bool pressed) {
    if (!xkbState_ || !keyboardFocus_ || !keyboardFocus_->onInput) return;
    InputEvent e{EventType::Key, px_, py_};
    e.pressed = pressed;
    e.keysym = xkb_state_key_get_one_sym(xkbState_, key + 8);
    e.utf32 = xkb_state_key_get_utf32(xkbState_, key + 8);
    {
        const xkb_keysym_t* syms = nullptr;
        int n = xkb_keymap_key_get_syms_by_level(xkbKeymap_, key + 8, 0, 0, &syms);
        e.latin = n > 0 ? syms[0] : e.keysym;
    }
    e.ctrl = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    e.alt = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0;
    e.shift = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0;
    e.super = xkb_state_mod_name_is_active(xkbState_, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0;
    keyboardFocus_->onInput(e);
}

void Display::key(uint32_t serial, uint32_t key, bool pressed) {
    inputSerial_ = serial;
    emitKey(key, pressed);
    if (pressed && xkbKeymap_ && xkb_keymap_key_repeats(xkbKeymap_, key + 8) && repeatRate_ > 0) {
        repeatKey_ = key;
        repeatNext_ = nowSec() + repeatDelay_ / 1000.0;
    } else if (!pressed && key == repeatKey_) {
        repeatKey_ = 0;
    }
}

// --------------------------------------------------------------- activation
struct TokenReq { std::function<void(std::string)> done; };
static void token_done(void* d, xdg_activation_token_v1* t, const char* token) {
    auto* req = static_cast<TokenReq*>(d);
    req->done(token ? token : "");
    xdg_activation_token_v1_destroy(t);
    delete req;
}
static const xdg_activation_token_v1_listener kToken = {token_done};

void Display::activationToken(Surface* from, const std::string& appId, std::function<void(std::string)> done) {
    if (!activation_) { done(""); return; }
    xdg_activation_token_v1* t = xdg_activation_v1_get_activation_token(activation_);
    xdg_activation_token_v1_add_listener(t, &kToken, new TokenReq{std::move(done)});
    if (seat_ && inputSerial_) xdg_activation_token_v1_set_serial(t, inputSerial_, seat_);
    if (from && from->surface_) xdg_activation_token_v1_set_surface(t, from->surface_);
    if (!appId.empty()) xdg_activation_token_v1_set_app_id(t, appId.c_str());
    xdg_activation_token_v1_commit(t);
    wl_display_flush(display_);
}

void Display::activate(Surface* s, const std::string& token) {
    if (!activation_ || !s || token.empty()) return;
    xdg_activation_v1_activate(activation_, token.c_str(), s->surface_);
    wl_display_flush(display_);
}

// --------------------------------------------------------------------- loop
void Display::watch(int fd, std::function<void()> cb) { watches_.push_back({fd, std::move(cb)}); }
void Display::unwatch(int fd) {
    watches_.erase(std::remove_if(watches_.begin(), watches_.end(), [&](auto& w) { return w.fd == fd; }),
                   watches_.end());
}

// ---------------------------------------------------------- weston shell
void Display::westonConfigure(wl_surface* ws, int w, int h) {
    // sent for the background and the panel with the output's size
    if (w > 0 && h > 0) { outW_ = w; outH_ = h; }
    Surface* s = find(ws);
    if (!s) return;
    int nw = s->cfg_.width > 0 ? s->cfg_.width : w;
    int nh = s->cfg_.height > 0 ? s->cfg_.height : h;
    bool changed = nw != s->width_ || nh != s->height_ || !s->configured_;
    s->width_ = nw;
    s->height_ = nh;
    s->configured_ = true;
    if (changed) {
        if (s->eglWindow_) wl_egl_window_resize(s->eglWindow_, nw * s->scale_, nh * s->scale_, 0, 0);
        if (s->onResize) s->onResize(nw, nh);
    }
    s->dirty_ = true;
    for (auto& o : surfaces_)
        if (o->westonRole_ == 3) o->placeOnPanel();
}

void Display::westonGrabCursor(uint32_t c) {
    switch (c) {
    case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_TOP: grabCursor_ = "top_side"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_BOTTOM: grabCursor_ = "bottom_side"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_LEFT: grabCursor_ = "left_side"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_RIGHT: grabCursor_ = "right_side"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_TOP_LEFT: grabCursor_ = "top_left_corner"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_TOP_RIGHT: grabCursor_ = "top_right_corner"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_BOTTOM_LEFT: grabCursor_ = "bottom_left_corner"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_RESIZE_BOTTOM_RIGHT: grabCursor_ = "bottom_right_corner"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_MOVE: grabCursor_ = "grabbing"; break;
    case WESTON_DESKTOP_SHELL_CURSOR_BUSY: grabCursor_ = "watch"; break;
    default: grabCursor_ = "left_ptr"; break;
    }
}

// no lock screen yet: let Weston resume right away
void Display::westonLock() { weston_desktop_shell_unlock(westonShell_); }

// Subsurfaces of the panel get the layer-shell geometry by hand: the panel
// sits at the output's top-left, so panel-relative = output coordinates.
void Surface::placeOnPanel() {
    if (!sub_ || d_->outW_ <= 0) return;
    int ow = d_->outW_, oh = d_->outH_;
    uint32_t a = cfg_.anchor;
    int w = cfg_.width > 0 ? cfg_.width : ow, h = cfg_.height > 0 ? cfg_.height : oh;
    int x = (a & AnchorLeft) ? 0 : (a & AnchorRight) ? ow - w : (ow - w) / 2;
    int y = (a & AnchorTop) ? 0 : (a & AnchorBottom) ? oh - h : (oh - h) / 2;
    wl_subsurface_set_position(sub_, x, y);
    bool changed = w != width_ || h != height_ || !configured_;
    width_ = w;
    height_ = h;
    configured_ = true;
    if (changed) {
        if (eglWindow_) wl_egl_window_resize(eglWindow_, width_ * scale_, height_ * scale_, 0, 0);
        if (onResize) onResize(width_, height_);
    }
    dirty_ = true;
    // the position takes effect with the panel's next commit
    if (d_->westonPanel_) d_->westonPanel_->dirty_ = true;
}

void Display::render(Surface& s) {
    if (!s.eglSurface_) s.ensureEgl();
    if (!s.eglSurface_) return;
    eglMakeCurrent(eglDisplay_, s.eglSurface_, s.eglSurface_, eglContext_);
    s.dirty_ = false;
    s.rendering_ = true;
    if (s.onRender) s.onRender();
    s.rendering_ = false;
    wl_callback* cb = wl_surface_frame(s.surface_);
    wl_callback_add_listener(cb, &kFrame, &s);
    s.framePending_ = true;
    eglSwapBuffers(eglDisplay_, s.eglSurface_);   // attaches + commits
    if (westonShell_ && !westonReady_ && s.westonRole_ == 2) {
        westonReady_ = true;
        weston_desktop_shell_desktop_ready(westonShell_);
    }
}

void Display::run(const std::function<void()>& tick, int idleMs) {
    int fd = wl_display_get_fd(display_);
    while (running_) {
        wl_display_dispatch_pending(display_);
        if (repeatKey_ && nowSec() >= repeatNext_) {
            emitKey(repeatKey_, true);
            repeatNext_ = nowSec() + 1.0 / repeatRate_;
        }
        if (outputsChanged_) {
            outputsChanged_ = false;
            if (onOutputsChanged) onOutputsChanged();
        }
        if (graphicsChanged_) {
            graphicsChanged_ = false;
            fprintf(stderr, "[wl] compositor blur %s\n", blurCaps_ ? "is back" : "went away: lite graphics");
            if (onGraphicsChanged) onGraphicsChanged();
        }
        if (tch_.phase == TouchState::Pending || tch_.flingSurf) touchFling();
        if (tick) tick();
        bool busy = false;
        // render() can create/destroy surfaces through callbacks: iterate a snapshot
        std::vector<Surface*> snap;
        for (auto& s : surfaces_) snap.push_back(s.get());
        for (Surface* s : snap) {
            if (std::none_of(surfaces_.begin(), surfaces_.end(), [&](auto& p) { return p.get() == s; })) continue;
            if (s->dirty_ && !s->framePending_ && s->configured_ && !s->closed_) render(*s);
            busy |= s->dirty_ && !s->framePending_;
        }
        if (!running_) break;

        while (wl_display_prepare_read(display_) != 0) wl_display_dispatch_pending(display_);
        wl_display_flush(display_);
        std::vector<pollfd> fds{{fd, POLLIN, 0}};
        for (auto& w : watches_) fds.push_back({w.fd, POLLIN, 0});
        int timeout = busy ? 0 : idleMs;
        if (repeatKey_) timeout = std::min(timeout, std::max(0, (int)((repeatNext_ - nowSec()) * 1000)));
        if (tch_.flingSurf) timeout = std::min(timeout, 12);
        else if (tch_.phase == TouchState::Pending)
            timeout = std::min(timeout, std::max(0, (int)((tch_.t0 + kLongPress - nowSec()) * 1000) + 1));
        int n = poll(fds.data(), fds.size(), timeout);
        if (n > 0 && (fds[0].revents & POLLIN)) {
            if (wl_display_read_events(display_) == -1) {
                fprintf(stderr, "[wl] lost the compositor (%s): quitting\n", strerror(wl_display_get_error(display_)));
                break;
            }
        } else {
            wl_display_cancel_read(display_);
        }
        if (fds[0].revents & (POLLERR | POLLHUP)) {
            fprintf(stderr, "[wl] the compositor closed the connection: quitting\n");
            break;
        }
        if (n > 0) {
            auto ws = watches_;   // callbacks may (un)watch
            for (size_t i = 1; i < fds.size(); i++)
                if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    for (auto& w : ws)
                        if (w.fd == fds[i].fd) { w.cb(); break; }
                }
        }
    }
}

// ================================================================== Surface
Rect Surface::content() const {
    if (cfg_.role != Role::Toplevel || fullscreen_) return {0, 0, (float)width_, (float)height_};
    return {cfg_.marginL, cfg_.marginT, width_ - cfg_.marginL - cfg_.marginR, height_ - cfg_.marginT - cfg_.marginB};
}

void Surface::applyGeometry() {
    if (!xdgSurface_ || cfg_.role != Role::Toplevel) return;
    Rect c = content();
    xdg_surface_set_window_geometry(xdgSurface_, (int)c.x, (int)c.y, (int)c.w, (int)c.h);
}

void Surface::ensureEgl() {
    if (eglSurface_ != EGL_NO_SURFACE || width_ <= 0 || height_ <= 0) return;
    eglWindow_ = wl_egl_window_create(surface_, width_ * scale_, height_ * scale_);
    eglSurface_ = eglCreateWindowSurface(d_->eglDisplay_, d_->eglConfig_, (EGLNativeWindowType)eglWindow_, nullptr);
    eglMakeCurrent(d_->eglDisplay_, eglSurface_, eglSurface_, d_->eglContext_);
    eglSwapInterval(d_->eglDisplay_, 0);   // pacing comes from wl_surface.frame callbacks
}

void Surface::handleConfigure(int w, int h, const uint32_t* states, size_t n) {
    pendingW_ = w;
    pendingH_ = h;
    bool act = false;
    maximized_ = fullscreen_ = false;
    for (size_t i = 0; i < n; i++) {
        if (states[i] == XDG_TOPLEVEL_STATE_ACTIVATED) act = true;
        if (states[i] == XDG_TOPLEVEL_STATE_MAXIMIZED) maximized_ = true;
        if (states[i] == XDG_TOPLEVEL_STATE_FULLSCREEN) fullscreen_ = true;
    }
    if (act != activated_) {
        activated_ = act;
        dirty_ = true;
        if (onActivated) onActivated(act);
    }
}

void Surface::handleAck(uint32_t serial) {
    xdg_surface_ack_configure(xdgSurface_, serial);
    int w, h;
    if (cfg_.role == Role::Toplevel && !fullscreen_) {
        // configure sizes are the window geometry: add the shadow margins
        bool stale = pendingW_ == staleW_ && pendingH_ == staleH_;
        if (!stale) staleW_ = staleH_ = -1;
        bool own = stale || pendingW_ <= 0 || pendingH_ <= 0;
        int cw = !own ? pendingW_ : (configured_ ? (int)content().w : cfg_.width);
        int ch = !own ? pendingH_ : (configured_ ? (int)content().h : cfg_.height);
        w = (int)std::lround(cw + cfg_.marginL + cfg_.marginR);
        h = (int)std::lround(ch + cfg_.marginT + cfg_.marginB);
    } else {
        w = pendingW_ > 0 ? pendingW_ : (width_ ? width_ : cfg_.width);
        h = pendingH_ > 0 ? pendingH_ : (height_ ? height_ : cfg_.height);
    }
    bool changed = w != width_ || h != height_ || !configured_;
    width_ = w;
    height_ = h;
    applyGeometry();
    configured_ = true;
    if (changed) {
        if (eglWindow_) wl_egl_window_resize(eglWindow_, width_ * scale_, height_ * scale_, 0, 0);
        if (onResize) onResize(width_, height_);
    }
    dirty_ = true;
}

void Surface::handleLayerConfigure(uint32_t serial, int w, int h) {
    if (lockSurf_) ext_session_lock_surface_v1_ack_configure(lockSurf_, serial);
    else zwlr_layer_surface_v1_ack_configure(layer_, serial);
    if (w <= 0) w = cfg_.width;
    if (h <= 0) h = cfg_.height;
    bool changed = w != width_ || h != height_ || !configured_;
    width_ = w;
    height_ = h;
    configured_ = true;
    if (changed) {
        if (eglWindow_) wl_egl_window_resize(eglWindow_, width_ * scale_, height_ * scale_, 0, 0);
        if (onResize) onResize(width_, height_);
    }
    dirty_ = true;
}

void Surface::handleScale(int s) {
    if (d_->forcedScale_ > 0 || s < 1 || s == scale_) return;
    scale_ = s;
    wl_surface_set_buffer_scale(surface_, scale_);
    if (eglWindow_) wl_egl_window_resize(eglWindow_, width_ * scale_, height_ * scale_, 0, 0);
    if (configured_ && onResize) onResize(width_, height_);
    dirty_ = true;
}

void Surface::handleEnter(wl_output* o, bool in) {
    auto it = std::find(on_.begin(), on_.end(), o);
    if (in && it == on_.end()) on_.push_back(o);
    if (!in && it != on_.end()) on_.erase(it);
    d_->outputsChanged_ = true;   // the shell's wallpapers follow where its main one is
}

bool Surface::isOn(wl_output* o) const { return std::find(on_.begin(), on_.end(), o) != on_.end(); }

void Surface::handleClosed() {
    if (cfg_.role == Role::Layer) closed_ = true;
    if (onClose) onClose();
    else d_->quit();
}

static wl_region* makeRegion(wl_compositor* c, const std::vector<Rect>& rects) {
    wl_region* r = wl_compositor_create_region(c);
    for (const Rect& x : rects)
        if (x.w > 0 && x.h > 0)
            wl_region_add(r, (int)std::floor(x.x), (int)std::floor(x.y), (int)std::ceil(x.w), (int)std::ceil(x.h));
    return r;
}

void Surface::setInputRegion(const std::vector<Rect>& rects) {
    if (inputRegionSet_ && !inputRegionAll_ && inputRegionRects_.size() == rects.size()) {
        bool same = true;
        for (size_t i = 0; i < rects.size(); i++) {
            const Rect& a = inputRegionRects_[i], &b = rects[i];
            if (std::fabs(a.x - b.x) > 0.5f || std::fabs(a.y - b.y) > 0.5f ||
                std::fabs(a.w - b.w) > 0.5f || std::fabs(a.h - b.h) > 0.5f) {
                same = false;
                break;
            }
        }
        if (same) return;
    }
    inputRegionSet_ = true;
    inputRegionAll_ = false;
    inputRegionRects_ = rects;
    wl_region* r = makeRegion(d_->compositor_, rects);
    wl_surface_set_input_region(surface_, r);
    wl_region_destroy(r);
    if (!rendering_) dirty_ = true;   // already inside render() commits right after
}

void Surface::setInputRegionAll() {
    if (inputRegionSet_ && inputRegionAll_) return;
    inputRegionSet_ = true;
    inputRegionAll_ = true;
    inputRegionRects_.clear();
    wl_surface_set_input_region(surface_, nullptr);
    if (!rendering_) dirty_ = true;
}

bool Surface::setBlurRegion(const std::vector<Rect>& rects) {
    if (!d_->blurMgr_ || !(d_->blurCaps_ & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR)) return false;
    if (!blur_) blur_ = ext_background_effect_manager_v1_get_background_effect(d_->blurMgr_, surface_);
    wl_region* r = makeRegion(d_->compositor_, rects);
    ext_background_effect_surface_v1_set_blur_region(blur_, r);
    wl_region_destroy(r);
    return true;
}

void Surface::setLayerSize(int w, int h) {
    if (sub_) {
        cfg_.width = w;
        cfg_.height = h;
        placeOnPanel();
        return;
    }
    if (!layer_) return;
    cfg_.width = w;
    cfg_.height = h;
    zwlr_layer_surface_v1_set_size(layer_, w, h);
    wl_surface_commit(surface_);
}

void Surface::setExclusiveZone(int z) {
    if (!layer_ || cfg_.exclusive == z) return;
    cfg_.exclusive = z;
    zwlr_layer_surface_v1_set_exclusive_zone(layer_, z);
    dirty_ = true;
}

void Surface::setKeyboardInteractivity(int mode) {
    if (!layer_ || cfg_.keyboard == mode) return;
    cfg_.keyboard = mode;
    zwlr_layer_surface_v1_set_keyboard_interactivity(layer_, (uint32_t)mode);
    dirty_ = true;
}

void Surface::move() {
    if (toplevel_ && d_->seat_) xdg_toplevel_move(toplevel_, d_->seat_, d_->inputSerial_);
}
void Surface::resize(uint32_t edges) {
    if (toplevel_ && d_->seat_) xdg_toplevel_resize(toplevel_, d_->seat_, d_->inputSerial_, edges);
}
void Surface::minimize() { if (toplevel_) xdg_toplevel_set_minimized(toplevel_); }
void Surface::toggleMaximize() {
    if (!toplevel_) return;
    if (maximized_) xdg_toplevel_unset_maximized(toplevel_);
    else xdg_toplevel_set_maximized(toplevel_);
}
void Surface::toggleFullscreen() {
    if (!toplevel_) return;
    if (fullscreen_) xdg_toplevel_unset_fullscreen(toplevel_);
    else xdg_toplevel_set_fullscreen(toplevel_, nullptr);
}
void Surface::setContentSize(int w, int h) {
    if (cfg_.role != Role::Toplevel || !toplevel_ || !configured_ || fullscreen_ || maximized_) return;
    int nw = (int)std::lround(w + cfg_.marginL + cfg_.marginR), nh = (int)std::lround(h + cfg_.marginT + cfg_.marginB);
    if (nw == width_ && nh == height_) return;
    if (staleW_ < 0) {
        staleW_ = pendingW_;
        staleH_ = pendingH_;
    }
    width_ = nw;
    height_ = nh;
    applyGeometry();
    if (eglWindow_) wl_egl_window_resize(eglWindow_, width_ * scale_, height_ * scale_, 0, 0);
    if (onResize) onResize(width_, height_);
    dirty_ = true;
}
void Surface::setMinSize(int w, int h) {
    cfg_.minW = w;
    cfg_.minH = h;
    if (toplevel_ && cfg_.role == Role::Toplevel) xdg_toplevel_set_min_size(toplevel_, w, h);
}
void Surface::setTitle(const std::string& t) {
    cfg_.title = t;
    if (toplevel_) xdg_toplevel_set_title(toplevel_, t.c_str());
}
void Surface::setCursor(const char* name) {
    if (d_->pointerFocus_ == this && d_->cursorName_ != name) d_->setCursorImage(name);
}
void Surface::activate(const std::string& token) { d_->activate(this, token); }

} // namespace platform
