// velocity-compositor: desktops (workspaces).
//
// Every window is on one desktop (or on all of them: "allSpaces"); one desktop is shown at a time,
// on every screen. New windows open on the desktop shown; bringing a window forward that is on another
// desktop (the Dock, Alt-Tab, a notification) goes to its desktop.
//
// Switching (Ctrl-Alt-Left / Right, Ctrl-Super-1..9, four fingers sideways, the menu bar's desktop menu,
// Mission Control's desktops): the whole screen slides sideways - the desktop (the wallpaper and what is
// on it: a picture of the background and bottom layers, the same on every desktop) with its windows
// (pictures of them, shadows included), the new desktop coming in beside it. Each screen's pictures are
// clipped to it, so nothing crosses onto the screen next to it; the menu bar, the Dock and windows on
// every desktop stay where they are. The fingers
// drive the slide; let go past a third of the way (or with a flick) it goes on, else it comes back.
// At the first or last desktop the windows give a little and spring back. A capsule under the menu bar
// shows the desktop's name and a dot for each desktop, the lit one gliding along with the slide.
//
// Kept in ~/.config/velocityos/spaces.conf ("desktop = NAME" per desktop, in order; an empty name is
// "Desktop N"); the shell reads $XDG_RUNTIME_DIR/velocity-compositor-<socket>.spaces:
//   CURRENT COUNT ALL                (ALL 1: the window in front is on every desktop)
//   NAME<TAB>WINDOWS<TAB>CUSTOM      (one line per desktop; CUSTOM 1: the name was given)
// Control fifo: "space N" (0-based), "space next|prev", "space new [go]", "space remove N",
// "space rename N NAME", "space move N" (the focused window there, and along with it),
// "space move-next|move-prev", "space reorder FROM TO", "space all" (the focused window on all desktops,
// or back to this one).
#include "server.h"
#include "../sphere/i18n.h"
#include "../sphere/motion.h"
#include <cairo.h>
#include <pango/pangocairo.h>
#include <fstream>
#include <sys/stat.h>

namespace sc {

namespace mo = sphere::motion;

wlr_buffer* cairoBuffer(cairo_surface_t* surf);   // deco.cpp
// anim.cpp
bool viewPicture(Server* s, View* v, wlr_buffer** buf, int* bw, int* bh, wlr_box* box, wlr_buffer** glass);
constexpr double kGlassFade = 0.16;   // the blur behind a sliding window's glass fades out (as anim.cpp's)

bool View::onSpace() const { return allSpaces || space == s->space; }

namespace {

constexpr mo::Bezier kSlide{0.22f, 0.8f, 0.2f, 1.0f};   // quick off the mark, a long soft landing
constexpr double kSlideDur = 0.42, kBounceDur = 0.34;
constexpr double kHudHold = 0.85, kHudFade = 0.28;
constexpr int kMaxSpaces = 16;

void scheduleAll(Server* s) {
    for (Output* o : s->outputs) wlr_output_schedule_frame(o->out);
}

bool noInput(wlr_scene_buffer*, double*, double*) { return false; }

void setOpacity(wlr_scene_buffer* b, float o) {
    if (!b) return;
    if (!(o > 0)) o = 0;
    wlr_scene_buffer_set_opacity(b, o < 1 ? o : 1);
}

std::string confPath() {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    return base + "/velocityos/spaces.conf";
}

void roundRect(cairo_t* cr, double x, double y, double w, double h, double r) {
    r = std::min({r, w / 2, h / 2});
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 1.5 * M_PI);
    cairo_close_path(cr);
}

PangoLayout* textLayout(cairo_t* cr, const std::string& text, double px, bool bold) {
    PangoLayout* lay = pango_cairo_create_layout(cr);
    const char* fam = getenv("VELOCITY_UI_FONT");
    PangoFontDescription* f = pango_font_description_from_string(fam ? fam : "Inter, Cantarell, sans");
    pango_font_description_set_weight(f, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_MEDIUM);
    pango_font_description_set_absolute_size(f, px * PANGO_SCALE);
    pango_layout_set_font_description(lay, f);
    pango_font_description_free(f);
    pango_layout_set_text(lay, text.c_str(), -1);
    pango_layout_set_single_paragraph_mode(lay, true);
    pango_layout_set_width(lay, 300 * PANGO_SCALE);
    pango_layout_set_ellipsize(lay, PANGO_ELLIPSIZE_END);
    return lay;
}

} // namespace

