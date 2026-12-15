// velocity-compositor: screen modes (Super+P) for several screens.
//
//   Main Display Only   the other screens off
//   Mirror              every screen shows the main display
//   Extend              each screen its own part of the desktop (displays.conf's places)
//   Other Screens Only  the main display (the laptop's panel) off
//
// A mirror is on but out of the layout: clients see no wl_output for it (the shell puts no menu bar or
// wallpaper there, no window goes to it), and its own scene output looks at the main display's area,
// scaled to fit and centred (black bars when the shapes differ). wlr_cursor draws the pointer only on
// screens in the layout, so the mirrors draw it themselves (an output cursor of their own).
//
// Super+P shows the chooser on the screen under the pointer: P again (Super held) steps to the next
// choice and letting go of Super picks it; arrows / Tab step, Return picks, 1-4 pick at once, Escape
// closes; a click picks. Mirror is kept in ~/.config/velocityos/screen-mode and set up again as screens
// come and go and after a client (System Settings, velocity-displays at login) placed the screens.
// The others are what displays.conf's enabled= says, written here, so the next login keeps them.
#include "server.h"
#include "../sphere/i18n.h"
#include <cairo.h>
#include <pango/pangocairo.h>
#include <fstream>
#include <sstream>

namespace sc {

wlr_buffer* cairoBuffer(cairo_surface_t* surf);   // deco.cpp

namespace {

std::string selfDir() {   // where this program is (velocity-shell is beside it)
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return "";
    exe[n] = 0;
    std::string d = exe;
    return d.substr(0, d.rfind('/'));
}

constexpr double kAccentR = 0.04, kAccentG = 0.42, kAccentB = 0.92;
constexpr int kCardMaxW = 150, kCardMinW = 104, kCardH = 132, kPad = 18, kTitleH = 34, kLinkH = 40, kShadow = 28;
constexpr int kModes = 4, kSettings = 4;   // the cards, then the "Display Settings…" row

const Server::ScreenMode kOrder[kModes] = {Server::ScreenMode::MainOnly, Server::ScreenMode::Mirror,
                                           Server::ScreenMode::Extend, Server::ScreenMode::OthersOnly};

std::string configDir() {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    return base + "/velocityos";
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

PangoLayout* textLayout(cairo_t* cr, const std::string& text, double px, bool bold, double width) {
    PangoLayout* lay = pango_cairo_create_layout(cr);
    const char* fam = getenv("VELOCITY_UI_FONT");
    PangoFontDescription* f = pango_font_description_from_string(fam ? fam : "Inter, Cantarell, sans");
    pango_font_description_set_weight(f, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_MEDIUM);
    pango_font_description_set_absolute_size(f, px * PANGO_SCALE);
    pango_layout_set_font_description(lay, f);
    pango_font_description_free(f);
    pango_layout_set_text(lay, text.c_str(), -1);
    pango_layout_set_alignment(lay, PANGO_ALIGN_CENTER);
    if (width > 0) {
        pango_layout_set_width(lay, (int)(width * PANGO_SCALE));
        pango_layout_set_wrap(lay, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_height(lay, -2);   // at most two lines
        pango_layout_set_ellipsize(lay, PANGO_ELLIPSIZE_END);
    }
    return lay;
}

bool noInput(wlr_scene_buffer*, double*, double*) { return false; }

bool inside(const wlr_box& b, double x, double y) {
    return x >= b.x && y >= b.y && x < b.x + b.width && y < b.y + b.height;
}

// displays.conf: `key=value` set on the connector's line (a line added if it has none)
void setDisplayKey(const std::string& con, const std::string& key, const std::string& value) {
    std::string path = configDir() + "/displays.conf";
    std::ifstream in(path);
    std::vector<std::string> lines;
    std::string line;
    bool found = false;
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::string first;
        ss >> first;
        if (!line.empty() && line[0] != '#' && first == con) {
            found = true;
            std::string out = first, kv;
            bool set = false;
            while (ss >> kv) {
                if (kv.rfind(key + "=", 0) == 0) {
                    kv = key + "=" + value;
                    set = true;
                }
                out += " " + kv;
            }
            if (!set) out += " " + key + "=" + value;
            line = out;
        }
        lines.push_back(line);
    }
    if (!found) lines.push_back(con + " " + key + "=" + value);
    std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp);
        for (auto& l : lines) out << l << "\n";
        if (!out) return;
    }
    rename(tmp.c_str(), path.c_str());
}

void saveMirror(bool on) {
    std::ofstream(configDir() + "/screen-mode") << (on ? "mirror\n" : "extend\n");
}

} // namespace

