// velocity-compositor: window frames for apps that let the compositor draw them
// (xdg-decoration server-side, KDE server-decoration, X11 windows with WM decorations):
// a titlebar with the traffic lights and the title, and a soft shadow (9-slice of one blurred image).
// Drawn with cairo + pango at the screen's scale.
#include "server.h"
#include "../sphere/motion.h"
#include <map>
#include <cairo.h>
#include <pango/pangocairo.h>

namespace sc {
namespace mo = sphere::motion;

constexpr int kTitleH = 28;
constexpr double kRadius = 18;     // window corner radius (top corners of the frame)
constexpr double kLightD = 14;     // traffic light diameter, as in the Velocity OS GTK theme
constexpr double kLight0 = 19;     // first light's centre
constexpr double kLightPitch = 22;

// ---- a cairo image as a wlr_buffer
struct CairoBuffer {
    wlr_buffer base;
    cairo_surface_t* surf;
};
static void cbDestroy(wlr_buffer* b) {
    auto* cb = reinterpret_cast<CairoBuffer*>(b);
    cairo_surface_destroy(cb->surf);
    delete cb;
}
static bool cbBegin(wlr_buffer* b, uint32_t flags, void** data, uint32_t* format, size_t* stride) {
    auto* cb = reinterpret_cast<CairoBuffer*>(b);
    if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) return false;
    *data = cairo_image_surface_get_data(cb->surf);
    *format = DRM_FORMAT_ARGB8888;   // cairo ARGB32: premultiplied, native-endian = little-endian ARGB8888
    *stride = cairo_image_surface_get_stride(cb->surf);
    return true;
}
static void cbEnd(wlr_buffer*) {}
static const wlr_buffer_impl kCairoImpl = {cbDestroy, nullptr, nullptr, cbBegin, cbEnd};

static wlr_buffer* toBuffer(cairo_surface_t* surf) {
    cairo_surface_flush(surf);
    auto* cb = new CairoBuffer();
    cb->surf = surf;
    wlr_buffer_init(&cb->base, &kCairoImpl, cairo_image_surface_get_width(surf), cairo_image_surface_get_height(surf));
    return &cb->base;
}

static bool noInput(wlr_scene_buffer*, double*, double*) { return false; }

// for overview.cpp: its pictures are cairo-drawn too
wlr_buffer* cairoBuffer(cairo_surface_t* surf) { return toBuffer(surf); }

static void rgb(cairo_t* cr, uint32_t c, double a = 1) {
    cairo_set_source_rgba(cr, ((c >> 16) & 255) / 255.0, ((c >> 8) & 255) / 255.0, (c & 255) / 255.0, a);
}

static void roundedTop(cairo_t* cr, double w, double h, double r) {
    cairo_new_path(cr);
    cairo_move_to(cr, 0, h);
    cairo_line_to(cr, 0, r);
    cairo_arc(cr, r, r, r, M_PI, 1.5 * M_PI);
    cairo_line_to(cr, w - r, 0);
    cairo_arc(cr, w - r, r, r, 1.5 * M_PI, 2 * M_PI);
    cairo_line_to(cr, w, h);
    cairo_close_path(cr);
}

// ---- the shadow: one blurred rounded rectangle, cut into 8 pieces around the frame
struct ShadowImage {
    wlr_buffer* buf = nullptr;
    int q = 0, a = 0, dy = 0;     // image half-size, the rectangle's half-size, its downward offset (pixels)
};

static void boxBlur(std::vector<float>& img, int n, int r) {
    std::vector<float> tmp(img.size());
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < n; y++) {   // rows
            float acc = 0;
            for (int x = -r; x <= r; x++) acc += img[y * n + std::clamp(x, 0, n - 1)];
            for (int x = 0; x < n; x++) {
                tmp[y * n + x] = acc / (2 * r + 1);
                acc += img[y * n + std::min(x + r + 1, n - 1)] - img[y * n + std::max(x - r, 0)];
            }
        }
        for (int x = 0; x < n; x++) {   // columns
            float acc = 0;
            for (int y = -r; y <= r; y++) acc += tmp[std::clamp(y, 0, n - 1) * n + x];
            for (int y = 0; y < n; y++) {
                img[y * n + x] = acc / (2 * r + 1);
                acc += tmp[std::min(y + r + 1, n - 1) * n + x] - tmp[std::max(y - r, 0) * n + x];
            }
        }
    }
}

static const ShadowImage& shadowImage(float scale, bool active) {
    static std::map<std::pair<int, bool>, ShadowImage> cache;
    auto key = std::make_pair((int)std::lround(scale * 100), active);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    ShadowImage si;
    double blur = (active ? 40 : 22) * scale, alpha = active ? 0.55 : 0.3;
    si.dy = (int)std::lround((active ? 16 : 6) * scale);
    int r = (int)std::lround(kRadius * scale), p = (int)std::ceil(blur);
    si.a = r + p;                        // long enough that the middle row / column is a straight edge's profile
    si.q = si.a + p + si.dy;
    int n = 2 * si.q + 1;
    // the rectangle, as alpha, drawn with cairo for its rounded corners
    cairo_surface_t* mask = cairo_image_surface_create(CAIRO_FORMAT_A8, n, n);
    cairo_t* cr = cairo_create(mask);
    double x0 = si.q - si.a, y0 = si.q - si.a + si.dy, side = 2 * si.a + 1;
    cairo_new_path(cr);
    cairo_arc(cr, x0 + r, y0 + r, r, M_PI, 1.5 * M_PI);
    cairo_arc(cr, x0 + side - r, y0 + r, r, 1.5 * M_PI, 2 * M_PI);
    cairo_arc(cr, x0 + side - r, y0 + side - r, r, 0, 0.5 * M_PI);
    cairo_arc(cr, x0 + r, y0 + side - r, r, 0.5 * M_PI, M_PI);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 1);
    cairo_fill(cr);
    cairo_destroy(cr);
    cairo_surface_flush(mask);
    std::vector<float> img(n * n);
    unsigned char* m = cairo_image_surface_get_data(mask);
    int ms = cairo_image_surface_get_stride(mask);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) img[y * n + x] = m[y * ms + x] / 255.f;
    cairo_surface_destroy(mask);
    boxBlur(img, n, std::max(1, p / 3));
    cairo_surface_t* out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, n, n);
    cairo_surface_flush(out);
    unsigned char* o = cairo_image_surface_get_data(out);
    int os = cairo_image_surface_get_stride(out);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            auto* px = reinterpret_cast<uint32_t*>(o + y * os) + x;
            uint32_t av = (uint32_t)std::lround(std::clamp(img[y * n + x] * alpha, 0.0, 1.0) * 255);
            *px = av << 24;   // premultiplied black
        }
    cairo_surface_mark_dirty(out);
    si.buf = toBuffer(out);   // kept for the compositor's lifetime
    return cache[key] = si;
}

