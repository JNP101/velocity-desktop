// Lineup: one app at a time in the middle of the screen, the others waiting in a line on the left.
//
// While it is on (Super+Ctrl+L, Control Center's Lineup row, "lineup on|off|toggle" on the control fifo;
// kept in ~/.config/velocityos/lineup), each screen shows the windows of one app - the app in front there -
// in the space right of the line, and every other app's windows are put aside: hidden, and drawn as cards
// down the left edge, turned away from the screen in perspective like pictures on a wall (an app's windows
// stacked, its name under them), most recent first.
//
// The cards are live: the windows in the line still get frame callbacks (a few a second) and each one that
// draws something new is pictured again, at most kLiveDt apart. Clicking a card brings its app forward:
// its cards turn to face the screen and fly to where its windows go, while the app that was in front flies
// into the line - one motion, drawn as cards (a snapshot of each window) that hand over to the live
// windows when they land. A window is moved into the middle the first time it comes forward and goes back
// to where it was when Lineup is turned off (its card flies back there). Mission Control, Alt-Tab and the
// Dock still reach every window: what they bring forward comes out of the line with its app.
//
// With GLES2 the cards are drawn with a real perspective (a camera at the screen's middle; textures mapped
// perspective-correct, edges anti-aliased, a soft shadow under each) into one buffer per screen: the line's
// strip while nothing flies, the whole screen while something does. Without it they are flat pictures.
#include "server.h"
#include "../sphere/motion.h"

#include <cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <set>