// one window's picture in the slide
struct Slide {
    View* v = nullptr;
    wlr_buffer* buf = nullptr;
    wlr_scene_buffer* node = nullptr;
    wlr_buffer* glassBuf = nullptr;     // the blur behind its glass as the slide began (a shown window)
    wlr_scene_buffer* glass = nullptr;  // ... fading out, under the picture (kGlassFade)
    wlr_box box{};               // where the picture belongs at rest (layout coordinates)
    int bw = 0, bh = 0;
    wlr_box screen{};            // its screen: never drawn outside it
    bool incoming = false;       // on the desktop slid to (else on the one slid from)
};

// one screen's desktop in the slide: the picture twice, the desktop slid from and the one slid to
struct Desk {
    wlr_box screen{};
    wlr_buffer* buf = nullptr;
    int bw = 0, bh = 0;
    wlr_scene_buffer* out = nullptr;   // the desktop slid from
    wlr_scene_buffer* in = nullptr;    // ... and to
};

struct Spaces {
    std::vector<std::string> names;   // one per desktop ("" = "Desktop N")
    // the slide
    wlr_scene_tree* tree = nullptr;
    wlr_scene_tree* deskTree = nullptr;   // the desktops' pictures: on top of the bottom layer, under every window
    std::vector<Desk> desks;
    std::vector<Slide> items;
    bool active = false;
    int from = 0, to = 0, dir = 1;    // dir +1: the new desktop comes in from the right
    bool bounce = false;              // no desktop that way: they give a little and come back
    bool follow = false;              // fingers drive it
    double fingers = 0;               // px the fingers went (along dir)
    float p = 0;                      // 0: `from` in place .. 1: `to` in place
    float pa = 0, pb = 1;             // the glide: from pa to pb
    double t0 = 0, dur = 0;
    double began = 0;            // when the slide began (the glass's blur fades from then)
    bool glassFading = false;
    // the capsule
    wlr_scene_tree* hudTree = nullptr;
    std::vector<std::pair<Output*, wlr_scene_buffer*>> huds;
    double hudSince = 0, hudUntil = 0;   // shown since; held until (then it fades)
    float hudAt = -1;                     // the lit dot, drawn for this position
    std::string hudName;
    bool saved = true;
    std::string published;
};

// ================================================================== the model
int Server::spaceCount() const { return sp ? std::max(1, (int)sp->names.size()) : 1; }

std::string Server::spaceName(int i) const {
    if (sp && i >= 0 && i < (int)sp->names.size() && !sp->names[i].empty()) return sp->names[i];
    return trf("Desktop %1", i + 1);
}

int Server::spaceWindows(int i) const {
    int n = 0;
    for (View* v : views)
        if (v->mapped && !v->allSpaces && v->space == i) n++;
    return n;
}

static void save(Server* s) {
    std::string path = confPath(), tmp = path + ".tmp";
    mkdir(path.substr(0, path.rfind('/')).c_str(), 0755);
    std::ofstream f(tmp);
    if (!f) return;
    f << "# Velocity OS desktops (velocity-compositor): one line per desktop, in order\n";
    for (auto& n : s->sp->names) f << "desktop = " << n << "\n";
    f.close();
    rename(tmp.c_str(), path.c_str());
}

static void publish(Server* s) {
    if (s->spacesFile.empty()) return;
    bool all = s->focused && s->focused->mapped && s->focused->allSpaces;
    std::string out = std::to_string(s->space) + " " + std::to_string(s->spaceCount()) + " " + (all ? "1" : "0") + "\n";
    for (int i = 0; i < s->spaceCount(); i++) {
        std::string name = s->spaceName(i);
        for (char& c : name)
            if (c == '\t' || c == '\n') c = ' ';
        bool custom = i < (int)s->sp->names.size() && !s->sp->names[i].empty();
        out += name + "\t" + std::to_string(s->spaceWindows(i)) + "\t" + (custom ? "1" : "0") + "\n";
    }
    if (out == s->sp->published) return;   // (focus changes publish too: mostly nothing new)
    s->sp->published = out;
    std::string tmp = s->spacesFile + ".part";
    if (FILE* f = fopen(tmp.c_str(), "w")) {
        fwrite(out.data(), 1, out.size(), f);
        fclose(f);
        rename(tmp.c_str(), s->spacesFile.c_str());
    }
}

void Server::spacesChanged() {
    if (!sp) return;
    if (!sp->saved) {
        save(this);
        sp->saved = true;
    }
    publish(this);
}