// the three lights, first centre at (x0, cy); hover >= 0: the pointer is over them (glyphs shown).
// full: a full-screen window's: no minimising (yellow off), the green one leaves full screen.
static void drawLights(cairo_t* cr, bool on, int hover, int pressed, double x0, double cy, bool dark,
                       bool full = false) {
    static const uint32_t topC[3] = {0xfc6f65, 0xfbba29, 0x61cf29};
    static const uint32_t botC[3] = {0xf38b83, 0xfed343, 0x98da77};
    static const uint32_t ringC[3] = {0xc41614, 0xc47a10, 0x166e12};
    auto ch = [](uint32_t c, int sh) { return ((c >> sh) & 255) / 255.0; };
    double r = kLightD / 2;
    bool glyphs = hover >= 0 || pressed >= 0;
    for (int i = 0; i < 3; i++) {
        double cx = x0 + i * kLightPitch;
        bool off = full && i == 1;
        if ((on || glyphs) && !off) {
            // Soft luminous bottom glow matching shaders/light_fs.glsl
            cairo_pattern_t* gl = cairo_pattern_create_radial(cx, cy + 1.2, r * 0.45, cx, cy + 1.2, r + 2.4);
            double gr = ch(botC[i], 16) * 0.55 + 0.45;
            double gg = ch(botC[i], 8) * 0.55 + 0.45;
            double gb = ch(botC[i], 0) * 0.55 + 0.45;
            cairo_pattern_add_color_stop_rgba(gl, 0.0, gr, gg, gb, 0.34);
            cairo_pattern_add_color_stop_rgba(gl, 1.0, gr, gg, gb, 0.0);
            cairo_new_path(cr);
            cairo_arc(cr, cx, cy + 1.2, r + 2.4, 0, 2 * M_PI);
            cairo_set_source(cr, gl);
            cairo_fill(cr);
            cairo_pattern_destroy(gl);

            cairo_new_path(cr);
            cairo_arc(cr, cx, cy, r - 0.25, 0, 2 * M_PI);
            cairo_pattern_t* pat = cairo_pattern_create_linear(cx, cy - r, cx, cy + r);
            cairo_pattern_add_color_stop_rgba(pat, 0.22, ch(topC[i], 16), ch(topC[i], 8), ch(topC[i], 0), 1.0);
            cairo_pattern_add_color_stop_rgba(pat, 0.80, ch(botC[i], 16), ch(botC[i], 8), ch(botC[i], 0), 1.0);
            cairo_set_source(cr, pat);
            cairo_fill_preserve(cr);
            cairo_pattern_destroy(pat);
            if (pressed == i) {
                cairo_set_source_rgba(cr, 0, 0, 0, 0.22);
                cairo_fill_preserve(cr);
            }
            rgb(cr, ringC[i], 0.55);
            cairo_set_line_width(cr, 0.75);
            cairo_stroke(cr);
        } else {
            cairo_new_path(cr);
            cairo_arc(cr, cx, cy, r - 0.25, 0, 2 * M_PI);
            uint32_t tc = dark ? 0x545353 : 0xe9eaeb;
            uint32_t bc = dark ? 0x4a4949 : 0xecedef;
            cairo_pattern_t* pat = cairo_pattern_create_linear(cx, cy - r, cx, cy + r);
            cairo_pattern_add_color_stop_rgba(pat, 0.0, ch(tc, 16), ch(tc, 8), ch(tc, 0), 1.0);
            cairo_pattern_add_color_stop_rgba(pat, 1.0, ch(bc, 16), ch(bc, 8), ch(bc, 0), 1.0);
            cairo_set_source(cr, pat);
            cairo_fill_preserve(cr);
            cairo_pattern_destroy(pat);
            rgb(cr, dark ? 0xb4b4b4 : 0xa7a7ab, dark ? 0.45 : 0.50);
            cairo_set_line_width(cr, 0.6);
            cairo_stroke(cr);
        }
        if (!glyphs || off) continue;
        cairo_set_source_rgba(cr, 0, 0, 0, 0.6);
        cairo_set_line_width(cr, 1.25);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        double g = 3.2;
        if (i == 0) {   // ×
            cairo_move_to(cr, cx - g, cy - g); cairo_line_to(cr, cx + g, cy + g);
            cairo_move_to(cr, cx + g, cy - g); cairo_line_to(cr, cx - g, cy + g);
            cairo_stroke(cr);
        } else if (i == 1) {   // −
            cairo_move_to(cr, cx - 3.8, cy); cairo_line_to(cr, cx + 3.8, cy);
            cairo_stroke(cr);
        } else if (full) {   // leave full screen: two triangles pointing at each other
            double t = 3.4, g = 0.7;
            cairo_move_to(cr, cx - g, cy - g); cairo_line_to(cr, cx - g - t, cy - g);
            cairo_line_to(cr, cx - g, cy - g - t);
            cairo_close_path(cr);
            cairo_move_to(cr, cx + g, cy + g); cairo_line_to(cr, cx + g + t, cy + g);
            cairo_line_to(cr, cx + g, cy + g + t);
            cairo_close_path(cr);
            cairo_fill(cr);
        } else {   // full screen: two triangles pointing apart
            double t = 3.6;
            cairo_move_to(cr, cx - t, cy + 1.0); cairo_line_to(cr, cx - t, cy - t); cairo_line_to(cr, cx + 1.0, cy - t);
            cairo_close_path(cr);
            cairo_move_to(cr, cx + t, cy - 1.0); cairo_line_to(cr, cx + t, cy + t); cairo_line_to(cr, cx - 1.0, cy + t);
            cairo_close_path(cr);
            cairo_fill(cr);
        }
    }
}

// ================================================================== Deco
void Deco::create(View* view) {
    kind = Kind::Deco;
    v = view;
    tree = wlr_scene_tree_create(v->tree);
    tree->node.data = static_cast<Tagged*>(this);
    for (auto& sh : shadow) {
        sh = wlr_scene_buffer_create(tree, nullptr);
        sh->point_accepts_input = noInput;
    }
    bar = wlr_scene_buffer_create(tree, nullptr);
    wlr_scene_node_set_enabled(&tree->node, false);
    overTree = wlr_scene_tree_create(v->tree);
    overTree->node.data = static_cast<Tagged*>(this);
    over = wlr_scene_buffer_create(overTree, nullptr);
    wlr_scene_node_set_enabled(&overTree->node, false);
    cornerTree = wlr_scene_tree_create(v->tree);
    for (int i = 0; i < 2; i++) {
        corner[i] = wlr_scene_buffer_create(cornerTree, nullptr);
        corner[i]->point_accepts_input = noInput;
    }
    wlr_scene_node_set_enabled(&cornerTree->node, false);
}

void Deco::raiseOver() {
    if (overTree) wlr_scene_node_raise_to_top(&overTree->node);
}