namespace sc {
namespace mo = sphere::motion;

wlr_buffer* cairoBuffer(cairo_surface_t* surf);   // deco.cpp

namespace {

constexpr int kStripW = 200;          // the line's width (the windows' space starts after it)
constexpr double kThumbW = 150, kThumbH = 104;   // the box a card fits in, flat
constexpr double kGap = 38;           // between apps (the name sits in it)
constexpr int kMaxGroups = 6;
constexpr double kTurn = 40;          // degrees the cards turn away from the screen
constexpr double kTurnHover = 12;     // under the pointer: nearly facing it
constexpr double kDepth = 850;        // the camera's distance (logical px)
constexpr double kFly = 0.52, kSlot = 0.4, kHover = 0.24, kAppear = 0.32;
constexpr mo::Bezier kCurve{0.2f, 0.82f, 0.22f, 1.0f};   // quick away, a long soft landing
constexpr double kLiveDt = 1.0 / 12;  // a changed window is pictured again at most this often
constexpr int kTimerMs = 50;          // frame callbacks to the windows in the line

std::string confFile() {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    return base + "/velocityos/lineup";
}

std::string groupOf(View* v) {
    std::string id = v->appId();
    if (!id.empty()) return id;
    char b[32];
    snprintf(b, sizeof b, "view:%p", (void*)v);
    return b;
}

// "org.velocityos.files" -> "Files", "firefox" -> "Firefox"
std::string appLabel(View* v) {
    std::string id = v->appId();
    if (size_t dot = id.rfind('.'); dot != std::string::npos) id = id.substr(dot + 1);
    if (id.empty()) id = v->title();
    if (!id.empty() && id[0] >= 'a' && id[0] <= 'z') id[0] = (char)(id[0] - 32);
    for (char& c : id)
        if (c == '-' || c == '_') c = ' ';
    return id;
}

bool noInput(wlr_scene_buffer*, double*, double*) { return false; }

void setOpacity(wlr_scene_buffer* b, float o) {
    if (!(o > 0)) o = 0;
    wlr_scene_buffer_set_opacity(b, o < 1 ? o : 1);
}

// the app's name under its cards: white with a dark halo (on any wallpaper), ellipsized
wlr_buffer* labelBuffer(const std::string& text, int maxW, float scale, int* lw, int* lh) {
    const int h = 18;
    int pw = (int)std::ceil(maxW * scale), phh = (int)std::ceil(h * scale);
    cairo_surface_t* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, phh);
    cairo_t* cr = cairo_create(s);
    cairo_scale(cr, scale, scale);
    PangoLayout* l = pango_cairo_create_layout(cr);
    PangoFontDescription* fd = pango_font_description_from_string("Sans Medium 9.5");
    pango_layout_set_font_description(l, fd);
    pango_layout_set_text(l, text.c_str(), -1);
    pango_layout_set_width(l, (maxW - 4) * PANGO_SCALE);
    pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    pango_layout_set_alignment(l, PANGO_ALIGN_CENTER);
    int tw, th;
    pango_layout_get_pixel_size(l, &tw, &th);
    double y = (h - th) / 2.0;
    for (int dx = -1; dx <= 1; dx++)
        for (int dy = -1; dy <= 1; dy++) {
            cairo_move_to(cr, 2 + dx * 0.8, y + dy * 0.8 + 0.6);
            cairo_set_source_rgba(cr, 0, 0, 0, 0.22);
            pango_cairo_show_layout(cr, l);
        }
    cairo_move_to(cr, 2, y);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
    pango_cairo_show_layout(cr, l);
    pango_font_description_free(fd);
    g_object_unref(l);
    cairo_destroy(cr);
    *lw = maxW;
    *lh = h;
    return cairoBuffer(s);
}

// ---------------------------------------------------------------- a card's pose and the camera

struct Pose {
    double x = 0, y = 0, w = 1, h = 1;   // the card's box (layout), flat: where it is before it turns
    double a = 0;                        // its turn about its upright middle (degrees; + : right side away)
    double z = 0;                        // pushed back (layout px)
    double alpha = 1;
};

Pose lerp(const Pose& p, const Pose& q, double k) {
    auto L = [k](double a, double b) { return a + (b - a) * k; };
    return {L(p.x, q.x), L(p.y, q.y), L(p.w, q.w), L(p.h, q.h), L(p.a, q.a), L(p.z, q.z), L(p.alpha, q.alpha)};
}

bool same(const Pose& p, const Pose& q) {
    return std::fabs(p.x - q.x) < 0.25 && std::fabs(p.y - q.y) < 0.25 && std::fabs(p.w - q.w) < 0.25 &&
           std::fabs(p.h - q.h) < 0.25 && std::fabs(p.a - q.a) < 0.05 && std::fabs(p.z - q.z) < 0.25 &&
           std::fabs(p.alpha - q.alpha) < 0.005;
}

Pose poseOf(const wlr_box& b) { return {(double)b.x, (double)b.y, (double)b.width, (double)b.height, 0, 0, 1}; }

struct Camera { double ox, oy, d; };

Camera cameraFor(Output* o) {
    return {o->full.x + o->full.width / 2.0, o->full.y + o->full.height / 2.0, kDepth};
}

// a point of the card (u, v in 0..1 across / down) on the screen
void project(const Pose& p, const Camera& c, double u, double v, double& sx, double& sy) {
    double a = p.a * M_PI / 180, lu = (u - 0.5) * p.w;
    double X = p.x + p.w / 2 + lu * std::cos(a), Y = p.y + v * p.h, Z = p.z + lu * std::sin(a);
    double w = (c.d + Z) / c.d;
    sx = c.ox + (X - c.ox) / w;
    sy = c.oy + (Y - c.oy) / w;
}

struct Box { double x0, y0, x1, y1; };
Box projected(const Pose& p, const Camera& c) {
    Box b{1e9, 1e9, -1e9, -1e9};
    for (double u : {0.0, 1.0})
        for (double v : {0.0, 1.0}) {
            double x, y;
            project(p, c, u, v, x, y);
            b.x0 = std::min(b.x0, x);
            b.y0 = std::min(b.y0, y);
            b.x1 = std::max(b.x1, x);
            b.y1 = std::max(b.y1, y);
        }
    return b;
}

// ---------------------------------------------------------------- GLES2

struct CardGL {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    GLuint prog[2] = {0, 0};   // sampler2D / samplerExternalOES
    EGLDisplay prevDpy = EGL_NO_DISPLAY;
    EGLContext prevCtx = EGL_NO_CONTEXT;
    EGLSurface prevRead = EGL_NO_SURFACE, prevDraw = EGL_NO_SURFACE;
    void begin() {
        prevDpy = eglGetCurrentDisplay();
        prevCtx = eglGetCurrentContext();
        prevRead = eglGetCurrentSurface(EGL_READ);
        prevDraw = eglGetCurrentSurface(EGL_DRAW);
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    }
    void end() {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glUseProgram(0);
        glDisableVertexAttribArray(0);
        glDisable(GL_BLEND);
        glFlush();
        if (prevCtx != EGL_NO_CONTEXT) eglMakeCurrent(prevDpy, prevDraw, prevRead, prevCtx);
        else eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
};

// The card as a quad in 3D: w carried to the rasteriser, so its picture is mapped perspective-correct.
const char* kCardVs = R"(
attribute vec2 aUv;
uniform vec4 uRect;   // the card's flat box (layout)
uniform vec3 uTurn;   // cos, sin of its turn; its depth
uniform vec3 uCam;    // the camera: origin x, y, distance (layout)
uniform vec3 uArea;   // the buffer's corner (layout), its scale
uniform vec2 uSize;   // the buffer (px)
uniform vec2 uPad;    // drawn this far past the card's sides (uv): the shadow, the edges' ramp
uniform vec2 uOff;    // moved (layout): the shadow lower
varying vec2 vUv;
void main() {
    vec2 uv = mix(-uPad, vec2(1.0) + uPad, aUv);
    vUv = uv;
    float lu = (uv.x - 0.5) * uRect.z;
    vec3 P = vec3(uRect.x + uRect.z * 0.5 + lu * uTurn.x + uOff.x, uRect.y + uv.y * uRect.w + uOff.y, uTurn.z + lu * uTurn.y);
    float w = (uCam.z + P.z) / uCam.z;
    vec2 s = uCam.xy + (P.xy - uCam.xy) / w;
    vec2 ndc = (s - uArea.xy) * uArea.z / uSize * 2.0 - 1.0;
    gl_Position = vec4(ndc * w, 0.0, w);
}
)";
const char* kCardFs = R"(
uniform SAMPLER uTex;
uniform float uAlpha;
uniform float uShade;    // the far side this much darker
uniform float uShadow;   // > 0: the shadow, this dark (no picture)
uniform vec3 uBox;       // the card's w, h, corner radius (layout)
uniform float uBlur;     // the shadow's sigma (layout)
varying vec2 vUv;
void main() {
    if (uShadow > 0.0) {
        vec2 p = (vUv - 0.5) * uBox.xy;
        vec2 q = abs(p) - (uBox.xy * 0.5 - vec2(uBox.z));
        float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - uBox.z;
        float a = d <= 0.0 ? 1.0 : exp(-d * d / (2.0 * uBlur * uBlur));
        gl_FragColor = vec4(0.0, 0.0, 0.0, uShadow * uAlpha * a);
        return;
    }
    COVERAGE
    vec4 c = texture2D(uTex, clamp(vUv, 0.0, 1.0));
    c.rgb *= 1.0 - uShade * clamp(vUv.x, 0.0, 1.0);
    gl_FragColor = c * (uAlpha * cov);
}
)";

