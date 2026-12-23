// velocity-compositor: screens, layer-shell arrangement (work area), wlr-output-management, gamma.
//
// Several screens: each is placed in one layout (side by side unless displays.conf gives a position),
// set up from ~/.config/velocityos/displays.conf as it comes (so a monitor plugged in later gets its
// saved mode / scale / rotation without waiting for the next login), and drawn by its own scene output.
// The main display holds what velocity-shell puts up without naming a screen (menu bar, Dock, popups,
// its wallpaper); the shell adds a wallpaper of its own on each other screen. When a screen goes away
// or is turned off, its windows move to the main display (same place relative to the work area,
// zoomed and full-screen ones again so), the shell's surfaces follow the main display, and the
// layer surfaces that asked for that very screen are closed (the shell drops them).
//
// Motion: a screen that comes on while another is up fades in from black once the shell's wallpaper is
// on it, under the windows. Started out of the boot splash, every screen starts as the splash left it
// (black, its logo in the same place) and that fades away once the wallpaper or the login screen is up. Windows moved off a screen that went away grow in where they land, and
// remember it: when it comes back they glide back onto it (as does a window sent to another screen).
#include "server.h"
#include "../sphere/motion.h"
#include <cairo.h>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <fstream>
#include <sstream>

namespace sc {

wlr_buffer* cairoBuffer(cairo_surface_t* surf);   // deco.cpp

static bool isBuiltin(const char* name) {
    return name && (!strncmp(name, "eDP", 3) || !strncmp(name, "LVDS", 4) || !strncmp(name, "DSI", 3));
}

bool Output::active() const { return out->enabled && wlr_output_layout_get(s->layout, out) != nullptr; }

// ---------------------------------------------------------------- displays.conf
static std::string displaysConfPath() {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    return base + "/velocityos/displays.conf";
}

static bool yes(const std::string& v) { return v == "yes" || v == "1" || v == "true" || v == "on"; }

void Server::loadDisplayPrefs() {
    static const char* kTransforms[] = {"normal", "rotate-90", "rotate-180", "rotate-270"};
    displayPrefs.clear();
    mainName.clear();
    std::ifstream f(displaysConfPath());
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        std::string con, kv;
        ss >> con;
        if (con.empty()) continue;
        DisplayPrefs& p = displayPrefs[con];
        while (ss >> kv) {
            auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
            if (k == "mode") sscanf(v.c_str(), "%dx%d@%d", &p.w, &p.h, &p.hz);
            else if (k == "scale") p.scale = atof(v.c_str());
            else if (k == "transform") {
                for (int i = 0; i < 4; i++)
                    if (v == kTransforms[i]) p.transform = i;
            } else if (k == "pos") p.hasPos = sscanf(v.c_str(), "%d,%d", &p.x, &p.y) == 2;
            else if (k == "main" || k == "primary") p.main = yes(v);
            else if (k == "enabled") p.enabled = yes(v);
        }
        if (p.main) mainName = con;
    }
    if (const char* m = getenv("VELOCITY_MAIN_DISPLAY"); m && *m && mainName.empty()) mainName = m;
}

// No saved scale: from the screen's density when it reports a size (HiDPI panels and 4K monitors
// at 2x, the 1.5x laptops of ~150-190 dpi), else 1. velocity-displays (at login) and Settings decide
// the same way from then on.
static float autoScale(wlr_output* o, int width, bool builtin) {
    if (const char* sc = getenv("VELOCITY_SCALE")) return std::max(0.5f, (float)atof(sc));
    if (o->phys_width <= 0 || width <= 0) return 1;
    double dpi = width / (o->phys_width / 25.4);
    if (dpi >= 190) return 2;
    if (builtin && dpi >= 150) return 1.5f;
    return 1;
}

static wlr_output_mode* findMode(wlr_output* o, const DisplayPrefs& p) {
    wlr_output_mode* best = nullptr;
    wlr_output_mode* m;
    wl_list_for_each(m, &o->modes, link) {
        if (m->width != p.w || m->height != p.h) continue;
        if (p.hz && (int)std::lround(m->refresh / 1000.0) == p.hz) return m;
        if (!best || m->refresh > best->refresh) best = m;
    }
    return p.hz ? nullptr : best;
}