void Server::setupSpaces() {
    sp = new Spaces;
    std::ifstream f(confPath());
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        k.erase(k.find_last_not_of(" \t") + 1);
        size_t a = v.find_first_not_of(" \t");
        v = a == std::string::npos ? "" : v.substr(a);
        v.erase(v.find_last_not_of(" \t\r") + 1);
        if (k == "desktop" && (int)sp->names.size() < kMaxSpaces) sp->names.push_back(v);
    }
    if (sp->names.empty()) sp->names.push_back("");
    if (!layoutFile.empty()) spacesFile = layoutFile.substr(0, layoutFile.rfind('.')) + ".spaces";
    publish(this);
}

// the windows of the shown desktop shown, the others hidden (during a slide: all of them, the
// pictures are what moves)
void Server::showSpace() {
    for (View* v : views) {
        if (!v->mapped || v->pendingOpen) continue;
        bool on = !v->minimized && v->onSpace() && !(sp && sp->active && !v->allSpaces) && !v->shelved;
        if (!on && animating(v)) endAnims(v, false);
        wlr_scene_node_set_enabled(&v->tree->node, on);
        v->syncForeignOutput();
    }
    pointerRefocusSoon();
    lineupSoon();   // (another desktop: its own app in front)
    tilingSoon();   // (and its own tiles)
}

// ================================================================== the capsule
static void drawHud(Server* s) {
    Spaces* sp = s->sp;
    int n = s->spaceCount();
    float at = sp->active ? sp->from + (sp->to - sp->from) * sp->p : (float)s->space;
    if (sp->bounce) at = (float)s->space + sp->dir * sp->p * 2;   // the lit dot leans that way
    int lit = std::clamp((int)std::lround(at), 0, n - 1);
    std::string name = s->spaceName(lit);
    if (sp->hudTree && std::fabs(at - sp->hudAt) < 0.004f && name == sp->hudName) return;
    sp->hudAt = at;
    sp->hudName = name;
    if (!sp->hudTree) {
        sp->hudTree = wlr_scene_tree_create(s->lOverlay);
    } else {
        for (auto& h : sp->huds) wlr_scene_node_destroy(&h.second->node);
    }
    sp->huds.clear();
    // dots: 7 px, the lit one a 22 px pill; the name above them
    const double dot = 7, gap = 7, wide = 22;
    double dotsW = n * dot + (n - 1) * gap + (wide - dot);
    for (Output* o : s->outputs) {
        if (!o->active()) continue;
        float scale = o->out->scale;
        // measure the name
        cairo_surface_t* probe = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
        cairo_t* pc = cairo_create(probe);
        PangoLayout* lay = textLayout(pc, name, 14, true);
        int tw = 0, th = 0;
        pango_layout_get_pixel_size(lay, &tw, &th);
        g_object_unref(lay);
        cairo_destroy(pc);
        cairo_surface_destroy(probe);
        const int M = 18;   // room for the shadow
        int w = (int)std::ceil(std::max<double>(tw, dotsW) + 44), h = 62;
        int pw = (int)std::ceil((w + 2 * M) * scale), ph = (int)std::ceil((h + 2 * M) * scale);
        cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
        cairo_t* cr = cairo_create(surf);
        cairo_scale(cr, scale, scale);
        for (int i = M; i > 0; i -= 2) {   // a soft shadow
            roundRect(cr, M - i, M - i + 5, w + 2 * i, h + 2 * i, 22 + i);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.018);
            cairo_fill(cr);
        }
        cairo_translate(cr, M, M);
        roundRect(cr, 0.5, 0.5, w - 1, h - 1, 20);
        if (s->dark) cairo_set_source_rgba(cr, 0.13, 0.13, 0.15, 0.86);
        else cairo_set_source_rgba(cr, 0.97, 0.97, 0.98, 0.90);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, s->dark ? 1 : 0, s->dark ? 1 : 0, s->dark ? 1 : 0, s->dark ? 0.16 : 0.10);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        lay = textLayout(cr, name, 14, true);
        cairo_move_to(cr, (w - tw) / 2.0, 11);
        if (s->dark) cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
        else cairo_set_source_rgba(cr, 0, 0, 0, 0.86);
        pango_cairo_show_layout(cr, lay);
        g_object_unref(lay);
        // the dots; the lit pill glides between them with the slide
        double x0 = (w - dotsW) / 2, y = 41;
        for (int i = 0; i < n; i++) {
            double cx = x0 + i * (dot + gap) + (i > at ? wide - dot : 0);
            roundRect(cr, cx, y, dot, dot, dot / 2);
            if (s->dark) cairo_set_source_rgba(cr, 1, 1, 1, 0.28);
            else cairo_set_source_rgba(cr, 0, 0, 0, 0.22);
            cairo_fill(cr);
        }
        double litX = x0 + std::clamp(at, 0.f, (float)(n - 1)) * (dot + gap);
        roundRect(cr, litX, y, wide, dot, dot / 2);
        cairo_set_source_rgba(cr, 10 / 255.0, 132 / 255.0, 1, 1);
        cairo_fill(cr);
        cairo_destroy(cr);
        wlr_buffer* b = cairoBuffer(surf);
        wlr_scene_buffer* node = wlr_scene_buffer_create(sp->hudTree, b);
        wlr_buffer_drop(b);
        node->point_accepts_input = noInput;
        wlr_scene_buffer_set_dest_size(node, w + 2 * M, h + 2 * M);
        wlr_box u = o->usable.width > 0 ? o->usable : o->full;
        wlr_scene_node_set_position(&node->node, u.x + (u.width - w) / 2 - M, u.y + 14 - M);
        sp->huds.push_back({o, node});
    }
}