struct ScreenChooser {
    Output* out = nullptr;
    wlr_scene_tree* tree = nullptr;
    wlr_scene_buffer* panel = nullptr;
    wlr_box box{};                       // the panel (layout coordinates)
    wlr_box cells[kModes + 1]{};         // the cards and the settings row
    int cardW = kCardMaxW;
    int sel = 0, hover = -1;
    bool several = true;                 // more than one screen: the modes can be chosen
    bool cycled = false;                 // P pressed again with Super held: letting go of Super picks
};

// ---------------------------------------------------------------- which screens, what they do
Output* Server::homeOutput() {
    Output *first = nullptr, *built = nullptr;
    for (Output* o : outputs) {
        if (!mainName.empty() && mainName == o->out->name) return o;
        if (!first) first = o;
        if (o->builtin && !built) built = o;
    }
    return built ? built : first;
}

Server::ScreenMode Server::screenMode() {
    Output* home = homeOutput();
    if (mirrorOn) return ScreenMode::Mirror;
    bool homeOn = home && home->active(), othersOn = false, othersOff = false;
    for (Output* o : outputs)
        if (o != home) (o->active() ? othersOn : othersOff) = true;
    if (!homeOn) return ScreenMode::OthersOnly;
    if (!othersOn && othersOff) return ScreenMode::MainOnly;
    return ScreenMode::Extend;
}

void Server::loadScreenMode() {
    std::ifstream f(configDir() + "/screen-mode");
    std::string w;
    f >> w;
    mirrorOn = w == "mirror";
}

static void stopMirror(Server* s, Output* o) {
    if (!o->mirroring) return;
    o->mirroring = false;
    if (o->mirrorCursor) wlr_output_cursor_destroy(o->mirrorCursor);
    o->mirrorCursor = nullptr;
    o->mirrorCursorKey.clear();
    if (o->so) {   // a scene output of its own: place() makes the layout's
        wlr_scene_output* so = o->so;
        o->soDestroy.off();
        o->so = nullptr;
        wlr_scene_output_destroy(so);
    }
    (void)s;
}

static void startMirror(Server* s, Output* o) {
    // its windows go to the main display
    if (wlr_output_layout_get(s->layout, o->out)) wlr_output_layout_remove(s->layout, o->out);
    o->mirroring = true;
    if (!o->so) {
        o->so = wlr_scene_output_create(s->scene, o->out);
        o->soDestroy.on(&o->so->events.destroy, [o](void*) {
            o->soDestroy.off();
            o->so = nullptr;
        });
    }
    if (!o->mirrorCursor) o->mirrorCursor = wlr_output_cursor_create(o->out);
    o->mirrorCursorKey.clear();
}

// on, in the layout where displays.conf puts it (else beside the others)
static void showOn(Server* s, Output* o) {
    stopMirror(s, o);
    DisplayPrefs p = s->displayPrefs.count(o->out->name) ? s->displayPrefs[o->out->name] : DisplayPrefs{};
    bool wasMirror = o->out->enabled && !wlr_output_layout_get(s->layout, o->out);
    if (!o->out->enabled || wasMirror) o->configure(true);   // a mirror's scale was the fitting one
    if (!wlr_output_layout_get(s->layout, o->out)) o->place(p.hasPos, p.x, p.y);
}

static void turnOff(Server* s, Output* o) {
    stopMirror(s, o);
    if (wlr_output_layout_get(s->layout, o->out)) wlr_output_layout_remove(s->layout, o->out);
    if (o->out->enabled) o->configure(false);
}