GLuint cardProgram(bool external, bool derivatives) {
    std::string head = derivatives ? "#extension GL_OES_standard_derivatives : enable\n" : "";
    head += external
        ? "#extension GL_OES_EGL_image_external : require\nprecision highp float;\n#define SAMPLER samplerExternalOES\n"
                     : "precision highp float;\n#define SAMPLER sampler2D\n";
    // the sides anti-aliased: coverage across the last pixel (fwidth: uv per pixel)
    head += derivatives ? "#define COVERAGE vec2 fw_ = max(fwidth(vUv), vec2(1e-5)); vec2 e_ = clamp(min(vUv, vec2(1.0) - vUv) / fw_ + 0.5, 0.0, 1.0); float cov = e_.x * e_.y;\n"
                        : "#define COVERAGE float cov = (vUv.x >= 0.0 && vUv.x <= 1.0 && vUv.y >= 0.0 && vUv.y <= 1.0) ? 1.0 : 0.0;\n";
    auto compile = [](GLenum type, const std::string& src) -> GLuint {
        GLuint sh = glCreateShader(type);
        const char* p = src.c_str();
        glShaderSource(sh, 1, &p, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetShaderInfoLog(sh, sizeof log, nullptr, log);
            fprintf(stderr, "[compositor] lineup shader: %s\n", log);
            glDeleteShader(sh);
            return 0;
        }
        return sh;
    };
    GLuint v = compile(GL_VERTEX_SHADER, std::string("precision highp float;\n") + kCardVs);
    GLuint f = compile(GL_FRAGMENT_SHADER, head + kCardFs);
    if (!v || !f) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aUv");
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

// null without GLES2 (flat cards then); VELOCITY_LINEUP_3D=0 turns it off
CardGL* cardGL(Server* s) {
    static CardGL* g = nullptr;
    static bool tried = false;
    if (tried) return g;
    tried = true;
    const char* e = getenv("VELOCITY_LINEUP_3D");
    if ((e && *e == '0') || !wlr_renderer_is_gles2(s->renderer)) return nullptr;
    auto* c = new CardGL;
    wlr_egl* egl = wlr_gles2_renderer_get_egl(s->renderer);
    c->dpy = wlr_egl_get_display(egl);
    c->ctx = wlr_egl_get_context(egl);
    bool deriv = wlr_gles2_renderer_check_ext(s->renderer, "GL_OES_standard_derivatives");
    c->begin();
    c->prog[0] = cardProgram(false, deriv);
    if (wlr_gles2_renderer_check_ext(s->renderer, "GL_OES_EGL_image_external")) c->prog[1] = cardProgram(true, deriv);
    c->end();
    if (!c->prog[0]) {
        delete c;
        return nullptr;
    }
    g = c;
    return g;
}

} // namespace

// ---------------------------------------------------------------- state

struct Card {
    View* v = nullptr;
    Output* o = nullptr;
    std::string group;
    wlr_buffer* lo = nullptr;            // the live picture, card sized
    wlr_buffer* hi = nullptr;            // full size, for a flight (taken as it starts)
    wlr_texture* loTex = nullptr;
    wlr_texture* hiTex = nullptr;
    int natW = 1, natH = 1;              // the window's frame (layout) when it was pictured
    wlr_scene_buffer* flat = nullptr;    // without GLES2: the picture, flat
    unsigned commits = 0;
    double shotAt = 0;
    Pose cur, from, to;
    double t0 = 0, dur = 0;
    bool toStage = false;                // flying to its window: the window shows when it lands
    int slot = -1, k = 0;                // its app's place in the line, its place in the app's stack
};

struct Lineup {
    bool on = false;
    bool arranging = false;
    wl_event_source* idle = nullptr;
    wl_event_source* timer = nullptr;
    wlr_scene_tree* tree = nullptr;          // under every window
    wlr_scene_tree* cardsTree = nullptr;
    wlr_scene_tree* labelsTree = nullptr;
    std::map<View*, wlr_box> restore;        // where it was before Lineup moved it (content box)
    std::set<View*> placed;                  // moved into the middle once already
    std::vector<Card*> cards;
    std::map<Output*, std::string> stage;    // the app in front on each screen
    struct Out {
        wlr_swapchain* chain = nullptr;
        int cw = 0, ch = 0;
        wlr_scene_buffer* node = nullptr;
        bool dirty = true;
    };
    std::map<Output*, Out> outs;
    struct Label {
        wlr_scene_buffer* node = nullptr;
        std::string text;
        float scale = 0;
        bool used = false;
    };
    std::map<std::string, Label> labels;     // per screen and app
    std::string hover, pressed;              // a card's key: screen and app
};

static std::string keyOf(const Card* c) {
    char b[24];
    snprintf(b, sizeof b, "%p|", (void*)c->o);
    return b + c->group;
}

static void dropTex(wlr_texture*& t) {
    if (t) wlr_texture_destroy(t);
    t = nullptr;
}

static void dropBuf(wlr_buffer*& b) {
    if (b) {
        forgetTexture(b);
        wlr_buffer_drop(b);
    }
    b = nullptr;
}

static void freeCard(Card* c) {
    dropTex(c->loTex);
    dropTex(c->hiTex);
    if (c->flat) wlr_scene_node_destroy(&c->flat->node);
    dropBuf(c->lo);
    dropBuf(c->hi);
    delete c;
}

static Card* cardOf(Lineup* lu, View* v) {
    for (Card* c : lu->cards)
        if (c->v == v) return c;
    return nullptr;
}

