#pragma once
#include "gfx/gl_util.h"
#include "gfx/types.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace gfx {

// GPU texture of a decoded image (premultiplied RGBA, mipmapped).
struct Texture {
    GLuint id = 0;
    int w = 0, h = 0;
    explicit operator bool() const { return id != 0; }
};

// Glass material parameters (see shaders/glass_fs.glsl).
struct GlassStyle {
    Color tint = Color::white();
    float tintAmount = 0.35f;
    float saturation = 1.7f;
    float brightness = 1.0f;
    Color rim = Color::white(1.0f);  // edge light colour; alpha scales it
    float frost = 1.0f;      // blur: 0 = clear, 0.38 = lens glass (sigma 6), 1 = frosted (sigma 16)
    float refract = 0.0f;    // lens strength 0..1 (0 = flat frosted panel, default 0.6)
    float chroma = 0.0f;     // chromatic aberration at the lens rim, 0..1
    float veil = 0.05f;      // white veil over the glass
    bool dark = true;        // dark appearance (edge light / hairline strengths)
    bool edgeLight = true;   // false: no built-in rim (the caller draws its own)
    // With compositor blur (setSeeThrough): tint opacity over the real backdrop
    // (< 0: tintAmount). Frost, lens and saturation are then the compositor's.
    float seeAmount = -1;
};

// The person's glass (System Settings > Appearance): every glass style drawn is adjusted by it, so
// the whole desktop goes clearer, more lens-like or more frosted together. Multipliers, 1 = as drawn.
struct GlassTuning {
    float tint = 1;         // tint and see-through tint opacity (how milky)
    float frost = 1;        // blur
    float refract = 1;      // lens strength at the rim
    float chroma = 1;       // colour fringes at the rim
    float rim = 1;          // edge light
    float veil = 1;         // white veil
    float saturation = 1;   // vibrancy of what shows through
    bool edges = true;      // false: no edge light at all
    Color color = Color::white();   // a colour the glass leans to (the accent)...
    float colorAmount = 0;          // ...this much (0..1)
};
void setGlassTuning(const GlassTuning& t);
const GlassTuning& glassTuning();

// Immediate-mode 2D renderer. All coordinates are logical pixels with a
// top-left origin; the scene is drawn into an offscreen target so that glass
// panels can sample a blurred copy of whatever was drawn beneath them.
class Renderer {
public:
    bool init();
    void resize(int physW, int physH, float scale);
    float width() const { return w_; }
    float height() const { return h_; }
    float scale() const { return scale_; }

    // transparent: start from (0,0,0,0) instead of opaque black (windows
    // with see-through margins, layer surfaces). Output is premultiplied.
    void beginFrame(bool transparent = false);
    void endFrame();                 // copies the scene to the window surface
    // Cross-fades (light / dark switched): keepFrame() keeps a copy of the last frame drawn (call it
    // between frames, before the next beginFrame clears the scene); drawKeptFrame(a) draws that copy
    // over what this frame drew, at opacity a (1 = only the old frame .. 0 = only the new). Nothing is
    // drawn once the size has changed. dropKeptFrame() frees it.
    void keepFrame();
    void drawKeptFrame(float a);
    void dropKeptFrame();
    bool hasKeptFrame() const { return kept_.tex != 0; }
    void clear(Color c = Color::black(0));   // clears the scene (inside the clip)

    // Several surfaces can share one screen-space layout: setScreen gives the
    // whole output's logical size (for the wallpaper), setOrigin where this
    // surface's top-left sits on it. All draw calls take screen coordinates.
    void setScreen(float w, float h) { if (w != sw_ || h != sh_) { sw_ = w; sh_ = h; wallDirty_ = true; } }
    void setOrigin(float x, float y) { flush(); ox_ = x; oy_ = y; applyScissor(); }
    float originX() const { return ox_; }
    float originY() const { return oy_; }

    void drawWallpaper();
    // Gaussian-blurs the current scene (sigma 6 and 16 px) so later
    // glass() calls can show what is beneath them.
    void captureBackdrop();
    // whether captureBackdrop() ran during this frame: glass that samples the backdrop must not use a
    // copy from an earlier frame (it would hold that glass itself, and refract it again every frame)
    bool backdropCurrent() const { return capFrame_ == frame_; }
    // the capture is out of date (more was drawn since): the next glass control captures again
    void forgetBackdrop() { capFrame_ = 0; }
    // Scales the frosted blur radius (1 = sigma 16 px).
    void setBlurScale(float k) { blurScale_ = k; }
    // The compositor blurs what is behind the surface (ext-background-effect):
    // glass() then replaces what was drawn under it with its translucent tint
    // and rim only, and records its rect (surface coordinates) for the region.
    void setSeeThrough(bool on) { seeThrough_ = on; }
    bool seeThrough() const { return seeThrough_; }
    // Lite graphics (GPUs that can't keep up, platform::Display::lite()): no Gaussian passes at all.
    // captureBackdrop() and blurShape() do nothing; glass() is a flat, nearly opaque frosted panel
    // with the same tint and rim (as over the compositor's blur, but covering). Starts on with
    // VELOCITY_GRAPHICS=lite.
    void setLite(bool on) { lite_ = on; }
    bool lite() const { return lite_; }
    const std::vector<Rect>& glassRects() const { return glassRects_; }