// ---------------------------------------------------------------- one screen
Output::Output(Server* srv, wlr_output* o) : s(srv), out(o) {
    o->data = this;
    builtin = isBuiltin(o->name);
    wlr_output_init_render(o, s->allocator, s->renderer);
    s->loadDisplayPrefs();   // re-read: Settings may have saved since the last screen came
    DisplayPrefs p = s->displayPrefs.count(o->name) ? s->displayPrefs[o->name] : DisplayPrefs{};
    // never turn off the only screen there is
    bool others = false;
    for (Output* x : s->outputs) others |= x->active();
    bool enable = p.enabled || !others;
    configure(enable);

    frame.on(&o->events.frame, [this](void*) {
        if (!so) return;
        // VELOCITY_FRAME_STATS=1: frames that took the compositor long (a stutter) go to the log
        static const bool stats = getenv("VELOCITY_FRAME_STATS") && *getenv("VELOCITY_FRAME_STATS") != '0';
        auto t0 = std::chrono::steady_clock::now();
        s->tickAnims();
        s->tickOverview();
        s->tickSpaces();
        s->tickFullBar();
        s->tickLineup();
        s->tickScreenCovers();
        s->tickIdleFade();
        if (s->mirrorOn) s->mirrorCursors();
        auto t1 = std::chrono::steady_clock::now();
        s->updateBlur();
        s->updateRoundedCorners();
        auto t2 = std::chrono::steady_clock::now();
        wlr_scene_output_commit(so, nullptr);
        if (stats) {
            auto t3 = std::chrono::steady_clock::now();
            auto ms = [](auto a, auto b) { return std::chrono::duration<float, std::milli>(b - a).count(); };
            float all = ms(t0, t3);
            static int frames = 0, slow = 0;
            static float worst = 0, sum = 0;
            frames++;
            sum += all;
            worst = std::max(worst, all);
            if (all > 6) {
                slow++;
                fprintf(stderr, "[frame] %s %.1f ms (anims %.1f, blur %.1f, commit %.1f)\n", out->name, all, ms(t0, t1),
                        ms(t1, t2), ms(t2, t3));
            }
            if (frames % 300 == 0) {
                fprintf(stderr, "[frame] %d frames: mean %.2f ms, worst %.1f ms, %d over 6 ms\n", frames, sum / frames,
                        worst, slow);
            }
        }
        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        wlr_scene_output_send_frame_done(so, &now);
    });
    requestState.on(&o->events.request_state, [this](void* d) {
        // nested (a window on another desktop) or headless: the host resized us
        auto* ev = static_cast<wlr_output_event_request_state*>(d);
        wlr_output_commit_state(out, ev->state);
        s->outputsChanged();
    });
    destroy.on(&o->events.destroy, [this](void*) { delete this; });

    s->outputs.push_back(this);
    if (enable) place(p.hasPos, p.x, p.y);
    s->screenModeSoon();   // a screen came: the screen mode (mirroring) takes it in
    fprintf(stderr, "[compositor] output %s%s %dx%d @%.2f%s\n", o->name, builtin ? " (built-in)" : "", o->width,
            o->height, o->scale, enable ? "" : " (off: displays.conf)");
}


static void kelvinToRgb(int kelvin, double& r, double& g, double& b) {
    if (kelvin >= 6500) { r = g = b = 1.0; return; }
    double t = std::clamp(kelvin, 1700, 6500) / 100.0;
    if (t <= 66.0) {
        r = 1.0;
        g = std::clamp((99.4708025861 * std::log(t) - 161.1195681661) / 255.0, 0.0, 1.0);
        b = t <= 19.0 ? 0.0 : std::clamp((138.5177312231 * std::log(t - 10.0) - 305.0447927307) / 255.0, 0.0, 1.0);
    } else {
        r = std::clamp((329.698727446 * std::pow(t - 60.0, -0.1332047592)) / 255.0, 0.0, 1.0);
        g = std::clamp((288.1221695283 * std::pow(t - 60.0, -0.0755148492)) / 255.0, 0.0, 1.0);
        b = 1.0;
    }
}

void Server::applyNightShift(Output* o) {
    if (!o || !o->out || !o->out->enabled) return;
    size_t sz = wlr_output_get_gamma_size(o->out);
    if (sz == 0) return;
    double r = 1, g = 1, b = 1;
    kelvinToRgb(nightTemp, r, g, b);
    std::vector<uint16_t> lut(sz * 3);
    for (size_t i = 0; i < sz; i++) {
        double t = sz > 1 ? (double)i / (double)(sz - 1) : 1.0;
        lut[i] = (uint16_t)std::lround(65535.0 * t * r);
        lut[sz + i] = (uint16_t)std::lround(65535.0 * t * g);
        lut[2 * sz + i] = (uint16_t)std::lround(65535.0 * t * b);
    }
    wlr_output_state st;
    wlr_output_state_init(&st);
    wlr_output_state_set_gamma_lut(&st, sz, lut.data(), lut.data() + sz, lut.data() + 2 * sz);
    if (wlr_output_test_state(o->out, &st)) wlr_output_commit_state(o->out, &st);
    wlr_output_state_finish(&st);
}

void Server::setNightShift(int kelvin) {
    nightTemp = std::clamp(kelvin, 1700, 6500);
    for (Output* o : outputs) applyNightShift(o);
}

