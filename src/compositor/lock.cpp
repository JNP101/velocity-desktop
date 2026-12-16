// Locking the screen (ext-session-lock-v1). A lock client (velocity-greeter --lock) asks to lock; from
// then until it says unlock, every screen is covered by an opaque layer over everything else (windows,
// the shell, menus, the Dock, the pointer's drag icon), the lock client's surfaces are the only ones shown
// on it, and they alone get the keyboard and the pointer. Screen captures see only the cover.
//
// If the lock client goes away without unlocking (it crashed, it was killed), the screen stays locked:
// covered, nothing reachable. The compositor starts the lock client again, so the person can unlock; a
// new client may take over an abandoned lock (and only then: while a client holds the lock, another
// one's request is refused).
#include "server.h"
#include <unistd.h>

namespace sc {

namespace {

// velocity-greeter, next to this program
std::string lockerPath() {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return "velocity-greeter";
    exe[n] = 0;
    std::string d = exe;
    return d.substr(0, d.rfind('/')) + "/velocity-greeter";
}

uint32_t monoMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

} // namespace

// one lock client's surface, on one screen
struct LockSurf {
    Server* s;
    wlr_session_lock_surface_v1* ls;
    wlr_scene_tree* tree = nullptr;
    Hook map, destroy;
};

struct LockState {
    wlr_session_lock_manager_v1* mgr = nullptr;
    wlr_session_lock_v1* lock = nullptr;   // the client's, while it is there
    std::list<LockSurf*> surfs;
    std::vector<wlr_scene_rect*> covers;   // one per screen
    wlr_scene_tree* surfTree = nullptr;    // the lock surfaces, over the covers
    Hook newLock, newSurf, unlock, lockGone;
    wl_event_source* restart = nullptr;    // starting the lock client again (abandoned)
    uint32_t restartsAt = 0;
    int restarts = 0;
};

bool Server::lockOwns(wlr_surface* surf) const {
    if (!surf) return false;
    wlr_surface* root = wlr_surface_get_root_surface(surf);
    return wlr_session_lock_surface_v1_try_from_wlr_surface(root) != nullptr;
}

// the covers follow the screens (one opaque rectangle over each)
void Server::lockCovers() {
    LockState* L = lockState;
    if (!L) return;
    for (wlr_scene_rect* r : L->covers) wlr_scene_node_destroy(&r->node);
    L->covers.clear();
    if (!locked) return;
    wlr_scene_node_raise_to_top(&lLock->node);   // (over any layer made after it)
    const float black[4] = {0, 0, 0, 1};
    for (Output* o : outputs) {
        if (!o->out->enabled) continue;
        wlr_box b{};
        wlr_output_layout_get_box(layout, o->out, &b);
        if (o->mirroring || b.width <= 0) {   // (a mirror shows the main display's area: covered there)
            continue;
        }
        wlr_scene_rect* r = wlr_scene_rect_create(lLock, b.width, b.height, black);
        wlr_scene_node_set_position(&r->node, b.x, b.y);
        L->covers.push_back(r);
    }
    // the lock surfaces over the covers, each at its screen
    wlr_scene_node_raise_to_top(&L->surfTree->node);
    for (LockSurf* ls : L->surfs) {
        wlr_box b{};
        wlr_output_layout_get_box(layout, ls->ls->output, &b);
        if (ls->tree) wlr_scene_node_set_position(&ls->tree->node, b.x, b.y);
        if (b.width > 0) wlr_session_lock_surface_v1_configure(ls->ls, b.width, b.height);
    }
    for (Output* o : outputs)
        if (o->out->enabled) wlr_output_schedule_frame(o->out);
}

// the keyboard to the lock surface on the screen under the pointer, else the first one there is
void Server::lockFocus() {
    LockState* L = lockState;
    if (!L) return;
    LockSurf* pick = nullptr;
    Output* under = outputAt(cursor->x, cursor->y);
    for (LockSurf* ls : L->surfs) {
        if (!ls->ls->surface->mapped) continue;
        if (!pick || (under && ls->ls->output == under->out)) pick = ls;
    }
    wlr_keyboard* kb = wlr_seat_get_keyboard(seat);
    if (!pick) {
        wlr_seat_keyboard_notify_clear_focus(seat);
        return;
    }
    if (seat->keyboard_state.focused_surface == pick->ls->surface) return;
    if (kb) wlr_seat_keyboard_notify_enter(seat, pick->ls->surface, kb->keycodes, kb->num_keycodes, &kb->modifiers);
    else wlr_seat_keyboard_notify_enter(seat, pick->ls->surface, nullptr, 0, nullptr);
}

// pointer motion while locked: only the lock surfaces are there
void Server::lockMotion(uint32_t timeMs) {
    double sx = 0, sy = 0;
    wlr_scene_node* n = wlr_scene_node_at(&lockState->surfTree->node, cursor->x, cursor->y, &sx, &sy);
    wlr_surface* surf = nullptr;
    if (n && n->type == WLR_SCENE_NODE_BUFFER)
        if (wlr_scene_surface* ss = wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(n)))
            surf = ss->surface;
    if (surf && lockOwns(surf)) {
        if (seat->pointer_state.focused_surface != surf) cursorName.clear();
        wlr_seat_pointer_notify_enter(seat, surf, sx, sy);
        wlr_seat_pointer_notify_motion(seat, timeMs, sx, sy);
    } else {
        wlr_seat_pointer_clear_focus(seat);
        setCursor("default");
    }
}