// Sets the screens up for `m`. reassert: screens came, went or were placed by a client - mirroring again,
// but no screen turned on that is off (System Settings turned it off).
static void applyMode(Server* s, Server::ScreenMode m, bool reassert) {
    using M = Server::ScreenMode;
    s->loadDisplayPrefs();
    Output* home = s->homeOutput();
    if (!home) return;
    if (s->outputs.size() < 2) {   // one screen: it shows the desktop, whatever the mode
        if (home->mirroring || !home->active()) showOn(s, home);
        return;
    }
    if (reassert && m != M::Mirror) return;
    if (reassert && !home->out->enabled) return;
    // the screens that show the desktop first (never a moment with none), then the rest
    for (Output* o : s->outputs) {
        bool desk = m == M::MainOnly || m == M::Mirror ? o == home : m == M::OthersOnly ? o != home : true;
        if (desk) showOn(s, o);
    }
    for (Output* o : s->outputs) {
        bool desk = m == M::MainOnly || m == M::Mirror ? o == home : m == M::OthersOnly ? o != home : true;
        if (desk) continue;
        if (m == M::Mirror) {
            if (reassert && !o->out->enabled) continue;
            if (!o->out->enabled) o->configure(true);
            startMirror(s, o);
        } else {
            turnOff(s, o);
        }
    }
    if (!reassert) {   // kept: the next login and Settings see the same
        for (Output* o : s->outputs) {
            bool on = m == M::MainOnly ? o == home : m == M::OthersOnly ? o != home : true;
            setDisplayKey(o->out->name, "enabled", on ? "yes" : "no");
        }
        s->loadDisplayPrefs();
    }
    s->outputsChanged();
}

void Server::setScreenMode(ScreenMode m) {
    mirrorOn = m == ScreenMode::Mirror;
    saveMirror(mirrorOn);
    fprintf(stderr, "[compositor] screen mode: %s\n",
            m == ScreenMode::MainOnly ? "main display only" : m == ScreenMode::Mirror ? "mirror"
            : m == ScreenMode::Extend ? "extend" : "other screens only");
    applyMode(this, m, false);
}

void Server::screenModeSoon() {
    if (screenModeIdle) return;
    screenModeIdle = wl_event_loop_add_idle(loop, [](void* d) {
        auto* s = static_cast<Server*>(d);
        s->screenModeIdle = nullptr;
        applyMode(s, s->mirrorOn ? ScreenMode::Mirror : ScreenMode::Extend, true);
    }, this);
}

// ---------------------------------------------------------------- the mirrors
void Server::syncMirrors() {
    Output* src = mainOutput();
    for (Output* o : outputs) {
        if (!o->mirroring || !o->so || !src || src->full.width <= 0 || src->full.height <= 0) continue;
        int pw = 0, ph = 0;
        wlr_output_transformed_resolution(o->out, &pw, &ph);
        if (pw <= 0 || ph <= 0) continue;
        // the whole main display, as large as fits
        const wlr_box& L = src->full;
        float k = std::min((float)pw / L.width, (float)ph / L.height);
        if (std::fabs(o->out->scale - k) > 0.001f) {
            wlr_output_state st;
            wlr_output_state_init(&st);
            wlr_output_state_set_scale(&st, k);
            wlr_output_commit_state(o->out, &st);
            wlr_output_state_finish(&st);
        }
        double w = pw / k, h = ph / k;
        wlr_scene_output_set_position(o->so, (int)std::lround(L.x - (w - L.width) / 2),
                                      (int)std::lround(L.y - (h - L.height) / 2));
        o->mirrorCursorKey.clear();   // the pointer at the new scale
        wlr_output_schedule_frame(o->out);
    }
    if (mirrorOn) mirrorCursors();
}