static void showHud(Server* s) {
    Spaces* sp = s->sp;
    if (s->ov) return;   // (the desktops bar shows it)
    double now = mo::now();
    if (!sp->hudTree || now > sp->hudUntil + kHudFade) sp->hudSince = now;
    sp->hudUntil = now + kHudHold;
    drawHud(s);
    scheduleAll(s);
}

static void tickHud(Server* s, double now) {
    Spaces* sp = s->sp;
    if (!sp->hudTree) return;
    if (sp->active) sp->hudUntil = now + kHudHold;
    if (s->ov) sp->hudUntil = std::min(sp->hudUntil, now);   // Mission Control's desktops bar says it: away
    drawHud(s);
    float in = mo::clamp01((float)((now - sp->hudSince) / 0.14));
    float out = now > sp->hudUntil ? 1 - mo::clamp01((float)((now - sp->hudUntil) / kHudFade)) : 1.f;
    float a = std::min(mo::easeOut(in), out);
    for (auto& h : sp->huds) setOpacity(h.second, a);
    if (now > sp->hudUntil + kHudFade) {
        wlr_scene_node_destroy(&sp->hudTree->node);
        sp->hudTree = nullptr;
        sp->huds.clear();
        sp->hudAt = -1;
        return;
    }
    scheduleAll(s);
}

// ================================================================== the slide
static Output* screenOf(Server* s, View* v) {
    if (v->lastOutput && v->lastOutput->active()) return v->lastOutput;
    wlr_box f = v->frameBox();
    if (Output* o = s->outputAt(f.x + f.width / 2.0, f.y + f.height / 2.0)) return o;
    return s->mainOutput();
}

static void dropSlide(Server* s) {
    Spaces* sp = s->sp;
    if (sp->tree) wlr_scene_node_destroy(&sp->tree->node);
    sp->tree = nullptr;
    if (sp->deskTree) wlr_scene_node_destroy(&sp->deskTree->node);
    sp->deskTree = nullptr;
    for (Desk& d : sp->desks)
        if (d.buf) wlr_buffer_drop(d.buf);
    sp->desks.clear();
    for (Slide& it : sp->items) {
        if (it.buf) wlr_buffer_drop(it.buf);
        if (it.glassBuf) wlr_buffer_drop(it.glassBuf);
    }
    sp->items.clear();
    sp->active = false;
    sp->follow = false;
    sp->bounce = false;
}

// the glass's blur, fading: true while it still shows
static bool placeGlass(Server* s, Slide& it) {
    if (!it.glass) return false;
    float g = 1 - mo::easeOut(mo::clamp01((float)((mo::now() - s->sp->began) / (kGlassFade * mo::slow()))));
    if (g <= 0 || !it.node->node.enabled) {
        wlr_scene_node_set_enabled(&it.glass->node, false);
        return g > 0;
    }
    wlr_scene_buffer_set_source_box(it.glass, &it.node->src_box);
    wlr_scene_buffer_set_dest_size(it.glass, it.node->dst_width, it.node->dst_height);
    wlr_scene_node_set_position(&it.glass->node, it.node->node.x, it.node->node.y);
    setOpacity(it.glass, g);
    wlr_scene_node_set_enabled(&it.glass->node, true);
    return true;
}

// a screen-sized picture with its left edge at x, the part on its screen shown
static void placeDesk(wlr_scene_buffer* n, const Desk& d, double x) {
    if (!n) return;
    const wlr_box& sc = d.screen;
    int bx = (int)std::lround(x);
    int x0 = std::max(bx, sc.x), x1 = std::min(bx + sc.width, sc.x + sc.width);
    if (x1 <= x0) {
        wlr_scene_node_set_enabled(&n->node, false);
        return;
    }
    double k = (double)d.bw / sc.width;
    wlr_fbox src{(x0 - bx) * k, 0, (x1 - x0) * k, (double)d.bh};
    wlr_scene_buffer_set_source_box(n, &src);
    wlr_scene_buffer_set_dest_size(n, x1 - x0, sc.height);
    wlr_scene_node_set_position(&n->node, x0, sc.y);
    wlr_scene_node_set_enabled(&n->node, true);
}

