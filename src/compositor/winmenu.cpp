// velocity-compositor: where a window goes, from its green light.
//
// The pointer resting on the green light a moment shows a popover under it:
//   Move & Resize    the left / right / top / bottom half of its screen, or a quarter
//   Fill & Arrange   the whole work area, the middle, or side by side (or one above the other) with the
//                    window behind it on that screen
//   Full Screen, Move to <the next screen>, Return to Previous Size (after one of the above)
// Each choice shows its name as the pointer goes over it; a click does it and the popover goes. Moving
// away from the light and the popover, a click elsewhere or Escape closes it.
//
// The lights the compositor draws (deco.cpp) say when the pointer is on the green one; Velocity OS apps
// draw their own, and say so on the control fifo: "zoom-hover PID X Y" (the light's centre in the
// window's own coordinates). Not with Tiling or Lineup on (they place the windows themselves), nor for a
// window of one size or in full screen.
//
// "place-<where>" in the key bindings and "place <where>" on the control fifo do the same for the window
// in front (left, right, top, bottom, top-left..., fill, center, left-right, top-bottom, restore).
#include "server.h"
#include "../sphere/i18n.h"
#include "../sphere/motion.h"

#include <cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <cmath>

namespace sc {

wlr_buffer* cairoBuffer(cairo_surface_t* surf);   // deco.cpp

namespace {

constexpr int kPad = 10, kCellW = 46, kCellH = 34, kCellGap = 4, kHeadH = 20, kItemH = 26, kSepH = 9,
              kShadow = 20, kDelayMs = 450;
constexpr double kRadius = 12;
constexpr double kAccentR = 0.04, kAccentG = 0.42, kAccentB = 0.92;

// a choice: a picture of where the window goes (in fractions of the screen), or a line of text
struct Cell {
    std::string id;
    const char* name;                 // English, translated when drawn
    double x = 0, y = 0, w = 0, h = 0;          // this window
    double ox = 0, oy = 0, ow = 0, oh = 0;      // the window behind it (Arrange), ow = 0: none
    bool item = false;                // a line of text (Full Screen...)
    std::string text;                 // ... its text, made when opened
    bool enabled = true;
    int section = 0;                  // 0 Move & Resize, 1 Fill & Arrange, 2 the lines
    wlr_box r{};                      // where it is (layout coordinates)
};

const Cell kPictures[] = {
    {"left", N_("Left"), 0, 0, .5, 1},
    {"right", N_("Right"), .5, 0, .5, 1},
    {"top", N_("Top"), 0, 0, 1, .5},
    {"bottom", N_("Bottom"), 0, .5, 1, .5},
    {"top-left", N_("Top Left"), 0, 0, .5, .5},
    {"top-right", N_("Top Right"), .5, 0, .5, .5},
    {"bottom-left", N_("Bottom Left"), 0, .5, .5, .5},
    {"bottom-right", N_("Bottom Right"), .5, .5, .5, .5},
    {"fill", N_("Fill"), 0, 0, 1, 1},
    {"center", N_("Center"), .2, .16, .6, .68},
    {"left-right", N_("Left & Right"), 0, 0, .5, 1, .5, 0, .5, 1},
    {"top-bottom", N_("Top & Bottom"), 0, 0, 1, .5, 0, .5, 1, .5},
};

bool inside(const wlr_box& b, double x, double y) {
    return x >= b.x && y >= b.y && x < b.x + b.width && y < b.y + b.height;
}

bool noInput(wlr_scene_buffer*, double*, double*) { return false; }

void roundRect(cairo_t* cr, double x, double y, double w, double h, double r) {
    r = std::min({r, w / 2, h / 2});
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 1.5 * M_PI);
    cairo_close_path(cr);
}

PangoLayout* textLayout(cairo_t* cr, const std::string& text, double px, bool bold, double width) {
    PangoLayout* lay = pango_cairo_create_layout(cr);
    const char* fam = getenv("VELOCITY_UI_FONT");
    PangoFontDescription* f = pango_font_description_from_string(fam ? fam : "Inter, Cantarell, sans");
    pango_font_description_set_weight(f, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_absolute_size(f, px * PANGO_SCALE);
    pango_layout_set_font_description(lay, f);
    pango_font_description_free(f);
    pango_layout_set_text(lay, text.c_str(), -1);
    if (width > 0) {
        pango_layout_set_width(lay, (int)(width * PANGO_SCALE));
        pango_layout_set_ellipsize(lay, PANGO_ELLIPSIZE_END);
    }
    return lay;
}

// a window that can't be resized (its smallest size is its largest), or a dialog
bool fixedSize(View* v) {
    if (v->xdg) {
        if (v->xdg->parent) return true;
        const auto& c = v->xdg->current;
        return c.min_width > 0 && c.min_width == c.max_width && c.min_height > 0 && c.min_height == c.max_height;
    }
    if (v->xw) {
        if (v->xw->parent || v->xw->modal) return true;
        if (const xcb_size_hints_t* h = v->xw->size_hints)
            return (h->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) && (h->flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) &&
                   h->min_width > 0 && h->min_width == h->max_width && h->min_height > 0 &&
                   h->min_height == h->max_height;
    }
    return false;
}

int pidOf(View* v) {
    if (v->xw) return v->xw->pid;
    if (v->xdg && v->xdg->resource) {
        pid_t pid = 0;
        uid_t uid;
        gid_t gid;
        wl_client_get_credentials(wl_resource_get_client(v->xdg->resource), &pid, &uid, &gid);
        return pid;
    }
    return 0;
}

std::string screenName(Output* o) {
    if (o->builtin) return tr("Built-in Display");
    if (o->out->model && *o->out->model) return o->out->model;
    return o->out->name;
}

} // namespace

struct ZoomMenu {
    View* v = nullptr;
    wlr_box anchor{};              // the green light (layout coordinates)
    bool open = false;
    wl_event_source* timer = nullptr;
    Output* out = nullptr;
    wlr_box box{};                 // the popover
    std::vector<Cell> cells;
    int hover = -1;
    bool swallow = false;          // the release of the click that picked
    View* other = nullptr;         // the window behind it (Arrange)
    Output* nextScreen = nullptr;
    wlr_scene_tree* tree = nullptr;
    wlr_scene_buffer* panel = nullptr;
};

// the window behind v on its screen (the one it is arranged with)
static View* behind(Server* s, View* v) {
    for (View* w : s->views)
        if (w != v && w->shown() && !w->fullscreen && !w->shelved && w->lastOutput == v->lastOutput && !fixedSize(w))
            return w;
    return nullptr;
}

static void closeMenu(Server* s) {
    ZoomMenu* z = s->zm;
    if (!z) return;
    if (z->tree) {
        wlr_scene_node_destroy(&z->tree->node);
        z->tree = nullptr;
        z->panel = nullptr;
    }
    bool was = z->open;
    z->open = false;
    z->hover = -1;
    z->v = nullptr;
    if (z->timer) wl_event_source_timer_update(z->timer, 0);
    if (was) {
        for (Output* o : s->outputs) wlr_output_schedule_frame(o->out);
        s->cursorName.clear();
        s->pointerRefocusSoon();
    }
}

static void drawMenu(Server* s) {
    ZoomMenu* z = s->zm;
    if (!z || !z->panel) return;
    float scale = z->out ? z->out->out->scale : 1;
    const wlr_box& pb = z->box;
    const int M = kShadow;
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                       std::max(1, (int)std::ceil((pb.width + 2 * M) * scale)),
                                                       std::max(1, (int)std::ceil((pb.height + 2 * M) * scale)));
    cairo_t* cr = cairo_create(surf);
    cairo_scale(cr, scale, scale);
    const bool dark = s->dark;
    auto ink = [&](double a) {
        if (dark) cairo_set_source_rgba(cr, 1, 1, 1, a);
        else cairo_set_source_rgba(cr, 0, 0, 0, a);
    };
    auto accent = [&](double a) { cairo_set_source_rgba(cr, kAccentR, kAccentG, kAccentB, a); };
    for (int i = M; i > 0; i -= 2) {   // a soft shadow
        roundRect(cr, M - i, M - i + 5, pb.width + 2 * i, pb.height + 2 * i, kRadius + i);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.02);
        cairo_fill(cr);
    }
    cairo_translate(cr, M, M);
    roundRect(cr, 0.5, 0.5, pb.width - 1, pb.height - 1, kRadius);
    if (dark) cairo_set_source_rgba(cr, 0.16, 0.16, 0.18, 1);
    else cairo_set_source_rgba(cr, 0.97, 0.97, 0.98, 1);
    cairo_fill_preserve(cr);
    ink(dark ? 0.18 : 0.12);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);

    auto text = [&](const std::string& t, double x, double y, double px, bool bold, double a, double maxW,
                    bool right = false, bool blue = false) {
        PangoLayout* lay = textLayout(cr, t, px, bold, maxW);
        int tw, th;
        pango_layout_get_pixel_size(lay, &tw, &th);
        cairo_move_to(cr, right ? x - tw : x, y - th / 2.0);
        if (blue) accent(1);
        else ink(a);
        pango_cairo_show_layout(cr, lay);
        g_object_unref(lay);
    };
    // the sections' titles, and the name of the picture under the pointer beside its section's
    const Cell* hot = z->hover >= 0 ? &z->cells[(size_t)z->hover] : nullptr;
    double headY[2] = {-1, -1};
    for (const Cell& c : z->cells)
        if (!c.item && headY[c.section] < 0) headY[c.section] = c.r.y - pb.y - kHeadH / 2.0 - 1;
    const char* heads[2] = {N_("Move & Resize"), N_("Fill & Arrange")};
    for (int sct = 0; sct < 2; sct++) {
        if (headY[sct] < 0) continue;
        bool named = hot && !hot->item && hot->section == sct;
        text(tr(heads[sct]), kPad + 2, headY[sct], 11.5, true, 0.5, pb.width / 2.0);
        if (named) text(tr(hot->name), pb.width - kPad - 2, headY[sct], 11.5, false, 0.8, pb.width / 2.0, true, true);
    }
    bool sepDrawn = false;
    for (size_t i = 0; i < z->cells.size(); i++) {
        const Cell& c = z->cells[i];
        double x = c.r.x - pb.x, y = c.r.y - pb.y;
        bool h = (int)i == z->hover && c.enabled;
        if (c.item) {
            if (!sepDrawn) {   // a line between the pictures and the text
                cairo_rectangle(cr, kPad, y - kSepH / 2.0 - 0.5, pb.width - 2 * kPad, 1);
                ink(dark ? 0.12 : 0.10);
                cairo_fill(cr);
                sepDrawn = true;
            }
            if (h) {
                roundRect(cr, x, y, c.r.width, c.r.height, 6);
                accent(0.95);
                cairo_fill(cr);
            }
            PangoLayout* lay = textLayout(cr, c.text, 13, false, c.r.width - 20);
            int tw, th;
            pango_layout_get_pixel_size(lay, &tw, &th);
            cairo_move_to(cr, x + 10, y + (c.r.height - th) / 2.0);
            if (h) cairo_set_source_rgba(cr, 1, 1, 1, 1);
            else ink(c.enabled ? 0.88 : 0.3);
            pango_cairo_show_layout(cr, lay);
            g_object_unref(lay);
            continue;
        }
        if (h) {
            roundRect(cr, x + 1, y + 1, c.r.width - 2, c.r.height - 2, 7);
            ink(dark ? 0.12 : 0.07);
            cairo_fill(cr);
        }
        // the screen, and where the window goes on it
        const double sw = 30, sh = 20;
        double sx = x + (c.r.width - sw) / 2, sy = y + (c.r.height - sh) / 2;
        double a = c.enabled ? 1 : 0.35;
        roundRect(cr, sx, sy, sw, sh, 3.5);
        ink(0.42 * a);
        cairo_set_line_width(cr, 1.3);
        cairo_stroke(cr);
        auto region = [&](double fx, double fy, double fw, double fh, bool main) {
            const double in = 2.3, gap = 0.9;
            double rx = sx + in + fx * (sw - 2 * in), ry = sy + in + fy * (sh - 2 * in);
            double rw = fw * (sw - 2 * in), rh = fh * (sh - 2 * in);
            if (fx > 0) rx += gap, rw -= gap;
            if (fx + fw < 1) rw -= gap;
            if (fy > 0) ry += gap, rh -= gap;
            if (fy + fh < 1) rh -= gap;
            roundRect(cr, rx, ry, rw, rh, 1.6);
            if (main) {
                if (h) accent(1);
                else ink(0.62 * a);
            } else {
                ink(0.22 * a);
            }
            cairo_fill(cr);
        };
        if (c.ow > 0) region(c.ox, c.oy, c.ow, c.oh, false);
        region(c.x, c.y, c.w, c.h, true);
    }
    cairo_destroy(cr);
    wlr_buffer* b = cairoBuffer(surf);
    wlr_scene_buffer_set_buffer(z->panel, b);
    wlr_buffer_drop(b);
    wlr_scene_buffer_set_dest_size(z->panel, pb.width + 2 * M, pb.height + 2 * M);
    for (Output* o : s->outputs) wlr_output_schedule_frame(o->out);
}