// one pixel of the app's own drawing (window-local, logical), to match its titlebar colour
static bool samplePixel(View* v, int x, int y, uint32_t* out) {
    wlr_surface* s = v->surface();
    if (!s || s->current.width <= 0 || s->current.height <= 0) return false;
    wlr_texture* tex = wlr_surface_get_texture(s);
    if (!tex) return false;
    wlr_box g = v->geo();
    double fx = (double)tex->width / s->current.width, fy = (double)tex->height / s->current.height;
    int px = (int)((x + (v->xdg ? g.x : 0)) * fx), py = (int)((y + (v->xdg ? g.y : 0)) * fy);
    if (px < 0 || py < 0 || px >= (int)tex->width || py >= (int)tex->height) return false;
    uint32_t pixel = 0;
    wlr_texture_read_pixels_options o = {&pixel, DRM_FORMAT_ARGB8888, 4, 0, 0, {px, py, 1, 1}};
    if (!wlr_texture_read_pixels(tex, &o)) return false;
    *out = pixel & 0xffffff;
    return true;
}

// A rule is for the app's main windows, the ones with its own titlebar buttons: not for its other
// windows (an Electron app's quick-entry bar or overlay, a dialog), which have none to cover. Those are
// children of another window, of a fixed size (not resizable), X11 dialogs / menus / splashes, or too
// short for a titlebar at all.
static bool ruleApplies(const View* v, const CsdRule* r) {
    if (!r || r->covers.empty()) return false;
    if (v->xdg) {
        if (v->xdg->parent) return false;
        const wlr_xdg_toplevel_state& c = v->xdg->current;
        if (c.min_width > 0 && c.min_width == c.max_width && c.min_height > 0 && c.min_height == c.max_height)
            return false;
    } else if (v->xw) {
        const wlr_xwayland_surface* x = v->xw;
        if (x->parent || x->modal) return false;
        for (auto t : {WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY,
                       WLR_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR,
                       WLR_XWAYLAND_NET_WM_WINDOW_TYPE_MENU, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU,
                       WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION})
            if (wlr_xwayland_surface_has_window_type(x, t)) return false;
        if (const xcb_size_hints_t* h = x->size_hints)
            if ((h->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) && (h->flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) &&
                h->min_width > 0 && h->min_width == h->max_width && h->min_height > 0 && h->min_height == h->max_height)
                return false;
    }
    int bottom = 0;
    for (const wlr_box& b : r->covers) bottom = std::max(bottom, b.y + b.height);
    return v->geo().height >= bottom * 3;
}

static void updateOverlay(Deco* d) {
    View* v = d->v;
    const CsdRule* r = d->rule;
    bool show = ruleApplies(v, r) && !v->ssd && !v->fullscreen && v->mapped;
    wlr_scene_node_set_enabled(&d->overTree->node, show);
    if (!show) return;
    auto now = std::chrono::steady_clock::now();
    // (reading a pixel back waits for the GPU, which stalls everything on NVIDIA: seldom, and never
    // while windows animate)
    bool first = d->lastSample == std::chrono::steady_clock::time_point{};
    if (r->sampleX >= 0 && (first || (now - d->lastSample > std::chrono::seconds(3) && v->s->anims.empty()))) {
        uint32_t px;
        if (samplePixel(v, r->sampleX, r->sampleY, &px)) {
            d->overBg = px;
            d->lastSample = now;
        } else {
            if (r->hasBg) d->overBg = r->bg;
            d->lastSample = now - std::chrono::milliseconds(2600);   // nothing drawn yet: again soon
        }
    } else if (r->sampleX < 0 && r->hasBg) d->overBg = r->bg;
    float sc = v->lastOutput ? v->lastOutput->out->scale : v->s->maxScale();
    wlr_box g = v->geo();
    // the covered areas; a negative x counts from the right edge
    std::vector<wlr_box> boxes;
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
    for (wlr_box b : r->covers) {
        if (b.x < 0) b.x += g.width;
        boxes.push_back(b);
        x0 = std::min(x0, b.x);
        y0 = std::min(y0, b.y);
        x1 = std::max(x1, b.x + b.width);
        y1 = std::max(y1, b.y + b.height);
    }
    if (x1 <= x0 || y1 <= y0) return;
    if (d->overBg == d->overDrawnBg && d->active == d->overDrawnActive && d->hover == d->overHover &&
        d->pressed == d->overPressed && sc == d->overScale)
        return;
    d->overDrawnBg = d->overBg;
    d->overDrawnActive = d->active;
    d->overHover = d->hover;
    d->overPressed = d->pressed;
    d->overScale = sc;
    int w = x1 - x0, h = y1 - y0;
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)std::ceil(w * sc),
                                                       (int)std::ceil(h * sc));
    cairo_t* cr = cairo_create(surf);
    cairo_scale(cr, sc, sc);
    cairo_translate(cr, -x0, -y0);
    uint32_t bg = d->overBg;
    for (const wlr_box& b : boxes) cairo_rectangle(cr, b.x, b.y, b.width, b.height);
    rgb(cr, bg);
    cairo_fill(cr);
    double lum = 0.299 * ((bg >> 16) & 255) + 0.587 * ((bg >> 8) & 255) + 0.114 * (bg & 255);
    drawLights(cr, d->active, d->hover, d->pressed, r->lightX, r->lightY, lum < 128);
    cairo_destroy(cr);
    wlr_buffer* buf = toBuffer(surf);
    wlr_scene_buffer_set_buffer(d->over, buf);
    wlr_buffer_drop(buf);
    wlr_scene_buffer_set_dest_size(d->over, w, h);
    wlr_scene_node_set_position(&d->overTree->node, x0, y0);
}

void Deco::destroy() {
    // the nodes go with the view's tree
    tree = nullptr;
    bar = nullptr;
    if (v && v->s && v->s->tileMenuOpen()) v->s->closeTileMenu();
    cornerTree = nullptr;
    corner[0] = corner[1] = nullptr;
    cornerSig = 0;
}

int Deco::buttonAt(double lx, double ly) const {
    if (!v || v->fullscreen) return -1;
    double x0, cy;
    if (!v->ssd && ruleApplies(v, rule)) {
        x0 = rule->lightX;
        cy = rule->lightY;
    } else if (v->ssd) {
        x0 = kLight0;
        cy = kTitleH / 2.0;
    } else return -1;
    for (int i = 0; i < 3; i++) {
        double cx = x0 + i * kLightPitch;
        if (std::hypot(lx - cx, ly - cy) <= kLightD / 2 + 2) return i;
    }
    return -1;
}

bool Deco::lightCentre(int i, double* lx, double* ly) const {
    if (!v || v->fullscreen) return false;
    double x0, cy;
    if (!v->ssd && ruleApplies(v, rule)) {
        x0 = rule->lightX;
        cy = rule->lightY;
    } else if (v->ssd) {
        x0 = kLight0;
        cy = kTitleH / 2.0;
    } else return false;
    *lx = x0 + i * kLightPitch;
    *ly = cy;
    return true;
}