void Server::mirrorCursors() {
    for (Output* o : outputs) {
        if (!o->mirroring || !o->mirrorCursor || !o->so) continue;
        float k = o->out->scale;
        std::string key;
        wlr_buffer* buf = nullptr;
        bool own = false;
        int hx = 0, hy = 0;
        if (cursorHidden) {
            key = "-";
        } else if (cursorSurf) {
            char b[64];
            snprintf(b, sizeof b, "s%p/%p", (void*)cursorSurf, (void*)cursorSurf->buffer);
            key = b;
            if (cursorSurf->buffer) {
                buf = &cursorSurf->buffer->base;
                hx = cursorHotX * cursorSurf->current.scale;
                hy = cursorHotY * cursorSurf->current.scale;
            }
        } else if (!cursorXName.empty()) {
            key = "x" + cursorXName + "@" + std::to_string(k);
            if (key != o->mirrorCursorKey) {
                wlr_xcursor_manager_load(xcursor, k);
                wlr_xcursor* xc = wlr_xcursor_manager_get_xcursor(xcursor, cursorXName.c_str(), k);
                if (!xc) xc = wlr_xcursor_manager_get_xcursor(xcursor, "default", k);
                if (xc && xc->image_count > 0) {
                    wlr_xcursor_image* img = xc->images[0];
                    cairo_surface_t* cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, img->width, img->height);
                    cairo_surface_flush(cs);
                    unsigned char* dst = cairo_image_surface_get_data(cs);
                    int stride = cairo_image_surface_get_stride(cs);
                    for (uint32_t y = 0; y < img->height; y++)
                        memcpy(dst + y * stride, img->buffer + y * img->width * 4, img->width * 4);
                    cairo_surface_mark_dirty(cs);
                    buf = cairoBuffer(cs);
                    own = true;
                    hx = img->hotspot_x;
                    hy = img->hotspot_y;
                }
            }
        } else {
            key = "-";
        }
        if (key != o->mirrorCursorKey) {
            wlr_output_cursor_set_buffer(o->mirrorCursor, buf, hx, hy);
            o->mirrorCursorKey = key;
        }
        if (own) wlr_buffer_drop(buf);
        wlr_output_cursor_move(o->mirrorCursor, cursor->x - o->so->x, cursor->y - o->so->y);
    }
}