static void openMenu(Server* s) {
    ZoomMenu* z = s->zm;
    View* v = z->v;
    if (!v || !v->shown() || v->fullscreen) return;
    i18n::reload();
    z->out = v->lastOutput ? v->lastOutput : s->outputAt(z->anchor.x, z->anchor.y);
    if (!z->out) return;
    z->other = behind(s, v);
    z->nextScreen = s->outputs.size() > 1 ? s->outputNear(z->out, 4) : nullptr;
    if (z->nextScreen == z->out) z->nextScreen = nullptr;
    // the pictures: two rows of four, then a row of four; then the lines
    z->cells.clear();
    const int w = 2 * kPad + 4 * kCellW + 3 * kCellGap;
    int y = kPad + kHeadH;
    for (size_t i = 0; i < sizeof kPictures / sizeof kPictures[0]; i++) {
        Cell c = kPictures[i];
        int row = (int)i / 4, col = (int)i % 4;
        c.section = row < 2 ? 0 : 1;
        int ry = y + row * (kCellH + kCellGap) + (row >= 2 ? kHeadH + 4 : 0);
        c.r = {kPad + col * (kCellW + kCellGap), ry, kCellW, kCellH};
        if (c.ow > 0) c.enabled = z->other != nullptr;
        z->cells.push_back(c);
    }
    y = z->cells.back().r.y + kCellH + kSepH;
    auto line = [&](const std::string& id, const std::string& t) {
        Cell c;
        c.id = id;
        c.name = "";
        c.item = true;
        c.text = t;
        c.section = 2;
        c.r = {kPad - 4, y, w - 2 * kPad + 8, kItemH};
        y += kItemH;
        z->cells.push_back(c);
    };
    line("fullscreen", tr("Enter Full Screen"));
    if (z->nextScreen) line("display-next", trf("Move to %1", screenName(z->nextScreen)));
    if (v->tilePlaced || v->maximized) line("restore", tr("Return to Previous Size"));
    int h = y + kPad - 4;
    // under the light, its left edge a little left of it; on the screen
    wlr_box u = z->out->usable.width > 0 ? z->out->usable : z->out->full;
    int bx = z->anchor.x + z->anchor.width / 2 - 34, by = z->anchor.y + z->anchor.height + 6;
    bx = std::clamp(bx, u.x + 6, std::max(u.x + 6, u.x + u.width - w - 6));
    if (by + h > u.y + u.height - 6) by = std::max(u.y + 6, z->anchor.y - h - 6);   // no room under it: above
    z->box = {bx, by, w, h};
    for (Cell& c : z->cells) {
        c.r.x += bx;
        c.r.y += by;
    }
    if (!z->tree) {
        z->tree = wlr_scene_tree_create(s->lDrag);
        z->panel = wlr_scene_buffer_create(z->tree, nullptr);
        z->panel->point_accepts_input = noInput;
    }
    wlr_scene_node_set_position(&z->panel->node, bx - kShadow, by - kShadow);
    z->open = true;
    z->hover = -1;
    drawMenu(s);
}