static void drawTitle(cairo_t* cr, const std::string& title, double w, uint32_t color);

static void drawBar(Deco* d, int w, float scale) {
    Server* s = d->v->s;
    int pw = (int)std::ceil(w * scale), ph = (int)std::ceil(kTitleH * scale);
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
    cairo_t* cr = cairo_create(surf);
    cairo_scale(cr, scale, scale);
    bool dark = s->dark, on = d->active;
    // the bar
    roundedTop(cr, w, kTitleH, kRadius);
    rgb(cr, dark ? (on ? 0x2c2c2e : 0x252527) : (on ? 0xe8e8e8 : 0xf4f4f4));
    cairo_fill_preserve(cr);
    // a hairline highlight along the top edge, a separator along the bottom
    cairo_set_line_width(cr, 1);
    cairo_save(cr);
    cairo_clip(cr);
    roundedTop(cr, w, kTitleH + 2, kRadius);
    cairo_translate(cr, 0, 0.5);
    cairo_set_source_rgba(cr, 1, 1, 1, dark ? 0.10 : 0.6);
    cairo_stroke(cr);
    cairo_restore(cr);
    cairo_rectangle(cr, 0, kTitleH - 1, w, 1);
    cairo_set_source_rgba(cr, 0, 0, 0, dark ? 0.55 : 0.12);
    cairo_fill(cr);
    drawLights(cr, d->active, d->hover, d->pressed, kLight0, kTitleH / 2.0, dark);
    drawTitle(cr, d->title, w, dark ? (on ? 0xe2e2e4 : 0x8a8a8e) : (on ? 0x3a3a3c : 0xa2a2a4));
    cairo_destroy(cr);
    wlr_buffer* buf = toBuffer(surf);
    wlr_scene_buffer_set_buffer(d->bar, buf);
    wlr_buffer_drop(buf);
    wlr_scene_buffer_set_dest_size(d->bar, w, kTitleH);
}

// the title: on the left, just after the lights (as macOS 26 has it), cut short with …
static void drawTitle(cairo_t* cr, const std::string& title, double w, uint32_t color) {
    const double lightsEnd = kLight0 + 2 * kLightPitch + kLightD / 2 + 12;
    double room = w - lightsEnd - 12;
    if (room > 16 && !title.empty()) {
        PangoLayout* lay = pango_cairo_create_layout(cr);
        static PangoFontDescription* font = [] {
            const char* fam = getenv("VELOCITY_UI_FONT");
            PangoFontDescription* f = pango_font_description_from_string(fam ? fam : "Inter, Cantarell, sans");
            pango_font_description_set_weight(f, PANGO_WEIGHT_SEMIBOLD);
            pango_font_description_set_absolute_size(f, 13 * PANGO_SCALE);
            return f;
        }();
        pango_layout_set_font_description(lay, font);
        pango_layout_set_text(lay, title.c_str(), -1);
        pango_layout_set_ellipsize(lay, PANGO_ELLIPSIZE_END);
        pango_layout_set_width(lay, (int)(room * PANGO_SCALE));
        pango_layout_set_single_paragraph_mode(lay, true);
        int th;
        pango_layout_get_pixel_size(lay, nullptr, &th);
        cairo_move_to(cr, lightsEnd, (kTitleH - th) / 2.0);
        rgb(cr, color);
        pango_cairo_show_layout(cr, lay);
        g_object_unref(lay);
    }
}

static void placeShadow(Deco* d, int w, int h, float scale) {
    const ShadowImage& si = shadowImage(scale, d->active);
    double S = scale;
    double q = si.q, a = si.a, dy = si.dy, n = 2 * si.q + 1;
    // in frame coordinates (logical): where the straight edges begin, how far the shadow reaches
    double A = a / S, L = (q - a) / S, T = (q - a + dy) / S, B = (q - dy) / S - A;
    // small windows: the corners meet in the middle instead of overlapping
    double wA = std::min(A, w / 2.0), hA = std::min(A, h / 2.0);
    double cw = (A - wA) * S, ch = (A - hA) * S;   // source pixels cut off the inner side of the corners
    double midW = w - 2 * wA, midH = h - 2 * hA;
    double top = q + dy - ch, botY = q + dy + 1 + ch, left = q - cw, rightX = q + 1 + cw;
    struct P { double sx, sy, sw, sh, dx, dy, dw, dh; };
    const P pieces[8] = {
        {0, 0, left, top, -L, -T, L + wA, T + hA},                                       // top left
        {q, 0, 1, top, wA, -T, midW, T + hA},                                            // top
        {rightX, 0, n - rightX, top, w - wA, -T, wA + L, T + hA},                        // top right
        {0, q + dy, left, 1, -L, hA, L + wA, midH},                                      // left
        {rightX, q + dy, n - rightX, 1, w - wA, hA, wA + L, midH},                       // right
        {0, botY, left, n - botY, -L, h - hA, L + wA, hA + B},                           // bottom left
        {q, botY, 1, n - botY, wA, h - hA, midW, hA + B},                                // bottom
        {rightX, botY, n - rightX, n - botY, w - wA, h - hA, wA + L, hA + B},            // bottom right
    };
    for (int i = 0; i < 8; i++) {
        const P& p = pieces[i];
        wlr_scene_buffer* sb = d->shadow[i];
        // whole logical pixels, edges rounded the same way on both sides so pieces neither overlap nor gap
        int x0 = (int)std::lround(p.dx), y0 = (int)std::lround(p.dy);
        int dw = (int)std::lround(p.dx + p.dw) - x0, dh = (int)std::lround(p.dy + p.dh) - y0;
        if (dw <= 0 || dh <= 0 || p.sw <= 0 || p.sh <= 0) {
            wlr_scene_node_set_enabled(&sb->node, false);
            continue;
        }
        if (sb->buffer != si.buf) wlr_scene_buffer_set_buffer(sb, si.buf);
        wlr_fbox src = {p.sx, p.sy, p.sw, p.sh};
        wlr_scene_buffer_set_source_box(sb, &src);
        wlr_scene_buffer_set_dest_size(sb, dw, dh);
        wlr_scene_node_set_position(&sb->node, x0, y0);
        wlr_scene_node_set_enabled(&sb->node, true);
    }
}