static void placeSlide(Server* s) {
    Spaces* sp = s->sp;
    float p = sp->p;
    for (const Desk& d : sp->desks) {
        int W = d.screen.width;
        placeDesk(d.out, d, d.screen.x - sp->dir * p * W);
        if (sp->bounce) wlr_scene_node_set_enabled(&d.in->node, false);
        else placeDesk(d.in, d, d.screen.x + sp->dir * (1 - p) * W);
    }
    for (Slide& it : sp->items) {
        if (!it.node) continue;
        int W = it.screen.width;
        double off = sp->bounce ? -sp->dir * p * W : it.incoming ? sp->dir * (1 - p) * W : -sp->dir * p * W;
        int bx = it.box.x + (int)std::lround(off);
        int x0 = std::max(bx, it.screen.x), x1 = std::min(bx + it.box.width, it.screen.x + it.screen.width);
        int y0 = std::max(it.box.y, it.screen.y),
            y1 = std::min(it.box.y + it.box.height, it.screen.y + it.screen.height);
        if (x1 <= x0 || y1 <= y0) {
            wlr_scene_node_set_enabled(&it.node->node, false);
            continue;
        }
        double kx = (double)it.bw / it.box.width, ky = (double)it.bh / it.box.height;
        wlr_fbox src{(x0 - bx) * kx, (y0 - it.box.y) * ky, (x1 - x0) * kx, (y1 - y0) * ky};
        wlr_scene_buffer_set_source_box(it.node, &src);
        wlr_scene_buffer_set_dest_size(it.node, x1 - x0, y1 - y0);
        wlr_scene_node_set_position(&it.node->node, x0, y0);
        wlr_scene_node_set_enabled(&it.node->node, true);
    }
    sp->glassFading = false;
    for (Slide& it : sp->items) sp->glassFading |= placeGlass(s, it);
}

// pictures of the windows of `from` and `to` (back to front), the real ones hidden
static void beginSlide(Server* s, int from, int to, int dir, bool bounce) {
    Spaces* sp = s->sp;
    dropSlide(s);
    sp->active = true;
    sp->from = from;
    sp->to = to;
    sp->dir = dir;
    sp->bounce = bounce;
    sp->p = 0;
    sp->began = mo::now();
    // each screen's desktop (the wallpaper, the desktop's icons) as it is now, over the real one and
    // under every window: what is left of the screen during a bounce is dark
    std::vector<SceneItem> desk;
    sceneWalk(&s->lBackground->node, 0, 0, nullptr, desk);
    sceneWalk(&s->lBottom->node, 0, 0, nullptr, desk);
    const wlr_drm_format* fmt = argbFormat(s);
    for (Output* o : s->outputs) {
        if (!o->active() || !fmt || o->full.width < 2 || o->full.height < 2) continue;
        Desk d;
        d.screen = o->full;
        d.bw = std::min(8192, (int)std::ceil(o->full.width * o->out->scale));
        d.bh = std::min(8192, (int)std::ceil(o->full.height * o->out->scale));
        d.buf = wlr_allocator_create_buffer(s->allocator, d.bw, d.bh, fmt);
        wlr_render_pass* pass = d.buf ? wlr_renderer_begin_buffer_pass(s->renderer, d.buf, nullptr) : nullptr;
        if (!pass) {
            if (d.buf) wlr_buffer_drop(d.buf);
            continue;
        }
        wlr_render_rect_options clear{};
        clear.box = {0, 0, d.bw, d.bh};
        clear.color = {0.06f, 0.07f, 0.10f, 1};
        clear.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
        wlr_render_pass_add_rect(pass, &clear);
        sceneRender(s, pass, desk, o->full.x, o->full.y, (float)d.bw / o->full.width, (float)d.bh / o->full.height);
        wlr_render_pass_submit(pass);
        sp->desks.push_back(d);
    }
    dropTempTextures(s);
    if (!sp->desks.empty()) {
        sp->deskTree = wlr_scene_tree_create(s->lBottom);
        for (Desk& d : sp->desks) {
            const float dark[4] = {0.06f, 0.07f, 0.10f, 1};
            wlr_scene_rect* back = wlr_scene_rect_create(sp->deskTree, d.screen.width, d.screen.height, dark);
            if (back) wlr_scene_node_set_position(&back->node, d.screen.x, d.screen.y);
            d.out = wlr_scene_buffer_create(sp->deskTree, d.buf);
            d.in = wlr_scene_buffer_create(sp->deskTree, d.buf);
            for (wlr_scene_buffer* n : {d.out, d.in})
                if (n) n->point_accepts_input = noInput;
        }
    }
    sp->tree = wlr_scene_tree_create(s->lAnim);
    for (auto it = s->views.rbegin(); it != s->views.rend(); ++it) {
        View* v = *it;
        if (!v->mapped || v->minimized || v->allSpaces || v->pendingOpen) continue;
        bool in = v->space == to && !bounce;
        if (v->space != from && !in) continue;
        s->endAnims(v, true);
        Slide sl;
        sl.v = v;
        sl.incoming = in;
        // (the incoming windows are hidden: the blur they had then is old, and theirs fades in on landing)
        bool live = v->tree->node.enabled && !mo::reduceMotion();
        if (!viewPicture(s, v, &sl.buf, &sl.bw, &sl.bh, &sl.box, live ? &sl.glassBuf : nullptr)) continue;
        Output* o = screenOf(s, v);
        sl.screen = o ? o->full : sl.box;
        if (sl.glassBuf) {
            sl.glass = wlr_scene_buffer_create(sp->tree, sl.glassBuf);
            sl.glass->point_accepts_input = noInput;
        }
        sl.node = wlr_scene_buffer_create(sp->tree, sl.buf);
        sl.node->point_accepts_input = noInput;
        sp->items.push_back(sl);
    }
    placeSlide(s);
    s->showSpace();
    if (getenv("VELOCITY_ANIM_DEBUG"))
        fprintf(stderr, "[spaces] %.3f slide %d -> %d (dir %d%s): %zu pictures\n", mo::now(), from, to, dir,
                bounce ? ", bounce" : "",
                sp->items.size());
}