// ---------------------------------------------------------------- the chooser
static void drawChooser(Server* s) {
    ScreenChooser* c = s->chooser;
    if (!c || !c->panel) return;
    float scale = c->out ? c->out->out->scale : 1;
    const wlr_box& pb = c->box;
    const int M = kShadow;
    int pw = std::max(1, (int)std::ceil((pb.width + 2 * M) * scale)),
        ph = std::max(1, (int)std::ceil((pb.height + 2 * M) * scale));
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
    cairo_t* cr = cairo_create(surf);
    cairo_scale(cr, scale, scale);
    bool dark = s->dark;
    auto ink = [&](double a) {
        if (dark) cairo_set_source_rgba(cr, 1, 1, 1, a);
        else cairo_set_source_rgba(cr, 0, 0, 0, a);
    };
    for (int i = M; i > 0; i -= 2) {   // a soft shadow
        roundRect(cr, M - i, M - i + 6, pb.width + 2 * i, pb.height + 2 * i, 26 + i);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.022);
        cairo_fill(cr);
    }
    cairo_translate(cr, M, M);
    roundRect(cr, 0.5, 0.5, pb.width - 1, pb.height - 1, 26);
    if (dark) cairo_set_source_rgba(cr, 0.17, 0.17, 0.19, 0.97);
    else cairo_set_source_rgba(cr, 0.96, 0.96, 0.97, 0.97);
    cairo_fill_preserve(cr);
    ink(dark ? 0.20 : 0.12);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);

    // the title, and why nothing can be chosen with one screen
    {
        std::string t = c->several ? tr("Screen Mode") : tr("Screen Mode: only one screen is connected");
        PangoLayout* lay = textLayout(cr, t, 14, true, pb.width - 2 * kPad);
        int tw, th;
        pango_layout_get_pixel_size(lay, &tw, &th);
        cairo_move_to(cr, kPad, kPad - 2 + (kTitleH - th) / 2.0 - 4);
        ink(0.92);
        pango_cairo_show_layout(cr, lay);
        g_object_unref(lay);
    }
    static const char* kLabels[kModes] =
        {N_("Main Display Only"), NC_("screen mode", "Mirror"), N_("Extend"), N_("Other Screens Only")};
    Server::ScreenMode now = s->screenMode();
    for (int i = 0; i <= kSettings; i++) {
        wlr_box cb = c->cells[i];
        double x = cb.x - pb.x, y = cb.y - pb.y;
        bool enabled = i == kSettings || c->several;
        bool on = i == c->sel, hot = i == c->hover && enabled;
        if (on || hot) {
            roundRect(cr, x + 3, y + 3, cb.width - 6, cb.height - 6, 14);
            ink(on ? (dark ? 0.14 : 0.08) : (dark ? 0.08 : 0.05));
            cairo_fill_preserve(cr);
            if (on) {
                cairo_set_source_rgba(cr, kAccentR, kAccentG, kAccentB, 0.9);
                cairo_set_line_width(cr, 2);
                cairo_stroke(cr);
            } else {
                cairo_new_path(cr);
            }
        }
        if (i == kSettings) {
            PangoLayout* lay = textLayout(cr, tr("Display Settings…"), 13, false, cb.width - 20);
            int tw, th;
            pango_layout_get_pixel_size(lay, &tw, &th);
            cairo_move_to(cr, x + 10, y + (cb.height - th) / 2.0);
            cairo_set_source_rgba(cr, kAccentR + (dark ? 0.25 : 0), kAccentG + (dark ? 0.2 : 0), kAccentB, 1);
            pango_cairo_show_layout(cr, lay);
            g_object_unref(lay);
            continue;
        }
        double a = enabled ? 1 : 0.35;
        // the picture: two screens, which are lit and what is on them
        const double sw = 44, sh = 30, gap = 8;
        double ox = x + (cb.width - (2 * sw + gap)) / 2, oy = y + 22;
        Server::ScreenMode m = kOrder[i];
        bool lit[2] = {m != Server::ScreenMode::OthersOnly, m != Server::ScreenMode::MainOnly};
        for (int k = 0; k < 2; k++) {
            double sx = ox + k * (sw + gap);
            roundRect(cr, sx, oy, sw, sh, 4);
            if (lit[k]) {
                cairo_set_source_rgba(cr, kAccentR, kAccentG, kAccentB, 0.9 * a);
                cairo_fill(cr);
            } else {
                ink(0.35 * a);
                cairo_set_line_width(cr, 1.5);
                double dash[] = {3, 3};
                cairo_set_dash(cr, dash, 2, 0);
                cairo_stroke(cr);
                cairo_set_dash(cr, nullptr, 0, 0);
            }
            // a stand
            cairo_rectangle(cr, sx + sw / 2 - 5, oy + sh + 3, 10, 2.5);
            ink((lit[k] ? 0.55 : 0.25) * a);
            cairo_fill(cr);
        }
        // the window on them: the same on both (mirror), across both (extend), on the lit one
        cairo_set_source_rgba(cr, 1, 1, 1, 0.92 * a);
        if (m == Server::ScreenMode::Extend) {
            roundRect(cr, ox + sw - 14, oy + 8, 28 + gap, 14, 2.5);
            cairo_fill(cr);
        } else {
            for (int k = 0; k < 2; k++)
                if (lit[k]) {
                    roundRect(cr, ox + k * (sw + gap) + 10, oy + 8, 24, 14, 2.5);
                    cairo_fill(cr);
                }
        }
        // the name (two lines at most), the key that picks it, and a check on the one in use
        PangoLayout* lay = textLayout(cr, i == 1 ? trc("screen mode", "Mirror") : tr(kLabels[i]), 12.5, on,
                                      cb.width - 16);
        int tw, th;
        pango_layout_get_pixel_size(lay, &tw, &th);
        cairo_move_to(cr, x + 8, oy + sh + 16);
        ink((on ? 0.95 : 0.75) * a);
        pango_cairo_show_layout(cr, lay);
        g_object_unref(lay);
        PangoLayout* num = textLayout(cr, std::to_string(i + 1), 10, true, 0);
        pango_layout_get_pixel_size(num, &tw, &th);
        roundRect(cr, x + 10, y + 10, 16, 16, 4);
        ink(0.10 * a);
        cairo_fill(cr);
        cairo_move_to(cr, x + 18 - tw / 2.0, y + 18 - th / 2.0);
        ink(0.6 * a);
        pango_cairo_show_layout(cr, num);
        g_object_unref(num);
        if (enabled && m == now) {
            double cx = x + cb.width - 18, cy = y + 18;
            cairo_arc(cr, cx, cy, 7, 0, 2 * M_PI);
            cairo_set_source_rgba(cr, kAccentR, kAccentG, kAccentB, 1);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, 1, 1, 1, 1);
            cairo_set_line_width(cr, 1.6);
            cairo_move_to(cr, cx - 3.2, cy + 0.2);
            cairo_line_to(cr, cx - 0.8, cy + 2.6);
            cairo_line_to(cr, cx + 3.4, cy - 2.4);
            cairo_stroke(cr);
        }
    }
    cairo_destroy(cr);
    wlr_buffer* b = cairoBuffer(surf);
    wlr_scene_buffer_set_buffer(c->panel, b);
    wlr_buffer_drop(b);
    wlr_scene_buffer_set_dest_size(c->panel, pb.width + 2 * M, pb.height + 2 * M);
    for (Output* o : s->outputs) wlr_output_schedule_frame(o->out);
}

