#include "sphere/theme.h"
#include "sphere/motion.h"
#include <map>
#include "sphere/wallpaper.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <sys/stat.h>
#include <cmath>
#include "sphere/settings.h"
#include "sphere/system.h"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <filesystem>
#include <unistd.h>

namespace sphere {

using gfx::GlassStyle;

static bool gDark = true;

bool isDark() { return gDark; }

bool wantDark() {
    if (const char* e = getenv("VELOCITY_APPEARANCE")) {
        if (!strcmp(e, "light")) return false;
        if (!strcmp(e, "dark")) return true;
    }
    std::string cs = sys::gsString("org.gnome.desktop.interface", "color-scheme", "prefer-dark");
    if (cs == "prefer-dark") return true;
    if (cs == "prefer-light") return false;
    return autoDarkNow();   // "default": Auto, until the shell writes what it comes to
}

bool autoDarkNow() {
    time_t t = time(nullptr);
    tm lt{};
    localtime_r(&t, &lt);
    return lt.tm_hour < 7 || lt.tm_hour >= 19;
}

int appearance(const Settings& s) {
    std::string a = s.str("appearance");
    if (a == "light") return AppearLight;
    if (a == "dark") return AppearDark;
    if (a == "auto") return AppearAuto;
    std::string cs = sys::gsString("org.gnome.desktop.interface", "color-scheme", "prefer-dark");
    return cs == "prefer-dark" ? AppearDark : cs == "prefer-light" ? AppearLight : AppearAuto;
}

const char* colorSchemeFor(int a) {
    bool dark = a == AppearDark || (a == AppearAuto && autoDarkNow());
    return dark ? "prefer-dark" : "prefer-light";
}

void setAppearance(Settings& s, int a) {
    static const char* names[] = {"light", "dark", "auto"};
    a = std::clamp(a, 0, 2);
    s.setStr("appearance", names[a]);
    sys::gsSetString("org.gnome.desktop.interface", "color-scheme", colorSchemeFor(a));
}

Color fg(float a) { return gDark ? Color::white(a) : Color::black(a * 0.85f); }

void setDark(bool dark) {
    gDark = dark;
    if (dark) {
        kInk = Color{0.96f, 0.96f, 0.97f, 1};
        kInk2 = Color::white(0.50f);
        kLine = Color::white(0.10f);
        kHover = Color::white(0.08f);
        kContent = Color{0.118f, 0.118f, 0.125f, 1};
        kGrouped = kContent;
        kCard = Color::white(0.045f);
        kField = Color::rgb(28, 28, 30);
        kRaised = Color::rgb(46, 46, 50);
    } else {
        // light: near-black text, white content, Settings' grey page with white boxes
        kInk = Color{0.11f, 0.11f, 0.12f, 1};
        kInk2 = Color::black(0.48f);
        kLine = Color::black(0.09f);
        kHover = Color::black(0.055f);
        kContent = Color::white();
        kGrouped = Color::rgb(242, 242, 245);
        kCard = Color::white();
        kField = Color::white();
        kRaised = Color::rgb(246, 246, 248);
    }
}

// Frosted glass: Gaussian sigma 16 + vibrancy 1.65, a warm charcoal
// tint, dark contour + light rim.
GlassStyle menuGlass() {
    GlassStyle g;
    g.tint = Color{0.17f, 0.165f, 0.165f, 1};
    g.tintAmount = 0.74f;
    g.seeAmount = 0.52f;   // over the compositor's live blur: windows show through
    g.saturation = 1.65f;
    g.brightness = 0.85f;
    g.frost = 1;
    if (!gDark) {   // light: a milky white pane
        g.tint = Color{0.965f, 0.965f, 0.97f, 1};
        g.tintAmount = 0.66f;
        g.seeAmount = 0.58f;
        g.saturation = 1.5f;
        g.brightness = 1.04f;
        g.dark = false;
    }
    return g;
}

// Lens glass: light blur (sigma ~6), saturate(180%),
// Snell lens at the rim with chromatic aberration, 5 % veil, specular edge.
GlassStyle liquidGlass() {
    GlassStyle g;
    g.tint = Color::white();
    g.tintAmount = 0.07f;
    g.saturation = 1.8f;
    g.brightness = 1.0f;
    g.frost = 0.38f;
    g.refract = 0.6f;
    g.chroma = 1.0f;
    if (!gDark) {
        g.tintAmount = 0.22f;
        g.dark = false;
    }
    return g;
}

Color accentInk() {
    if (!gDark) return kAccent;
    return Color{kAccent.r + (1 - kAccent.r) * 0.28f, kAccent.g + (1 - kAccent.g) * 0.28f,
                 kAccent.b + (1 - kAccent.b) * 0.28f, 1};
}

Color accentHot() {
    return Color{kAccent.r + (1 - kAccent.r) * 0.12f, kAccent.g + (1 - kAccent.g) * 0.12f,
                 kAccent.b + (1 - kAccent.b) * 0.12f, kAccent.a};
}

// Auto (wallpaper-adaptive) and Velocity's own accent unless the settings name another (applyGlass)
static bool gAutoAccent = false;
static Color gAutoColor = kVelocityAccent;
static bool gVelocityAccent = true;

bool autoAccent() { return gAutoAccent; }

static void rgbToHsv(double r, double g, double b, double& h, double& s, double& v) {
    double mx = std::max({r, g, b}), mn = std::min({r, g, b}), d = mx - mn;
    v = mx;
    s = mx > 1e-6 ? d / mx : 0.0;
    if (d < 1e-6) { h = 0.0; return; }
    if (mx == r) h = 60.0 * std::fmod((g - b) / d + 6.0, 6.0);
    else if (mx == g) h = 60.0 * ((b - r) / d + 2.0);
    else h = 60.0 * ((r - g) / d + 4.0);
}

static Color hsvToRgb(double h, double s, double v) {
    double c = v * s;
    double x = c * (1.0 - std::abs(std::fmod(h / 60.0, 2.0) - 1.0));
    double m = v - c;
    double r = 0, g = 0, b = 0;
    if (h < 60) { r = c; g = x; }
    else if (h < 120) { r = x; g = c; }
    else if (h < 180) { g = c; b = x; }
    else if (h < 240) { g = x; b = c; }
    else if (h < 300) { r = x; b = c; }
    else { r = c; b = x; }
    return Color{(float)(r + m), (float)(g + m), (float)(b + m), 1.0f};
}

Color wallpaperAccent(const std::string& path) {
    static std::string lastPath;
    static time_t lastMtime = 0;
    static Color lastColor = kVelocityAccent;
    if (path.empty()) return Color::rgb(235, 132, 62);   // procedural Golden Hour
    struct stat st{};
    time_t mt = stat(path.c_str(), &st) == 0 ? st.st_mtime : 0;
    if (path == lastPath && mt == lastMtime) return lastColor;
    GdkPixbuf* pb = gdk_pixbuf_new_from_file_at_scale(path.c_str(), 48, 48, FALSE, nullptr);
    if (!pb) return kVelocityAccent;
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    int ch = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
    const guchar* px = gdk_pixbuf_read_pixels(pb);
    double bw[12] = {}, br[12] = {}, bg[12] = {}, bb[12] = {};
    for (int y = 0; y < h; y++) {
        const guchar* row = px + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            const guchar* p = row + x * ch;
            if (ch >= 4 && p[3] < 128) continue;
            double r = p[0] / 255.0, g = p[1] / 255.0, b = p[2] / 255.0;
            double hh, ss, vv;
            rgbToHsv(r, g, b, hh, ss, vv);
            double wt = ss * ss * (0.25 + 0.75 * std::max(0.0, 1.0 - std::abs(vv - 0.55) * 1.6));
            int bin = ((int)(hh / 30.0)) % 12;
            bw[bin] += wt; br[bin] += wt * r; bg[bin] += wt * g; bb[bin] += wt * b;
        }
    }
    g_object_unref(pb);
    int best = 0;
    for (int i = 1; i < 12; i++) if (bw[i] > bw[best]) best = i;
    Color out = kVelocityAccent;
    if (bw[best] >= 1.0) {
        double hh, ss, vv;
        rgbToHsv(br[best] / bw[best], bg[best] / bw[best], bb[best] / bw[best], hh, ss, vv);
        out = hsvToRgb(hh, std::clamp(ss, 0.55, 0.85), std::clamp(vv, 0.68, 0.92));
    }
    lastPath = path; lastMtime = mt; lastColor = out;
    return out;
}

