#include "sphere/theme.h"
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

// Velocity's own accent unless the settings name another (applyGlass)
static bool gVelocityAccent = true;
// ... and GNOME's accent-color is the distribution's default (some make it orange) or blue
static bool velocityNow() {
    if (!gVelocityAccent) return false;
    const char* IF = "org.gnome.desktop.interface";
    std::string a = sys::gsString(IF, "accent-color", "blue");
    return a.empty() || a == "blue" || !sys::gsUserSet(IF, "accent-color");
}
bool velocityAccent() { return velocityNow(); }

// the controls' and the menus' accent: Velocity's, or the one chosen, a shade deeper for the menus' white text
static void applyAccent() {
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
    static const std::pair<const char*, Color> cols[] = {
        {"blue", Color::rgb(10, 122, 255)}, {"purple", Color::rgb(175, 82, 222)}, {"pink", Color::rgb(255, 55, 95)},
        {"red", Color::rgb(255, 59, 48)}, {"orange", Color::rgb(255, 149, 0)}, {"yellow", Color::rgb(255, 204, 0)},
        {"green", Color::rgb(52, 199, 89)}, {"teal", Color::rgb(48, 176, 199)}, {"slate", Color::rgb(142, 142, 147)}};
    if (velocityNow()) return kVelocityAccent;   // (another desktop may have set GNOME's: then that one)
    std::string a = sys::gsString("org.gnome.desktop.interface", "accent-color", "blue");
    for (auto& [n, c] : cols)
        if (a == n) return c;
    return cols[0].second;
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
    gVelocityAccent = acc.empty() || acc == "velocity";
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
    r.rectBorder(f.inset(-0.5f), rad + 0.5f, Color::black(0), 0.75f, Color::black(gDark ? 0.85f : 0.16f));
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
    g.refract = 0.55f;
    g.chroma = 0.55f;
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
    r.setSeeThrough(see);
}

void popoverGlass(gfx::Renderer& r, const Rect& f, float rad) {
    r.captureBackdrop();
    r.shadow(f.offset(0, 8), rad, 24, Color::black(gDark ? 0.42f : 0.2f));
    GlassStyle g = menuGlass();
    g.tintAmount = gDark ? 0.6f : 0.7f;    // clearer than frosted menus
    g.refract = 0.25f;      // a soft lens at the rim
    g.chroma = 0.3f;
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
    r.rect(f, f.h / 2, on ? kAccent : fg(0.16f));
    float d = f.h - 4;
    float x = on ? f.right() - d - 2 : f.x + 2;
    r.shadow({x, f.y + 2.5f, d, d}, d / 2, 3, Color::black(0.25f));
    r.rect({x, f.y + 2, d, d}, d / 2, Color::white());
}

// The sidebar: see-through, frosted, light dark
// tint, a 1 px light rim fading from the top-left to the bottom-right and a
// 1 px dark line just outside.
void sidebarPanel(gfx::Renderer& r, const Rect& f, bool focused, bool seeThrough) {
    if (seeThrough) {
        // the compositor blurs what is behind the window: cut through the
        // window body under the panel, then only tint it
        r.erase(f, kSideR);
        // a calm, near-neutral tint (the wallpaper only shows through a little), leaning to the accent
        Color t = gDark ? Color{0.118f, 0.116f, 0.124f, focused ? 0.74f : 0.84f}
                        : Color{0.952f, 0.952f, 0.962f, focused ? 0.78f : 0.86f};
        float k = 0.05f;
        r.rect(f, kSideR, Color{t.r + (kAccent.r - t.r) * k, t.g + (kAccent.g - t.g) * k, t.b + (kAccent.b - t.b) * k,
                                t.a});
    } else if (gDark) {
        // no compositor blur: an opaque panel of the average frosted tone
        r.rectGradient(f, kSideR, Color{0.200f, 0.192f, 0.196f, 1}, Color{0.168f, 0.162f, 0.168f, 1});
    } else {
        r.rectGradient(f, kSideR, Color::rgb(238, 238, 242), Color::rgb(228, 228, 233));
    }
    const float inner[4] = {0.34f, 0.08f, 0.05f, 0.22f};
    const float innerLight[4] = {0.9f, 0.45f, 0.3f, 0.7f};
    r.rimGradient(f, kSideR, 1, Color::white(), gDark ? inner : innerLight, 0.25f, 0.75f, true);
    r.rectBorder(f.inset(-1), kSideR + 1, Color::black(0), 1, Color::black(gDark ? 0.40f : 0.10f));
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