// On (with its mode, scale and rotation from displays.conf, else its preferred mode and a scale for its
// density) or off. Not into the layout: place() does that.
bool Output::configure(bool enable) {
    DisplayPrefs p = s->displayPrefs.count(out->name) ? s->displayPrefs[out->name] : DisplayPrefs{};
    wlr_output* o = out;
    auto commit = [&](bool saved) {
        wlr_output_state st;
        wlr_output_state_init(&st);
        wlr_output_state_set_enabled(&st, enable);
        if (enable) {
            wlr_output_mode* mode = saved && p.w ? findMode(o, p) : nullptr;
            int width = 0;
            if (mode) wlr_output_state_set_mode(&st, mode), width = mode->width;
            else if (saved && p.w) wlr_output_state_set_custom_mode(&st, p.w, p.h, p.hz * 1000), width = p.w;
            else if (wlr_output_mode* m = wlr_output_preferred_mode(o))
                wlr_output_state_set_mode(&st, m), width = m->width;
            // headless tests: VELOCITY_HEADLESS_SIZE=1440x900 (outputs without modes take any size; a size in
            // displays.conf wins)
            if (const char* hs = getenv("VELOCITY_HEADLESS_SIZE"); hs && wl_list_empty(&o->modes) && !(saved && p.w)) {
                int w = 0, h = 0;
                if (sscanf(hs, "%dx%d", &w, &h) == 2 && w > 0 && h > 0)
                    wlr_output_state_set_custom_mode(&st, w, h, 0), width = w;
            }
            float sc = saved && p.scale > 0 ? (float)p.scale : autoScale(o, width, builtin);
            wlr_output_state_set_scale(&st, sc);
            wlr_output_state_set_transform(&st,
                                           saved && p.transform >= 0 ? (wl_output_transform)p.transform
                                           : WL_OUTPUT_TRANSFORM_NORMAL);
        }
        bool ok = wlr_output_commit_state(o, &st);
        wlr_output_state_finish(&st);
        return ok;
    };
    bool ok = commit(true);
    if (!ok) {
        fprintf(stderr, "[compositor] %s: the saved setup failed, using the preferred mode\n", o->name);
        ok = commit(false);
    }
    if (ok && enable && s->nightTemp < 6500) s->applyNightShift(this);
    return ok;
}

// In the layout (at x, y, or right of the others), with a scene output tied to it. wlroots drops the
// scene output when the screen leaves the layout, so a screen turned back on gets a new one.
void Output::place(bool hasPos, int x, int y) {
    bool fresh = wlr_output_layout_get(s->layout, out) == nullptr;
    wlr_output_layout_output* lo = hasPos ? wlr_output_layout_add(s->layout, out, x, y)
        : wlr_output_layout_add_auto(s->layout, out);
    if (!lo || !fresh) return;
    // another screen is up (not the first one at startup): this one fades in
    bool others = false;
    for (Output* x : s->outputs) others |= x != this && x->active();
    if (s->bootHandoff) bootCover();
    else if (others && !cover && !sphere::motion::reduceMotion()) {
        wlr_box b{};
        wlr_output_layout_get_box(s->layout, out, &b);
        const float black[4] = {0, 0, 0, 1};
        cover = wlr_scene_rect_create(s->lScreenIn, b.width, b.height, black);
        wlr_scene_node_set_position(&cover->node, b.x, b.y);
        coverAt = sphere::motion::now();
        coverFade = -1;
    }
    if (!so) {
        so = wlr_scene_output_create(s->scene, out);
        soDestroy.on(&so->events.destroy, [this](void*) {
            soDestroy.off();
            so = nullptr;
        });
    }
    wlr_scene_output_layout_add_output(s->sceneLayout, lo, so);
}

Output::~Output() {
    s->outputs.remove(this);
    s->chooserScreenGone(this);
    s->lineupScreenGone(this);
    if (mirrorCursor) wlr_output_cursor_destroy(mirrorCursor);
    mirrorCursor = nullptr;
    if (cover) wlr_scene_node_destroy(&cover->node);
    cover = nullptr;
    if (boot) wlr_scene_node_destroy(&boot->node);
    boot = nullptr;
    if (so) {
        soDestroy.off();
        so = nullptr;   // wlroots destroys it with the output
    }
    // the shell's own surfaces move to the main display; ones made for this screen close
    std::vector<wlr_layer_surface_v1*> close;
    for (LayerSurf* l : s->layers) {
        if (l->ls->output != out) continue;
        l->ls->output = nullptr;
        if (!l->autoOutput) close.push_back(l->ls);
    }
    for (View* v : s->views)
        if (v->lastOutput == this) {
            v->lastOutput = nullptr;   // outBox still says where it was
            v->home = out->name;       // and it goes back when this screen does
        }
    for (wlr_layer_surface_v1* ls : close) wlr_layer_surface_v1_destroy(ls);
    s->outputsChanged();
    s->screenModeSoon();   // the mirrored screen went: another one shows the desktop
}