static const std::pair<const char*, Color> kGnomeAccents[] = {
    {"blue", Color::rgb(10, 122, 255)}, {"purple", Color::rgb(175, 82, 222)}, {"pink", Color::rgb(255, 55, 95)},
    {"red", Color::rgb(255, 59, 48)}, {"orange", Color::rgb(255, 149, 0)}, {"yellow", Color::rgb(255, 204, 0)},
    {"green", Color::rgb(52, 199, 89)}, {"teal", Color::rgb(48, 176, 199)}, {"slate", Color::rgb(142, 142, 147)}};

std::string nearestGnomeAccent(Color c) {
    const char* best = "blue";
    float bestD = 1e9f;
    for (auto& [n, gc] : kGnomeAccents) {
        float dr = c.r - gc.r, dg = c.g - gc.g, db = c.b - gc.b;
        float d = dr * dr + dg * dg + db * db;
        if (d < bestD) { bestD = d; best = n; }
    }
    return best;
}

// ... and GNOME's accent-color is the distribution's default (some make it orange) or blue
static bool velocityNow() {
    if (gAutoAccent || !gVelocityAccent) return false;
    const char* IF = "org.gnome.desktop.interface";
    std::string a = sys::gsString(IF, "accent-color", "blue");
    return a.empty() || a == "blue" || !sys::gsUserSet(IF, "accent-color");
}
bool velocityAccent() { return velocityNow(); }