bool Server::zoomMenuOpen() const { return zm && zm->open; }

void Server::zoomMenuCancelPending() {
    if (zm && !zm->open && zm->timer) {
        wl_event_source_timer_update(zm->timer, 0);
        zm->v = nullptr;
    }
}

void Server::zoomHover(View* v, double cx, double cy) {
    if (lastInputTouch) return;
    if (!v || v->fullscreen || !v->shown() || tilingOn() || lineupOn() || ov || chooser || fixedSize(v)) return;
    if (!zm) zm = new ZoomMenu;
    ZoomMenu* z = zm;
    wlr_box a{(int)std::lround(cx - 9), (int)std::lround(cy - 9), 18, 18};
    if (z->v == v && (z->open || (z->timer && z->anchor.x == a.x && z->anchor.y == a.y))) return;   // already
    if (z->open) closeMenu(this);
    z->v = v;
    z->anchor = a;
    if (!z->timer)
        z->timer = wl_event_loop_add_timer(loop, [](void* d) {
            auto* s = static_cast<Server*>(d);
            ZoomMenu* z = s->zm;
            // still on the light: shown
            if (z && z->v && !z->open && inside(z->anchor, s->cursor->x, s->cursor->y) &&
                s->mode == CursorMode::Passthrough)
                openMenu(s);
            else if (z && !z->open)
                z->v = nullptr;
            return 0;
        }, this);
    wl_event_source_timer_update(z->timer, kDelayMs);
}