static Output* outputOf(Server* s, View* v) {
    if (v->lastOutput && v->lastOutput->active()) return v->lastOutput;
    wlr_box f = v->frameBox();
    return s->outputAt(f.x + f.width / 2.0, f.y + f.height / 2.0);
}

static void dirty(Lineup* lu, Output* o) {
    if (o) lu->outs[o].dirty = true;
}

static void scheduleAll(Server* s) {
    for (Output* o : s->outputs) wlr_output_schedule_frame(o->out);
}

// the card's small picture, as the window looks now
static void pictureSmall(Server* s, Card* c) {
    float scale = c->o ? c->o->out->scale : s->maxScale();
    wlr_buffer* b = s->framePicture(c->v, (int)std::ceil(kThumbW * 1.25 * scale));
    if (!b) return;
    if (c->flat) wlr_scene_buffer_set_buffer(c->flat, nullptr);
    dropTex(c->loTex);
    dropBuf(c->lo);
    c->lo = b;
    wlr_box f = c->v->frameBox();
    c->natW = std::max(1, f.width);
    c->natH = std::max(1, f.height);
    c->commits = c->v->commits;
    c->shotAt = mo::now();
}

static void pictureBig(Server* s, Card* c) {
    wlr_buffer* b = s->framePicture(c->v, 0);
    if (!b) return;
    if (c->flat) wlr_scene_buffer_set_buffer(c->flat, nullptr);
    dropTex(c->hiTex);
    dropBuf(c->hi);
    c->hi = b;
}

static void retarget(Card* c, const Pose& to, double dur) {
    if (same(c->to, to) && (c->dur > 0 || same(c->cur, to))) return;
    c->from = c->cur;
    c->to = to;
    c->t0 = mo::now();
    c->dur = mo::reduceMotion() ? 0 : dur * mo::slow();
    if (c->dur <= 0) c->cur = to;
}

// where a card of the line goes: its app's place (slot), its place in the stack (k), its picture's shape
static Pose slotPose(Output* o, int slot, int groups, int k, int natW, int natH, bool hot) {
    const wlr_box& u = o->usable;
    int shown = std::min(groups, kMaxGroups);
    double total = shown * kThumbH + (shown - 1) * kGap;
    double top = u.y + std::max(20.0, (u.height - total) / 2);
    int s = std::min(slot, kMaxGroups - 1);
    double cy = top + s * (kThumbH + kGap) + kThumbH / 2;
    double cx = u.x + kStripW / 2.0 + 4;
    double f = std::min(kThumbW / natW, kThumbH / natH);
    double w = natW * f, h = natH * f;
    double grow = hot ? 1.07 : 1.0, back = 1 - 0.07 * k;
    w *= grow * back;
    h *= grow * back;
    Pose p;
    p.w = w;
    p.h = h;
    p.x = cx - w / 2 + (hot ? 12 : 0) + 14 * k;
    p.y = cy - h / 2 - 9 * k;
    p.a = hot ? kTurnHover : kTurn;
    p.z = 30 * k;
    p.alpha = slot >= kMaxGroups || k > 2 ? 0 : k == 0 ? 1 : 0.9;
    return p;
}

// ---------------------------------------------------------------- on / off

void Server::loadLineup() {
    if (!lu) lu = new Lineup();
    std::ifstream f(confFile());
    std::string w;
    f >> w;
    lu->on = w == "on";   // (no windows yet: they line up as they come)
}

bool Server::lineupOn() const { return lu && lu->on; }

static int liveTick(void* d);

static void armTimer(Server* s) {
    Lineup* lu = s->lu;
    if (!lu->timer) lu->timer = wl_event_loop_add_timer(s->loop, liveTick, s);
    wl_event_source_timer_update(lu->timer, kTimerMs);
}

void Server::setLineup(int want) {
    if (!lu) lu = new Lineup();
    bool on = want < 0 ? !lu->on : want > 0;
    if (on == lu->on) return;
    if (on && tilingOn()) setTiling(0);   // one way of arranging the windows at a time
    lu->on = on;
    std::ofstream(confFile()) << (on ? "on\n" : "off\n");
    if (on) {
        lu->placed.clear();
        lu->stage.clear();
        lineupArrange();
    } else {
        // everything back where it was: the line's cards fly there, the windows in front glide there
        for (View* v : views) {
            auto r = lu->restore.find(v);
            bool back = r != lu->restore.end() && v->mapped && !v->maximized && !v->fullscreen;
            wlr_box from = v->frameBox();
            if (back) {
                v->setContent(r->second);
                v->moveTo(r->second.x, r->second.y - v->titleH());
            }
            if (Card* c = cardOf(lu, v)) {
                if (!c->hi) pictureBig(this, c);
                c->toStage = true;
                retarget(c, poseOf(v->frameBox()), kFly);
                dirty(lu, c->o);
            } else if (back && v->shown()) {
                animZoom(v, from, v->frameBox());
            }
        }
        lu->restore.clear();
        lu->placed.clear();
        lu->stage.clear();
        lu->hover.clear();
        scheduleAll(this);
    }
    fprintf(stderr, "[compositor] lineup %s\n", on ? "on" : "off");
}

void Server::lineupSoon() {
    if (!lineupOn() || lu->arranging || lu->idle) return;
    lu->idle = wl_event_loop_add_idle(loop, [](void* d) {
        auto* s = static_cast<Server*>(d);
        s->lu->idle = nullptr;
        s->lineupArrange();
    }, this);
}