// the controls' and the menus' accent: Auto, Velocity's, or the one chosen, a shade deeper for the menus' white text
static void applyAccent() {
    if (gAutoAccent) {
        kAccent = gAutoColor;
        kMenuAccent = Color{gAutoColor.r * 0.88f, gAutoColor.g * 0.88f, gAutoColor.b * 0.88f, 1};
        return;
    }
    if (velocityNow()) {
        kAccent = kVelocityAccent;
        kMenuAccent = kVelocityMenuAccent;
        return;
    }
    Color c = accentColor();
    kAccent = c;
    kMenuAccent = Color{c.r * 0.88f, c.g * 0.88f, c.b * 0.88f, 1};
}

Color accentColor() {
    if (gAutoAccent) return gAutoColor;
    if (velocityNow()) return kVelocityAccent;   // (another desktop may have set GNOME's: then that one)
    std::string a = sys::gsString("org.gnome.desktop.interface", "accent-color", "blue");
    for (auto& [n, c] : kGnomeAccents)
        if (a == n) return c;
    return kGnomeAccents[0].second;
}

gfx::GlassTuning glassTuningFor(int style, float opacity, bool accent, bool edges) {
    gfx::GlassTuning t;
    switch (style) {
    case GlassClear:   // almost nothing between you and what is behind: thin blur, little tint
        t.tint = 0.35f; t.frost = 0.3f; t.chroma = 0.7f; t.veil = 0.3f; t.saturation = 1.05f;
        break;
    case GlassRealistic:   // a thick lens: strong bending and colour fringes at the rim, bright edges
        t.tint = 0.75f; t.frost = 0.75f; t.refract = 1.6f; t.chroma = 1.6f; t.rim = 1.35f; t.veil = 0.8f;
        t.saturation = 1.1f;
        break;
    case GlassFrosted:   // milky, calm, easiest to read over busy pictures
        t.tint = 1.6f; t.frost = 1.7f; t.refract = 0.5f; t.chroma = 0.3f; t.veil = 1.6f; t.saturation = 0.95f;
        break;
    default: break;
    }
    // opacity 0..1 around the style's own (0.5): half as milky .. twice
    t.tint *= std::pow(2.f, (std::clamp(opacity, 0.f, 1.f) - 0.5f) * 2);
    t.edges = edges;
    if (accent) {
        t.color = accentColor();
        t.colorAmount = 0.35f;
    }
    return t;
}

