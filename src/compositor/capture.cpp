// velocity-compositor: screens for screen sharing (ext-image-copy-capture-v1 with an output source
// of our own, ext-image-capture-source-v1).
//
// A screen turned in Displays (rotate-180 for a monitor mounted upside down, 90 / 270 for a portrait
// one) is drawn into its buffer turned. wlroots' own output source (and wlr-screencopy) hand that
// buffer over as it is, with the turn as a note on the frame; xdg-desktop-portal-wlr passes the note
// on to PipeWire, and most apps (Discord, browsers) ignore it: the shared screen came out upside
// down or on its side. Ours draws the buffer upright into a buffer of its own first and says
// "normal", so every app gets the screen as you see it. xdg-desktop-portal-wlr 0.8 prefers
// ext-image-copy-capture when the compositor has it.
//
// Windows: ext-foreign-toplevel-list lists them (title, app id) and our toplevel source draws one
// alone, offscreen (its frame and content without the shadow, whole even when covered or on
// another desktop), 30 times a second while it is shared. With both, the portal offers windows
// as well as screens ("Window: Title (identifier)" in the shell's chooser).
#include "server.h"
extern "C" {
#define static
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#undef static
}
#include "ext-image-capture-source-v1-protocol.h"
extern "C" {
#define static
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#undef static
}
#include <memory>
#include <unordered_map>