bool Server::zoomMenuMotion() {
    ZoomMenu* z = zm;
    if (!z || !z->open) return false;
    double x = cursor->x, y = cursor->y;
    if (inside(z->box, x, y)) {
        int h = -1;
        for (size_t i = 0; i < z->cells.size(); i++)
            if (inside(z->cells[i].r, x, y) && z->cells[i].enabled) h = (int)i;
        if (h != z->hover) {
            z->hover = h;
            drawMenu(this);
        }
        wlr_seat_pointer_clear_focus(seat);
        setCursor("default");
        return true;
    }
    if (z->hover >= 0) {
        z->hover = -1;
        drawMenu(this);
    }
    // on the way from the light to the popover: still open
    wlr_box bridge{std::min(z->anchor.x, z->box.x), std::min(z->anchor.y, z->box.y),
                   std::max(z->anchor.x + z->anchor.width, z->box.x + z->box.width) - std::min(z->anchor.x, z->box.x), 0};
    int top = std::min(z->anchor.y + z->anchor.height, z->box.y + z->box.height);
    int bottom = std::max(z->anchor.y, z->box.y);
    bridge.y = std::min(top, bottom);
    bridge.height = std::abs(bottom - top) + 1;
    bridge.x = z->anchor.x - 12;
    bridge.width = z->anchor.width + 24;
    if (inside(z->anchor, x, y) || inside(bridge, x, y)) return false;
    closeMenu(this);
    return false;
}