void applyGlass(const Settings& s) {
    std::string acc = s.str("accent");
    gAutoAccent = (acc == "auto");
    gVelocityAccent = acc.empty() || acc == "velocity";
    if (gAutoAccent) gAutoColor = wallpaperAccent(resolveWallpaper(s).path);
    applyAccent();
    gfx::setGlassTuning(glassTuningFor((int)s.num("glass.style"), s.num("glass.opacity"), s.flag("glass.accent"),
                                       s.flag("glass.edges")));
}

float glassBlurScale(const Settings& s) {
    switch ((int)s.num("glass.style")) {
    case GlassClear: return 0.45f;
    case GlassRealistic: return 0.8f;
    case GlassFrosted: return 1.5f;
    default: return 1;
    }
}

// A dark contour outside; inside, Velocity's edge light: a hairline that catches the light along the
// top edge and fades down the sides, so a glass panel reads as lit from above.
void popoverBorder(gfx::Renderer& r, const Rect& f, float rad) {
    if (!gfx::glassTuning().edges) return;
    static const float dark[4] = {0.42f, 0.13f, 0.07f, 0.09f};
    static const float light[4] = {1.0f, 0.6f, 0.4f, 0.45f};
    r.rimGradient(f.inset(0.5f), rad - 0.5f, 1, Color::white(), gDark ? dark : light, 0.16f, 0.55f, false);
}

// controls: a clearer lens than the Dock's (less frost, no white veil)
// so the content under a toolbar stays readable through it, a faint light
// tint that grows on hover.
GlassStyle controlGlass(bool hot) {
    GlassStyle g;
    g.tint = Color::white();
    g.tintAmount = hot ? 0.15f : 0.085f;
    g.saturation = 1.6f;
    g.brightness = 1.0f;
    g.frost = 0.5f;
    g.refract = hot ? 0.78f : 0.58f;
    g.chroma = hot ? 0.72f : 0.55f;
    g.veil = 0.02f;
    if (!gDark) {   // light: whitish capsules over the white page
        g.tintAmount = hot ? 0.62f : 0.48f;
        g.brightness = 1.03f;
        g.dark = false;
    }
    return g;
}

void glassControl(gfx::Renderer& r, const Rect& f, float radius, bool hot) {
    // a lens needs this frame's backdrop: a copy left from an earlier frame holds this very control,
    // which it would refract (and saturate) again every frame, drifting into strong colour
    if (!r.backdropCurrent()) r.captureBackdrop();
    r.shadow(f.offset(0, 1.5f), radius, 7, Color::black(gDark ? 0.22f : 0.13f));
    // a lens over this window's own content, not a hole onto the desktop
    bool see = r.seeThrough();
    r.setSeeThrough(false);
    r.glass(f, radius, controlGlass(hot));
    if (hot && gfx::glassTuning().edges) {
        static const float rimHot[4] = {0.72f, 0.25f, 0.14f, 0.18f};
        r.rimGradient(f.inset(0.5f), std::max(0.f, radius - 0.5f), 1.f, Color::white(), rimHot, 0.18f, 0.55f, false);
    }
    r.setSeeThrough(see);
}

void popoverGlass(gfx::Renderer& r, const Rect& f, float rad) {
    r.captureBackdrop();
    r.shadow(f.offset(0, 8), rad, 24, Color::black(gDark ? 0.42f : 0.2f));
    GlassStyle g = menuGlass();
    g.tintAmount = gDark ? 0.6f : 0.7f;    // clearer than frosted menus
    g.refract = 0.42f;      // richer Liquid Glass lens at the rim
    g.chroma = 0.45f;
    bool see = r.seeThrough();
    r.setSeeThrough(false);
    r.glass(f, rad, g);
    r.setSeeThrough(see);
    popoverBorder(r, f, rad);
    // the controls inside (glassControl) are lenses over this panel, not holes onto what lies behind it
    r.captureBackdrop();
}

void capsule(gfx::Renderer& r, const Rect& f, bool hot) { glassControl(r, f, f.h / 2, hot); }