static void glide(Server* s, float to, double dur) {
    Spaces* sp = s->sp;
    sp->pa = sp->p;
    sp->pb = to;
    sp->t0 = mo::now();
    sp->dur = dur * mo::slow() * std::max(0.35f, std::fabs(to - sp->p));
    scheduleAll(s);
}

static void endSlide(Server* s) {
    Spaces* sp = s->sp;
    if (getenv("VELOCITY_ANIM_DEBUG")) fprintf(stderr, "[spaces] %.3f slide ends at %.2f\n", mo::now(), sp->p);
    bool back = !sp->bounce && sp->p < 0.5f;
    if (back && s->space != sp->from) s->space = sp->from;   // the fingers turned back
    dropSlide(s);
    s->showSpace();
    if (!s->focused || !s->focused->shown()) {
        if (s->focused) s->focused->setActivated(false);
        s->focused = nullptr;
        s->focusTop();
    }
    s->spacesChanged();
    scheduleAll(s);
}

void Server::spacesSettle() {
    if (!sp || !sp->active) return;
    sp->p = sp->follow ? (sp->p > 0.5f ? 1.f : 0.f) : sp->pb;
    endSlide(this);
}

void Server::tickSpaces() {
    if (!sp) return;
    double now = mo::now();
    if (sp->active && !sp->follow) {
        float k = sp->dur > 0 ? mo::clamp01((float)((now - sp->t0) / sp->dur)) : 1.f;
        if (sp->bounce) sp->p = 0.07f * std::sin((float)M_PI * k);   // out and back
        else sp->p = sp->pa + (sp->pb - sp->pa) * kSlide(k);
        placeSlide(this);
        if (k >= 1) endSlide(this);
        else scheduleAll(this);
    } else if (sp->active && sp->glassFading) {   // held by the fingers: the glass's blur still fades
        placeSlide(this);
        scheduleAll(this);
    }
    tickHud(this, now);
}

void Server::switchSpace(int to, bool animate) {
    if (!sp) return;
    to = std::clamp(to, 0, spaceCount() - 1);
    if (ov) animate = false;   // Mission Control shows the desktop's windows itself
    if (sp->active) spacesSettle();
    if (to == space) {
        showHud(this);
        return;
    }
    int from = space;
    space = to;
    if (animate && !mo::reduceMotion()) {
        beginSlide(this, from, to, to > from ? 1 : -1, false);
        glide(this, 1, kSlideDur);
    } else {
        showSpace();
    }
    // the keyboard goes to the front window there at once (its window shows when the slide lands)
    if (focused && !focused->onSpace()) {
        focused->setActivated(false);
        focused = nullptr;
    }
    if (!focused) focusTop();
    if (!ov) showHud(this);
    spacesChanged();
}