void Server::lineupLine(const char* arg) {
    std::string a = arg ? arg : "";
    while (!a.empty() && a.front() == ' ') a.erase(0, 1);
    while (!a.empty() && (a.back() == ' ' || a.back() == '\n')) a.pop_back();
    setLineup(a == "on" ? 1 : a == "off" ? 0 : -1);
}

void Server::lineupForget(View* v) {
    if (!lu) return;
    for (auto it = lu->cards.begin(); it != lu->cards.end(); ++it)
        if ((*it)->v == v) {
            dirty(lu, (*it)->o);
            freeCard(*it);
            lu->cards.erase(it);
            break;
        }
    lu->restore.erase(v);
    lu->placed.erase(v);
    v->shelved = false;
    scheduleAll(this);
    lineupSoon();
}

void Server::lineupScreenGone(Output* o) {
    if (!lu) return;
    auto it = lu->outs.find(o);
    if (it != lu->outs.end()) {
        if (it->second.node) wlr_scene_node_destroy(&it->second.node->node);
        if (it->second.chain) wlr_swapchain_destroy(it->second.chain);
        lu->outs.erase(it);
    }
    lu->stage.erase(o);
    for (Card* c : lu->cards)
        if (c->o == o) c->o = nullptr;
    lineupSoon();
}

// ---------------------------------------------------------------- who is in front, who in the line

void Server::lineupArrange() {
    if (!lineupOn()) return;
    lu->arranging = true;
    std::set<Card*> keep;
    for (Output* o : outputs) {
        if (!o->active() || o->mirroring) continue;
        std::vector<View*> vs;
        for (View* v : views)
            // (a window still opening counts: it is the one in front, it is only not drawn yet)
            if (v->mapped && !v->minimized && v->onSpace() && !v->fullscreen && outputOf(this, v) == o) vs.push_back(v);
        if (vs.empty()) continue;
        // the app in front: the focused window's; else the one that was; else the front window's
        std::string& stage = lu->stage[o];
        if (focused && std::find(vs.begin(), vs.end(), focused) != vs.end()) stage = groupOf(focused);
        if (std::none_of(vs.begin(), vs.end(), [&](View* v) { return groupOf(v) == stage; })) {
            stage = groupOf(vs[0]);
            for (View* v : vs)
                if (!v->shelved) {
                    stage = groupOf(v);
                    break;
                }
        }
        wlr_box u = o->usable;
        wlr_box area{u.x + kStripW, u.y, u.width - kStripW, u.height};
        std::vector<std::string> order;   // the line's apps, most recent first
        for (View* v : vs) {
            std::string g = groupOf(v);
            Card* c = cardOf(lu, v);
            if (g == stage) {
                if (!lu->placed.count(v) && !v->maximized) {
                    // the first time in front: into the space right of the line, as big as it is (if it fits)
                    lu->placed.insert(v);
                    if (!lu->restore.count(v)) lu->restore[v] = v->contentBox();
                    wlr_box cb = v->contentBox(), from = v->frameBox();
                    int th = v->titleH();
                    const int pad = 24;
                    int cw = std::min(cb.width, area.width - 2 * pad),
                        ch = std::min(cb.height, area.height - 2 * pad - th);
                    if (v->xdg) {   // never under the size it asks for at least
                        cw = std::max(cw, v->xdg->current.min_width);
                        ch = std::max(ch, v->xdg->current.min_height);
                    }
                    int fx = area.x + (area.width - cw) / 2,
                        fy = area.y + std::max(pad / 2, (area.height - ch - th) / 2);
                    if (cw != cb.width || ch != cb.height) v->setContent({fx, fy + th, cw, ch});
                    v->moveTo(fx, fy);
                    if (!c && v->shown() && v->tree->node.enabled) animZoom(v, from, v->frameBox());
                }
                if (c) {
                    if (!c->toStage) {
                        c->toStage = true;
                        if (!c->hi) pictureBig(this, c);
                    }
                    c->o = o;
                    retarget(c, poseOf(v->frameBox()), kFly);
                    keep.insert(c);
                    dirty(lu, o);
                } else {
                    v->shelved = false;
                }
                continue;
            }
            if (std::find(order.begin(), order.end(), g) == order.end()) order.push_back(g);
            if (!c && !v->pendingOpen) {
                // into the line: from where it is on the screen (a flight), else it fades in there
                c = new Card();
                c->v = v;
                c->o = o;
                c->group = g;
                bool onScreen = v->tree->node.enabled && v->shown();
                if (animating(v)) endAnims(v, true);
                pictureSmall(this, c);
                if (onScreen) {
                    pictureBig(this, c);
                    c->cur = c->to = poseOf(v->frameBox());
                } else {
                    c->cur.alpha = 0;
                    c->slot = -2;   // placed below, where its place is
                }
                lu->cards.push_back(c);
                v->shelved = true;
                if (focused == v) {
                    v->setActivated(false);
                    focused = nullptr;
                }
            }
            if (c) {
                c->toStage = false;
                c->o = o;
                c->group = g;
                keep.insert(c);
            }
        }
        // the line's places
        std::map<std::string, int> kOf;
        for (View* v : vs) {
            Card* c = cardOf(lu, v);
            if (!c || c->toStage) continue;
            int slot = (int)(std::find(order.begin(), order.end(), c->group) - order.begin());
            int k = kOf[c->group]++;
            bool fresh = c->slot == -2;
            bool hot = lu->hover == keyOf(c);
            Pose p = slotPose(o, slot, (int)order.size(), k, c->natW, c->natH, hot);
            if (fresh) {   // fades in where it goes, sliding in from the left
                c->cur = p;
                c->cur.alpha = 0;
                c->cur.x -= 24;
                c->to = c->cur;
            }
            bool fromScreen = c->cur.w > kThumbW * 1.5;
            c->slot = slot;
            c->k = k;
            retarget(c, p, fresh ? kAppear : fromScreen ? kFly : kSlot);
            dirty(lu, o);
        }
        // the app in front stays together, in its order, above the rest
        std::vector<View*> front;
        for (View* v : vs)
            if (groupOf(v) == stage) front.push_back(v);
        for (auto it = front.rbegin(); it != front.rend(); ++it) {
            wlr_scene_node_raise_to_top(&(*it)->tree->node);
            views.remove(*it);
            views.push_front(*it);
        }
    }
    // windows no longer here (minimised, another desktop, full screen): their cards go, they are theirs again
    for (auto it = lu->cards.begin(); it != lu->cards.end();) {
        if (keep.count(*it)) {
            ++it;
            continue;
        }
        (*it)->v->shelved = false;
        dirty(lu, (*it)->o);
        freeCard(*it);
        it = lu->cards.erase(it);
    }
    showSpace();
    if (!focused || (focused->shelved && !cardOf(lu, focused))) {
        for (View* v : views)
            if (v->shown() && !v->shelved) {
                focusView(v, false);
                break;
            }
    }
    if (!lu->cards.empty()) armTimer(this);
    scheduleAll(this);
    lu->arranging = false;
}