    void rect(const Rect& r, float radius, Color c) { rectGradient(r, radius, c, c); }
    void rectGradient(const Rect& r, float radius, Color top, Color bottom);
    void rectBorder(const Rect& r, float radius, Color fill, float border, Color borderCol);
    // a straight line with round caps (spinner spokes)
    void line(float x0, float y0, float x1, float y1, float width, Color c);
    // Light rim stroke: border alpha is c.a * hi at the top, lo along the
    // sides and 0.75 hi at the bottom (window / Dock edge light).
    void rim(const Rect& r, float radius, float width, Color c, float hi, float lo);
    // Border whose alpha follows 4 stops (at 0, p1, p2, 1), top to bottom or
    // corner to corner (top-left to bottom-right).
    void rimGradient(const Rect& r, float radius, float width, Color c,
                     const float stops[4], float p1, float p2, bool diagonal);
    // cut (w > 0): nothing inside that rounded rect (cutRadius), only around it
    void shadow(const Rect& r, float radius, float blur, Color c, const Rect& cut = {}, float cutRadius = 0);
    // Clears what was drawn in the corners of the rounded rect outside its curve (a window's corners:
    // a square toolbar or panel must not stick out of them); then `after` runs clipped to each corner
    // (to draw the window's shadow there again).
    void clipCorners(const Rect& r, float radius, const std::function<void()>& after = {});
    void glass(const Rect& r, float radius, const GlassStyle& g);
    // Liquid glass: the smooth union of up to 6 rounded rects, which pull
    // together and merge like drops of water within `k` px of each other
    // (sphere's Spotlight). The first shape sets the lens thickness.
    struct Blob { Rect r; float radius; };
    void glassBlobs(const std::vector<Blob>& blobs, float k, const GlassStyle& g);
    // Blur what is already drawn inside a shape, keeping its transparency: panels blur in as they
    // appear and out as they go (amount 0 = sharp .. 1 = the frosted sigma). Captures the backdrop.
    void blurShape(const Rect& r, float radius, float amount);
    void blurBlobs(const std::vector<Blob>& blobs, float k, float amount);
    // Scales what is already drawn inside the rounded rect by (1 - coverage):
    // a hole down to whatever the compositor shows behind the surface.
    void erase(const Rect& r, float radius);
    void icon(const Rect& r, int id, Color mono = Color::white());
    // window button: kind 0 close, 1 minimise, 2 zoom,
    // 3 inactive (light mode), 4 inactive (dark mode); glyph = hover symbol.
    void trafficLight(const Rect& r, int kind, bool glyph);
    void image(const Rect& r, GLuint tex, float radius);

    // Decodes PNG/JPEG/... (gdk-pixbuf) into a cached texture. With fitW/fitH
    // the image is decoded already scaled to cover that size (keeps aspect).
    // Returns an empty Texture if the file can't be read; failures are cached.
    Texture loadImage(const std::string& path, int fitW = 0, int fitH = 0, bool contain = false);
    // The same, decoded on a background thread (through the shared freedesktop thumbnail cache,
    // ~/.cache/thumbnails, when the size is thumbnail-sized): an empty Texture until it is ready.
    // Call takeDecoded() every tick and redraw when it returns true.
    Texture loadImageAsync(const std::string& path, int fitW, int fitH, bool contain = false);
    bool takeDecoded();
    // A texture whose pixels change every frame (a movie playing): RGBA rows, top first. Same size:
    // updated in place; another size: made again. dropStream frees it.
    void streamPixels(Texture& t, int w, int h, const unsigned char* rgba);
    void dropStream(Texture& t);
    bool decoding() const;   // images still queued
    // Draws only the alpha of `tex` filled with `c` (monochrome symbols/SVGs).
    void mask(const Rect& r, GLuint tex, Color c);
    // Photo wallpaper instead of the procedural one ("" = procedural).
    void setWallpaperImage(const std::string& path) { if (path != wallPath_ ||
                                                          wallFailed_) { wallPath_ = path; wallFailed_ =
        false; wallDirty_ = true; } }
    // How the photo fills the screen. Span: one picture across every screen; `span` is the whole
    // desktop's box in this screen's coordinates (logical px), so each screen shows its own part.
    void setWallpaperFit(WallFit fit, Rect span = {}) {
        if (fit == wallFit_ && span.x == wallSpan_.x && span.y == wallSpan_.y && span.w == wallSpan_.w &&
            span.h == wallSpan_.h) return;
        wallFit_ = fit;
        wallSpan_ = span;
        wallDirty_ = true;
    }