void Server::spaceStep(int dir) {
    if (!sp) return;
    if (sp->active) spacesSettle();
    int to = space + dir;
    if (to < 0 || to >= spaceCount()) {   // nothing that way: a little push and back
        if (mo::reduceMotion() || ov) return;
        beginSlide(this, space, space, dir, true);
        sp->t0 = mo::now();
        sp->dur = kBounceDur * mo::slow();
        showHud(this);
        scheduleAll(this);
        return;
    }
    switchSpace(to);
}

// ================================================================== four fingers
bool Server::spaceFollowBegin() {
    if (!sp || ov || mo::reduceMotion()) return false;
    if (sp->active) spacesSettle();
    sp->follow = true;   // (the slide itself starts once the fingers say which way)
    sp->fingers = 0;
    sp->active = false;
    return true;
}

void Server::spaceFollow(double dx) {
    if (!sp || !sp->follow) return;
    // natural: fingers to the left bring the desktop on the right
    int dir = dx < 0 ? 1 : -1;
    Output* o = primaryOutput();
    double W = o ? o->full.width : 1440;
    if (!sp->active || (sp->dir != dir && std::fabs(dx) > 4)) {
        int to = space + dir;
        if (sp->active) {   // the fingers turned the other way past where they started
            if (!sp->bounce) space = sp->from;
            dropSlide(this);
            showSpace();
            sp->follow = true;
        }
        bool bounce = to < 0 || to >= spaceCount();
        int from = space;
        if (!bounce) space = to;
        beginSlide(this, from, bounce ? from : to, dir, bounce);
        sp->follow = true;
        showHud(this);
    }
    double along = std::fabs(dx) / (W * 0.55);   // the fingers cover about half a screen's width
    if (sp->bounce) sp->p = 0.07f * (float)(1 - std::exp(-along * 3));   // rubber band
    else sp->p = (float)std::min(1.0, along);
    placeSlide(this);
    scheduleAll(this);
}

void Server::spaceFollowEnd(bool cancelled, double speed) {
    if (!sp || !sp->follow) return;
    sp->follow = false;
    if (!sp->active) return;
    if (sp->bounce) {
        sp->pa = sp->p;
        // back from the stretch: a glide to 0 (tickSpaces' bounce curve would jump)
        sp->bounce = false;
        sp->to = sp->from;
        for (Slide& it : sp->items) it.incoming = false;
        glide(this, 0, kBounceDur);
        return;
    }
    bool go = !cancelled && (sp->p > 0.33f || speed > 0.5);
    glide(this, go ? 1.f : 0.f, kSlideDur);
}

void Server::spacesForget(View* v) {
    if (!sp) return;
    for (Slide& it : sp->items)
        if (it.v == v) it.v = nullptr;   // the picture stays until the slide ends
    spacesChanged();
}

// ================================================================== desktops come and go
int Server::addSpace() {
    if (!sp || (int)sp->names.size() >= kMaxSpaces) return -1;
    sp->names.push_back("");
    sp->saved = false;
    spacesChanged();
    return (int)sp->names.size() - 1;
}

void Server::removeSpace(int i) {
    if (!sp || spaceCount() <= 1 || i < 0 || i >= spaceCount()) return;
    spacesSettle();
    int into = i > 0 ? i - 1 : 0;   // its windows join the one before it (the first: the next)
    for (View* v : views) {
        if (v->space == i) v->space = into;
        else if (v->space > i) v->space--;
    }
    sp->names.erase(sp->names.begin() + i);
    if (space > i || space >= spaceCount()) space = std::max(0, space - 1);
    sp->saved = false;
    showSpace();
    if (!focused || !focused->shown()) focusTop();
    spacesChanged();
}

void Server::renameSpace(int i, const std::string& name) {
    if (!sp || i < 0 || i >= spaceCount()) return;
    std::string n = name;
    while (!n.empty() && (n.back() == ' ' || n.back() == '\r')) n.pop_back();
    if (n == trf("Desktop %1", i + 1)) n.clear();
    sp->names[i] = n;
    sp->saved = false;
    spacesChanged();
}