// ---------------------------------------------------------------- which screen
Output* Server::outputAt(double lx, double ly) {
    wlr_output* o = wlr_output_layout_output_at(layout, lx, ly);
    if (o) return static_cast<Output*>(o->data);
    return primaryOutput();
}

Output* Server::primaryOutput() {
    if (wlr_output* o = wlr_output_layout_output_at(layout, cursor->x, cursor->y)) return static_cast<Output*>(o->data);
    return mainOutput();
}

Output* Server::mainOutput() {
    Output *first = nullptr, *built = nullptr;
    for (Output* o : outputs) {
        if (!o->active()) continue;
        if (!mainName.empty() && mainName == o->out->name) return o;
        if (!first) first = o;
        if (o->builtin && !built) built = o;
    }
    return built ? built : first;
}

Output* Server::outputNear(Output* from, int dir) {
    if (!from) return mainOutput();
    std::vector<Output*> act;
    for (Output* o : outputs)
        if (o->active()) act.push_back(o);
    if (dir == 4) {
        for (size_t i = 0; i < act.size(); i++)
            if (act[i] == from) return act[(i + 1) % act.size()];
        return act.empty() ? nullptr : act.front();
    }
    const wlr_box& f = from->full;
    double fx = f.x + f.width / 2.0, fy = f.y + f.height / 2.0;
    Output* best = nullptr;
    double bestD = 1e18;
    for (Output* o : act) {
        if (o == from) continue;
        const wlr_box& b = o->full;
        double cx = b.x + b.width / 2.0, cy = b.y + b.height / 2.0, dx = cx - fx, dy = cy - fy;
        bool ok = dir == 0 ? dx < 0 && std::fabs(dx) >= std::fabs(dy) * 0.5
                : dir == 1 ? dx > 0 && std::fabs(dx) >= std::fabs(dy) * 0.5
                : dir == 2 ? dy < 0 && std::fabs(dy) >= std::fabs(dx) * 0.5
                           : dy > 0 && std::fabs(dy) >= std::fabs(dx) * 0.5;
        double d = dx * dx + dy * dy;
        if (ok && d < bestD) best = o, bestD = d;
    }
    return best;
}

float Server::maxScale() {
    float m = 1;
    for (Output* o : outputs)
        if (o->out->enabled) m = std::max(m, o->out->scale);
    return m;
}

// ---------------------------------------------------------------- windows between screens
static int mapAxis(int pos, int size, int fromPos, int fromSize, int toPos, int toSize) {
    if (toSize <= size) return toPos;
    double rel = fromSize > size ? std::clamp((double)(pos - fromPos) / (fromSize - size), 0.0, 1.0) : 0.5;
    return toPos + (int)std::lround(rel * (toSize - size));
}

// Moves a window to another screen: the same place relative to the work area (smaller if it would
// not fit), zoomed / full-screen again there, its un-zoomed size kept for later.
void Server::moveToOutput(View* v, Output* to) {
    if (!v || !to || !to->active()) return;
    tilingSoon();   // (it leaves one screen's tiles for another's)
    Output* was = v->lastOutput;
    if (was == to && was->active()) return;
    endAnims(v, true);
    wlr_box before = v->frameBox();
    bool gone = !(was && was->active());   // its screen went away: nowhere on a screen to glide from
    wlr_box from = was && was->active() ? was->usable : v->outBox;
    wlr_box u = to->usable.width > 0 ? to->usable : to->full;
    if (from.width <= 0 || from.height <= 0) from = u;
    if (v->ftl && was && was != to) wlr_foreign_toplevel_handle_v1_output_leave(v->ftl, was->out);
    v->lastOutput = to;
    v->outBox = u;
    if (v->ftl) wlr_foreign_toplevel_handle_v1_output_enter(v->ftl, to->out);

    auto mapBox = [&](wlr_box c) {   // a content box from `from` to `u`
        int th = v->titleH();
        c.width = std::min(c.width, u.width);
        c.height = std::min(c.height, std::max(1, u.height - th));
        int fx = mapAxis(c.x, c.width, from.x, from.width, u.x, u.width);
        int fy = mapAxis(c.y - th, c.height + th, from.y, from.height, u.y, u.height);
        return wlr_box{fx, fy + th, c.width, c.height};
    };
    if (v->restore.width > 0) v->restore = mapBox(v->restore);
    wlr_box after{};   // the frame where it lands (its size once the client has redrawn)
    if (v->fullscreen || v->maximized) {
        if (v->fullscreen) v->setFullscreen(true);
        else v->setMaximized(true);
        after = {v->x, v->y, v->requested.width, v->requested.height + v->titleH()};
    } else {
        wlr_box c = v->contentBox();
        wlr_box n = mapBox(c);
        if (n.width != c.width || n.height != c.height) v->setContent(n);
        else v->moveTo(n.x, n.y - v->titleH());
        after = {v->x, v->y, n.width, n.height + v->titleH()};
    }
    v->deco.update();   // the frame's pixels follow the new screen's scale
    if (getenv("VELOCITY_ANIM_DEBUG"))
        fprintf(stderr, "[anim] to screen %s: %d,%d %dx%d -> %d,%d %dx%d%s\n", to->out->name, before.x, before.y,
                before.width, before.height, after.x, after.y, after.width, after.height,
                gone ? " (its screen went)" : "");
    animScreenMove(v, before, after, gone);
    for (Output* o : outputs) wlr_output_schedule_frame(o->out);
}

