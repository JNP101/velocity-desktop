// velocity-compositor: real backdrop blur (ext-background-effect-v1).
//
// A client marks part of its surface as glass with set_blur_region. Every output frame, for
// each such surface, the compositor:
//   1. renders everything in the scene *below* the surface (wallpaper, windows, shadows, other
//      glass) into a buffer, cropped to the region plus the blur's reach;
//   2. halves it with anti-aliased down-samples and runs a separable Gaussian on the small copy;
//   3. writes the result, with vibrancy (saturation), into a buffer the size of the region and
//      shows it in a scene node placed directly under the surface.
// The client then draws only its tint, rim and content with partial alpha on top - glass you
// can see windows through, not a blurred wallpaper ("Mica").
//
// The client's own alpha is used as a mask (any pixel it paints over the region gets blur), so
// rounded panels get rounded glass without a corner radius in the protocol.
//
// wlr_scene has no custom shaders, so the blur runs in wlroots' GLES2 context between the
// scene's render passes. A backdrop is only rebuilt when something below it, or the surface
// itself, changed (a signature of the nodes below), so an idle desktop stays idle.
//
// The backdrop is right for where the window is now, and only there: a picture of the window
// (animations, the desktop slide, Mission Control, a window screenshot or a shared window) leaves it
// out (withoutBlur), so the glass shows what is really behind it, unblurred, instead of a frozen
// blur. An animation fades the live blur out as it starts (glassPicture), and the blur fades back in
// whenever it shows again (kBlurFadeIn) - at the end of an animation, a desktop switch, a restore.
#include "server.h"
#include "ext-background-effect-v1-protocol.h"
#include "../sphere/motion.h"
#include <unordered_map>
#include <unordered_set>
#include <filesystem>
#include <fstream>

namespace sc {

struct Level { unsigned tex = 0, fbo = 0; int w = 0, h = 0; };

struct BlurSurf {
    Server* s = nullptr;
    wlr_surface* surf = nullptr;
    wl_resource* res = nullptr;
    pixman_region32_t pending, current;
    bool pendingSet = false;
    Hook commit, destroy, nodeDestroy, surfNodeDestroy;
    wlr_scene_buffer* node = nullptr;       // the blurred backdrop, right under the surface
    wlr_scene_buffer* surfNode = nullptr;   // the surface's own buffer node
    wlr_swapchain* chain = nullptr;
    int chainW = 0, chainH = 0;
    wlr_buffer* cap = nullptr;              // capture of what is below
    wlr_texture* capTex = nullptr;
    int capW = 0, capH = 0;
    // its own scratch: the down-samples and a Gaussian temp. (Shared between glass surfaces of
    // different sizes they were reallocated for each one, every frame: a GPU sync on NVIDIA.)
    std::vector<Level> levels;
    uint64_t sig = 0;
    bool hidden = true;         // not shown last frame: the blur fades in when it shows again
    bool shown = false;         // shown this frame
    double fadeFrom = 0;        // when it started to

    BlurSurf() {
        pixman_region32_init(&pending);
        pixman_region32_init(&current);
    }
    ~BlurSurf();
    void dropNode();
};

// the backdrop nodes, so pictures of a window can leave them out
static std::unordered_set<wlr_scene_node*> gBlurNodes;

bool isBlurNode(wlr_scene_node* n) { return gBlurNodes.count(n) != 0; }

void withoutBlur(std::vector<SceneItem>& items, std::vector<SceneItem>* glass) {
    if (gBlurNodes.empty()) return;
    std::vector<SceneItem> keep;
    keep.reserve(items.size());
    for (const SceneItem& it : items) {
        if (!gBlurNodes.count(it.n)) keep.push_back(it);
        else if (glass && it.n->enabled) glass->push_back(it);   // (one hidden on its own: not shown)
    }
    items.swap(keep);
}

void BlurSurf::dropNode() {
    if (node) {
        gBlurNodes.erase(&node->node);
        nodeDestroy.off();
        wlr_scene_node_destroy(&node->node);
        node = nullptr;
    }
}

// the blur fading in as it shows again (seconds; slowed with the animations)
constexpr double kBlurFadeIn = 0.22;
static bool gBlurFading = false;   // a frame more, please

static void showBlur(BlurSurf* b) {
    double now = sphere::motion::now();
    b->shown = true;
    if (b->hidden) {
        b->hidden = false;
        b->fadeFrom = sphere::motion::reduceMotion() ? -1e9 : now;
    }
    double k = (now - b->fadeFrom) / (kBlurFadeIn * sphere::motion::slow());
    float a = k >= 1 ? 1.f : sphere::motion::easeOut((float)std::max(0.0, k));
    if (a < 1) gBlurFading = true;
    if (b->node->opacity != a) wlr_scene_buffer_set_opacity(b->node, a);
    wlr_scene_node_set_enabled(&b->node->node, true);
}

// ---------------------------------------------------------------------------- GL


struct BlurGL {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    GLuint down[2] = {0, 0};      // sampler2D / samplerExternalOES source
    GLuint gauss = 0;
    GLuint fin[2] = {0, 0};       // mask from a sampler2D / samplerExternalOES surface texture
    bool ok = false;
    // GPU time of a frame's blur, read back a frame or more later (GL_EXT_disjoint_timer_query), so
    // timing never waits for the GPU; without the extension, glFinish now and then
    PFNGLGENQUERIESEXTPROC genQueries = nullptr;
    PFNGLBEGINQUERYEXTPROC beginQuery = nullptr;
    PFNGLENDQUERYEXTPROC endQuery = nullptr;
    PFNGLGETQUERYOBJECTUIVEXTPROC queryU = nullptr;
    PFNGLGETQUERYOBJECTUI64VEXTPROC queryU64 = nullptr;
    GLuint query = 0;
    bool queryPending = false;
    float queryCpuMs = 0;         // what the CPU spent on that frame's blur
    bool timer() const { return query != 0; }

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
        glBindTexture(GL_TEXTURE_2D, 0);
        glUseProgram(0);
        glDisable(GL_SCISSOR_TEST);
        glDisableVertexAttribArray(0);
        glFlush();
        if (prevCtx != EGL_NO_CONTEXT) eglMakeCurrent(prevDpy, prevDraw, prevRead, prevCtx);
        else eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
};

static const char* kVs = R"(
attribute vec2 aPos;
varying vec2 vUv;
void main() { vUv = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }
)";

// down-sample to half the size: 13 taps (each a bilinear 2x2 average) spread over 6x6 source texels,
// weighted like a small Gaussian - it anti-aliases, so thin lines and fine stripes don't turn into
// blocks or shimmer as the window moves. (A 2x2 average - the old 5 taps a half texel out, which all
// land on texel centres - lets them through.) uTexel: one source texel; 0 copies.
static const char* kDown = R"(
uniform SAMPLER uTex;
uniform vec2 uTexel;
varying vec2 vUv;
vec4 at(float x, float y) { return texture2D(uTex, vUv + uTexel * vec2(x, y)); }
void main() {
    vec4 s = at(0.0, 0.0) * 0.125;
    s += (at(-1.0, -1.0) + at(1.0, -1.0) + at(-1.0, 1.0) + at(1.0, 1.0)) * 0.125;
    s += (at(0.0, -2.0) + at(-2.0, 0.0) + at(2.0, 0.0) + at(0.0, 2.0)) * 0.0625;
    s += (at(-2.0, -2.0) + at(2.0, -2.0) + at(-2.0, 2.0) + at(2.0, 2.0)) * 0.03125;
    gl_FragColor = s;
}
)";