void Server::moveSpace(int from, int to) {
    if (!sp || from == to || from < 0 || to < 0 || from >= spaceCount() || to >= spaceCount()) return;
    spacesSettle();
    std::string n = sp->names[from];
    sp->names.erase(sp->names.begin() + from);
    sp->names.insert(sp->names.begin() + to, n);
    auto remap = [&](int k) {
        if (k == from) return to;
        if (from < to && k > from && k <= to) return k - 1;
        if (from > to && k >= to && k < from) return k + 1;
        return k;
    };
    for (View* v : views) v->space = remap(v->space);
    space = remap(space);
    sp->saved = false;
    spacesChanged();
}

void Server::moveToSpace(View* v, int to, bool follow) {
    if (!sp || !v || !v->mapped || to < 0) return;
    if (to >= spaceCount()) to = addSpace();
    if (to < 0) return;
    v->allSpaces = false;
    if (v->space == to && !follow) return;
    spacesSettle();
    v->space = to;
    if (follow) {
        // it goes along: hidden during the slide like the others, then in front on the new desktop
        if (to != space) switchSpace(to);
        focusView(v);
    } else {
        showSpace();
        if (focused == v) {
            v->setActivated(false);
            focused = nullptr;
            focusTop();
        }
    }
    spacesChanged();
}

// ================================================================== a desktop's picture
wlr_buffer* Server::spacePicture(int i, Output* o, int dw, int dh) {
    if (!o || dw < 2 || dh < 2) return nullptr;
    std::vector<SceneItem> items, one;
    sceneWalk(&lBackground->node, 0, 0, nullptr, items);
    sceneWalk(&lBottom->node, 0, 0, nullptr, items);
    for (auto it = views.rbegin(); it != views.rend(); ++it) {
        View* v = *it;
        if (!v->mapped || v->minimized || (v->space != i && !v->allSpaces)) continue;
        wlr_scene_node* root = &v->tree->node;
        int px = 0, py = 0;
        if (root->parent) wlr_scene_node_coords(&root->parent->node, &px, &py);
        one.clear();
        sceneWalk(root, px, py, nullptr, one, true);
        if (!root->enabled) withoutBlur(one);   // a hidden window's blur is a still of when it was shown
        items.insert(items.end(), one.begin(), one.end());
    }
    const wlr_drm_format* fmt = argbFormat(this);
    wlr_buffer* buf = fmt ? wlr_allocator_create_buffer(allocator, dw, dh, fmt) : nullptr;
    if (!buf) return nullptr;
    wlr_render_pass* pass = wlr_renderer_begin_buffer_pass(renderer, buf, nullptr);
    if (!pass) {
        wlr_buffer_drop(buf);
        return nullptr;
    }
    wlr_render_rect_options clear{};
    clear.box = {0, 0, dw, dh};
    clear.color = {0.08f, 0.09f, 0.12f, 1};
    clear.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
    wlr_render_pass_add_rect(pass, &clear);
    sceneRender(this, pass, items, o->full.x, o->full.y, (float)dw / o->full.width, (float)dh / o->full.height);
    wlr_render_pass_submit(pass);
    dropTempTextures(this);
    return buf;
}

// ================================================================== the control fifo
void Server::spaceLine(const char* line) {
    std::string l = line;
    auto word = [&](size_t& p) {
        while (p < l.size() && l[p] == ' ') p++;
        size_t q = l.find(' ', p);
        if (q == std::string::npos) q = l.size();
        std::string w = l.substr(p, q - p);
        p = q;
        return w;
    };
    size_t p = 0;
    std::string a = word(p);
    View* v = focused && focused->mapped ? focused : nullptr;
    if (a == "next") spaceStep(1);
    else if (a == "prev") spaceStep(-1);
    else if (a == "new") {
        int i = addSpace();
        if (word(p) == "go" && i >= 0) switchSpace(i);
        else if (i >= 0) showHud(this);
    } else if (a == "remove") removeSpace(atoi(word(p).c_str()));
    else if (a == "rename") {
        int i = atoi(word(p).c_str());
        while (p < l.size() && l[p] == ' ') p++;
        renameSpace(i, l.substr(std::min(p, l.size())));
    } else if (a == "move") moveToSpace(v, atoi(word(p).c_str()), true);
    else if (a == "move-next") { if (v && space + 1 < spaceCount()) moveToSpace(v, space + 1, true); }
    else if (a == "move-prev") { if (v && space > 0) moveToSpace(v, space - 1, true); }
    else if (a == "reorder") {
        int f = atoi(word(p).c_str());
        moveSpace(f, atoi(word(p).c_str()));
    } else if (a == "all") {
        if (v) {
            v->allSpaces = !v->allSpaces;
            v->space = space;
            spacesChanged();
        }
    } else if (!a.empty() && isdigit((unsigned char)a[0])) {
        switchSpace(atoi(a.c_str()));
    }
}

} // namespace sc