static void shiftView(View* v, int dx, int dy) {
    v->moveTo(v->x + dx, v->y + dy);
    v->requested.x += dx;
    v->requested.y += dy;
    if (v->restore.width > 0) {
        v->restore.x += dx;
        v->restore.y += dy;
    }
}

void Server::outputsChanged() {
    tilingSoon();   // (screens came or went: each one's tiles again)
    for (Output* o : outputs)
        if (o->boot && o->active()) o->bootCover();   // (moved, or a new mode or scale: the logo stays put)
    // 1. a screen that moved in the layout takes its windows along
    for (Output* o : outputs) {
        wlr_box now{};
        if (o->active()) wlr_output_layout_get_box(layout, o->out, &now);
        if (o->full.width <= 0 || now.width <= 0) continue;
        int dx = now.x - o->full.x, dy = now.y - o->full.y;
        if (!dx && !dy) continue;
        for (View* v : views)
            if (v->lastOutput == o) {
                shiftView(v, dx, dy);
                shiftAnims(v, dx, dy);
            }
    }
    // 2. the shell's surfaces live on the main display; those made for a screen that is off close
    Output* m = mainOutput();
    std::vector<wlr_layer_surface_v1*> close;
    std::vector<Output*> rearrange;
    for (LayerSurf* l : layers) {
        Output* lo = l->ls->output ? static_cast<Output*>(l->ls->output->data) : nullptr;
        if (l->autoOutput) {
            if (m && lo != m) {
                l->ls->output = m->out;
                if (lo) rearrange.push_back(lo);
            }
        } else if (lo && !lo->active()) close.push_back(l->ls);
    }
    for (wlr_layer_surface_v1* ls : close) wlr_layer_surface_v1_destroy(ls);
    // 3. work areas
    for (Output* o : outputs) {
        if (o->active()) arrangeLayers(o);
        else o->full = o->usable = {};
    }
    // 4. windows on no screen (it went away, was turned off, or shrank under them) go to the main one
    for (View* v : views) {
        if (!v->placed || !v->mapped) continue;
        Output* lo = v->lastOutput;
        bool ok = lo && lo->active();
        if (ok) {
            wlr_box f = v->frameBox();
            wlr_box bar{f.x, f.y, std::max(1, f.width), std::max(24, v->titleH())};   // something to grab
            ok = wlr_output_layout_intersects(layout, nullptr, &bar);
        }
        if (!ok && m) {
            if (lo && !lo->active()) v->home = lo->out->name;   // turned off: back on it when it comes on
            if (lo && lo->active()) v->outBox = lo->usable;
            v->lastOutput = lo && lo->active() ? lo : nullptr;
            moveToOutput(v, lo && lo->active() ? lo : m);
            if (v->lastOutput == lo && lo) {   // shrank under it, same screen: pull it back in
                wlr_box u = lo->usable;
                wlr_box f = v->frameBox();
                int nx = std::clamp(f.x, u.x, std::max(u.x, u.x + u.width - f.width));
                int ny = std::clamp(f.y, u.y, std::max(u.y, u.y + u.height - f.height));
                v->moveTo(nx, ny);
            }
        } else if (ok) {
            v->outBox = lo->usable;
        }
    }
    // 5. windows whose screen came back go back onto it (when the layout has settled: one change of
    // screens can move them several times, a glide would start from a place that is no longer there)
    windowsHomeSoon();
    updateOutputConfig();
    overviewScreensChanged();
    shotScreensChanged();
    recordScreensChanged();
    // the pointer never stays on a screen that is gone
    if (m && cursor && !wlr_output_layout_output_at(layout, cursor->x, cursor->y)) {
        wlr_cursor_warp(cursor, nullptr, m->full.x + m->full.width / 2.0, m->full.y + m->full.height / 2.0);
        pointerRefocus();
    }
    syncMirrors();
    lockCovers();   // (locked: a cover over each screen as they are now)
    for (Output* o : outputs)
        if (o->out->enabled) wlr_output_schedule_frame(o->out);
}