// one direction of a Gaussian, sigma in texels, linear-sampled pairs
static const char* kGauss = R"(
uniform sampler2D uTex;
uniform vec2 uStep;
uniform float uSigma;
varying vec2 vUv;
void main() {
    vec4 acc = texture2D(uTex, vUv);
    float tot = 1.0;
    float k = -0.5 / (uSigma * uSigma);
    for (int j = 0; j < 24; j++) {
        float a = float(2 * j + 1), b = a + 1.0;
        if (a > 3.0 * uSigma) break;
        float wa = exp(a * a * k), wb = exp(b * b * k), w = wa + wb;
        float o = (a * wa + b * wb) / w;
        acc += (texture2D(uTex, vUv + uStep * o) + texture2D(uTex, vUv - uStep * o)) * w;
        tot += 2.0 * w;
    }
    gl_FragColor = acc / tot;
}
)";

// region-sized output: vibrancy, the client's alpha as mask, dither. The small blurred copy is
// read with a cubic B-spline (4 bilinear taps) rather than bilinear: magnified 4-16x, bilinear
// shows its grid as diamonds and creases in smooth light; the B-spline is smooth to the 2nd derivative.
static const char* kFinal = R"(
uniform sampler2D uBlur;
uniform vec2 uBlurSize;  // texels
uniform SAMPLER uMask;
uniform float uHasMask;
uniform vec4 uMap;      // blur uv  = vUv * zw + xy
uniform vec4 uMaskMap;  // mask uv  = vUv * zw + xy
uniform float uSat;
varying vec2 vUv;
float hash(vec2 p) { return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453); }
vec4 bspline(float t) {
    vec4 n = vec4(1.0, 2.0, 3.0, 4.0) - t;
    vec4 s = n * n * n;
    float x = s.x, y = s.y - 4.0 * s.x, z = s.z - 4.0 * s.y + 6.0 * s.x;
    return vec4(x, y, z, 6.0 - x - y - z) / 6.0;
}
vec3 smoothSample(vec2 uv) {
    vec2 p = uv * uBlurSize - 0.5;
    vec2 f = fract(p);
    p -= f;
    vec4 wx = bspline(f.x), wy = bspline(f.y);
    vec4 c = p.xxyy + vec2(-0.5, 1.5).xyxy;
    vec4 s = vec4(wx.xz + wx.yw, wy.xz + wy.yw);
    vec4 o = (c + vec4(wx.yw, wy.yw) / s) / uBlurSize.xxyy;
    vec3 a = texture2D(uBlur, o.xz).rgb, b = texture2D(uBlur, o.yz).rgb;
    vec3 d = texture2D(uBlur, o.xw).rgb, e = texture2D(uBlur, o.yw).rgb;
    float sx = s.x / (s.x + s.y), sy = s.z / (s.z + s.w);
    return mix(mix(e, d, sx), mix(b, a, sx), sy);
}
void main() {
    vec3 c = smoothSample(vUv * uMap.zw + uMap.xy);
    float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
    c = clamp(mix(vec3(l), c, uSat), 0.0, 1.0);
    // triangular dither, one step either way: no bands in the slow gradients a blur makes
    vec2 q = floor(gl_FragCoord.xy);
    c += (hash(q) + hash(q + 17.31) - 1.0) / 255.0;
    float m = 1.0;
    if (uHasMask > 0.5) m = clamp(texture2D(uMask, vUv * uMaskMap.zw + uMaskMap.xy).a * 48.0, 0.0, 1.0);
    gl_FragColor = vec4(clamp(c, 0.0, 1.0) * m, m);
}
)";