void Deco::update() {
    if (!tree || !v) return;
    updateOverlay(this);
    bool show = v->ssd && !v->fullscreen && v->mapped;
    wlr_scene_node_set_enabled(&tree->node, show);
    if (!show) return;
    wlr_box g = v->geo();
    if (g.width <= 0 || g.height <= 0) return;
    float sc = v->lastOutput ? v->lastOutput->out->scale : v->s->maxScale();
    std::string t = v->title();
    int h = g.height + kTitleH;
    bool barDirty = g.width != w || sc != scale || t != title || barActive != active || barHover != hover ||
        barPressed != pressed;
    bool shadowDirty = g.width != w || h != fh || sc != scale || shadowActive != active || shadowMax != v->maximized;
    w = g.width;
    fh = h;
    scale = sc;
    title = t;
    if (barDirty) {
        barActive = active;
        barHover = hover;
        barPressed = pressed;
        drawBar(this, w, scale);
    }
    if (shadowDirty) {
        shadowActive = active;
        shadowMax = v->maximized;
        if (v->maximized) for (auto* sh : shadow) wlr_scene_node_set_enabled(&sh->node, false);
        else placeShadow(this, w, h, scale);
    }
    if (cornerTree) {
        bool cshow = show && !v->maximized && g.width >= 40 && g.height >= 40;
        wlr_scene_node_set_enabled(&cornerTree->node, cshow);
        if (cshow) {
            int R = (int)kRadius;
            wlr_scene_node_raise_to_top(&cornerTree->node);
            wlr_scene_node_set_position(&corner[0]->node, 0, kTitleH + g.height - R);
            wlr_scene_node_set_position(&corner[1]->node, g.width - R, kTitleH + g.height - R);
        } else {
            cornerSig = 0;
        }
    }
}

static void scheduleOutputs(Server* s);

// light / dark switched (the shell tells, Settings > Appearance): every titlebar and shadow again; the
// full-screen bar, Mission Control and the rest take s->dark the next time they draw
void Server::setDark(bool d) {
    if (getenv("VELOCITY_APPEARANCE") || d == dark) return;   // (pinned for tests)
    dark = d;
    for (View* v : views) {
        v->deco.w = -1;   // redraw
        v->deco.update();
    }
    scheduleOutputs(this);
}

// ================================================================== window rules
// window-rules: one app per line, e.g.
//   com.anthropic.Claude  cover=12,0,102,12  cover=0,12,114,32  lights=21.5,21.5  sample=120,4  bg=#1f1f1f
// cover=x,y,w,h   an area of the app's own buttons to paint over (window-local; x < 0: from the right edge)
// lights=x,y      centre of the first traffic light; sample=x,y  where to read the titlebar colour;
// bg=#rrggbb      the colour when it cannot be read
void Server::loadRules() {
    std::vector<std::string> files;
    if (const char* f = getenv("VELOCITY_WINDOW_RULES")) files.push_back(f);
    const char* home = getenv("HOME");
    const char* xch = getenv("XDG_CONFIG_HOME");
    files.push_back(std::string(xch ? xch : std::string(home ? home : "") + "/.config") + "/velocityos/window-rules");
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        std::string dir = exe;
        dir = dir.substr(0, dir.rfind('/'));
        files.push_back(dir + "/../share/velocityos/window-rules");
        files.push_back(dir + "/../session/window-rules");   // the build tree
    }
    for (const std::string& f : files) {
        FILE* fp = fopen(f.c_str(), "r");
        if (!fp) continue;
        char line[1024];
        while (fgets(line, sizeof line, fp)) {
            char* save = nullptr;
            char* tok = strtok_r(line, " \t\r\n", &save);
            if (!tok || tok[0] == '#') continue;
            CsdRule r;
            r.appId = tok;
            while ((tok = strtok_r(nullptr, " \t\r\n", &save))) {
                double a, b, c, e;
                if (sscanf(tok, "cover=%lf,%lf,%lf,%lf", &a, &b, &c, &e) == 4)
                    r.covers.push_back({(int)a, (int)b, (int)c, (int)e});
                else if (sscanf(tok, "lights=%lf,%lf", &a, &b) == 2) { r.lightX = a; r.lightY = b; }
                else if (sscanf(tok, "sample=%lf,%lf", &a, &b) == 2) { r.sampleX = (int)a; r.sampleY = (int)b; }
                else if (!strncmp(tok, "bg=#", 4)) { r.bg = (uint32_t)strtoul(tok + 4, nullptr, 16); r.hasBg = true; }
            }
            csdRules.push_back(r);
        }
        fclose(fp);
        fprintf(stderr, "[compositor] window rules: %s\n", f.c_str());
    }
}

const CsdRule* Server::ruleFor(const std::string& appId) const {
    for (const CsdRule& r : csdRules)
        if (!strcasecmp(r.appId.c_str(), appId.c_str())) return &r;
    return nullptr;
}


// ================================================================== full screen: the titlebar on demand
// Push the pointer against the top of a full-screen window's screen and the menu bar
// slides down, with a titlebar under it (the lights and the title) over the window's own top edge;
// move away and both slide up again. The menu bar is the shell's own surface, borrowed from its layer
// (lTop, under full-screen windows) into lFullBar while it shows.
constexpr int kFullShadow = 14;    // the titlebar's shadow below it
constexpr double kFullShow = 0.24, kFullHide = 0.2;   // seconds to slide in / out

struct FullBar {
    View* v = nullptr;             // the full-screen window it is shown for (null: none)
    Output* o = nullptr;
    LayerSurf* menu = nullptr;     // the borrowed menu bar
    wlr_scene_tree* menuParent = nullptr;
    int menuX = 0, menuY = 0, menuH = 0;
    wlr_scene_tree* tree = nullptr;
    wlr_scene_buffer* bar = nullptr;
    bool want = false;             // the pointer wants it shown
    float k = 0;                   // 0 hidden .. 1 shown (linear in time)
    double last = 0;               // when k was last stepped
    int hover = -1, pressed = -1;  // light under the pointer / held down
    bool held = false;             // a button went down on the titlebar
    // what the buffer shows
    int drawnW = 0, drawnHover = -2, drawnPressed = -2;
    float drawnScale = 0;
    bool drawnDark = false;
    std::string drawnTitle;
};

static void scheduleOutputs(Server* s) {
    for (Output* o : s->outputs) wlr_output_schedule_frame(o->out);
}

// the shell's menu bar on o: a top-layer surface along the top edge that keeps room for itself
static LayerSurf* menuBarOn(Server* s, Output* o) {
    for (LayerSurf* l : s->layers) {
        if (!l->scene || !l->mapped || l->ls->output != o->out) continue;
        const auto& st = l->ls->current;
        uint32_t a = st.anchor;
        if (st.layer == ZWLR_LAYER_SHELL_V1_LAYER_TOP && (a & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) &&
            !(a & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) && st.exclusive_zone > 0)
            return l;
    }
    return nullptr;
}

static void giveMenuBack(FullBar* f) {
    if (!f->menu) return;
    wlr_scene_node* n = &f->menu->scene->tree->node;
    wlr_scene_node_reparent(n, f->menuParent);
    wlr_scene_node_set_position(n, f->menuX, f->menuY);
    f->menu->borrowed = false;
    f->menu = nullptr;
}