void Server::lockStartClient() {
    LockState* L = lockState;
    if (!L || L->restart) return;
    // starting again and again (it keeps crashing): at most 5 times a minute; the screen stays covered
    uint32_t now = monoMs();
    if (now - L->restartsAt > 60000) {
        L->restartsAt = now;
        L->restarts = 0;
    }
    if (++L->restarts > 5) {
        fprintf(stderr, "[lock] the lock screen keeps going away: the screen stays covered\n");
        return;
    }
    L->restart = wl_event_loop_add_timer(loop, [](void* d) {
        auto* s = static_cast<Server*>(d);
        wl_event_source_remove(s->lockState->restart);
        s->lockState->restart = nullptr;
        if (s->locked && !s->lockState->lock) {
            fprintf(stderr, "[lock] starting the lock screen again\n");
            s->spawn("'" + lockerPath() + "' --lock");
        }
        return 0;
    }, this);
    wl_event_source_timer_update(L->restart, 400);
}

void Server::setupLock() {
    lockState = new LockState;
    LockState* L = lockState;
    lLock = wlr_scene_tree_create(&scene->tree);   // over every other layer (made last)
    L->surfTree = wlr_scene_tree_create(lLock);
    L->mgr = wlr_session_lock_manager_v1_create(dpy);
    L->newLock.on(&L->mgr->events.new_lock, [this](void* d) {
        auto* lock = static_cast<wlr_session_lock_v1*>(d);
        LockState* L = lockState;
        if (L->lock) {   // a client holds the lock already: refused (it is told "finished")
            wlr_session_lock_v1_destroy(lock);
            return;
        }
        bool was = locked;
        L->lock = lock;
        locked = true;
        fprintf(stderr, "[lock] %s\n", was ? "a lock screen took over the locked screen" : "locked");
        if (!was) {
            // whatever was going on with the pointer ends (a drag, a move, a resize)
            mode = CursorMode::Passthrough;
            grabView = nullptr;
            wlr_seat_pointer_clear_focus(seat);
            wlr_seat_keyboard_notify_clear_focus(seat);
        }
        lockCovers();
        L->newSurf.on(&lock->events.new_surface, [this](void* d) {
            auto* surf = static_cast<wlr_session_lock_surface_v1*>(d);
            auto* ls = new LockSurf{this, surf};
            ls->tree = wlr_scene_subsurface_tree_create(lockState->surfTree, surf->surface);
            lockState->surfs.push_back(ls);
            ls->map.on(&surf->surface->events.map, [this](void*) {
                lockFocus();
                pointerRefocus();
            });
            ls->destroy.on(&surf->events.destroy, [this, ls](void*) {
                lockState->surfs.remove(ls);
                if (ls->tree) wlr_scene_node_destroy(&ls->tree->node);
                delete ls;
                if (locked) lockFocus();
            });
            lockCovers();   // (configures it to its screen's size)
        });
        L->unlock.on(&lock->events.unlock, [this](void*) {
            fprintf(stderr, "[lock] unlocked\n");
            locked = false;
            lockState->restarts = 0;
            lockCovers();   // (none: unlocked)
            // the keyboard back to what had it
            if (layerFocus) focusLayer(layerFocus);
            else if (focused && focused->mapped) focusView(focused, false);
            else focusTop();
            pointerRefocus();
        });
        L->lockGone.on(&lock->events.destroy, [this](void*) {
            LockState* L = lockState;
            L->lock = nullptr;
            L->newSurf.off();
            L->unlock.off();
            L->lockGone.off();
            if (locked) {   // went away without unlocking: stays locked, and the lock screen comes back
                fprintf(stderr, "[lock] the lock screen went away: the screen stays locked\n");
                wlr_seat_keyboard_notify_clear_focus(seat);
                wlr_seat_pointer_clear_focus(seat);
                lockStartClient();
            }
        });
        // (the covers are in the scene now: the next frame on every screen shows them)
        wlr_session_lock_v1_send_locked(lock);
    });
}

} // namespace sc