void Server::windowsHomeSoon() {
    bool any = false;
    for (View* v : views) any |= !v->home.empty();
    if (!any || homeIdle) return;
    homeIdle = wl_event_loop_add_idle(loop, [](void* d) {
        auto* s = static_cast<Server*>(d);
        s->homeIdle = nullptr;
        for (View* v : s->views) {
            if (v->home.empty() || !v->placed || !v->mapped) continue;
            Output* h = nullptr;
            for (Output* o : s->outputs)
                if (o->active() && v->home == o->out->name) h = o;
            if (!h) continue;
            v->home.clear();   // back where it was: it stays, wherever it goes from here
            if (v->lastOutput != h) s->moveToOutput(v, h);
        }
    }, this);
}

// ---------------------------------------------------------------- out of the boot splash
// Plymouth's theme (os/plymouth/velocityos): the logo and where its two-step module puts it
namespace {
const char* kTheme = "/usr/share/plymouth/themes/velocityos";
struct BootLogo {
    cairo_surface_t* img = nullptr;
    double ax = .5, ay = .42;   // WatermarkHorizontalAlignment / WatermarkVerticalAlignment
};
const BootLogo& splashLogo() {
    static BootLogo l = [] {
        BootLogo b;
        cairo_surface_t* s = cairo_image_surface_create_from_png((std::string(kTheme) + "/watermark.png").c_str());
        if (cairo_surface_status(s) == CAIRO_STATUS_SUCCESS) b.img = s;
        else cairo_surface_destroy(s);
        std::ifstream f(std::string(kTheme) + "/velocityos.plymouth");
        for (std::string line; std::getline(f, line);) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "WatermarkHorizontalAlignment") b.ax = atof(v.c_str());
            else if (k == "WatermarkVerticalAlignment") b.ay = atof(v.c_str());
        }
        return b;
    }();
    return l;
}
// Plymouth's own guess at a screen's scale (ply-utils.c): 2 for a tall enough screen past 192 dpi
int plymouthScale(int w, int h, int wmm, int hmm) {
    if (h < 1200 || wmm <= 0 || hmm <= 0) return 1;
    if ((wmm == 160 && hmm == 90) || (wmm == 160 && hmm == 100) || (wmm == 16 && hmm == 9) || (wmm == 16 && hmm == 10))
        return 1;   // an aspect ratio, not a size
    return w / (wmm / 25.4) > 192 && h / (hmm / 25.4) > 192 ? 2 : 1;
}
bool plymouthUp() {
    std::ifstream f("/run/plymouth/pid");
    long pid = 0;
    if (!(f >> pid) || pid <= 1) return false;
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
}
}  // namespace

void Output::bootCover() {
    if (!boot) {
        boot = wlr_scene_tree_create(s->lBoot);
        const float black[4] = {0, 0, 0, 1};
        bootBg = wlr_scene_rect_create(boot, 1, 1, black);
        if (cairo_surface_t* img = splashLogo().img)
            bootLogo = wlr_scene_buffer_create(boot, cairoBuffer(cairo_surface_reference(img)));
        bootFade = -1;
        wlr_scene_node_raise_to_top(&s->lBoot->node);
    }
    wlr_box b{};
    wlr_output_layout_get_box(s->layout, out, &b);
    wlr_scene_node_set_position(&boot->node, b.x, b.y);
    wlr_scene_rect_set_size(bootBg, std::max(b.width, 1), std::max(b.height, 1));
    if (!bootLogo) return;
    // where Plymouth drew it, in its pixels (x = alignment * (width - logo width), at its scale), then ours
    const BootLogo& l = splashLogo();
    int pw = 0, ph = 0;
    wlr_output_transformed_resolution(out, &pw, &ph);
    int ps = plymouthScale(pw, ph, out->phys_width, out->phys_height);
    int lw = cairo_image_surface_get_width(l.img), lh = cairo_image_surface_get_height(l.img);
    double x = std::floor(l.ax * (pw / ps - lw)) * ps, y = std::floor(l.ay * (ph / ps - lh)) * ps;
    float k = out->scale > 0 ? out->scale : 1;
    wlr_scene_buffer_set_dest_size(bootLogo, (int)std::lround(lw * ps / k), (int)std::lround(lh * ps / k));
    wlr_scene_node_set_position(&bootLogo->node, (int)std::lround(x / k), (int)std::lround(y / k));
}