// gone at once (no slide): the window left full screen, or something it relied on went away
static void release(Server* s, FullBar* f) {
    giveMenuBack(f);
    if (f->tree) wlr_scene_node_set_enabled(&f->tree->node, false);
    f->v = nullptr;
    f->o = nullptr;
    f->want = f->held = false;
    f->k = 0;
    f->hover = f->pressed = -1;
    scheduleOutputs(s);
}

static void attach(Server* s, FullBar* f, View* v, Output* o) {
    release(s, f);
    if (!f->tree) {
        f->tree = wlr_scene_tree_create(s->lFullBar);
        f->bar = wlr_scene_buffer_create(f->tree, nullptr);
        f->bar->point_accepts_input = noInput;   // clicks are taken by geometry (fullBarButton)
    }
    f->v = v;
    f->o = o;
    f->menuH = 0;
    if (LayerSurf* m = menuBarOn(s, o)) {
        wlr_scene_node* n = &m->scene->tree->node;
        f->menu = m;
        f->menuParent = n->parent;
        f->menuX = n->x;
        f->menuY = n->y;
        f->menuH = (int)m->ls->current.actual_height;
        m->borrowed = true;
        wlr_scene_node_reparent(n, s->lFullBar);
        wlr_scene_node_raise_to_top(n);   // over the titlebar's shadow
    }
    wlr_scene_node_set_enabled(&f->tree->node, true);
    f->drawnW = 0;   // redraw
}

static void drawFullBar(Server* s, FullBar* f) {
    int w = f->o->full.width;
    float sc = f->o->out->scale;
    std::string title = f->v->title();
    if (w == f->drawnW && sc == f->drawnScale && title == f->drawnTitle && s->dark == f->drawnDark &&
        f->hover == f->drawnHover && f->pressed == f->drawnPressed)
        return;
    f->drawnW = w;
    f->drawnScale = sc;
    f->drawnTitle = title;
    f->drawnDark = s->dark;
    f->drawnHover = f->hover;
    f->drawnPressed = f->pressed;
    int h = kTitleH + kFullShadow;
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)std::ceil(w * sc),
                                                       (int)std::ceil(h * sc));
    cairo_t* cr = cairo_create(surf);
    cairo_scale(cr, sc, sc);
    bool dark = s->dark;
    // a soft shadow under the bar, over the window
    cairo_pattern_t* g = cairo_pattern_create_linear(0, kTitleH, 0, h);
    cairo_pattern_add_color_stop_rgba(g, 0, 0, 0, 0, dark ? 0.35 : 0.16);
    cairo_pattern_add_color_stop_rgba(g, 1, 0, 0, 0, 0);
    cairo_rectangle(cr, 0, kTitleH, w, kFullShadow);
    cairo_set_source(cr, g);
    cairo_fill(cr);
    cairo_pattern_destroy(g);
    cairo_rectangle(cr, 0, 0, w, kTitleH);
    rgb(cr, dark ? 0x2c2c2e : 0xe8e8e8);
    cairo_fill(cr);
    cairo_rectangle(cr, 0, kTitleH - 1, w, 1);
    cairo_set_source_rgba(cr, 0, 0, 0, dark ? 0.55 : 0.12);
    cairo_fill(cr);
    drawLights(cr, true, f->hover, f->pressed, kLight0, kTitleH / 2.0, dark, true);
    drawTitle(cr, title, w, dark ? 0xe2e2e4 : 0x3a3a3c);
    cairo_destroy(cr);
    wlr_buffer* buf = toBuffer(surf);
    wlr_scene_buffer_set_buffer(f->bar, buf);
    wlr_buffer_drop(buf);
    wlr_scene_buffer_set_dest_size(f->bar, w, h);
}

// where the titlebar is now (layout coordinates)
static wlr_box fullBarBox(const FullBar* f) {
    double e = mo::easeInOut(f->k);
    int off = (int)std::lround(-(f->menuH + kTitleH + kFullShadow) * (1 - e));
    return {f->o->full.x, f->o->full.y + f->menuH + off, f->o->full.width, kTitleH};
}

static int fullBarLightAt(const FullBar* f, double lx, double ly) {
    wlr_box b = fullBarBox(f);
    for (int i = 0; i < 3; i++)
        if (std::hypot(lx - (b.x + kLight0 + i * kLightPitch), ly - (b.y + kTitleH / 2.0)) <= kLightD / 2 + 2) return i;
    return -1;
}

static bool overFullBar(const FullBar* f, double lx, double ly) {
    if (!f->v || f->k < 0.5f) return false;
    wlr_box b = fullBarBox(f);
    return lx >= b.x && lx < b.x + b.width && ly >= b.y && ly < b.y + b.height;
}

bool Server::fullBarMotion(Tagged* hit) {
    if (!fb) fb = new FullBar;
    FullBar* f = fb;
    double cx = cursor->x, cy = cursor->y;
    Output* o = outputAt(cx, cy);
    // the full-screen window on this screen (the topmost, if there are several)
    View* v = nullptr;
    if (o)
        for (View* w : views)
            if (w->shown() && w->fullscreen && w->lastOutput == o) {
                v = w;
                break;
            }
    // Setup Assistant (velocity-setup) is the whole screen, with its own status bar: no menu bar over it
    if (v && v->appId() == "org.velocityos.setup") v = nullptr;
    bool atTop = v && cy <= o->full.y + 1;
    bool wanted = f->want;
    if (f->v && f->v == v) {
        // stays while the pointer is on the menu bar, the titlebar or one of the shell's menus
        double reach = o->full.y + f->menuH + kTitleH + 6;
        bool onShell = hit && hit->kind == Kind::Layer;
        f->want = atTop || (f->want && (cy < reach || onShell || f->held));
    } else if (atTop && !(f->v && f->k > 0)) {
        attach(this, f, v, o);
        f->want = true;
    } else f->want = false;   // another screen or window: the old one slides away first
    if (f->want != wanted) {
        if (f->k <= 0 || f->k >= 1) f->last = mo::now();
        scheduleOutputs(this);
    }
    int hov = -1;
    bool over = overFullBar(f, cx, cy);
    if (over && fullBarLightAt(f, cx, cy) >= 0) hov = 3;   // (any light: glyphs on all three)
    if (f->held) hov = 3;
    if (hov != f->hover && f->v) {
        f->hover = hov;
        drawFullBar(this, f);
    }
    return over || f->held;
}

bool Server::fullBarButton(bool press) {
    FullBar* f = fb;
    if (!f || !f->v) return false;
    double cx = cursor->x, cy = cursor->y;
    if (press) {
        if (!overFullBar(f, cx, cy)) return false;
        f->held = true;
        f->pressed = fullBarLightAt(f, cx, cy);
        drawFullBar(this, f);
        return true;
    }
    if (!f->held) return false;
    int b = fullBarLightAt(f, cx, cy), p = f->pressed;
    f->held = false;
    f->pressed = -1;
    drawFullBar(this, f);
    if (b != p) return true;
    View* v = f->v;
    if (b == 0) v->close();
    else if (b == 2) v->setFullscreen(false);   // (minimising stays off in full screen)
    return true;
}