void scrollEdge(gfx::Renderer& r, const Rect& f, Color bg, float floor, bool roundLeft) {
    // solid through the window's corner curve (content must not show outside
    // it), then a fade; drawn wider and taller under a clip so only the
    // top-right corner is rounded (both, roundLeft)
    float solid = std::min(std::max(kWinR, f.h * 0.5f), f.h);
    r.pushClip({f.x, f.y, f.w, solid});
    float ext = roundLeft ? 0 : kWinR;
    r.rect({f.x - ext, f.y, f.w + ext, solid + kWinR}, kWinR, bg);
    r.popClip();
    if (f.h > solid) r.rectGradient({f.x, f.y + solid, f.w, f.h - solid}, 0, bg, Color{bg.r, bg.g, bg.b, bg.a * floor});
}

void toggleSwitch(gfx::Renderer& r, const Rect& f, bool on) {
    struct SwAnim { bool last; double t0; float from; };
    static std::map<long long, SwAnim> anims;
    if (anims.size() > 64) anims.clear();
    long long key = ((long long)std::lround(f.x) << 20) ^ (long long)std::lround(f.y);
    double now = motion::now();
    auto it = anims.find(key);
    if (it == anims.end()) {
        it = anims.emplace(key, SwAnim{on, -10.0, on ? 1.f : 0.f}).first;
    } else if (it->second.last != on) {
        it->second.from = it->second.last ? 1.f : 0.f;
        it->second.last = on;
        it->second.t0 = now;
    }
    float target = on ? 1.f : 0.f;
    float dt = (float)(now - it->second.t0);
    float k = target, stretch = 0.f;
    if (!motion::reduceMotion() && dt >= 0.f && dt < 0.38f * motion::slow()) {
        float sp = motion::spring(dt / motion::slow(), 0.34f, 0.72f);
        k = it->second.from + (target - it->second.from) * sp;
        stretch = std::sin(std::clamp(dt / (0.22f * motion::slow()), 0.f, 1.f) * 3.14159f) * 4.5f;
    }
    float t = std::clamp(k, 0.f, 1.f);
    Color offC = fg(0.16f);
    Color trC{offC.r + (kAccent.r - offC.r) * t, offC.g + (kAccent.g - offC.g) * t,
              offC.b + (kAccent.b - offC.b) * t, offC.a + (kAccent.a - offC.a) * t};
    r.rect(f, f.h / 2, trC);
    float d = f.h - 4;
    float kw = d + stretch;
    float minX = f.x + 2, maxX = f.right() - kw - 2;
    float x = std::clamp(minX + (maxX - minX) * k, f.x + 1, f.right() - kw - 1);
    r.shadow({x, f.y + 2.5f, kw, d}, d / 2, 3.5f, Color::black(0.25f));
    r.rect({x, f.y + 2, kw, d}, d / 2, Color::white());
}

// The sidebar: a pane flush with the window's left, top and bottom edges, from its corner curve
// to a square right edge, a shade off the content (darker in the light, deeper in the dark) and
// no line between them. f is the panel the apps lay out kSideInset inside that column; the pane
// fills the column. Neutral grey, leaning a touch to the accent; paler when the window is in the
// background. With compositor blur (`seeThrough`) it is nearly opaque: the blurred desktop only
// shows through faintly; without, the same grey, solid.
void sidebarPanel(gfx::Renderer& r, const Rect& f, bool focused, bool seeThrough) {
    Color t = gDark ? (focused ? Color::rgb(22, 22, 24) : Color::rgb(20, 20, 22))
                    : (focused ? Color::rgb(230, 230, 232) : Color::rgb(243, 243, 244));
    const float k = focused ? 0.03f : 0.015f;
    t = Color{t.r + (kAccent.r - t.r) * k, t.g + (kAccent.g - t.g) * k, t.b + (kAccent.b - t.b) * k, 1};
    if (seeThrough) t.a = gDark ? (focused ? 0.78f : 0.86f) : (focused ? 0.76f : 0.86f);
    // macOS 26 Tahoe floating Liquid Glass sidebar with concentric radius (kWinR - kSideInset = 18px)
    float rad = kWinR - kSideInset;
    r.shadow(f.offset(0, 2), rad, 10, Color::black(gDark ? 0.24f : 0.08f));
    if (seeThrough) r.erase(f, rad);
    r.rect(f, rad, t);
    if (gfx::glassTuning().edges) {
        static const float sbRim[4] = {0.36f, 0.12f, 0.06f, 0.08f};
        r.rimGradient(f.inset(0.5f), rad - 0.5f, 1.f, Color::white(), sbRim, 0.16f, 0.55f, false);
    }
}