bool Server::zoomMenuButton(bool press) {
    ZoomMenu* z = zm;
    if (!z) return false;
    if (!press && z->swallow) {
        z->swallow = false;
        return true;
    }
    if (!z->open || !press) return false;
    if (!inside(z->box, cursor->x, cursor->y)) {   // a click elsewhere: closed, and the click goes on
        closeMenu(this);
        return false;
    }
    z->swallow = true;
    int i = -1;
    for (size_t k = 0; k < z->cells.size(); k++)
        if (inside(z->cells[k].r, cursor->x, cursor->y) && z->cells[k].enabled) i = (int)k;
    if (i < 0) return true;
    View* v = z->v;
    std::string id = z->cells[(size_t)i].id;
    closeMenu(this);
    if (!v || !v->mapped) return true;
    focusView(v);
    if (id == "fullscreen") v->setFullscreen(true);
    else if (id == "display-next") runAction("display-next", "");
    else placeView(v, id);
    return true;
}

bool Server::zoomMenuKey(xkb_keysym_t sym) {
    if (!zm || !zm->open) return false;
    closeMenu(this);
    return sym == XKB_KEY_Escape;   // other keys go on to the window
}

void Server::zoomMenuForget(View* v) {
    if (!zm) return;
    if (zm->v == v) closeMenu(this);
}