void Server::tickFullBar() {
    FullBar* f = fb;
    if (!f || !f->v) return;
    double now = mo::now();
    double dt = std::min(now - f->last, 0.1);
    f->last = now;
    float target = f->want ? 1 : 0;
    if (mo::reduceMotion()) f->k = target;
    else if (f->k < target) f->k = std::min(target, f->k + (float)(dt / (kFullShow * mo::slow())));
    else if (f->k > target) f->k = std::max(target, f->k - (float)(dt / (kFullHide * mo::slow())));
    if (f->k <= 0 && !f->want) {
        release(this, f);
        return;
    }
    drawFullBar(this, f);
    wlr_box b = fullBarBox(f);
    wlr_scene_node_set_position(&f->bar->node, b.x, b.y);
    if (f->menu) wlr_scene_node_set_position(&f->menu->scene->tree->node, f->menuX, b.y - f->menuH);
    if (f->k != target) scheduleOutputs(this);
}

void Server::fullBarForget(View* v) {
    if (fb && fb->v == v) release(this, fb);
}

void Server::fullBarForget(LayerSurf* l) {
    if (fb && fb->menu == l) {
        fb->menu = nullptr;   // its tree goes with it
        fb->menuH = 0;
    }
}



// =================================================================== Rounded bottom corners for SSD/XWayland
static inline uint64_t fnv(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ULL; }

void Server::updateRoundedCorners() {
    const int R = (int)kRadius;
    for (View* v : views) {
        if (!v->ssd || !v->mapped || v->fullscreen || v->maximized || !v->shown()) continue;
        if (!v->deco.cornerTree || !v->deco.cornerTree->node.enabled || !v->content) continue;
        wlr_box g = v->geo();
        if (g.width < 40 || g.height < 40) continue;
        float sc = v->lastOutput ? v->lastOutput->out->scale : maxScale();
        wlr_box box[2] = {
            {v->x, v->y + kTitleH + g.height - R, R, R},
            {v->x + g.width - R, v->y + kTitleH + g.height - R, R, R},
        };
        std::vector<SceneItem> all;
        sceneWalk(&scene->tree.node, 0, 0, &v->content->node, all);
        std::vector<SceneItem> items[2];
        uint64_t sig = 1469598103934665603ULL;
        sig = fnv(sig, (uint64_t)v->x);
        sig = fnv(sig, (uint64_t)v->y);
        sig = fnv(sig, (uint64_t)g.width);
        sig = fnv(sig, (uint64_t)g.height);
        sig = fnv(sig, (uint64_t)std::lround(sc * 100));
        for (int c = 0; c < 2; c++) {
            const wlr_box& b = box[c];
            for (const SceneItem& it : all) {
                if (it.x + it.w <= b.x || it.x >= b.x + b.width || it.y + it.h <= b.y || it.y >= b.y + b.height)
                    continue;
                items[c].push_back(it);
                sig = fnv(sig, (uint64_t)(uintptr_t)it.n);
                sig = fnv(sig, (uint64_t)it.x);
                sig = fnv(sig, (uint64_t)it.y);
                sig = fnv(sig, (uint64_t)it.w);
                sig = fnv(sig, (uint64_t)it.h);
                if (it.n->type == WLR_SCENE_NODE_BUFFER) {
                    auto* sb = wlr_scene_buffer_from_node(it.n);
                    sig = fnv(sig, (uint64_t)(uintptr_t)sb->buffer);
                }
            }
        }
        if (sig == v->deco.cornerSig) continue;
        v->deco.cornerSig = sig;
        int pw = std::max(1, (int)std::ceil(R * sc));
        int ph = pw;
        double rpx = R * sc;
        for (int c = 0; c < 2; c++) {
            wlr_buffer* cap = wlr_allocator_create_buffer(allocator, pw, ph, argbFormat(this));
            if (!cap) continue;
            wlr_render_pass* pass = wlr_renderer_begin_buffer_pass(renderer, cap, nullptr);
            if (!pass) { wlr_buffer_drop(cap); continue; }
            sceneRender(this, pass, items[c], box[c].x, box[c].y, sc, sc);
            wlr_render_pass_submit(pass);
            wlr_texture* tex = wlr_texture_from_buffer(renderer, cap);
            cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
            cairo_surface_flush(surf);
            bool ok = false;
            if (tex) {
                wlr_texture_read_pixels_options ro{};
                ro.data = cairo_image_surface_get_data(surf);
                ro.format = DRM_FORMAT_ARGB8888;
                ro.stride = (uint32_t)cairo_image_surface_get_stride(surf);
                ok = wlr_texture_read_pixels(tex, &ro);
                wlr_texture_destroy(tex);
            }
            wlr_buffer_drop(cap);
            if (!ok) { cairo_surface_destroy(surf); continue; }
            unsigned char* data = cairo_image_surface_get_data(surf);
            int stride = cairo_image_surface_get_stride(surf);
            double cx = (c == 0) ? rpx : 0.0;
            double cy = 0.0;
            for (int py = 0; py < ph; py++) {
                auto* row = reinterpret_cast<uint32_t*>(data + py * stride);
                for (int px = 0; px < pw; px++) {
                    double dist = std::hypot((px + 0.5) - cx, (py + 0.5) - cy);
                    double a = std::clamp(dist - (rpx - 0.5), 0.0, 1.0);
                    if (a <= 0.0) { row[px] = 0; continue; }
                    if (a < 1.0) {
                        uint32_t p = row[px];
                        uint32_t pb = (uint32_t)std::lround((p & 255) * a);
                        uint32_t pg = (uint32_t)std::lround(((p >> 8) & 255) * a);
                        uint32_t pr = (uint32_t)std::lround(((p >> 16) & 255) * a);
                        uint32_t pa = (uint32_t)std::lround(((p >> 24) & 255) * a);
                        row[px] = (pa << 24) | (pr << 16) | (pg << 8) | pb;
                    }
                }
            }
            cairo_surface_mark_dirty(surf);
            wlr_buffer* buf = toBuffer(surf);
            wlr_scene_buffer_set_buffer(v->deco.corner[c], buf);
            wlr_buffer_drop(buf);
            wlr_scene_buffer_set_dest_size(v->deco.corner[c], R, R);
        }
    }
    dropTempTextures(this);
}