// the desktop (or the login screen) is up everywhere: the pointer comes back
void Server::bootHandoffDone() {
    if (!bootHandoff) return;
    bootHandoff = false;
    wlr_cursor_set_xcursor(cursor, xcursor, cursorName.empty() || cursorName == "(client)" ? "default" : cursorName.c_str());
    if (cursorName == "(client)") cursorName = "default";
}

// A screen that came on: black over its desktop until the shell's wallpaper is on it (or it has
// waited long enough), then fading away under the windows. Out of the boot splash, the splash's
// picture over everything instead, until the wallpaper or the login screen is up.
void Server::tickScreenCovers() {
    namespace mo = sphere::motion;
    constexpr double kMaxWait = 1.2, kSettle = 0.12, kFade = 0.45;
    constexpr double kBootWait = 8, kBootFade = 0.5;
    double now = mo::now();
    bool booting = false;
    for (Output* o : outputs) {
        if (!o->boot) continue;
        if (!o->active()) {
            wlr_scene_node_destroy(&o->boot->node);
            o->boot = nullptr;
            continue;
        }
        if (o->bootFade < 0) {
            bool up = now - bootSince > kBootWait;
            for (LayerSurf* l : layers)
                up |= l->mapped && l->ls->output == o->out &&
                    (l->ls->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND ||
                     l->ls->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);   // (the login screen)
            // or a full-screen window on it: Setup Assistant, which comes before the shell
            for (View* v : views) up |= v->mapped && v->fullscreen && v->lastOutput == o;
            if (up) o->bootFade = now + kSettle;
        }
        float a = 1;
        if (o->bootFade >= 0 && now > o->bootFade)
            a = 1 - mo::easeOut(mo::clamp01((float)((now - o->bootFade) / (mo::reduceMotion() ? 0.01 : kBootFade))));
        if (a <= 0) {
            wlr_scene_node_destroy(&o->boot->node);
            o->boot = nullptr;
            continue;
        }
        booting = true;   // (the pointer comes back once it is gone)
        const float black[4] = {0, 0, 0, a};
        wlr_scene_rect_set_color(o->bootBg, black);
        if (o->bootLogo) wlr_scene_buffer_set_opacity(o->bootLogo, a);
        wlr_output_schedule_frame(o->out);
    }
    if (bootHandoff && !booting && now - bootSince > 0.5) bootHandoffDone();
    for (Output* o : outputs) {
        if (!o->cover) continue;
        if (!o->active()) {
            wlr_scene_node_destroy(&o->cover->node);
            o->cover = nullptr;
            continue;
        }
        if (o->coverFade < 0) {
            bool up = now - o->coverAt > kMaxWait;
            for (LayerSurf* l : layers)
                up |= l->mapped && l->ls->output == o->out &&
                    l->ls->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
            if (up) o->coverFade = now + kSettle;   // a moment for its first picture
        }
        float a = 1;
        if (o->coverFade >= 0 && now > o->coverFade)
            a = 1 - mo::easeOut(mo::clamp01((float)((now - o->coverFade) / (kFade * mo::slow()))));
        if (a <= 0) {
            wlr_scene_node_destroy(&o->cover->node);
            o->cover = nullptr;
            continue;
        }
        const float black[4] = {0, 0, 0, a};
        wlr_scene_rect_set_color(o->cover, black);
        wlr_scene_rect_set_size(o->cover, o->full.width, o->full.height);
        wlr_scene_node_set_position(&o->cover->node, o->full.x, o->full.y);
        wlr_output_schedule_frame(o->out);
    }
}

// ---------------------------------------------------------------- work area
void Server::arrangeLayers(Output* o) {
    wlr_box full{};
    wlr_output_layout_get_box(layout, o->out, &full);
    o->full = full;
    wlr_box usable = full;
    // exclusive zones first (top to bottom), then everything else in what is left
    const zwlr_layer_shell_v1_layer order[] = {ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                                               ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND};
    for (int pass = 0; pass < 2; pass++)
        for (auto layer : order)
            for (LayerSurf* l : layers) {
                if (l->ls->output != o->out || l->ls->current.layer != layer || !l->ls->initialized) continue;
                bool excl = l->ls->current.exclusive_zone > 0;
                if ((pass == 0) != excl) continue;
                wlr_scene_layer_surface_v1_configure(l->scene, &full, &usable);
                int lx, ly;
                wlr_scene_node_coords(&l->scene->tree->node, &lx, &ly);
                wlr_scene_node_set_position(&l->popups->node, lx, ly);
            }
    bool changed = usable.x != o->usable.x || usable.y != o->usable.y || usable.width != o->usable.width ||
                   usable.height != o->usable.height;
    o->usable = usable;
    if (changed)
        for (View* v : views) {
            if (v->lastOutput != o) continue;
            v->outBox = usable;
            if (v->maximized) v->setMaximized(true);
            if (v->fullscreen) v->setFullscreen(true);
        }
    if (changed) tilingSoon();   // (the Dock grew, a screen's scale changed: the tiles follow the work area)
}