namespace sc {

namespace {

struct Source {
    wlr_ext_image_capture_source_v1 base{};
    Server* srv = nullptr;
    wlr_output* output = nullptr;
    wlr_swapchain* swapchain = nullptr;   // upright buffers: the frame's picture before it is copied out
    int started = 0;
    bool cursorsLocked = false;
    Hook commit, destroy;
};

// what an output commit hands to the copy (base first: wlroots passes &base)
struct FrameEvent {
    wlr_ext_image_capture_source_v1_frame_event base;
    wlr_buffer* buffer;
    const timespec* when;
};

std::unordered_map<wlr_output*, std::unique_ptr<Source>> gSources;

Source* sourceOf(wlr_ext_image_capture_source_v1* b) {
    for (auto& [o, s] : gSources)
        if (&s->base == b) return s.get();
    return nullptr;
}

// the size apps get (the screen as you see it) and the formats: from the screen's own swapchain
void updateConstraints(Source* s) {
    wlr_output* o = s->output;
    if (!o->enabled || !wlr_output_configure_primary_swapchain(o, nullptr, &o->swapchain) || !o->swapchain) return;
    int w = 0, h = 0;
    wlr_output_transformed_resolution(o, &w, &h);
    if (w <= 0 || h <= 0) return;
    if (!s->swapchain || s->swapchain->width != w || s->swapchain->height != h ||
        s->swapchain->format.format != o->swapchain->format.format) {
        if (s->swapchain) wlr_swapchain_destroy(s->swapchain);
        s->swapchain = wlr_swapchain_create(s->srv->allocator, w, h, &o->swapchain->format);
    }
    if (s->swapchain)
        wlr_ext_image_capture_source_v1_set_constraints_from_swapchain(&s->base, s->swapchain, o->renderer);
}

void srcStart(wlr_ext_image_capture_source_v1* b, bool withCursors) {
    Source* s = sourceOf(b);
    if (!s || ++s->started > 1) return;
    wlr_output_lock_attach_render(s->output, true);
    if (withCursors) wlr_output_lock_software_cursors(s->output, true);   // the pointer in the picture
    s->cursorsLocked = withCursors;
}

void srcStop(wlr_ext_image_capture_source_v1* b) {
    Source* s = sourceOf(b);
    if (!s || s->started == 0 || --s->started > 0) return;
    wlr_output_lock_attach_render(s->output, false);
    if (s->cursorsLocked) wlr_output_lock_software_cursors(s->output, false);
    s->cursorsLocked = false;
}

void srcSchedule(wlr_ext_image_capture_source_v1* b) {
    if (Source* s = sourceOf(b)) wlr_output_update_needs_frame(s->output);
}

void srcCopy(wlr_ext_image_capture_source_v1* b, wlr_ext_image_copy_capture_frame_v1* frame,
             wlr_ext_image_capture_source_v1_frame_event* be) {
    Source* s = sourceOf(b);
    auto* ev = reinterpret_cast<FrameEvent*>(be);
    if (!s || !s->swapchain) {
        wlr_ext_image_copy_capture_frame_v1_fail(frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    wlr_renderer* r = s->output->renderer;
    wlr_buffer* up = wlr_swapchain_acquire(s->swapchain);
    wlr_texture* tex = up ? wlr_texture_from_buffer(r, ev->buffer) : nullptr;
    wlr_render_pass* pass = tex ? wlr_renderer_begin_buffer_pass(r, up, nullptr) : nullptr;
    bool ok = false;
    if (pass) {
        wlr_render_texture_options t{};
        t.texture = tex;
        t.dst_box = {0, 0, up->width, up->height};
        t.transform = wlr_output_transform_invert(s->output->transform);   // undo the screen's turn
        t.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
        wlr_render_pass_add_texture(pass, &t);
        ok = wlr_render_pass_submit(pass);
    }
    if (tex) wlr_texture_destroy(tex);
    if (!ok) {
        if (up) wlr_buffer_unlock(up);
        wlr_ext_image_copy_capture_frame_v1_fail(frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    // (fails the frame itself when it can't)
    if (wlr_ext_image_copy_capture_frame_v1_copy_buffer(frame, up, r))
        wlr_ext_image_copy_capture_frame_v1_ready(frame, WL_OUTPUT_TRANSFORM_NORMAL, ev->when);
    wlr_buffer_unlock(up);
}

const wlr_ext_image_capture_source_v1_interface kSourceImpl = {
    srcStart, srcStop, srcSchedule, srcCopy, nullptr,
};

Source* sourceFor(Server* srv, wlr_output* o) {
    if (auto it = gSources.find(o); it != gSources.end()) return it->second.get();
    auto s = std::make_unique<Source>();
    Source* p = s.get();
    p->srv = srv;
    p->output = o;
    wlr_ext_image_capture_source_v1_init(&p->base, &kSourceImpl);
    p->commit.on(&o->events.commit, [p](void* d) {
        auto* e = static_cast<wlr_output_event_commit*>(d);
        if (e->state->committed & (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_RENDER_FORMAT | WLR_OUTPUT_STATE_ENABLED |
                                   WLR_OUTPUT_STATE_TRANSFORM))
            updateConstraints(p);
        if (!(e->state->committed & WLR_OUTPUT_STATE_BUFFER) || !p->swapchain) return;
        pixman_region32_t all;   // turned, the damage would have to be turned too: all of it
        pixman_region32_init_rect(&all, 0, 0, p->swapchain->width, p->swapchain->height);
        FrameEvent fe{};
        fe.base.damage = &all;
        fe.buffer = e->state->buffer;
        fe.when = e->when;
        wl_signal_emit_mutable(&p->base.events.frame, &fe);
        pixman_region32_fini(&all);
    });
    p->destroy.on(&o->events.destroy, [o](void*) {
        auto it = gSources.find(o);
        if (it == gSources.end()) return;
        Source* s = it->second.get();
        s->commit.off();
        s->destroy.off();
        wlr_ext_image_capture_source_v1_finish(&s->base);   // ends its sessions
        if (s->swapchain) wlr_swapchain_destroy(s->swapchain);
        gSources.erase(it);
    });
    gSources[o] = std::move(s);
    updateConstraints(p);
    return p;
}

void mgrCreateSource(wl_client* client, wl_resource* mgr, uint32_t id, wl_resource* outputRes) {
    wlr_output* o = wlr_output_from_resource(outputRes);
    Server* srv = static_cast<Server*>(wl_resource_get_user_data(mgr));
    Source* s = o ? sourceFor(srv, o) : nullptr;
    if (!wlr_ext_image_capture_source_v1_create_resource(s ? &s->base : nullptr, client, id))
        wl_client_post_no_memory(client);
}

void mgrDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

const struct ext_output_image_capture_source_manager_v1_interface kMgrImpl = {mgrCreateSource, mgrDestroy};

void mgrBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* r = wl_resource_create(client, &ext_output_image_capture_source_manager_v1_interface, (int)version,
                                        id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &kMgrImpl, data, nullptr);
}

// ------------------------------------------------------------------ windows
wlr_ext_foreign_toplevel_list_v1* gList = nullptr;
std::unordered_map<View*, wlr_ext_foreign_toplevel_handle_v1*> gHandles;

struct WinSource {
    wlr_ext_image_capture_source_v1 base{};
    Server* srv = nullptr;
    View* view = nullptr;
    wlr_swapchain* swapchain = nullptr;
    wl_event_source* tick = nullptr;   // a frame every 33 ms while shared
    int started = 0;
};
std::unordered_map<View*, std::unique_ptr<WinSource>> gWinSources;

WinSource* winOf(wlr_ext_image_capture_source_v1* b) {
    for (auto& [v, w] : gWinSources)
        if (&w->base == b) return w.get();
    return nullptr;
}

// the window's frame (titlebar and content) in layout coordinates, and its size in pixels
bool winBox(WinSource* w, wlr_box& box, int& bw, int& bh) {
    View* v = w->view;
    if (!v || !v->mapped || !v->tree) return false;
    box = v->frameBox();
    if (box.width < 2 || box.height < 2) return false;
    float scale = v->lastOutput ? v->lastOutput->out->scale : w->srv->maxScale();
    bw = std::min(8192, (int)std::lround(box.width * scale)) & ~1;
    bh = std::min(8192, (int)std::lround(box.height * scale)) & ~1;
    return bw > 0 && bh > 0;
}

void winConstraints(WinSource* w) {
    wlr_box box;
    int bw, bh;
    if (!winBox(w, box, bw, bh)) return;
    if (w->swapchain && w->swapchain->width == bw && w->swapchain->height == bh) return;
    const wlr_drm_format* fmt = argbFormat(w->srv);
    if (!fmt) return;
    if (w->swapchain) wlr_swapchain_destroy(w->swapchain);
    w->swapchain = wlr_swapchain_create(w->srv->allocator, bw, bh, fmt);
    if (w->swapchain)
        wlr_ext_image_capture_source_v1_set_constraints_from_swapchain(&w->base, w->swapchain, w->srv->renderer);
}

void winFrame(WinSource* w) {
    winConstraints(w);   // resized: the app is told the new size
    if (!w->swapchain) return;
    pixman_region32_t all;
    pixman_region32_init_rect(&all, 0, 0, w->swapchain->width, w->swapchain->height);
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    FrameEvent fe{};
    fe.base.damage = &all;
    fe.buffer = nullptr;
    fe.when = &now;
    wl_signal_emit_mutable(&w->base.events.frame, &fe);
    pixman_region32_fini(&all);
}

int winTick(void* data) {
    auto* w = static_cast<WinSource*>(data);
    if (w->started > 0) {
        winFrame(w);
        wl_event_source_timer_update(w->tick, 33);
    }
    return 0;
}

void winStart(wlr_ext_image_capture_source_v1* b, bool) {
    WinSource* w = winOf(b);
    if (!w || ++w->started > 1) return;
    wl_event_source_timer_update(w->tick, 1);
}

void winStop(wlr_ext_image_capture_source_v1* b) {
    WinSource* w = winOf(b);
    if (!w || w->started == 0 || --w->started > 0) return;
    wl_event_source_timer_update(w->tick, 0);
}

void winSchedule(wlr_ext_image_capture_source_v1* b) {
    if (WinSource* w = winOf(b)) wl_event_source_timer_update(w->tick, 1);
}

void winCopy(wlr_ext_image_capture_source_v1* b, wlr_ext_image_copy_capture_frame_v1* frame,
             wlr_ext_image_capture_source_v1_frame_event* be) {
    WinSource* w = winOf(b);
    auto* ev = reinterpret_cast<FrameEvent*>(be);
    wlr_box box;
    int bw, bh;
    if (!w || !w->swapchain || !winBox(w, box, bw, bh)) {
        wlr_ext_image_copy_capture_frame_v1_fail(frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    Server* s = w->srv;
    View* v = w->view;
    // everything the window's tree draws but its shadow (as the screenshot of a window does)
    wlr_scene_node* root = &v->tree->node;
    int px = 0, py = 0;
    if (root->parent) wlr_scene_node_coords(&root->parent->node, &px, &py);
    std::vector<SceneItem> all, items;
    sceneWalk(root, px, py, nullptr, all, true);
    withoutBlur(all);   // (the backdrop blur is the screen's, not the window's: its glass shows clear)
    for (const SceneItem& it : all) {
        bool shadow = false;
        for (wlr_scene_buffer* sb : v->deco.shadow)
            if (sb && it.n == &sb->node) shadow = true;
        if (!shadow) items.push_back(it);
    }
    wlr_buffer* buf = wlr_swapchain_acquire(w->swapchain);
    wlr_render_pass* pass = buf ? wlr_renderer_begin_buffer_pass(s->renderer, buf, nullptr) : nullptr;
    if (!pass) {
        if (buf) wlr_buffer_unlock(buf);
        wlr_ext_image_copy_capture_frame_v1_fail(frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    wlr_render_rect_options clear{};
    clear.box = {0, 0, buf->width, buf->height};
    clear.color = {0, 0, 0, 1};
    clear.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
    wlr_render_pass_add_rect(pass, &clear);
    sceneRender(s, pass, items, box.x, box.y, (float)buf->width / box.width, (float)buf->height / box.height);
    bool ok = wlr_render_pass_submit(pass);
    dropTempTextures(s);
    if (!ok) {
        wlr_buffer_unlock(buf);
        wlr_ext_image_copy_capture_frame_v1_fail(frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    if (wlr_ext_image_copy_capture_frame_v1_copy_buffer(frame, buf, s->renderer))
        wlr_ext_image_copy_capture_frame_v1_ready(frame, WL_OUTPUT_TRANSFORM_NORMAL, ev->when);
    wlr_buffer_unlock(buf);
}

const wlr_ext_image_capture_source_v1_interface kWinImpl = {
    winStart, winStop, winSchedule, winCopy, nullptr,
};

WinSource* winSourceFor(Server* srv, View* v) {
    if (auto it = gWinSources.find(v); it != gWinSources.end()) return it->second.get();
    auto w = std::make_unique<WinSource>();
    WinSource* p = w.get();
    p->srv = srv;
    p->view = v;
    wlr_ext_image_capture_source_v1_init(&p->base, &kWinImpl);
    p->tick = wl_event_loop_add_timer(wl_display_get_event_loop(srv->dpy), winTick, p);
    gWinSources[v] = std::move(w);
    winConstraints(p);
    return p;
}

void winSourceEnd(View* v) {
    auto it = gWinSources.find(v);
    if (it == gWinSources.end()) return;
    WinSource* w = it->second.get();
    wlr_ext_image_capture_source_v1_finish(&w->base);   // ends its sessions: the app sees it stop
    if (w->tick) wl_event_source_remove(w->tick);
    if (w->swapchain) wlr_swapchain_destroy(w->swapchain);
    gWinSources.erase(it);
}

void tlCreateSource(wl_client* client, wl_resource* mgr, uint32_t id, wl_resource* handleRes) {
    Server* srv = static_cast<Server*>(wl_resource_get_user_data(mgr));
    wlr_ext_foreign_toplevel_handle_v1* h = wlr_ext_foreign_toplevel_handle_v1_from_resource(handleRes);
    View* v = h ? static_cast<View*>(h->data) : nullptr;
    WinSource* w = v && v->mapped ? winSourceFor(srv, v) : nullptr;
    if (!wlr_ext_image_capture_source_v1_create_resource(w ? &w->base : nullptr, client, id))
        wl_client_post_no_memory(client);
}

const struct ext_foreign_toplevel_image_capture_source_manager_v1_interface kTlMgrImpl = {tlCreateSource, mgrDestroy};

void tlMgrBind(wl_client* client, void* data, uint32_t version, uint32_t id) {
    wl_resource* r = wl_resource_create(client, &ext_foreign_toplevel_image_capture_source_manager_v1_interface,
                                        (int)version, id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &kTlMgrImpl, data, nullptr);
}

} // namespace

void Server::setupCapture() {
    if (const char* e = getenv("VELOCITY_UPRIGHT_CAPTURE"); e && *e == '0') return;   // wlr-screencopy only
    wlr_ext_image_copy_capture_manager_v1_create(dpy, 1);
    wl_global_create(dpy, &ext_output_image_capture_source_manager_v1_interface, 1, this, mgrBind);
    gList = wlr_ext_foreign_toplevel_list_v1_create(dpy, 1);
    wl_global_create(dpy, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1, this, tlMgrBind);
}

void Server::captureMapped(View* v) {
    if (!gList || gHandles.count(v)) return;
    std::string t = v->title(), a = v->appId();
    wlr_ext_foreign_toplevel_handle_v1_state st{t.c_str(), a.c_str()};
    if (wlr_ext_foreign_toplevel_handle_v1* h = wlr_ext_foreign_toplevel_handle_v1_create(gList, &st)) {
        h->data = v;
        gHandles[v] = h;
    }
}

void Server::captureRetitled(View* v) {
    auto it = gHandles.find(v);
    if (it == gHandles.end()) return;
    std::string t = v->title(), a = v->appId();
    wlr_ext_foreign_toplevel_handle_v1_state st{t.c_str(), a.c_str()};
    wlr_ext_foreign_toplevel_handle_v1_update_state(it->second, &st);
}

void Server::captureUnmapped(View* v) {
    winSourceEnd(v);
    if (auto it = gHandles.find(v); it != gHandles.end()) {
        it->second->data = nullptr;
        wlr_ext_foreign_toplevel_handle_v1_destroy(it->second);
        gHandles.erase(it);
    }
}

} // namespace sc