static GLuint compile(GLenum type, const std::string& src) {
    GLuint sh = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(sh, 1, &p, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(sh, sizeof log, nullptr, log);
        fprintf(stderr, "[compositor] blur shader: %s\n", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static GLuint program(const char* fs, bool external) {
    std::string head = external
        ? "#extension GL_OES_EGL_image_external : require\nprecision highp float;\n#define SAMPLER samplerExternalOES\n"
                                : "precision highp float;\n#define SAMPLER sampler2D\n";
    GLuint v = compile(GL_VERTEX_SHADER, kVs), f = compile(GL_FRAGMENT_SHADER, head + fs);
    if (!v || !f) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "aPos");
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

static void quad() {
    static const GLfloat v[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void ensureLevel(Level& l, int w, int h) {
    if (l.tex && l.w == w && l.h == h) return;
    if (!l.tex) {
        glGenTextures(1, &l.tex);
        glGenFramebuffers(1, &l.fbo);
    }
    glBindTexture(GL_TEXTURE_2D, l.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_FRAMEBUFFER, l.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, l.tex, 0);
    l.w = w;
    l.h = h;
}

// A buffer size for a region whose size can change every frame (a window growing in, the Dock's
// magnification): reallocating GPU buffers every frame stalls drivers, NVIDIA's most of all (a new
// GBM buffer, its EGLImage and FBO each time). Keep what there is while it is big enough and not much
// too big; otherwise round up, with room to grow.
static int bucket(int need, int have) {
    if (have >= need && have <= need + need / 4 + 64) return have;
    return std::max(1, (need + need / 8 + 63) / 64 * 64);
}

static void sampling(GLenum target, GLuint tex) {
    glBindTexture(target, tex);
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

// ---------------------------------------------------------------------------- protocol

// The GPU buffers of glass that went away, for the next glass of about the same size: a menu or a
// popover is a new surface each time it opens, and allocating its buffers again held up its first
// frame (NVIDIA most of all). The few most recent are kept.
namespace {
struct BlurSpare {
    wlr_buffer* cap = nullptr;
    wlr_texture* capTex = nullptr;
    int capW = 0, capH = 0;
    wlr_swapchain* chain = nullptr;
    int chainW = 0, chainH = 0;
    std::vector<Level> levels;
};
std::list<BlurSpare> blurSpares;   // most recent first
constexpr size_t kMaxSpares = 4;

void freeBlurResources(Server* s, wlr_buffer* cap, wlr_texture* capTex, wlr_swapchain* chain,
                       std::vector<Level>& levels) {
    if (capTex) wlr_texture_destroy(capTex);
    if (cap) wlr_buffer_drop(cap);
    if (chain) wlr_swapchain_destroy(chain);
    if (!levels.empty() && s->blurGL) {
        s->blurGL->begin();
        for (Level& l : levels) {
            if (l.fbo) glDeleteFramebuffers(1, &l.fbo);
            if (l.tex) glDeleteTextures(1, &l.tex);
        }
        s->blurGL->end();
    }
    levels.clear();
}

void dropBlurSpares(Server* s, size_t keep) {
    while (blurSpares.size() > keep) {
        BlurSpare& sp = blurSpares.back();
        freeBlurResources(s, sp.cap, sp.capTex, sp.chain, sp.levels);
        blurSpares.pop_back();
    }
}

// a spare whose buffers fit a capture of capW x capH and an output of outW x outH (as bucket() would
// keep them), moved into b
void adoptBlurSpare(BlurSurf* b, int capW, int capH, int outW, int outH) {
    for (auto it = blurSpares.begin(); it != blurSpares.end(); ++it) {
        if (bucket(capW, it->capW) != it->capW || bucket(capH, it->capH) != it->capH ||
            bucket(outW, it->chainW) != it->chainW ||
            bucket(outH, it->chainH) != it->chainH)
            continue;
        b->cap = it->cap;
        b->capTex = it->capTex;
        b->capW = it->capW;
        b->capH = it->capH;
        b->chain = it->chain;
        b->chainW = it->chainW;
        b->chainH = it->chainH;
        b->levels = std::move(it->levels);
        blurSpares.erase(it);
        return;
    }
}
} // namespace

BlurSurf::~BlurSurf() {
    s->blurs.remove(this);
    commit.off();
    destroy.off();
    surfNodeDestroy.off();
    dropNode();
    if ((cap || chain) && s->blurGL && !s->lite) {
        BlurSpare sp;
        sp.cap = cap;
        sp.capTex = capTex;
        sp.capW = capW;
        sp.capH = capH;
        sp.chain = chain;
        sp.chainW = chainW;
        sp.chainH = chainH;
        sp.levels = std::move(levels);
        blurSpares.push_front(std::move(sp));
        dropBlurSpares(s, kMaxSpares);
    } else {
        freeBlurResources(s, cap, capTex, chain, levels);
    }
    pixman_region32_fini(&pending);
    pixman_region32_fini(&current);
    if (res) wl_resource_set_user_data(res, nullptr);
}

static void scheduleAll(Server* s) {
    for (Output* o : s->outputs) wlr_output_schedule_frame(o->out);
}

static void effectDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

static void effectSetRegion(wl_client*, wl_resource* r, wl_resource* region) {
    auto* b = static_cast<BlurSurf*>(wl_resource_get_user_data(r));
    if (!b) {
        wl_resource_post_error(r, EXT_BACKGROUND_EFFECT_SURFACE_V1_ERROR_SURFACE_DESTROYED, "surface destroyed");
        return;
    }
    pixman_region32_clear(&b->pending);
    if (region) pixman_region32_copy(&b->pending, wlr_region_from_resource(region));
    b->pendingSet = true;
}

static const struct ext_background_effect_surface_v1_interface kEffectImpl = {effectDestroy, effectSetRegion};

static void effectResourceDestroy(wl_resource* r) {
    if (auto* b = static_cast<BlurSurf*>(wl_resource_get_user_data(r))) {
        b->res = nullptr;
        Server* s = b->s;
        delete b;
        scheduleAll(s);
    }
}

static void mgrDestroy(wl_client*, wl_resource* r) { wl_resource_destroy(r); }

static void mgrGet(wl_client* c, wl_resource* r, uint32_t id, wl_resource* surface) {
    auto* s = static_cast<Server*>(wl_resource_get_user_data(r));
    wlr_surface* surf = wlr_surface_from_resource(surface);
    for (BlurSurf* b : s->blurs)
        if (b->surf == surf) {
            wl_resource_post_error(r, EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS,
                                   "surface already has a background effect");
            return;
        }
    wl_resource* res = wl_resource_create(c, &ext_background_effect_surface_v1_interface, wl_resource_get_version(r),
                                          id);
    if (!res) {
        wl_client_post_no_memory(c);
        return;
    }
    auto* b = new BlurSurf;
    b->s = s;
    b->surf = surf;
    b->res = res;
    wl_resource_set_implementation(res, &kEffectImpl, b, effectResourceDestroy);
    b->commit.on(&surf->events.commit, [b](void*) {
        if (!b->pendingSet) return;
        b->pendingSet = false;
        pixman_region32_copy(&b->current, &b->pending);
        b->sig = 0;
    });
    b->destroy.on(&surf->events.destroy, [b](void*) {
        Server* s = b->s;
        delete b;   // the protocol object stays, inert
        scheduleAll(s);
    });
    s->blurs.push_back(b);
}

static const struct ext_background_effect_manager_v1_interface kMgrImpl = {mgrDestroy, mgrGet};

static void mgrResourceDestroy(wl_resource* r) {
    auto* s = static_cast<Server*>(wl_resource_get_user_data(r));
    s->blurManagers.erase(std::remove(s->blurManagers.begin(), s->blurManagers.end(), r), s->blurManagers.end());
}

static void mgrBind(wl_client* c, void* data, uint32_t version, uint32_t id) {
    wl_resource* r = wl_resource_create(c, &ext_background_effect_manager_v1_interface, (int)version, id);
    if (!r) {
        wl_client_post_no_memory(c);
        return;
    }
    auto* s = static_cast<Server*>(data);
    wl_resource_set_implementation(r, &kMgrImpl, data, mgrResourceDestroy);
    s->blurManagers.push_back(r);
    // lite graphics: the global is there, with nothing on offer (clients read that as "draw flat")
    ext_background_effect_manager_v1_send_capabilities(r,
                                                       s->lite || !s->blurGL ? 0
                                                       : EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR);
}

void Server::setBlurScale(float k) {
    if (blurBaseSigma < 0) blurBaseSigma = blurSigma;
    if (blurBaseSigma <= 0) return;   // turned off by hand
    float want = blurBaseSigma * std::clamp(k, 0.2f, 2.f);
    if (want == blurSigma) return;
    blurSigma = want;
    for (BlurSurf* b : blurs) b->sig = 0;   // every backdrop again
    for (Output* o : outputs) wlr_output_schedule_frame(o->out);
}

void Server::setupBlur() {
    if (const char* e = getenv("VELOCITY_BLUR_SIGMA")) blurSigma = std::max(0.f, (float)atof(e));
    if (const char* e = getenv("VELOCITY_BLUR_SATURATION")) blurSaturation = (float)atof(e);
    if (blurSigma <= 0) {   // turned off by hand: no global, clients blur on their own as on other compositors
        fprintf(stderr, "[compositor] backdrop blur: off (VELOCITY_BLUR_SIGMA=0)\n");
        return;
    }
    // the global is there in lite graphics too, advertising nothing: clients draw flat panels instead of
    // their own blur (and draw glass again when it offers blur later: System Settings' Full)
    wl_global_create(dpy, &ext_background_effect_manager_v1_interface, 1, this, mgrBind);
    if (lite || !wlr_renderer_is_gles2(renderer)) {
        fprintf(stderr, "[compositor] backdrop blur: off (lite graphics)\n");
        return;
    }
    if (initBlurGL())
        fprintf(stderr, "[compositor] backdrop blur: sigma %.0f, saturation %.2f\n", blurSigma, blurSaturation);
}

// the blur's shaders and timer query, on wlroots' GLES2 context (at start, or when Full is chosen later)
bool Server::initBlurGL() {
    if (blurGL) return true;
    if (blurSigma <= 0 || !wlr_renderer_is_gles2(renderer)) return false;
    auto* g = new BlurGL;
    wlr_egl* egl = wlr_gles2_renderer_get_egl(renderer);
    g->dpy = wlr_egl_get_display(egl);
    g->ctx = wlr_egl_get_context(egl);
    g->begin();
    bool ext = wlr_gles2_renderer_check_ext(renderer, "GL_OES_EGL_image_external");
    g->down[0] = program(kDown, false);
    g->down[1] = ext ? program(kDown, true) : 0;
    g->gauss = program(kGauss, false);
    g->fin[0] = program(kFinal, false);
    g->fin[1] = ext ? program(kFinal, true) : 0;
    g->ok = g->down[0] && g->gauss && g->fin[0];
    if (wlr_gles2_renderer_check_ext(renderer, "GL_EXT_disjoint_timer_query")) {
        g->genQueries = (PFNGLGENQUERIESEXTPROC)eglGetProcAddress("glGenQueriesEXT");
        g->beginQuery = (PFNGLBEGINQUERYEXTPROC)eglGetProcAddress("glBeginQueryEXT");
        g->endQuery = (PFNGLENDQUERYEXTPROC)eglGetProcAddress("glEndQueryEXT");
        g->queryU = (PFNGLGETQUERYOBJECTUIVEXTPROC)eglGetProcAddress("glGetQueryObjectuivEXT");
        g->queryU64 = (PFNGLGETQUERYOBJECTUI64VEXTPROC)eglGetProcAddress("glGetQueryObjectui64vEXT");
        if (g->genQueries && g->beginQuery && g->endQuery && g->queryU && g->queryU64) g->genQueries(1, &g->query);
    }
    g->end();
    if (!g->ok) {
        fprintf(stderr, "[compositor] backdrop blur: shaders failed, off\n");
        delete g;
        return false;
    }
    blurGL = g;
    return true;
}

// Down-sample src (w x h) with kDown until the blur left to do is 2.5-5 texels, then a separable
// Gaussian; the blurred copy is a level of `levels` (returned; w, h: its size). sigmaPx is in src
// texels. The down-samples and the B-spline the final pass reads with blur a little themselves:
// the Gaussian does only the rest, so the strength is the same however many halvings it took.
static const Level& blurLevels(BlurGL* g, std::vector<Level>& levels, GLenum srcTarget, GLuint srcTex, int& w, int& h,
                               float sigmaPx) {
    int downs = 0;
    float sig = sigmaPx;
    while (sig > 2.5f && downs < 5 && w >> (downs + 1) >= 4 && h >> (downs + 1) >= 4) {
        sig /= 2;
        downs++;
    }
    if (levels.size() < (size_t)downs + 2) levels.resize(downs + 2);
    for (int i = 0; i < downs; i++) {
        int nw = std::max(1, (w + 1) / 2), nh = std::max(1, (h + 1) / 2);
        Level& L = levels[i];
        ensureLevel(L, nw, nh);
        GLuint prog = g->down[srcTarget == GL_TEXTURE_EXTERNAL_OES ? 1 : 0];
        if (!prog) {
            downs = i;
            break;
        }
        glUseProgram(prog);
        sampling(srcTarget, srcTex);
        glUniform1i(glGetUniformLocation(prog, "uTex"), 0);
        glUniform2f(glGetUniformLocation(prog, "uTexel"), 1.f / w, 1.f / h);
        glBindFramebuffer(GL_FRAMEBUFFER, L.fbo);
        glViewport(0, 0, nw, nh);
        quad();
        srcTarget = GL_TEXTURE_2D;
        srcTex = L.tex;
        w = nw;
        h = nh;
    }
    sig = sigmaPx / float(1 << downs);
    if (srcTarget != GL_TEXTURE_2D) {
        // no down-sample happened and the source is an external texture: copy it once
        Level& L = levels[downs];
        ensureLevel(L, w, h);
        if (g->down[1]) {
            glUseProgram(g->down[1]);
            sampling(srcTarget, srcTex);
            glUniform1i(glGetUniformLocation(g->down[1], "uTex"), 0);
            glUniform2f(glGetUniformLocation(g->down[1], "uTexel"), 0.f, 0.f);
            glBindFramebuffer(GL_FRAMEBUFFER, L.fbo);
            glViewport(0, 0, w, h);
            quad();
        }
        srcTarget = GL_TEXTURE_2D;
        srcTex = L.tex;
    }
    // what is blurred already, in texels of this level: each kDown ~1.75 of its source texels^2
    // (summed over the halvings, ~0.58 of these), the final B-spline 1/3
    float have = (downs ? 1.75f / 3.f * (1.f - std::pow(0.25f, (float)downs)) : 0.f) + 1.f / 3.f;
    float gs = std::sqrt(std::max(0.25f, sig * sig - have));
    // separable Gaussian: src -> tmp (horizontal) -> a level of our own (vertical)
    Level& tmp = levels[downs + 1];
    Level& dst = levels[downs];
    ensureLevel(tmp, w, h);
    ensureLevel(dst, w, h);
    glUseProgram(g->gauss);
    glUniform1i(glGetUniformLocation(g->gauss, "uTex"), 0);
    glUniform1f(glGetUniformLocation(g->gauss, "uSigma"), gs);
    sampling(GL_TEXTURE_2D, srcTex);
    glUniform2f(glGetUniformLocation(g->gauss, "uStep"), 1.f / w, 0.f);
    glBindFramebuffer(GL_FRAMEBUFFER, tmp.fbo);
    glViewport(0, 0, w, h);
    quad();
    sampling(GL_TEXTURE_2D, tmp.tex);
    glUniform2f(glGetUniformLocation(g->gauss, "uStep"), 0.f, 1.f / h);
    glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
    quad();
    return dst;
}

wlr_buffer* Server::blurredCopy(wlr_buffer* src, int w, int h, float sigma, float saturation) {
    if (!blurGL || lite || !src) return nullptr;
    BlurGL* g = blurGL;
    const wlr_drm_format* fmt = argbFormat(this);
    wlr_buffer* out = fmt ? wlr_allocator_create_buffer(allocator, w, h, fmt) : nullptr;
    wlr_texture* tex = out ? wlr_texture_from_buffer(renderer, src) : nullptr;
    if (!tex) {
        if (out) wlr_buffer_drop(out);
        return nullptr;
    }
    wlr_gles2_texture_attribs a{};
    wlr_gles2_texture_get_attribs(tex, &a);
    std::vector<Level> levels;
    g->begin();
    GLuint outFbo = wlr_gles2_renderer_get_buffer_fbo(renderer, out);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glActiveTexture(GL_TEXTURE0);
    int lw = w, lh = h;
    const Level& dst = blurLevels(g, levels, a.target, a.tex, lw, lh, sigma);
    GLuint fin = g->fin[0];
    glBindFramebuffer(GL_FRAMEBUFFER, outFbo);
    glViewport(0, 0, w, h);
    glUseProgram(fin);
    sampling(GL_TEXTURE_2D, dst.tex);
    glUniform1i(glGetUniformLocation(fin, "uBlur"), 0);
    glUniform2f(glGetUniformLocation(fin, "uBlurSize"), (float)dst.w, (float)dst.h);
    glUniform1i(glGetUniformLocation(fin, "uMask"), 1);
    glUniform1f(glGetUniformLocation(fin, "uHasMask"), 0.f);
    glUniform4f(glGetUniformLocation(fin, "uMap"), 0.f, 0.f, 1.f, 1.f);
    glUniform4f(glGetUniformLocation(fin, "uMaskMap"), 0.f, 0.f, 1.f, 1.f);
    glUniform1f(glGetUniformLocation(fin, "uSat"), saturation);
    quad();
    for (Level& l : levels) {
        if (l.fbo) glDeleteFramebuffers(1, &l.fbo);
        if (l.tex) glDeleteTextures(1, &l.tex);
    }
    g->end();
    wlr_texture_destroy(tex);
    return out;
}

// ---------------------------------------------------------------------------- per frame

// Everything drawn before `stop`, bottom to top, with layout coordinates.
bool sceneWalk(wlr_scene_node* n, int ox, int oy, wlr_scene_node* stop, std::vector<SceneItem>& out,
               bool rootEvenIfHidden) {
    if (n == stop) return false;
    if (!n->enabled && !rootEvenIfHidden) return true;
    int x = ox + n->x, y = oy + n->y;
    if (n->type == WLR_SCENE_NODE_TREE) {
        wlr_scene_tree* t = wlr_scene_tree_from_node(n);
        wlr_scene_node* c;
        wl_list_for_each(c, &t->children, link) {
            if (!sceneWalk(c, x, y, stop, out, false)) return false;
        }
    } else if (n->type == WLR_SCENE_NODE_RECT) {
        wlr_scene_rect* r = wlr_scene_rect_from_node(n);
        out.push_back({n, x, y, r->width, r->height});
    } else if (n->type == WLR_SCENE_NODE_BUFFER) {
        wlr_scene_buffer* b = wlr_scene_buffer_from_node(n);
        // wlroots lets go of a non-client buffer once its texture is uploaded (our titlebars,
        // shadows): the texture is what there is to draw then
        if (!b->buffer && !b->WLR_PRIVATE.texture) return true;
        int w = b->dst_width > 0 ? b->dst_width : b->WLR_PRIVATE.buffer_width;
        int h = b->dst_height > 0 ? b->dst_height : b->WLR_PRIVATE.buffer_height;
        out.push_back({n, x, y, w, h});
    }
    return true;
}

// Textures for GPU (dmabuf) buffers the scene has none for (animation snapshots, other blurs' output),
// kept while they are in use: importing one (an EGLImage) every frame is slow on NVIDIA. The texture
// shows the buffer's memory, so it stays right when the buffer is drawn into again.
// Such a texture holds a lock on its buffer (wlroots' GLES2 dmabuf import), so it must not outlive its
// use: a locked buffer never goes back to its swapchain, and a dropped one never goes. Kept "until the
// buffer is destroyed" (which the lock prevents), the blur and animation swapchains ran out of buffers
// a few frames in ("No free output buffer slot") and blur and animations stopped drawing.
namespace {
struct CachedTex {
    wlr_buffer* buf;
    wlr_texture* tex;
    double usedAt;
    wl_listener destroy;
};
std::unordered_map<wlr_buffer*, CachedTex*> texCache;
double texNow() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}
void freeCached(CachedTex* c) {   // the listener and the entry first: the unlock may destroy the buffer
    wl_list_remove(&c->destroy.link);
    texCache.erase(c->buf);
    wlr_texture* tex = c->tex;
    delete c;
    wlr_texture_destroy(tex);
}
void cachedTexGone(wl_listener* l, void*) {
    CachedTex* c = wl_container_of(l, c, destroy);
    freeCached(c);
}
wlr_texture* cachedTexture(wlr_renderer* r, wlr_buffer* buf) {
    if (auto it = texCache.find(buf); it != texCache.end()) {
        it->second->usedAt = texNow();
        return it->second->tex;
    }
    wlr_texture* tex = wlr_texture_from_buffer(r, buf);
    if (!tex) return nullptr;
    auto* c = new CachedTex{buf, tex, texNow(), {}};
    c->destroy.notify = cachedTexGone;
    wl_signal_add(&buf->events.destroy, &c->destroy);
    texCache[buf] = c;
    return tex;
}
// textures not drawn for a moment go (an animation uses its snapshots every frame)
void sweepCachedTextures() {
    double t = texNow();
    std::vector<CachedTex*> old;
    for (auto& [b, c] : texCache)
        if (t - c->usedAt > 0.25) old.push_back(c);
    for (CachedTex* c : old) freeCached(c);
}
} // namespace

void forgetTexture(wlr_buffer* buf) {
    if (!buf) return;
    if (auto it = texCache.find(buf); it != texCache.end()) freeCached(it->second);
}

// Draws scene items into a render pass: layout (x, y) lands at ((x - ox) * kx, (y - oy) * ky).
void sceneRender(Server* s, wlr_render_pass* pass, const std::vector<SceneItem>& items, int ox, int oy, float kx,
                 float ky) {
    std::vector<wlr_texture*> temp;
    for (const SceneItem& it : items) {
        int x0 = (int)std::floor((it.x - ox) * kx), y0 = (int)std::floor((it.y - oy) * ky);
        int x1 = (int)std::ceil((it.x + it.w - ox) * kx), y1 = (int)std::ceil((it.y + it.h - oy) * ky);
        wlr_box dst{x0, y0, x1 - x0, y1 - y0};
        if (dst.width <= 0 || dst.height <= 0) continue;
        if (it.n->type == WLR_SCENE_NODE_RECT) {
            wlr_scene_rect* r = wlr_scene_rect_from_node(it.n);
            wlr_render_rect_options ro{};
            ro.box = dst;
            ro.color = {r->color[0], r->color[1], r->color[2], r->color[3]};
            ro.blend_mode = r->color[3] < 1 ? WLR_RENDER_BLEND_MODE_PREMULTIPLIED : WLR_RENDER_BLEND_MODE_NONE;
            wlr_render_pass_add_rect(pass, &ro);
            continue;
        }
        wlr_scene_buffer* sb = wlr_scene_buffer_from_node(it.n);
        wlr_texture* tex = sb->WLR_PRIVATE.texture;
        if (!tex) {
            // client buffers keep their texture on the wlr_client_buffer (alive while the node holds it,
            // even after the surface dropped it: a window being unmapped)
            if (wlr_client_buffer* cb = wlr_client_buffer_get(sb->buffer)) tex = cb->texture;
        }
        if (!tex) {
            if (wlr_scene_surface* ss = wlr_scene_surface_try_from_buffer(sb))
                tex = wlr_surface_get_texture(ss->surface);
        }
        if (!tex) {
            wlr_dmabuf_attributes dmabuf;
            if (wlr_buffer_get_dmabuf(sb->buffer, &dmabuf)) {
                tex = cachedTexture(s->renderer, sb->buffer);
            } else {
                tex = wlr_texture_from_buffer(s->renderer, sb->buffer);   // (a copy: made again each time)
                if (tex) temp.push_back(tex);
            }
            if (!tex) continue;
        }
        wlr_render_texture_options to{};
        to.texture = tex;
        to.src_box = sb->src_box;
        to.dst_box = dst;
        float alpha = sb->opacity;
        to.alpha = &alpha;
        to.transform = wlr_output_transform_invert(sb->transform);
        to.filter_mode = WLR_SCALE_FILTER_BILINEAR;
        to.blend_mode = WLR_RENDER_BLEND_MODE_PREMULTIPLIED;
        // explicit sync: the GPU waits until the client's rendering into it is done
        to.wait_timeline = sb->WLR_PRIVATE.wait_timeline;
        to.wait_point = sb->WLR_PRIVATE.wait_point;
        wlr_render_pass_add_texture(pass, &to);
    }
    // the pass has to be submitted before these go: callers submit right after
    s->tempTextures.insert(s->tempTextures.end(), temp.begin(), temp.end());
}

void dropTempTextures(Server* s) {
    for (wlr_texture* t : s->tempTextures) wlr_texture_destroy(t);
    s->tempTextures.clear();
    sweepCachedTextures();
}

const wlr_drm_format* argbFormat(Server* s) {
    return wlr_drm_format_set_get(s->renderer->WLR_PRIVATE.impl->get_render_formats(s->renderer), DRM_FORMAT_ARGB8888);
}

namespace {

wlr_scene_buffer* findSurfaceNode(wlr_scene_node* n, wlr_surface* surf) {
    if (n->type == WLR_SCENE_NODE_TREE) {
        wlr_scene_node* c;
        wl_list_for_each(c, &wlr_scene_tree_from_node(n)->children, link) {
            if (wlr_scene_buffer* b = findSurfaceNode(c, surf)) return b;
        }
    } else if (n->type == WLR_SCENE_NODE_BUFFER) {
        wlr_scene_buffer* b = wlr_scene_buffer_from_node(n);
        wlr_scene_surface* ss = wlr_scene_surface_try_from_buffer(b);
        if (ss && ss->surface == surf) return b;
    }
    return nullptr;
}

struct Hash {
    uint64_t h = 1469598103934665603ull;
    template <class T> void add(const T& v) {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(&v);
        for (size_t i = 0; i < sizeof(T); i++) h = (h ^ p[i]) * 1099511628211ull;
    }
};

bool noInput(wlr_scene_buffer*, double*, double*) { return false; }

bool intersects(const wlr_box& a, int x, int y, int w, int h) {
    return x < a.x + a.width && y < a.y + a.height && x + w > a.x && y + h > a.y;
}

} // namespace

// true when it drew a new backdrop (GPU work this frame)
static bool updateOne(Server* s, BlurSurf* b) {
    BlurGL* g = s->blurGL;
    if (!pixman_region32_not_empty(&b->current) || !b->surf->mapped) {
        if (b->node) wlr_scene_node_set_enabled(&b->node->node, false);
        return false;
    }
    if (!b->surfNode) {
        b->surfNode = findSurfaceNode(&s->scene->tree.node, b->surf);
        if (!b->surfNode) return false;
        b->surfNodeDestroy.on(&b->surfNode->node.events.destroy, [b](void*) {
            b->surfNodeDestroy.off();
            b->surfNode = nullptr;
            b->dropNode();
        });
    }
    int sx, sy;
    if (!wlr_scene_node_coords(&b->surfNode->node, &sx, &sy)) return false;   // hidden: the node goes with it
    if (!b->node) {
        b->node = wlr_scene_buffer_create(b->surfNode->node.parent, nullptr);
        b->node->point_accepts_input = noInput;
        wlr_scene_node_place_below(&b->node->node, &b->surfNode->node);
        gBlurNodes.insert(&b->node->node);
        b->nodeDestroy.on(&b->node->node.events.destroy, [b](void*) {
            gBlurNodes.erase(&b->node->node);
            b->nodeDestroy.off();
            b->node = nullptr;
        });
        b->sig = 0;
    }

    // region extents on the surface, in surface coordinates
    int surfW = b->surf->current.width, surfH = b->surf->current.height;
    pixman_box32_t* e = pixman_region32_extents(&b->current);
    wlr_box E{std::max(0, e->x1), std::max(0, e->y1), 0, 0};
    E.width = std::min(e->x2, surfW) - E.x;
    E.height = std::min(e->y2, surfH) - E.y;
    if (E.width <= 0 || E.height <= 0) {
        wlr_scene_node_set_enabled(&b->node->node, false);
        return false;
    }
    float scale = b->surfNode->primary_output ? b->surfNode->primary_output->output->scale : 1.f;
    // what the blur reads: the region plus 3 sigma, inside the screens
    int reach = (int)std::ceil(s->blurSigma * 3);
    wlr_box screen;
    wlr_output_layout_get_box(s->layout, nullptr, &screen);
    wlr_box C{sx + E.x - reach, sy + E.y - reach, E.width + 2 * reach, E.height + 2 * reach};
    if (!wlr_box_intersection(&C, &C, &screen)) {
        wlr_scene_node_set_enabled(&b->node->node, false);
        return false;
    }

    std::vector<SceneItem> items;
    sceneWalk(&s->scene->tree.node, 0, 0, &b->node->node, items);
    Hash hs;
    hs.add(C);
    hs.add(E);
    hs.add(sx);
    hs.add(sy);
    hs.add(scale);
    hs.add(b->surf->current.seq);   // the mask follows the client's pixels
    std::vector<SceneItem> used;
    for (const SceneItem& it : items) {
        if (!intersects(C, it.x, it.y, it.w, it.h)) continue;
        used.push_back(it);
        hs.add(it.n);
        hs.add(it.x);
        hs.add(it.y);
        hs.add(it.w);
        hs.add(it.h);
        if (it.n->type == WLR_SCENE_NODE_BUFFER) {
            wlr_scene_buffer* sb = wlr_scene_buffer_from_node(it.n);
            hs.add(sb->buffer);
            hs.add(sb->opacity);
            if (wlr_scene_surface* ss = wlr_scene_surface_try_from_buffer(sb)) hs.add(ss->surface->current.seq);
        } else {
            wlr_scene_rect* r = wlr_scene_rect_from_node(it.n);
            hs.add(r->color);
        }
    }
    if (hs.h == b->sig && b->node->buffer) {
        showBlur(b);
        return false;
    }

    const wlr_drm_format* fmt = argbFormat(s);
    if (!fmt) return false;

    int outW = std::max(1, (int)std::ceil(E.width * scale)), outH = std::max(1, (int)std::ceil(E.height * scale));
    if (!b->cap && !b->chain && b->levels.empty())
        adoptBlurSpare(b, (int)std::ceil(C.width * scale), (int)std::ceil(C.height * scale), outW, outH);

    // 1. capture at full resolution, filling the whole capture buffer (whose size changes only in
    // steps: see bucket) - so a little magnified, never shrunk. Shrinking here (wlroots' bilinear, at
    // whatever ratio the bucket gives) skips pixels: fine stripes and text came out as bands that
    // crawled as things moved. kDown does the shrinking, filtered.
    int capW = bucket((int)std::ceil(C.width * scale), b->cap ? b->capW : 0);
    int capH = bucket((int)std::ceil(C.height * scale), b->cap ? b->capH : 0);
    if (!b->cap || b->capW != capW || b->capH != capH) {
        if (b->capTex) wlr_texture_destroy(b->capTex);
        if (b->cap) wlr_buffer_drop(b->cap);
        b->capTex = nullptr;
        b->cap = wlr_allocator_create_buffer(s->allocator, capW, capH, fmt);
        if (!b->cap) return false;
        b->capW = capW;
        b->capH = capH;
    }
    float kx = (float)capW / C.width, ky = (float)capH / C.height;
    wlr_render_pass* pass = wlr_renderer_begin_buffer_pass(s->renderer, b->cap, nullptr);
    if (!pass) return false;
    wlr_render_rect_options bg{};
    bg.box = {0, 0, capW, capH};
    bg.color = {0, 0, 0, 1};
    bg.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
    wlr_render_pass_add_rect(pass, &bg);
    sceneRender(s, pass, used, C.x, C.y, kx, ky);
    wlr_render_pass_submit(pass);
    dropTempTextures(s);
    if (!b->capTex) b->capTex = wlr_texture_from_buffer(s->renderer, b->cap);
    if (!b->capTex) return false;

    // the output: the region's size, in the top-left corner of a buffer that may be bigger (bucket)
    int chainW = bucket(outW, b->chain ? b->chainW : 0), chainH = bucket(outH, b->chain ? b->chainH : 0);
    if (!b->chain || b->chainW != chainW || b->chainH != chainH) {
        if (b->chain) wlr_swapchain_destroy(b->chain);
        b->chain = wlr_swapchain_create(s->allocator, chainW, chainH, fmt);
        if (!b->chain) return false;
        b->chainW = chainW;
        b->chainH = chainH;
    }
    wlr_buffer* outBuf = wlr_swapchain_acquire(b->chain);
    if (!outBuf) return false;
    wlr_texture* maskTex = wlr_surface_get_texture(b->surf);

    g->begin();
    GLuint outFbo = wlr_gles2_renderer_get_buffer_fbo(s->renderer, outBuf);
    wlr_gles2_texture_attribs capA{}, maskA{};
    wlr_gles2_texture_get_attribs(b->capTex, &capA);
    if (maskTex) wlr_gles2_texture_get_attribs(maskTex, &maskA);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glActiveTexture(GL_TEXTURE0);

    // 2. down-sample, then a Gaussian on the small copy
    float sigmaPx = s->blurSigma * (kx + ky) / 2;   // in capture texels
    int w = capW, h = capH;
    const Level& dst = blurLevels(g, b->levels, capA.target, capA.tex, w, h, sigmaPx);

    // 3. the region: vibrancy + mask, only inside the region's rectangles
    bool ext = maskTex && maskA.target == GL_TEXTURE_EXTERNAL_OES;
    GLuint fin = g->fin[ext ? 1 : 0];
    if (!fin) {
        fin = g->fin[0];
        ext = false;
        maskTex = nullptr;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, outFbo);
    glViewport(0, 0, outW, outH);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(fin);
    glActiveTexture(GL_TEXTURE0);
    sampling(GL_TEXTURE_2D, dst.tex);
    glUniform1i(glGetUniformLocation(fin, "uBlur"), 0);
    glUniform2f(glGetUniformLocation(fin, "uBlurSize"), (float)dst.w, (float)dst.h);
    glActiveTexture(GL_TEXTURE1);
    if (maskTex) sampling(maskA.target, maskA.tex);
    glUniform1i(glGetUniformLocation(fin, "uMask"), 1);
    glUniform1f(glGetUniformLocation(fin, "uHasMask"), maskTex && maskA.has_alpha ? 1.f : 0.f);
    // the capture covered C (rounded up to whole texels: capW / kx >= C.width)
    float cw = capW / kx, ch = capH / ky;
    glUniform4f(glGetUniformLocation(fin, "uMap"), (sx + E.x - C.x) / cw, (sy + E.y - C.y) / ch, E.width / cw,
                E.height / ch);
    glUniform4f(glGetUniformLocation(fin, "uMaskMap"), (float)E.x / surfW, (float)E.y / surfH, (float)E.width / surfW,
                (float)E.height / surfH);
    glUniform1f(glGetUniformLocation(fin, "uSat"), s->blurSaturation);
    glEnable(GL_SCISSOR_TEST);
    int nrects = 0;
    pixman_box32_t* rects = pixman_region32_rectangles(&b->current, &nrects);
    float fx = (float)outW / E.width, fy = (float)outH / E.height;
    for (int i = 0; i < nrects; i++) {
        int x0 = std::max(rects[i].x1, E.x) - E.x, y0 = std::max(rects[i].y1, E.y) - E.y;
        int x1 = std::min(rects[i].x2, E.x + E.width) - E.x, y1 = std::min(rects[i].y2, E.y + E.height) - E.y;
        if (x1 <= x0 || y1 <= y0) continue;
        int px0 = (int)std::floor(x0 * fx), py0 = (int)std::floor(y0 * fy);
        glScissor(px0, py0, (int)std::ceil(x1 * fx) - px0, (int)std::ceil(y1 * fy) - py0);
        quad();
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    g->end();

    forgetTexture(b->node->buffer);   // the one it replaces goes back to the swapchain
    wlr_scene_buffer_set_buffer(b->node, outBuf);
    wlr_buffer_unlock(outBuf);
    wlr_fbox inChain{0, 0, (double)outW, (double)outH};
    wlr_scene_buffer_set_source_box(b->node, &inChain);
    wlr_scene_buffer_set_dest_size(b->node, E.width, E.height);
    wlr_scene_node_set_position(&b->node->node, b->surfNode->node.x + E.x, b->surfNode->node.y + E.y);
    showBlur(b);
    b->sig = hs.h;
    return true;
}

// one frame's blur cost (ms); most of the last 30 over budget: lite graphics
static void noteBlurCost(Server* s, float ms) {
    s->blurCost.push_back(ms);
    if (s->blurCost.size() > 30) s->blurCost.erase(s->blurCost.begin());
    int over = 0;
    for (float c : s->blurCost) over += c > s->blurBudgetMs;
    if (s->blurCost.size() >= 20 && over >= 15) {
        std::vector<float> sorted = s->blurCost;
        std::sort(sorted.begin(), sorted.end());
        char why[160];
        snprintf(why, sizeof why, "backdrop blur took %.1f ms a frame (median of %zu, budget %.0f ms)",
                 sorted[sorted.size() / 2],
                 sorted.size(), s->blurBudgetMs);
        s->goLite(why);
    }
    // what System Settings shows: now and then
    if (s->blurCost.size() % 10 == 0) s->publishGraphics();
}

void Server::updateBlur() {
    sweepCachedTextures();
    if (!blurGL || blurs.empty() || lite) return;
    BlurGL* g = blurGL;
    // the GPU time of an earlier frame, once the GPU has it (never waited for)
    if (g->timer() && g->queryPending) {
        g->begin();
        GLuint avail = 0;
        g->queryU(g->query, GL_QUERY_RESULT_AVAILABLE_EXT, &avail);
        if (avail) {
            GLuint64 ns = 0;
            g->queryU64(g->query, GL_QUERY_RESULT_EXT, &ns);
            GLint disjoint = 0;
            glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);   // (clock changes, power states: no answer)
            g->queryPending = false;
            g->end();
            if (getenv("VELOCITY_BLUR_DEBUG"))
                fprintf(stderr, "[compositor] blur: %.2f ms GPU + %.2f ms CPU%s\n", ns / 1e6f, g->queryCpuMs,
                        disjoint ? " (disjoint)" : "");
            if (!disjoint && !blurForced) noteBlurCost(this, g->queryCpuMs + ns / 1e6f);
            if (lite) return;
        } else {
            g->end();
        }
    }
    // Can this GPU keep up? Of the frames drawn in a steady run (half a second of them, so the GPU has
    // clocked up), the first 120 that blur, then every 30th, are timed.
    double tNow = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (tNow - blurLastFrame > 0.1) blurRunStart = tNow;
    blurLastFrame = tNow;
    bool steady = tNow - blurRunStart >= 0.5;
    bool probe = !blurForced && steady && (blurFrames < 120 || blurFrames % 30 == 29) &&
        !(g->timer() && g->queryPending);
    if (probe && g->timer()) {
        g->begin();
        g->beginQuery(GL_TIME_ELAPSED_EXT, g->query);
        g->end();
    }
    auto t0 = std::chrono::steady_clock::now();
    // lower glass first, so glass over glass sees an up-to-date backdrop
    std::vector<BlurSurf*> order(blurs.begin(), blurs.end());
    std::vector<std::pair<int, BlurSurf*>> ranked;
    std::vector<SceneItem> all;
    sceneWalk(&scene->tree.node, 0, 0, nullptr, all);
    for (BlurSurf* b : order) {
        int rank = (int)all.size();
        for (size_t i = 0; i < all.size(); i++)
            if (b->surfNode && all[i].n == &b->surfNode->node) rank = (int)i;
        ranked.push_back({rank, b});
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](auto& a, auto& b) { return a.first < b.first; });
    int drawn = 0;
    gBlurFading = false;
    for (auto& [rank, b] : ranked) {
        b->shown = false;
        drawn += updateOne(this, b);
        b->hidden = !b->shown;
    }
    if (gBlurFading)
        for (Output* o : outputs) wlr_output_schedule_frame(o->out);
    float cpuMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (probe && g->timer()) {
        g->begin();
        g->endQuery(GL_TIME_ELAPSED_EXT);
        g->end();
        g->queryPending = drawn > 0;   // nothing drawn: nothing to learn (the result is dropped)
        g->queryCpuMs = cpuMs;
    }
    if (!drawn || blurForced) return;
    blurFrames++;
    if (!probe || g->timer()) return;
    // no timer queries: wait for the GPU (glFinish) and time the whole pass
    g->begin();
    glFinish();
    g->end();
    noteBlurCost(this, std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

// ---------------------------------------------------------------------------- graphics mode

bool gLiteGraphics = false;

static std::string liteMarker() {
    const char* c = getenv("XDG_CACHE_HOME");
    std::string base = c && *c ? c : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.cache";
    return base + "/velocityos/graphics-lite";
}

// What wlroots' renderer runs on, and whether it is up to blur: software rasterisers, GPUs without
// OpenGL ES 3 (whose EGL offers no ES3 config) and tiny texture limits get lite graphics. A GPU that
// measured too slow last time (graphics-lite in ~/.cache/velocityos names it) starts lite at once.
void Server::chooseGraphics() {
    if (const char* e = getenv("VELOCITY_BLUR_BUDGET_MS")) blurBudgetMs = std::max(1.f, (float)atof(e));
    std::string want = getenv("VELOCITY_GRAPHICS") ? getenv("VELOCITY_GRAPHICS") : "auto";
    std::string why;
    if (!wlr_renderer_is_gles2(renderer)) {
        gpuName = "not GLES2";
        why = hardwareWhy = "wlroots' renderer is not GLES2 (EGL): no backdrop blur here";
    } else {
        wlr_egl* egl = wlr_gles2_renderer_get_egl(renderer);
        EGLDisplay d = wlr_egl_get_display(egl);
        EGLContext prevCtx = eglGetCurrentContext();
        EGLDisplay prevDpy = eglGetCurrentDisplay();
        EGLSurface pr = eglGetCurrentSurface(EGL_READ), pd = eglGetCurrentSurface(EGL_DRAW);
        eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, wlr_egl_get_context(egl));
        const char* r = (const char*)glGetString(GL_RENDERER);
        const char* v = (const char*)glGetString(GL_VERSION);
        GLint maxTex = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
        if (prevCtx != EGL_NO_CONTEXT) eglMakeCurrent(prevDpy, pd, pr, prevCtx);
        else eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        gpuName = r ? r : "unknown";
        std::string lower = gpuName;
        for (char& c : lower) c = (char)tolower((unsigned char)c);
        // GLES 3 configs (EGL_OPENGL_ES3_BIT): what Velocity OS's own apps draw with
        bool es3 = false;
        EGLint n = 0;
        eglGetConfigs(d, nullptr, 0, &n);
        std::vector<EGLConfig> cfgs(std::max(0, n));
        if (n > 0 && eglGetConfigs(d, cfgs.data(), n, &n))
            for (int i = 0; i < n && !es3; i++) {
                EGLint rt = 0;
                eglGetConfigAttrib(d, cfgs[i], EGL_RENDERABLE_TYPE, &rt);
                es3 = rt & 0x0040;
            }
        for (const char* sw : {"llvmpipe", "softpipe", "swrast", "swiftshader", "software rasterizer", "lavapipe"})
            if (lower.find(sw) != std::string::npos) why = "software rendering (" + gpuName + ")";
        if (why.empty() && !es3) why = "no OpenGL ES 3 on " + gpuName;
        if (why.empty() && maxTex > 0 && maxTex < 4096) why = gpuName + " can't hold a screen-sized texture";
        hardwareWhy = why;
        gpuDriver = v ? v : "";
        // measured too slow before: the same GPU and driver, in the last two weeks (a new driver, or
        // after that, measures again)
        if (why.empty()) {
            std::ifstream f(liteMarker());
            std::string seen, driver;
            std::getline(f, seen);
            std::getline(f, driver);
            std::error_code ec;
            auto age = std::filesystem::file_time_type::clock::now() -
                std::filesystem::last_write_time(liteMarker(), ec);
            bool recent = !ec && age < std::chrono::hours(24 * 14);
            if (!seen.empty() && seen == gpuName && driver == "driver: " + gpuDriver && recent)
                why = gpuName + " was too slow for blur before (" + liteMarker() + ")";
        }
        fprintf(stderr, "[compositor] GPU: %s, %s, max texture %d\n", gpuName.c_str(), v ? v : "?", maxTex);
    }
    graphicsWant = want == "full" || want == "lite" ? want : "auto";
    if (want == "full") {
        blurForced = true;
        lite = false;
    } else if (want == "lite") {
        lite = true;
        liteWhy = "VELOCITY_GRAPHICS=lite";
    } else if (!why.empty()) {
        lite = true;
        liteWhy = why;
    }
    gLiteGraphics = lite;
    fprintf(stderr, "[compositor] graphics: %s%s%s\n", lite ? "lite (no blur)" : "full", lite ? ": " : "",
            lite ? liteWhy.c_str() : "");
    // what the shell and apps started from here see (they skip their own blur passes too)
    setenv("VELOCITY_GRAPHICS", lite ? "lite" : "full", 1);
}

void Server::goLite(const std::string& why, bool measured) {
    liteWhy = why;
    if (lite) {
        publishGraphics();
        return;
    }
    lite = true;
    gLiteGraphics = true;
    fprintf(stderr, "[compositor] graphics: lite from now on (no blur): %s\n", why.c_str());
    setenv("VELOCITY_GRAPHICS", "lite", 1);
    if (measured) {
        // next login starts lite on this GPU and driver, for two weeks (delete the file to measure again)
        std::string path = liteMarker();
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
        if (std::ofstream f(path); f) f << gpuName << "\ndriver: " << gpuDriver << "\n" << why << "\n";
    }
    for (BlurSurf* b : blurs) b->dropNode();
    dropBlurSpares(this, 0);
    // the protocol's way to say so: no capabilities. Clients drop their see-through glass for flat panels.
    for (wl_resource* r : blurManagers) ext_background_effect_manager_v1_send_capabilities(r, 0);
    scheduleAll(this);
    publishGraphics();
}

bool Server::goFull() {
    if (!initBlurGL()) return false;
    blurCost.clear();
    blurFrames = 0;   // measured again (unless Full was chosen)
    liteWhy.clear();
    if (!lite) {
        publishGraphics();
        return true;
    }
    lite = false;
    gLiteGraphics = false;
    fprintf(stderr, "[compositor] graphics: full (blur on)\n");
    setenv("VELOCITY_GRAPHICS", "full", 1);
    // clients put their glass back; their surfaces' blur regions come again with it
    for (wl_resource* r : blurManagers)
        ext_background_effect_manager_v1_send_capabilities(r, EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR);
    scheduleAll(this);
    publishGraphics();
    return true;
}

void Server::setGraphics(const std::string& want) {
    if (want == "measure") {   // forget "too slow" and measure from now on (Automatic)
        std::error_code ec;
        std::filesystem::remove(liteMarker(), ec);
        setGraphics("auto");
        return;
    }
    if (want != "auto" && want != "full" && want != "lite") return;
    graphicsWant = want;
    fprintf(stderr, "[compositor] graphics: %s chosen\n", want.c_str());
    if (want == "lite") {
        blurForced = false;
        goLite("chosen in System Settings", false);
    } else if (want == "full") {
        blurForced = true;
        if (!goFull()) goLite(hardwareWhy.empty() ? "no blur on this renderer" : hardwareWhy, false);
    } else {
        blurForced = false;
        // what auto picks at login: the GPU's limits, or what was measured on it before
        std::string why = hardwareWhy;
        if (why.empty()) {
            std::ifstream f(liteMarker());
            std::string seen, driver;
            std::getline(f, seen);
            std::getline(f, driver);
            if (!seen.empty() && seen == gpuName && driver == "driver: " + gpuDriver)
                why = gpuName + " was too slow for blur before (" + liteMarker() + ")";
        }
        if (!why.empty() || !goFull()) goLite(why.empty() ? "no blur on this renderer" : why, false);
    }
}

void Server::publishGraphics() {
    if (graphicsFile.empty()) return;
    const char* rend = wlr_renderer_is_gles2(renderer) ? "gles2" : wlr_renderer_is_pixman(renderer) ? "pixman"
        : "vulkan";
    float median = 0;
    if (!blurCost.empty()) {
        std::vector<float> v = blurCost;
        std::sort(v.begin(), v.end());
        median = v[v.size() / 2];
    }
    std::string tmp = graphicsFile + ".new";
    if (std::ofstream f(tmp); f) {
        f << "mode=" << (lite ? "lite" : "full") << "\nwant=" << graphicsWant << "\nwhy=" << liteWhy << "\ngpu=" <<
            gpuName
          << "\ndriver=" << gpuDriver << "\nrenderer=" << rend << "\nblur-ms=" << median << "\nbudget-ms=" <<
              blurBudgetMs << "\n";
    }
    std::rename(tmp.c_str(), graphicsFile.c_str());
}

} // namespace sc
