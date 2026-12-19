// Tiling (experimental): the whole system's windows side by side, none over another.
//
// While it is on (System Settings ▸ General ▸ Experimental Features, Ctrl+Super+T, "tiling on|off|toggle" on the
// control fifo; kept in ~/.config/velocityos/tiling) every window on every screen and desktop is given a tile of
// its screen's work area, with gaps between them: one window fills it; with more, the first (the main one)
// takes the left part and the others share the right, one above the other. New windows join at the end and
// open in their tile; one that closes or is minimized leaves room for the others, which glide to their new
// tiles.
//
// Not tiled: windows zoomed or full screen (they are over the tiles until they come back), dialogs (a window
// with a parent), windows of one size (their minimum is their maximum) and a few small panels that are not
// work windows (Calculator, Force Quit), any window floated with Super+Shift+F, and a window whose
// smallest size is bigger than the tile it would get (it waits over the tiles, in the middle of its screen,
// until there is room for it).
//
// By hand: dragging a window onto another swaps the two; dragging the edge between the main window and the
// others moves it (each screen keeps its own); Super+Left / Right swap the window with the one before or
// after it, Super+Return makes it the main one. Turned off, every window goes back where it was.
#include "server.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <set>

namespace sc {

namespace {

constexpr int kGap = 10;                         // around and between the tiles
constexpr double kRatio = 0.55;                  // the main window's share of the width, at first
constexpr double kRatioMin = 0.2, kRatioMax = 0.8;

std::string confFile() {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    return base + "/velocityos/tiling";
}

// panels that open over the work, not windows to work in (by app id)
bool floatsByKind(View* v) {
    static const std::set<std::string> kPanels = {
        "org.velocityos.calculator", "org.velocityos.forcequit", "org.velocityos.openwith", "org.velocityos.about",
        "org.velocityos.setup",      "org.gnome.Calculator",     "gnome-calculator"};
    return kPanels.count(v->appId()) > 0;
}

// a window of one size, or a dialog
bool fixedOrDialog(View* v) {
    if (v->xdg) {
        if (v->xdg->parent) return true;
        const auto& c = v->xdg->current;
        if (c.min_width > 0 && c.min_width == c.max_width && c.min_height > 0 && c.min_height == c.max_height)
            return true;
    } else if (v->xw) {
        if (v->xw->parent || v->xw->modal) return true;
        if (const xcb_size_hints_t* h = v->xw->size_hints)
            if (h->min_width > 0 && h->min_width == h->max_width && h->min_height > 0 &&
                h->min_height == h->max_height)
                return true;
    }
    return false;
}

// the smallest content size the window takes (0: any)
void minSize(View* v, int* w, int* h) {
    *w = *h = 0;
    if (v->xdg) {
        *w = v->xdg->current.min_width;
        *h = v->xdg->current.min_height;
    } else if (v->xw && v->xw->size_hints) {
        *w = std::max(0, (int)v->xw->size_hints->min_width);
        *h = std::max(0, (int)v->xw->size_hints->min_height);
    }
}

bool fits(View* v, const wlr_box& frame) {
    int w, h;
    minSize(v, &w, &h);
    return w <= frame.width && h <= frame.height - v->titleH();
}

Output* outputOf(Server* s, View* v) {
    if (v->lastOutput && v->lastOutput->active()) return v->lastOutput;
    wlr_box f = v->frameBox();
    Output* o = s->outputAt(f.x + f.width / 2.0, f.y + f.height / 2.0);
    return o ? o : s->primaryOutput();
}

bool sameBox(const wlr_box& a, const wlr_box& b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

}  // namespace

struct Tiling {
    bool on = false;
    std::vector<View*> order;              // the windows in tiling order (every screen's), the main one first
    std::map<View*, wlr_box> restore;      // where each was (content box) before it was tiled
    std::map<View*, wlr_box> given;        // the frame box it was given last (unchanged: not asked again)
    std::set<View*> floating;              // floated by hand
    std::set<View*> tooBig;                // bigger than the tile they'd get (this arrangement)
    std::map<std::string, double> ratio;   // the main window's share, per screen (connector name)
    wl_event_source* idle = nullptr;
    bool arranging = false;
    View* opening = nullptr;               // tilingPlace's window: put in its tile, not glided there
};

// ------------------------------------------------------------------ the layout
// which windows are tiled on `o` now, in order (new ones join at the end)
static std::vector<View*> tiledOn(Server* s, Output* o, View* extra = nullptr) {
    Tiling* t = s->tl;
    std::vector<View*> vs;
    for (View* v : t->order)
        if (v != extra && s->tileable(v) && outputOf(s, v) == o) vs.push_back(v);
    if (extra) vs.push_back(extra);
    return vs;
}

// the frame boxes of n tiles in o's work area
static std::vector<wlr_box> tiles(Server* s, Output* o, size_t n) {
    std::vector<wlr_box> out;
    if (!n) return out;
    wlr_box u = o->usable;
    wlr_box a{u.x + kGap, u.y + kGap, u.width - 2 * kGap, u.height - 2 * kGap};
    if (n == 1) return {a};
    auto it = s->tl->ratio.find(o->out->name);
    double r = it == s->tl->ratio.end() ? kRatio : it->second;
    int mw = (int)std::lround((a.width - kGap) * r);
    out.push_back({a.x, a.y, mw, a.height});
    int sx = a.x + mw + kGap, sw = a.width - mw - kGap;
    int m = (int)n - 1, h = (a.height - kGap * (m - 1)) / m;
    for (int i = 0; i < m; i++) {
        int y = a.y + i * (h + kGap);
        int hh = i == m - 1 ? a.y + a.height - y : h;   // the last one takes what rounding left over
        out.push_back({sx, y, sw, hh});
    }
    return out;
}

static void giveTile(Server* s, View* v, const wlr_box& b, bool animate) {
    Tiling* t = s->tl;
    auto g = t->given.find(v);
    if (g != t->given.end() && sameBox(g->second, b) && sameBox(v->frameBox(), b)) return;
    if (!t->restore.count(v)) t->restore[v] = v->contentBox();
    t->given[v] = b;
    wlr_box from = v->frameBox();
    int th = v->titleH();
    if (v->xdg)
        wlr_xdg_toplevel_set_tiled(v->xdg, WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
    v->setContent({b.x, b.y + th, b.width, b.height - th});
    if (animate && v->shown() && !v->pendingOpen && v != t->opening) s->animZoom(v, from, b);
}

// ------------------------------------------------------------------ Server
bool Server::tilingOn() const { return tl && tl->on; }

bool Server::tileable(View* v) const {
    if (!tl || !tl->on || !v->mapped || v->minimized || !v->onSpace() || v->fullscreen || v->maximized) return false;
    if (tl->floating.count(v) || tl->tooBig.count(v) || floatsByKind(v) || fixedOrDialog(v)) return false;
    return true;
}

bool Server::tiled(View* v) const { return tl && tl->given.count(v) && tileable(v); }

void Server::loadTiling() {
    if (!tl) tl = new Tiling();
    std::ifstream f(confFile());
    std::string w;
    f >> w;
    tl->on = w == "on";   // (no windows yet: they are tiled as they come)
}

void Server::setTiling(int want) {
    if (!tl) tl = new Tiling();
    bool on = want < 0 ? !tl->on : want > 0;
    if (on == tl->on) return;
    if (on && lineupOn()) setLineup(0);   // one way of arranging the windows at a time
    tl->on = on;
    std::ofstream(confFile()) << (on ? "on\n" : "off\n");
    if (on) {
        tl->given.clear();
        tl->order.clear();
        // the windows in their stacking order, the one in front first: it becomes the main one
        for (View* v : views)
            if (v->mapped) tl->order.push_back(v);
        tilingArrange(true);
        return;
    }
    // back where each was
    for (View* v : views) {
        auto r = tl->restore.find(v);
        if (r == tl->restore.end() || !v->mapped) continue;
        if (v->xdg) wlr_xdg_toplevel_set_tiled(v->xdg, WLR_EDGE_NONE);
        if (v->maximized || v->fullscreen) {
            v->restore = r->second;   // (where it goes when it leaves zoom / full screen)
            continue;
        }
        wlr_box from = v->frameBox();
        v->setContent(r->second);
        if (v->shown()) animZoom(v, from, {v->x, v->y, r->second.width, r->second.height + v->titleH()});
    }
    tl->restore.clear();
    tl->given.clear();
    tl->order.clear();
    tl->floating.clear();
    tl->tooBig.clear();
}

void Server::tilingLine(const char* arg) {
    std::string a = arg ? arg : "";
    while (!a.empty() && a.front() == ' ') a.erase(0, 1);
    while (!a.empty() && (a.back() == ' ' || a.back() == '\n')) a.pop_back();
    setTiling(a == "on" ? 1 : a == "off" ? 0 : -1);
}

void Server::tilingSoon() {
    if (!tilingOn() || tl->arranging || tl->idle) return;
    tl->idle = wl_event_loop_add_idle(loop, [](void* d) {
        auto* s = static_cast<Server*>(d);
        s->tl->idle = nullptr;
        s->tilingArrange(true);
    }, this);
}

void Server::tilingArrange(bool animate) {
    if (!tilingOn()) return;
    tl->arranging = true;
    // windows that came since: at the end, in the order they came (views: the newest first)
    for (auto it = views.rbegin(); it != views.rend(); ++it)
        if ((*it)->mapped && std::find(tl->order.begin(), tl->order.end(), *it) == tl->order.end())
            tl->order.push_back(*it);
    std::set<View*> wasTooBig;
    wasTooBig.swap(tl->tooBig);
    for (Output* o : outputs) {
        if (!o->active() || o->mirroring) continue;
        std::vector<View*> vs = tiledOn(this, o);
        std::vector<wlr_box> bs = tiles(this, o, vs.size());
        // one that can't be as small as its tile waits over the others; the rest share the screen
        for (bool again = true; again && !vs.empty();) {
            again = false;
            for (size_t i = 0; i < vs.size(); i++)
                if (!fits(vs[i], bs[i])) {
                    tl->tooBig.insert(vs[i]);
                    vs.erase(vs.begin() + (long)i);
                    bs = tiles(this, o, vs.size());
                    again = true;
                    break;
                }
        }
        for (size_t i = 0; i < vs.size(); i++) giveTile(this, vs[i], bs[i], animate);
    }
    // a window that left the tiles (floated, zoomed, a dialog now): given nothing, so it is asked again when
    // it comes back. One too big for its tile: in the middle of its screen, as big as it has to be.
    for (auto it = tl->given.begin(); it != tl->given.end();) {
        View* v = it->first;
        if (tileable(v)) {
            ++it;
            continue;
        }
        if (v->xdg && !v->maximized) wlr_xdg_toplevel_set_tiled(v->xdg, WLR_EDGE_NONE);
        if (tl->tooBig.count(v) && !wasTooBig.count(v) && v->mapped && !v->maximized && !v->fullscreen) {
            Output* o = outputOf(this, v);
            int mw, mh;
            minSize(v, &mw, &mh);
            auto r = tl->restore.find(v);
            wlr_box want = r != tl->restore.end() ? r->second : v->contentBox();
            wlr_box u = o->usable, from = v->frameBox();
            int w = std::min(std::max(want.width, mw), u.width);
            int h = std::min(std::max(want.height, mh), u.height - v->titleH());
            v->setContent({u.x + (u.width - w) / 2, u.y + (u.height - h - v->titleH()) / 2 + v->titleH(), w, h});
            if (animate && v->shown()) animZoom(v, from, {v->x, v->y, w, h + v->titleH()});
        }
        it = tl->given.erase(it);
    }
    tl->arranging = false;
}

bool Server::tilingPlan(View* v, wlr_box* frame) {
    if (!tilingOn() || floatsByKind(v) || fixedOrDialog(v)) return false;
    Output* o = primaryOutput();
    if (!o) return false;
    std::vector<View*> vs = tiledOn(this, o, v);
    std::vector<wlr_box> bs = tiles(this, o, vs.size());
    if (!fits(v, bs.back())) return false;   // (it opens as it would, over the tiles)
    *frame = bs.back();
    return true;
}

void Server::tilingPlace(View* v) {
    if (!tilingOn()) return;
    if (std::find(tl->order.begin(), tl->order.end(), v) == tl->order.end()) tl->order.push_back(v);
    // the new window straight into its tile (it opens there); the others glide aside
    tl->opening = v;
    tilingArrange(true);
    tl->opening = nullptr;
}

void Server::tilingForget(View* v) {
    if (!tl) return;
    tl->order.erase(std::remove(tl->order.begin(), tl->order.end(), v), tl->order.end());
    tl->restore.erase(v);
    tl->given.erase(v);
    tl->floating.erase(v);
    tl->tooBig.erase(v);
    tilingSoon();
}

// dropped after a move: onto another tiled window, the two swap; anywhere else it goes back to its tile
void Server::tilingMoved(View* v) {
    if (!tilingOn() || !tl->given.count(v)) return;
    v->updateOutput();
    for (View* w : views) {
        if (w == v || !tiled(w)) continue;
        wlr_box b = w->frameBox();
        if (cursor->x >= b.x && cursor->x < b.x + b.width && cursor->y >= b.y && cursor->y < b.y + b.height) {
            auto a = std::find(tl->order.begin(), tl->order.end(), v);
            auto c = std::find(tl->order.begin(), tl->order.end(), w);
            if (a != tl->order.end() && c != tl->order.end()) std::iter_swap(a, c);
            break;
        }
    }
    tl->given.erase(v);   // (asked again even if its tile is the same: it was dragged away from it)
    tilingArrange(true);
}

// the edge between the main window and the others, dragged: the share follows the pointer
bool Server::tilingResize(View* v) {
    if (!tilingOn() || !tl->given.count(v)) return false;
    if (resizeEdges & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
        Output* o = outputOf(this, v);
        if (o && tiledOn(this, o).size() > 1) {
            wlr_box u = o->usable;
            double r = (cursor->x - (u.x + kGap)) / std::max(1, u.width - 2 * kGap);
            tl->ratio[o->out->name] = std::clamp(r, kRatioMin, kRatioMax);
            tilingArrange(false);
        }
    }
    return true;   // (a tiled window isn't resized any other way)
}

// the keys' actions (input.cpp): tile-float, tile-main, and the snaps while tiling
bool Server::tilingAction(const std::string& a, View* v) {
    if (!tilingOn() || !v) return false;
    if (a == "tile-float") {
        if (tl->floating.count(v)) tl->floating.erase(v);
        else {
            tl->floating.insert(v);
            // out of its tile: back to the size it had, in the middle of its screen
            auto r = tl->restore.find(v);
            if (Output* o = outputOf(this, v); o && r != tl->restore.end()) {
                wlr_box u = o->usable, from = v->frameBox();
                int w = std::min(r->second.width, u.width - 80), h = std::min(r->second.height, u.height - 80);
                if (v->xdg) wlr_xdg_toplevel_set_tiled(v->xdg, WLR_EDGE_NONE);
                v->setContent({u.x + (u.width - w) / 2, u.y + (u.height - h) / 3 + v->titleH(), w, h});
                animZoom(v, from, {v->x, v->y, w, h + v->titleH()});
                tl->given.erase(v);
            }
        }
        tilingArrange(true);
        return true;
    }
    if (!tiled(v)) return false;
    Output* o = outputOf(this, v);
    std::vector<View*> vs = tiledOn(this, o);
    auto at = std::find(vs.begin(), vs.end(), v);
    if (at == vs.end()) return false;
    View* other = nullptr;
    if (a == "tile-main") other = vs.front();
    else if (a == "snap-left") other = at == vs.begin() ? nullptr : *(at - 1);
    else if (a == "snap-right") other = at + 1 == vs.end() ? nullptr : *(at + 1);
    else return false;
    if (other && other != v) {
        auto p = std::find(tl->order.begin(), tl->order.end(), v);
        auto q = std::find(tl->order.begin(), tl->order.end(), other);
        std::iter_swap(p, q);
        tilingArrange(true);
    }
    return true;
}

}  // namespace sc