void windowShadow(gfx::Renderer& r, const Rect& f, bool focused, bool around) {
    float k = gDark ? 1 : 0.6f;   // lighter on a light window
    Rect cut = around ? f : Rect{};
    r.shadow(f.offset(0, 22), kWinR, 50, Color::black((focused ? 0.55f : 0.35f) * k), cut, kWinR);
    r.shadow(f.offset(0, 2), kWinR, 5, Color::black(0.35f * k), cut, kWinR);
}

void windowFrame(gfx::Renderer& r, const Rect& f, bool focused) {
    float px = 1.0f / r.scale();
    if (!gDark) {   // light: a soft grey contour, no inner rim
        r.rectBorder(f.inset(-px), kWinR + px, Color::black(0), px, Color::black(focused ? 0.22f : 0.16f));
        return;
    }
    r.rectBorder(f.inset(-px), kWinR + px, Color::black(0), px, Color::black(focused ? 0.85f : 0.6f));
    r.rim(f, kWinR, px, Color::white(), focused ? 0.26f : 0.16f, 0.06f);
}

float easeOut(float t) {
    t = std::clamp(t, 0.f, 1.f);
    return 1 - (1 - t) * (1 - t) * (1 - t);
}

// (round-capped pieces: the colour should be opaque, or the joins show)
static void arc(gfx::Renderer& r, float cx, float cy, float R, float a0, float a1, float w, Color c) {
    int n = std::max(2, (int)std::ceil(std::fabs(a1 - a0) / 6.2831853f * 64));
    float px = cx + std::cos(a0) * R, py = cy + std::sin(a0) * R;
    for (int i = 1; i <= n; i++) {
        float a = a0 + (a1 - a0) * i / n;
        float x = cx + std::cos(a) * R, y = cy + std::sin(a) * R;
        r.line(px, py, x, y, w, c);
        px = x;
        py = y;
    }
}

void ringSpinner(gfx::Renderer& r, const Rect& f, Color c, double t, float width) {
    float R = std::min(f.w, f.h) / 2 - width / 2;
    // turns once a second; the arc breathes between a quarter and two thirds of the circle
    float head = (float)std::fmod(t, 1.0) * 6.2831853f;
    float len = 1.6f + 1.4f * (0.5f + 0.5f * (float)std::sin(t * 2.6));
    arc(r, f.cx(), f.cy(), R, head - len, head, width, c);
}

void progressRing(gfx::Renderer& r, const Rect& f, float frac, Color c, Color track, float width) {
    float R = std::min(f.w, f.h) / 2 - width / 2;
    const float top = -1.5707963f;
    r.rectBorder(f, std::min(f.w, f.h) / 2, Color::black(0), width, track);   // (smooth, any alpha)
    frac = std::clamp(frac, 0.f, 1.f);
    if (frac > 0.005f) arc(r, f.cx(), f.cy(), R, top, top + 6.2831853f * frac, width, c);
}

void spinner(gfx::Renderer& r, const Rect& f, Color c, double t) {
    float R = std::min(f.w, f.h) / 2, cx = f.cx(), cy = f.cy();
    float w = std::max(1.5f, R * 0.2f), r0 = R * 0.46f, r1 = R - w / 2;
    int head = (int)std::floor(std::fmod(t, 1.0) * 12);
    for (int i = 0; i < 12; i++) {
        float ang = (i / 12.f - 0.25f) * 2 * 3.14159265f;
        int behind = (head - i + 12) % 12;   // 0 = the bright one, then trailing off
        float a = std::max(0.22f, 1.f - behind * 0.085f);
        float co = std::cos(ang), si = std::sin(ang);
        r.line(cx + co * r0, cy + si * r0, cx + co * r1, cy + si * r1, w, {c.r, c.g, c.b, c.a * a});
    }
}