    void pushClip(const Rect& r);
    void popClip();
    // Draws what follows zoomed by `s` about (px, py), then shifted by (dx, dy), on top of
    // the transform already in force (animations: a dialog zooming in, a row gliding).
    void pushTransform(float s, float px, float py, float dx = 0, float dy = 0);
    void popTransform();
    bool transformed() const { return xf_.s != 1 || xf_.tx != 0 || xf_.ty != 0; }
    Rect mapRect(const Rect& r) const { return {r.x * xf_.s + xf_.tx, r.y * xf_.s + xf_.ty, r.w * xf_.s, r.h * xf_.s}; }
    void setOpacity(float o) { flush(); opacity_ = o; }
    float opacity() const { return opacity_; }

    // Text glyph quads are batched and flushed before the next non-text draw.
    void setAtlas(GLuint tex) { atlas_ = tex; }
    void glyphQuad(float x0, float y0, float x1, float y1,
                   float u0, float v0, float u1, float v1, Color c);
    void flush();

    bool screenshot(const std::string& path);
    // Part of the scene (logical rect), RGBA, box-filtered down to at most maxW px wide.
    bool snapshot(const std::string& path, const Rect& crop, int maxW);
    // Top-down RGBA pixels of a horizontal band [y0, y0+h) in logical coordinates.
    bool readSceneBand(int y0, int h, int& outW, int& outH, int& outPy0, std::vector<unsigned char>& rgba);
    // Draws something off screen and reads it back: paint() draws into the box (0, 0, w, h) (logical px,
    // window coordinates) on a transparent background. Premultiplied ARGB (wl_shm's ARGB8888), physical
    // px, top row first; pw / ph get the size. Call between frames (it uses the scene target, which the
    // next frame clears).
    std::vector<uint32_t> paintPixels(float w, float h, const std::function<void()>& paint, int& pw, int& ph);
    // Forgets cached images whose path starts with `path` (a file that was replaced or removed).
    void dropImage(const std::string& path);
    std::string glRendererName() const;

private:
    void quad(Program& p, const Rect& r);
    void fullscreen(Program& p);
    void bindScene();
    void applyScissor();
    void bakeWallpaper();

    float heavySigma() const { return 16.0f * blurScale_; }
    static constexpr float kLightSigma = 6.0f;
    static constexpr float kLiteTint = 0.9f;   // lite glass: how much the tint covers

    Program rrect_, shadow_, glass_, icon_, image_, text_, blit_, down_, gauss_, light_, wallpaper_;
    GLuint quadVao_ = 0, quadVbo_ = 0, textVao_ = 0, textVbo_ = 0, atlas_ = 0;
    RenderTarget scene_, wall_, sharp_, kept_;
    RenderTarget halfA_, halfB_, quarterA_, quarterB_;   // light / heavy blur + scratch
    float blurScale_ = 1.0f;
    int pw_ = 0, ph_ = 0;
    float w_ = 0, h_ = 0, scale_ = 1, opacity_ = 1;
    float ox_ = 0, oy_ = 0, sw_ = 0, sh_ = 0;   // origin on the screen, screen size (0 = own size)
    bool wallDirty_ = true;
    bool seeThrough_ = false;
    bool lite_ = false;
    unsigned long frame_ = 1, capFrame_ = 0;   // beginFrame() count, and the frame of the last capture
    std::vector<Rect> glassRects_;
    bool blurOnly_ = false;
    void glassUniforms(const Rect& r, float radius, const GlassStyle& g);
    std::vector<Rect> clips_;
    struct Xf { float s = 1, tx = 0, ty = 0; };
    Xf xf_;
    std::vector<Xf> xfs_;
    struct TV { float x, y, u, v, r, g, b, a; };
    std::vector<TV> text_verts_;
    std::unordered_map<std::string, Texture> images_;
    struct ImageJobs;
    std::shared_ptr<ImageJobs> jobs_;
    Texture upload(int w, int h, const unsigned char* rgbaBottomUp);
    std::string wallPath_;
    bool wallFailed_ = false;
    WallFit wallFit_ = WallFit::Fill;
    Rect wallSpan_;
};

} // namespace gfx