// =================================================================== TileMenu (Green button popover)
namespace {
struct TileMenu {
    wlr_scene_buffer* node = nullptr;
    View* v = nullptr;
    int x = 0, y = 0, w = 290, h = 54;
    int hover = -1;
};
static TileMenu gTileMenu;
static const char* const kTileIds[5] = {"fill", "left", "right", "center", "fullscreen"};
static const char* const kTileLabels[5] = {"Fill", "Left", "Right", "Center", "Full"};

static void drawTileMenu(Server* s) {
    if (!gTileMenu.node || !gTileMenu.v) return;
    float sc = gTileMenu.v->lastOutput ? gTileMenu.v->lastOutput->out->scale : s->maxScale();
    int w = gTileMenu.w, h = gTileMenu.h;
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, (int)std::ceil(w * sc), (int)std::ceil(h * sc));
    cairo_t* cr = cairo_create(surf);
    cairo_scale(cr, sc, sc);
    auto rrect = [&](double rx, double ry, double rw, double rh, double rad) {
        cairo_new_path(cr);
        cairo_arc(cr, rx + rad, ry + rad, rad, M_PI, 1.5 * M_PI);
        cairo_arc(cr, rx + rw - rad, ry + rad, rad, 1.5 * M_PI, 2 * M_PI);
        cairo_arc(cr, rx + rw - rad, ry + rh - rad, rad, 0, 0.5 * M_PI);
        cairo_arc(cr, rx + rad, ry + rh - rad, rad, 0.5 * M_PI, M_PI);
        cairo_close_path(cr);
    };
    rrect(0.5, 0.5, w - 1, h - 1, 14);
    cairo_set_source_rgba(cr, s->dark ? 0.14 : 0.96, s->dark ? 0.14 : 0.96, s->dark ? 0.17 : 0.98, 0.94);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, s->dark ? 1 : 0, s->dark ? 1 : 0, s->dark ? 1 : 0, s->dark ? 0.18 : 0.14);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    double bw = (w - 16.0) / 5.0;
    PangoLayout* lay = pango_cairo_create_layout(cr);
    PangoFontDescription* fd = pango_font_description_from_string("Sans Medium 9");
    pango_layout_set_font_description(lay, fd);
    for (int i = 0; i < 5; i++) {
        double bx = 8 + i * bw, by = 6, bhh = h - 12;
        if (gTileMenu.hover == i) {
            rrect(bx + 2, by, bw - 4, bhh, 9);
            cairo_set_source_rgba(cr, 0.32, 0.42, 0.96, 0.9);
            cairo_fill(cr);
        }
        // Mini window icon
        double ix = bx + (bw - 24) / 2.0, iy = by + 6, iw = 24, ih = 16;
        rrect(ix, iy, iw, ih, 3);
        double fg = gTileMenu.hover == i ? 1.0 : (s->dark ? 0.9 : 0.18);
        cairo_set_source_rgba(cr, fg, fg, fg, 0.28);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, fg, fg, fg, 0.75);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
        // Active region inside icon
        cairo_set_source_rgba(cr, fg, fg, fg, 0.85);
        if (i == 0) rrect(ix + 2, iy + 2, iw - 4, ih - 4, 1.5);
        else if (i == 1) rrect(ix + 2, iy + 2, iw / 2 - 2.5, ih - 4, 1.5);
        else if (i == 2) rrect(ix + iw / 2 + 0.5, iy + 2, iw / 2 - 2.5, ih - 4, 1.5);
        else if (i == 3) rrect(ix + 5, iy + 3.5, iw - 10, ih - 7, 1.5);
        else rrect(ix + 1, iy + 1, iw - 2, ih - 2, 2);
        cairo_fill(cr);

        pango_layout_set_text(lay, kTileLabels[i], -1);
        int tw, th;
        pango_layout_get_pixel_size(lay, &tw, &th);
        cairo_move_to(cr, bx + (bw - tw) / 2.0, by + 26);
        cairo_set_source_rgba(cr, fg, fg, fg, gTileMenu.hover == i ? 1.0 : 0.82);
        pango_cairo_show_layout(cr, lay);
    }
    pango_font_description_free(fd);
    g_object_unref(lay);
    cairo_destroy(cr);
    wlr_buffer* buf = toBuffer(surf);
    wlr_scene_buffer_set_buffer(gTileMenu.node, buf);
    wlr_buffer_drop(buf);
    wlr_scene_buffer_set_dest_size(gTileMenu.node, w, h);
    wlr_scene_node_set_position(&gTileMenu.node->node, gTileMenu.x, gTileMenu.y);
}
} // namespace

bool Server::tileMenuOpen() const { return gTileMenu.node != nullptr && gTileMenu.v != nullptr; }

void Server::closeTileMenu() {
    if (gTileMenu.node) {
        wlr_scene_node_destroy(&gTileMenu.node->node);
        gTileMenu.node = nullptr;
    }
    gTileMenu.v = nullptr;
    gTileMenu.hover = -1;
}

void Server::openTileMenu(View* v, int bx, int by) {
    closeTileMenu();
    if (!v || !v->mapped) return;
    gTileMenu.v = v;
    gTileMenu.x = std::max(4, bx);
    gTileMenu.y = std::max(4, by);
    if (Output* o = v->lastOutput ? v->lastOutput : outputAt(bx, by)) {
        if (gTileMenu.x + gTileMenu.w > o->full.x + o->full.width - 4)
            gTileMenu.x = o->full.x + o->full.width - gTileMenu.w - 4;
    }
    gTileMenu.node = wlr_scene_buffer_create(lOverlay, nullptr);
    gTileMenu.node->point_accepts_input = noInput;
    drawTileMenu(this);
}

bool Server::tileMenuMotion() {
    if (!tileMenuOpen()) return false;
    double cx = cursor->x, cy = cursor->y;
    int h = -1;
    if (cx >= gTileMenu.x && cx < gTileMenu.x + gTileMenu.w && cy >= gTileMenu.y && cy < gTileMenu.y + gTileMenu.h) {
        double bw = (gTileMenu.w - 16.0) / 5.0;
        int i = (int)((cx - gTileMenu.x - 8.0) / bw);
        if (i >= 0 && i < 5) h = i;
    }
    if (h != gTileMenu.hover) {
        gTileMenu.hover = h;
        drawTileMenu(this);
    }
    return h >= 0;
}

bool Server::tileMenuButton(bool press) {
    if (!tileMenuOpen()) return false;
    if (!press) return true;
    double cx = cursor->x, cy = cursor->y;
    View* v = gTileMenu.v;
    if (cx >= gTileMenu.x && cx < gTileMenu.x + gTileMenu.w && cy >= gTileMenu.y && cy < gTileMenu.y + gTileMenu.h) {
        double bw = (gTileMenu.w - 16.0) / 5.0;
        int i = (int)((cx - gTileMenu.x - 8.0) / bw);
        closeTileMenu();
        if (i >= 0 && i < 5 && v && v->mapped) v->snapTile(kTileIds[i]);
        return true;
    }
    closeTileMenu();
    return true;
}

} // namespace sc