std::string Icons::themeIconFile(const std::string& file, float px) const {
    if (file.empty() || symDir_.empty()) return "";
    // Velocity Shell Desktop's own app icons (data/appicons, next to the symbols, from art/icons/glass-desktop):
    // "-dark" in Dark Mode, "-small" (simplified) when drawn at 32 px or less
    const bool small = px > 0 && px <= 32.f;
    const bool dark = isDark();
    std::string key = file + (small ? "|s" : "|") + (dark ? "d" : "");
    if (auto it = themeFiles_.find(key); it != themeFiles_.end()) return it->second;   // (no file checks each frame)
    std::string found;
    const std::string b = symDir_ + "/../appicons/" + file;
    for (const char* v : {small && dark ? "-small-dark" : nullptr, dark ? "-dark" : nullptr,
                          small && !dark ? "-small" : nullptr, ""}) {
        if (!v) continue;
        std::string p = b + v + ".png";
        if (access(p.c_str(), R_OK) == 0) {
            found = p;
            break;
        }
    }
    themeFiles_[key] = found;
    return found;
}

gfx::Texture Icons::themeIcon(gfx::Renderer& r, const std::string& file, float px) const {
    std::string p = themeIconFile(file, px);
    return p.empty() ? gfx::Texture{} : r.loadImage(p);
}

std::string Icons::findSymbols() {
    std::error_code ec;
    if (const char* e = getenv("VELOCITY_SYMBOLS"); e && *e) return e;
    auto exeDir = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
    for (auto cand : {std::filesystem::path("data/symbols"), exeDir / ".." / "data" / "symbols",
                      exeDir / ".." / "share" / "velocityos" / "symbols"})
        if (std::filesystem::is_directory(cand, ec))
            return std::filesystem::absolute(cand, ec).lexically_normal().string();
    return {};
}

void Icons::symbol(gfx::Renderer& r, const Rect& box, const std::string& name, Color c, int fallback) const {
    if (name.empty()) {
        if (fallback >= 0) r.icon(box, fallback, c);
        return;
    }
    float sc = r.scale();
    int pw = (int)std::lround(box.w * sc), ph = (int)std::lround(box.h * sc);
    auto draw = [&](const gfx::Texture& t) {
        // centred, snapped to physical pixels so thin strokes stay crisp
        float tw = t.w / sc, th = t.h / sc;
        float x = std::round((box.cx() - tw / 2) * sc) / sc, y = std::round((box.cy() - th / 2) * sc) / sc;
        r.mask({x, y, tw, th}, t.id, c);
    };
    // Velocity OS Symbols (data/symbols: tight viewBox, drawn to fit the box)
    if (pw > 0 && ph > 0 && !symDir_.empty()) {
        std::string p = symDir_ + "/" + name + ".svg";
        if (access(p.c_str(), R_OK) == 0)
            if (gfx::Texture t = r.loadImage(p, pw, ph, true)) return draw(t);
    }
    if (fallback >= 0) r.icon(box, fallback, c);
}

void Icons::symbolScaled(gfx::Renderer& r, const Rect& box, const std::string& name, Color c, int fallback) const {
    std::string p = symDir_.empty() || name.empty() ? "" : symDir_ + "/" + name + ".svg";
    if (p.empty() || access(p.c_str(), R_OK) != 0) return symbol(r, box, name, c, fallback);
    int want = (int)std::lround(std::max(box.w, box.h) * r.scale()), px = 16;
    while (px < want && px < 1024) px = px % 3 == 0 ? px * 4 / 3 : px * 3 / 2;   // 16 24 32 48 64 96 ...
    gfx::Texture t = r.loadImage(p, px, px, true);
    if (!t) return symbol(r, box, name, c, fallback);
    float k = std::min(box.w / t.w, box.h / t.h);
    r.mask({box.cx() - t.w * k / 2, box.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, c);
}

void Icons::appIcon(gfx::Renderer& r, const Rect& f, int procId, const std::string& file) const {
    if (gfx::Texture t = themeIcon(r, file, f.w)) {
        // the PNGs leave a margin round the tile (~78.5 % of the canvas):
        // scale so the tile matches the procedural ones
        r.image(f.inset(-f.w * 0.06f), t.id, 0);
        return;
    }
    r.icon(f, procId);
}

} // namespace sphere