static void closeChooser(Server* s) {
    ScreenChooser* c = s->chooser;
    if (!c) return;
    if (c->tree) wlr_scene_node_destroy(&c->tree->node);
    s->chooser = nullptr;
    delete c;
    for (Output* o : s->outputs) wlr_output_schedule_frame(o->out);
    s->cursorName.clear();
    s->pointerRefocus();
}

static void pick(Server* s, int i) {
    closeChooser(s);
    if (i == kSettings) {
        s->spawn("'" + selfDir() + "/velocity-shell' --send open settings displays");   // System Settings > Displays
        return;
    }
    if (i < 0 || i >= kModes) return;
    if (kOrder[i] == s->screenMode()) return;
    s->setScreenMode(kOrder[i]);
}

static void stepChooser(Server* s, int d) {
    ScreenChooser* c = s->chooser;
    int n = kModes + 1;
    do c->sel = ((c->sel + d) % n + n) % n;
    while (!c->several && c->sel != kSettings);
    drawChooser(s);
}

void Server::screenModeChooser() {
    if (chooser) {   // Super+P again: the next one
        stepChooser(this, 1);
        wlr_keyboard* kb = wlr_seat_get_keyboard(seat);
        if (kb && (wlr_keyboard_get_modifiers(kb) & WLR_MODIFIER_LOGO)) chooser->cycled = true;
        return;
    }
    if (ov) missionControl(0);
    i18n::reload();
    auto* c = new ScreenChooser;
    c->out = primaryOutput();
    if (!c->out) {
        delete c;
        return;
    }
    c->several = outputs.size() > 1;
    if (c->several) {
        ScreenMode m = screenMode();
        for (int i = 0; i < kModes; i++)
            if (kOrder[i] == m) c->sel = i;
    } else {
        c->sel = kSettings;
    }
    wlr_box u = c->out->usable.width > 0 ? c->out->usable : c->out->full;
    // narrower cards on a small screen
    c->cardW = std::clamp((u.width - 32 - 2 * kPad) / kModes, kCardMinW, kCardMaxW);
    const int kCardW = c->cardW;
    int pw = kModes * kCardW + 2 * kPad, ph = kTitleH + kCardH + kLinkH + 2 * kPad;
    c->box = {u.x + std::max(0, (u.width - pw) / 2), u.y + std::max(0, (u.height - ph) * 2 / 5), pw, ph};
    for (int i = 0; i < kModes; i++)
        c->cells[i] = {c->box.x + kPad + i * kCardW, c->box.y + kPad + kTitleH, kCardW, kCardH};
    c->cells[kSettings] = {c->box.x + kPad, c->box.y + kPad + kTitleH + kCardH + 4, kModes * kCardW, kLinkH - 4};
    c->tree = wlr_scene_tree_create(lDrag);
    c->panel = wlr_scene_buffer_create(c->tree, nullptr);
    c->panel->point_accepts_input = noInput;
    wlr_scene_node_set_position(&c->panel->node, c->box.x - kShadow, c->box.y - kShadow);
    chooser = c;
    drawChooser(this);
    setCursor("default");
}