void Server::arrangeAll() { outputsChanged(); }

void Server::updateOutputConfig() {
    wlr_output_configuration_v1* cfg = wlr_output_configuration_v1_create();
    for (Output* o : outputs) {
        wlr_output_configuration_head_v1* h = wlr_output_configuration_head_v1_create(cfg, o->out);
        wlr_box b{};
        wlr_output_layout_get_box(layout, o->out, &b);
        if (o->mirroring) {   // on, over the screen it shows (as other tools report mirroring)
            if (Output* m = mainOutput()) b = m->full;
        }
        h->state.enabled = o->active() || o->mirroring;
        h->state.x = b.x;
        h->state.y = b.y;
    }
    wlr_output_manager_v1_set_configuration(outputMgr, cfg);
}

static bool applyConfig(Server* s, wlr_output_configuration_v1* cfg, bool test) {
    bool ok = true;
    // never turn every screen off
    bool anyOn = false;
    wlr_output_configuration_head_v1* h;
    wl_list_for_each(h, &cfg->heads, link) anyOn |= h->state.enabled;
    if (!anyOn) return false;
    wl_list_for_each(h, &cfg->heads, link) {
        wlr_output_state st;
        wlr_output_state_init(&st);
        wlr_output_head_v1_state_apply(&h->state, &st);
        if (test) ok &= wlr_output_test_state(h->state.output, &st);
        else ok &= wlr_output_commit_state(h->state.output, &st);
        wlr_output_state_finish(&st);
    }
    if (!test && ok) {
        // turned off first (their windows wait for the new layout), then placed
        wl_list_for_each(h, &cfg->heads, link)
            if (!h->state.enabled) wlr_output_layout_remove(s->layout, h->state.output);
        wl_list_for_each(h, &cfg->heads, link) {
            if (!h->state.enabled) continue;
            if (auto* o = static_cast<Output*>(h->state.output->data)) o->place(true, h->state.x, h->state.y);
        }
    }
    return ok;
}

void Server::setupOutputs() {
    // straight out of the boot splash (velocityos: plymouth-quit-handoff.conf): start as it left the screens
    // (VELOCITY_BOOT_COVER=1 / 0: as if it was / wasn't, for tests)
    const char* force = getenv("VELOCITY_BOOT_COVER");
    // (not for the session after the login screen, even when Plymouth hasn't quit yet: the greeter was over it)
    const char* login = getenv("VELOCITY_LOGIN_INTRO");
    bootHandoff = force ? *force == '1' : plymouthUp() && !(login && *login == '1');
    bootSince = sphere::motion::now();
    loadDisplayPrefs();
    loadScreenMode();
    loadLineup();
    loadTiling();
    newOutput.on(&backend->events.new_output, [this](void* d) { new Output(this, static_cast<wlr_output*>(d)); });
    layoutChange.on(&layout->events.change, [this](void*) { outputsChanged(); });

    outputMgr = wlr_output_manager_v1_create(dpy);
    outApply.on(&outputMgr->events.apply, [this](void* d) {
        auto* cfg = static_cast<wlr_output_configuration_v1*>(d);
        loadDisplayPrefs();   // velocity-displays applies what Settings saved: the main display may have changed
        if (applyConfig(this, cfg, false)) wlr_output_configuration_v1_send_succeeded(cfg);
        else wlr_output_configuration_v1_send_failed(cfg);
        wlr_output_configuration_v1_destroy(cfg);
        outputsChanged();
        for (View* v : views) v->deco.update();   // the frame's pixels follow the scale
        screenModeSoon();   // mirroring: the screens it placed show the main display again
    });
    outTest.on(&outputMgr->events.test, [this](void* d) {
        auto* cfg = static_cast<wlr_output_configuration_v1*>(d);
        if (applyConfig(this, cfg, true)) wlr_output_configuration_v1_send_succeeded(cfg);
        else wlr_output_configuration_v1_send_failed(cfg);
        wlr_output_configuration_v1_destroy(cfg);
    });

    gamma = wlr_gamma_control_manager_v1_create(dpy);
    setGamma.on(&gamma->events.set_gamma, [](void* d) {
        auto* ev = static_cast<wlr_gamma_control_manager_v1_set_gamma_event*>(d);
        wlr_output_state st;
        wlr_output_state_init(&st);
        if (wlr_gamma_control_v1_apply(ev->control, &st)) {
            if (!wlr_output_test_state(ev->output, &st)) wlr_gamma_control_v1_send_failed_and_destroy(ev->control);
            else wlr_output_commit_state(ev->output, &st);
        }
        wlr_output_state_finish(&st);
    });
}

} // namespace sc