// "PID X Y": a Velocity OS app's green light under the pointer, its centre in the window's coordinates
void Server::zoomMenuLine(const char* line) {
    int pid = 0;
    double x = 0, y = 0;
    if (sscanf(line, "%d %lf %lf", &pid, &x, &y) != 3 || pid <= 0) return;
    // that app's window under the pointer
    for (View* v : views) {
        if (!v->shown() || pidOf(v) != pid) continue;
        wlr_box c = v->contentBox();
        if (!inside(c, cursor->x, cursor->y)) continue;
        zoomHover(v, c.x + x, c.y + y);
        return;
    }
}

// ------------------------------------------------------------------------------------- placing

// v's frame (titlebar included) to f on its screen, gliding there
static void placeFrame(Server* s, View* v, const wlr_box& f) {
    if (v->fullscreen) v->setFullscreen(false, false);
    if (!v->tilePlaced) v->preTile = v->maximized ? v->restore : v->contentBox();
    if (v->maximized) {
        s->endAnims(v, true);
        v->setMaximized(false);
        s->endAnims(v, true);   // one glide, from where it is now
    }
    wlr_box before = v->frameBox();
    int th = v->titleH();
    v->setContent({f.x, f.y + th, f.width, f.height - th});
    v->tilePlaced = true;
    s->animZoom(v, before, f);
}

void Server::placeView(View* v, const std::string& where) {
    if (!v || !v->mapped) return;
    Output* o = v->lastOutput ? v->lastOutput : primaryOutput();
    if (!o) return;
    wlr_box u = o->usable.width > 0 ? o->usable : o->full;
    if (where == "restore") {
        if (v->maximized) {
            v->setMaximized(false);
            return;
        }
        if (!v->tilePlaced) return;
        wlr_box before = v->frameBox();
        wlr_box c = v->preTile;
        v->setContent(c);
        v->tilePlaced = false;
        animZoom(v, before, {c.x, c.y - v->titleH(), c.width, c.height + v->titleH()});
        return;
    }
    auto frac = [&](double x, double y, double w, double h) {
        int x0 = u.x + (int)std::lround(x * u.width), y0 = u.y + (int)std::lround(y * u.height);
        int x1 = u.x + (int)std::lround((x + w) * u.width), y1 = u.y + (int)std::lround((y + h) * u.height);
        return wlr_box{x0, y0, x1 - x0, y1 - y0};
    };
    if (where == "center") {   // its own size, in the middle (no bigger than the work area)
        wlr_box f = v->frameBox();
        f.width = std::min(f.width, u.width);
        f.height = std::min(f.height, u.height);
        placeFrame(this, v, {u.x + (u.width - f.width) / 2, u.y + (u.height - f.height) / 2, f.width, f.height});
        return;
    }
    for (const Cell& c : kPictures) {
        if (c.id != where) continue;
        if (c.ow > 0) {   // with the window behind it
            View* w = behind(this, v);
            if (w) placeFrame(this, w, frac(c.ox, c.oy, c.ow, c.oh));
        }
        placeFrame(this, v, frac(c.x, c.y, c.w, c.h));
        focusView(v);
        return;
    }
}

} // namespace sc