bool Server::chooserKey(uint32_t mods, xkb_keysym_t sym, bool pressed) {
    ScreenChooser* c = chooser;
    if (!c) return false;
    if (sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R) {
        superAlone = false;   // not the Launchpad key while this is up
        if (!pressed && c->cycled) pick(this, c->sel);
        return false;
    }
    if (!pressed) return false;
    switch (sym) {
    case XKB_KEY_Shift_L: case XKB_KEY_Shift_R: case XKB_KEY_Control_L: case XKB_KEY_Control_R:
    case XKB_KEY_Alt_L: case XKB_KEY_Alt_R: case XKB_KEY_ISO_Level3_Shift:
        return false;
    case XKB_KEY_p: case XKB_KEY_P:
        if (mods & WLR_MODIFIER_LOGO) c->cycled = true;
        stepChooser(this, 1);
        return true;
    case XKB_KEY_Right: case XKB_KEY_Down: case XKB_KEY_Tab:
        stepChooser(this, (mods & WLR_MODIFIER_SHIFT) && sym == XKB_KEY_Tab ? -1 : 1);
        return true;
    case XKB_KEY_Left: case XKB_KEY_Up: case XKB_KEY_ISO_Left_Tab:
        stepChooser(this, -1);
        return true;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: case XKB_KEY_space:
        pick(this, c->sel);
        return true;
    case XKB_KEY_1: case XKB_KEY_2: case XKB_KEY_3: case XKB_KEY_4:
        if (c->several) pick(this, (int)(sym - XKB_KEY_1));
        return true;
    case XKB_KEY_Escape:
        closeChooser(this);
        return true;
    default:
        return true;   // nothing reaches the windows while it is up
    }
}

bool Server::chooserMotion() {
    ScreenChooser* c = chooser;
    if (!c) return false;
    int h = -1;
    for (int i = 0; i <= kSettings; i++)
        if (inside(c->cells[i], cursor->x, cursor->y) && (c->several || i == kSettings)) h = i;
    if (h != c->hover) {
        c->hover = h;
        drawChooser(this);
    }
    wlr_seat_pointer_clear_focus(seat);
    setCursor("default");
    return true;
}

bool Server::chooserButton(bool press) {
    static bool swallow = false;
    ScreenChooser* c = chooser;
    if (!c) {
        if (!press && swallow) {
            swallow = false;
            return true;
        }
        return false;
    }
    if (!press) return true;
    swallow = true;
    for (int i = 0; i <= kSettings; i++)
        if (inside(c->cells[i], cursor->x, cursor->y)) {
            if (c->several || i == kSettings) pick(this, i);
            return true;
        }
    if (!inside(c->box, cursor->x, cursor->y)) closeChooser(this);   // a click beside it: closed
    return true;
}

// a screen went: the chooser may be on it, and what can be chosen changed
void Server::chooserScreenGone(Output*) { closeChooser(this); }

void Server::screenModeLine(const char* line) {
    while (*line == ' ') line++;
    std::string w = line;
    if (w.empty()) screenModeChooser();
    else if (w == "main") setScreenMode(ScreenMode::MainOnly);
    else if (w == "mirror") setScreenMode(ScreenMode::Mirror);
    else if (w == "extend") setScreenMode(ScreenMode::Extend);
    else if (w == "others") setScreenMode(ScreenMode::OthersOnly);
    else if (w == "close") closeChooser(this);
}

} // namespace sc