// ---------------------------------------------------------------- live pictures

static void frameDone(wlr_surface* surf, int, int, void* d) {
    wlr_surface_send_frame_done(surf, static_cast<timespec*>(d));
}

static int liveTick(void* d) {
    auto* s = static_cast<Server*>(d);
    Lineup* lu = s->lu;
    if (!lu || lu->cards.empty()) return 0;
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = mo::now();
    bool any = false;
    for (Card* c : lu->cards) {
        if (!c->v->mapped) continue;
        // still asked to draw, though hidden: what it shows stays current in the line
        if (wlr_surface* surf = c->v->surface()) wlr_surface_for_each_surface(surf, frameDone, &ts);
        if (c->toStage || c->v->commits == c->commits || now - c->shotAt < kLiveDt) continue;
        pictureSmall(s, c);
        dirty(lu, c->o);
        any = true;
    }
    if (any) scheduleAll(s);
    wl_event_source_timer_update(lu->timer, kTimerMs);
    return 0;
}

// ---------------------------------------------------------------- drawing

static bool inStrip(const Box& b, Output* o) { return b.x1 <= o->full.x + kStripW + 60; }

static void drawGL(Server* s, CardGL* g, Output* o, Lineup::Out& ob, const std::vector<Card*>& cs,
                   const wlr_box& area) {
    float scale = o->out->scale;
    int bw = std::max(1, (int)std::ceil(area.width * scale)), bh = std::max(1, (int)std::ceil(area.height * scale));
    if (!ob.chain || ob.cw != bw || ob.ch != bh) {
        if (ob.chain) wlr_swapchain_destroy(ob.chain);
        const wlr_drm_format* fmt = argbFormat(s);
        ob.chain = fmt ? wlr_swapchain_create(s->allocator, bw, bh, fmt) : nullptr;
        ob.cw = bw;
        ob.ch = bh;
    }
    wlr_buffer* out = ob.chain ? wlr_swapchain_acquire(ob.chain) : nullptr;
    if (!out) return;
    Camera cam = cameraFor(o);
    g->begin();
    GLuint fbo = wlr_gles2_renderer_get_buffer_fbo(s->renderer, out);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, bw, bh);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);   // premultiplied
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    static const GLfloat quad[] = {0, 0, 1, 0, 0, 1, 1, 1};
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    for (Card* c : cs) {
        const Pose& p = c->cur;
        if (p.alpha < 0.004 || p.w < 2 || p.h < 2) continue;
        // the big picture while it is big (flying), the live small one in the line
        bool big = c->hi && p.w > kThumbW * 1.6;
        wlr_buffer* buf = big ? c->hi : c->lo ? c->lo : c->hi;
        if (!buf) continue;
        wlr_texture*& tex = buf == c->hi ? c->hiTex : c->loTex;
        if (!tex) tex = wlr_texture_from_buffer(s->renderer, buf);
        if (!tex) continue;
        wlr_gles2_texture_attribs ta{};
        wlr_gles2_texture_get_attribs(tex, &ta);
        GLuint prog = ta.target == GL_TEXTURE_EXTERNAL_OES ? g->prog[1] : g->prog[0];
        if (!prog) continue;
        glUseProgram(prog);
        auto U = [prog](const char* n) { return glGetUniformLocation(prog, n); };
        double a = p.a * M_PI / 180;
        glUniform4f(U("uRect"), (float)p.x, (float)p.y, (float)p.w, (float)p.h);
        glUniform3f(U("uTurn"), (float)std::cos(a), (float)std::sin(a), (float)p.z);
        glUniform3f(U("uCam"), (float)cam.ox, (float)cam.oy, (float)cam.d);
        glUniform3f(U("uArea"), (float)area.x, (float)area.y, scale);
        glUniform2f(U("uSize"), (float)bw, (float)bh);
        glUniform1f(U("uAlpha"), (float)p.alpha);
        double radius = 10.0 * p.w / std::max(1, c->natW);
        glUniform3f(U("uBox"), (float)p.w, (float)p.h, (float)radius);
        // the shadow: softer and further down as the card grows
        double sigma = std::clamp(p.w * 0.045, 6.0, 22.0), drop = sigma * 0.6;
        glUniform1f(U("uBlur"), (float)sigma);
        glUniform1f(U("uShadow"), 0.34f);
        glUniform2f(U("uOff"), 0, (float)drop);
        glUniform2f(U("uPad"), (float)((3 * sigma) / p.w), (float)((3 * sigma) / p.h));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        // the picture, the far side a little in shadow as it turns away
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(ta.target, ta.tex);
        glTexParameteri(ta.target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(ta.target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(ta.target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(ta.target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glUniform1i(U("uTex"), 0);
        glUniform1f(U("uShadow"), 0);
        glUniform1f(U("uShade"), (float)(0.32 * std::max(0.0, std::sin(a))));
        glUniform2f(U("uOff"), 0, 0);
        glUniform2f(U("uPad"), (float)(2.0 / p.w), (float)(2.0 / p.h));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindTexture(ta.target, 0);
    }
    g->end();
    if (!ob.node) {
        ob.node = wlr_scene_buffer_create(s->lu->cardsTree, nullptr);
        ob.node->point_accepts_input = noInput;
    }
    forgetTexture(ob.node->buffer);   // back to the swapchain
    wlr_scene_buffer_set_buffer(ob.node, out);
    wlr_buffer_unlock(out);
    wlr_scene_buffer_set_dest_size(ob.node, area.width, area.height);
    wlr_scene_node_set_position(&ob.node->node, area.x, area.y);
    wlr_scene_node_set_enabled(&ob.node->node, true);
}

// without GLES2: each card its picture, flat, over where it would be
static void drawFlat(Server* s, Output* o, const std::vector<Card*>& cs) {
    Camera cam = cameraFor(o);
    for (Card* c : cs) {
        bool big = c->hi && c->cur.w > kThumbW * 1.6;
        wlr_buffer* buf = big ? c->hi : c->lo ? c->lo : c->hi;
        if (!c->flat) {
            c->flat = wlr_scene_buffer_create(s->lu->cardsTree, nullptr);
            c->flat->point_accepts_input = noInput;
        }
        if (c->flat->buffer != buf) wlr_scene_buffer_set_buffer(c->flat, buf);
        Box b = projected(c->cur, cam);
        int w = std::max(1, (int)std::lround(b.x1 - b.x0)), h = std::max(1, (int)std::lround(b.y1 - b.y0));
        wlr_scene_buffer_set_dest_size(c->flat, w, h);
        wlr_scene_node_set_position(&c->flat->node, (int)std::lround(b.x0), (int)std::lround(b.y0));
        setOpacity(c->flat, (float)c->cur.alpha);
        wlr_scene_node_set_enabled(&c->flat->node, buf && c->cur.alpha > 0.004);
        wlr_scene_node_raise_to_top(&c->flat->node);
    }
}

// the apps' names under their cards
static void drawLabels(Server* s) {
    Lineup* lu = s->lu;
    for (auto& [k, l] : lu->labels) l.used = false;
    for (Card* c : lu->cards) {
        if (c->k != 0 || c->toStage || !c->o || c->slot < 0 || c->slot >= kMaxGroups) continue;
        std::string key = keyOf(c);
        Lineup::Label& l = lu->labels[key];
        l.used = true;
        int n = 0;
        for (Card* d : lu->cards)
            if (d->o == c->o && d->group == c->group && !d->toStage) n++;
        std::string text = appLabel(c->v) + (n > 1 ? "  " + std::to_string(n) : "");
        float scale = c->o->out->scale;
        int lw = kStripW - 16, lh = 18;
        if (!l.node || l.text != text || l.scale != scale) {
            int w, h;
            wlr_buffer* b = labelBuffer(text, lw, scale, &w, &h);
            if (!l.node) {
                l.node = wlr_scene_buffer_create(lu->labelsTree, nullptr);
                l.node->point_accepts_input = noInput;
            }
            wlr_scene_buffer_set_buffer(l.node, b);
            wlr_buffer_drop(b);
            wlr_scene_buffer_set_dest_size(l.node, lw, lh);
            l.text = text;
            l.scale = scale;
        }
        Box b = projected(c->cur, cameraFor(c->o));
        wlr_scene_node_set_position(&l.node->node, (int)std::lround((b.x0 + b.x1) / 2 - lw / 2.0),
                                    (int)std::lround(b.y1 + 7));
        // only once it has (nearly) arrived in the line
        double small = std::clamp((kThumbW * 1.6 - c->cur.w) / (kThumbW * 0.5), 0.0, 1.0);
        setOpacity(l.node, (float)(c->cur.alpha * small));
        wlr_scene_node_set_enabled(&l.node->node, true);
    }
    for (auto it = lu->labels.begin(); it != lu->labels.end();) {
        if (it->second.used) {
            ++it;
            continue;
        }
        if (it->second.node) wlr_scene_node_destroy(&it->second.node->node);
        it = lu->labels.erase(it);
    }
}

// each frame: the cards move, land, are drawn
void Server::tickLineup() {
    if (!lu) return;
    if (!lu->tree) {
        lu->tree = wlr_scene_tree_create(lViews);
        wlr_scene_node_lower_to_bottom(&lu->tree->node);
        lu->cardsTree = wlr_scene_tree_create(lu->tree);
        lu->labelsTree = wlr_scene_tree_create(lu->tree);
    }
    wlr_scene_node_set_enabled(&lu->tree->node, !ov);   // Mission Control shows the windows itself
    double now = mo::now();
    bool more = false, landed = false;
    for (auto it = lu->cards.begin(); it != lu->cards.end();) {
        Card* c = *it;
        if (c->dur > 0) {
            float k = mo::clamp01((float)((now - c->t0) / c->dur));
            c->cur = lerp(c->from, c->to, kCurve(k));
            dirty(lu, c->o);
            if (k >= 1) {
                c->cur = c->to;
                c->dur = 0;
                if (!c->toStage && c->hi) {   // in the line: the small live picture from now on
                    if (c->flat) wlr_scene_buffer_set_buffer(c->flat, nullptr);
                    dropTex(c->hiTex);
                    dropBuf(c->hi);
                }
            } else {
                more = true;
            }
        }
        if (c->toStage && c->dur <= 0) {   // landed: the window itself from now on
            c->v->shelved = false;
            dirty(lu, c->o);
            freeCard(c);
            it = lu->cards.erase(it);
            landed = true;
            continue;
        }
        ++it;
    }
    if (landed) showSpace();
    CardGL* g = cardGL(this);
    for (auto& [o, ob] : lu->outs) {
        if (!ob.dirty) continue;
        ob.dirty = false;
        std::vector<Card*> cs;
        for (Card* c : lu->cards)
            if (c->o == o) cs.push_back(c);
        // back to front: the line's stacks from the back, then whatever flies (the one landing in front last)
        std::stable_sort(cs.begin(), cs.end(), [](Card* a, Card* b) {
            bool fa = a->dur > 0 || a->toStage, fb = b->dur > 0 || b->toStage;
            if (fa != fb) return !fa;
            if (fa) return !a->toStage && b->toStage;
            return a->k > b->k;
        });
        if (!g) {
            drawFlat(this, o, cs);
            continue;
        }
        if (cs.empty()) {
            if (ob.node) wlr_scene_node_set_enabled(&ob.node->node, false);
            if (ob.chain) {   // nothing in the line: its buffers go
                if (ob.node) {
                    forgetTexture(ob.node->buffer);
                    wlr_scene_buffer_set_buffer(ob.node, nullptr);
                }
                wlr_swapchain_destroy(ob.chain);
                ob.chain = nullptr;
            }
            continue;
        }
        // the strip while everything is in the line; the whole screen while something flies
        Camera cam = cameraFor(o);
        bool wide = false;
        for (Card* c : cs) wide |= !inStrip(projected(c->cur, cam), o);
        wlr_box area = o->full;
        if (!wide) area.width = std::min(o->full.width, kStripW + 60);
        drawGL(this, g, o, ob, cs, area);
    }
    drawLabels(this);
    if (more) scheduleAll(this);
    if (!lu->on && lu->cards.empty() && !lu->outs.empty()) {   // off, everything landed: nothing kept
        for (auto& [o, ob] : lu->outs) {
            if (ob.node) wlr_scene_node_destroy(&ob.node->node);
            if (ob.chain) wlr_swapchain_destroy(ob.chain);
        }
        lu->outs.clear();
    }
}

// ---------------------------------------------------------------- the pointer

// the app's card under the pointer (its key), "" if none
static std::string cardAt(Server* s, double x, double y) {
    if (!s->lineupOn() || s->ov) return "";
    // a window over the line has the pointer; the wallpaper under it does not
    wlr_surface* surf = nullptr;
    double sx, sy;
    wlr_scene_node* node = nullptr;
    Tagged* tag = tagAt(s, x, y, &surf, &sx, &sy, &node);
    if (tag && tag->kind != Kind::Layer) return "";
    if (tag) {
        auto* l = static_cast<LayerSurf*>(tag);
        if (l->ls->current.layer != ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND &&
            l->ls->current.layer != ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM)
            return "";
    }
    for (Card* c : s->lu->cards) {
        if (c->k != 0 || c->toStage || !c->o || c->slot < 0 || c->slot >= kMaxGroups) continue;
        // where it is going (a card under the pointer that leans towards it keeps it)
        Box b = projected(c->to, cameraFor(c->o));
        if (x >= b.x0 - 10 && x < b.x1 + 16 && y >= b.y0 - 14 && y < b.y1 + 26) return keyOf(c);
    }
    return "";
}

bool Server::lineupMotion() {
    if (!lu) return false;
    std::string h = cardAt(this, cursor->x, cursor->y);
    if (h != lu->hover) {
        lu->hover = h;
        // the card under the pointer turns towards it (and the one it left turns back)
        for (Card* c : lu->cards) {
            if (c->toStage || !c->o || c->slot < 0) continue;
            std::set<std::string> groups;
            for (Card* d : lu->cards)
                if (d->o == c->o && !d->toStage) groups.insert(d->group);
            bool hot = keyOf(c) == h;
            Pose p = slotPose(c->o, c->slot, (int)groups.size(), c->k, c->natW, c->natH, hot);
            if (c->dur > 0 && c->from.w > kThumbW * 1.5) c->to = p;   // still flying in: only where it lands changes
            else retarget(c, p, kHover);
            dirty(lu, c->o);
        }
        scheduleAll(this);
    }
    if (h.empty()) return false;
    setCursor("default");
    wlr_seat_pointer_clear_focus(seat);
    return true;
}

bool Server::lineupButton(bool press) {
    if (!lu) return false;
    if (press) {
        lu->pressed = cardAt(this, cursor->x, cursor->y);
        return !lu->pressed.empty();
    }
    std::string p = lu->pressed;
    lu->pressed.clear();
    if (p.empty()) return false;
    if (cardAt(this, cursor->x, cursor->y) == p) {
        for (Card* c : lu->cards)
            if (keyOf(c) == p && c->k == 0 && c->v->mapped) {
                View* v = c->v;
                lu->hover.clear();
                focusView(v);
                lineupArrange();
                break;
            }
    }
    return true;
}

} // namespace sc
