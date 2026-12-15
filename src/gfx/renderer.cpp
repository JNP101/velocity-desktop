#include "gfx/renderer.h"
#include <cstdlib>
#include <cstring>
#include "shaders_embedded.h"
#include <cstdio>
#include <png.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <cmath>
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <set>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace gfx {

// Splices the shared shape library (continuous corners) into a shader.
static std::string withLib(const char* src) {
    std::string s = src;
    const std::string tag = "//@lib_shape";
    if (auto p = s.find(tag); p != std::string::npos) s.replace(p, tag.size(), shaders::lib_shape);
    return s;
}

bool Renderer::init() {
    using namespace shaders;
    bool ok = rrect_.build("rrect", quad_vs, withLib(rrect_fs).c_str()) &&
              shadow_.build("shadow", quad_vs, withLib(shadow_fs).c_str()) &&
              glass_.build("glass", quad_vs, withLib(glass_fs).c_str()) &&
              icon_.build("icon", quad_vs, icon_fs) &&
              image_.build("image", quad_vs, withLib(image_fs).c_str()) &&
              text_.build("text", text_vs, text_fs) &&
              blit_.build("blit", fs_vs, blit_fs) &&
              down_.build("kawase_down", fs_vs, kawase_down_fs) &&
              gauss_.build("gauss", fs_vs, gauss_fs) &&
              light_.build("light", quad_vs, light_fs) &&
              wallpaper_.build("wallpaper", fs_vs, wallpaper_fs);
    if (!ok) return false;
    if (const char* g = getenv("VELOCITY_GRAPHICS"); g && !strcmp(g, "lite")) lite_ = true;

    const float unit[] = {0, 0, 1, 0, 0, 1, 1, 1};
    glGenVertexArrays(1, &quadVao_);
    glBindVertexArray(quadVao_);
    glGenBuffers(1, &quadVbo_);
    glBindBuffer(GL_ARRAY_BUFFER, quadVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof unit, unit, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

    glGenVertexArrays(1, &textVao_);
    glBindVertexArray(textVao_);
    glGenBuffers(1, &textVbo_);
    glBindBuffer(GL_ARRAY_BUFFER, textVbo_);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(TV), (void*)offsetof(TV, x));
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(TV), (void*)offsetof(TV, u));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(TV), (void*)offsetof(TV, r));
    glBindVertexArray(0);

    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);   // premultiplied alpha everywhere
    return true;
}

std::string Renderer::glRendererName() const {
    const char* r = (const char*)glGetString(GL_RENDERER);
    return r ? r : "unknown";
}

void Renderer::resize(int physW, int physH, float scale) {
    if (physW == pw_ && physH == ph_ && scale == scale_) return;
    if (physW <= 0 || physH <= 0) return;   // a surface not configured yet (a pre-warmed overlay): no 0x0 targets
    pw_ = physW;
    ph_ = physH;
    scale_ = scale;
    w_ = physW / scale;
    h_ = physH / scale;
    scene_.create(pw_, ph_);
    sharp_.create(pw_, ph_);
    int hw = std::max(1, pw_ / 2), hh = std::max(1, ph_ / 2);
    int qw = std::max(1, pw_ / 4), qh = std::max(1, ph_ / 4);
    halfA_.create(hw, hh);
    halfB_.create(hw, hh);
    quarterA_.create(qw, qh);
    quarterB_.create(qw, qh);
    wallDirty_ = true;   // baked lazily, on the first drawWallpaper()
}

// premultiplied RGBA, rows bottom-up (the image shader samples with a flipped v)
static void toRgba(GdkPixbuf* pb, int& w, int& h, std::vector<unsigned char>& buf) {
    w = gdk_pixbuf_get_width(pb);
    h = gdk_pixbuf_get_height(pb);
    int n = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
    bool alpha = gdk_pixbuf_get_has_alpha(pb);
    const guchar* px = gdk_pixbuf_read_pixels(pb);
    buf.resize((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
        const guchar* src = px + (size_t)y * stride;
        unsigned char* dst = buf.data() + (size_t)(h - 1 - y) * w * 4;
        for (int x = 0; x < w; x++, src += n, dst += 4) {
            unsigned a = alpha ? src[3] : 255;
            dst[0] = (unsigned char)((src[0] * a + 127) / 255);
            dst[1] = (unsigned char)((src[1] * a + 127) / 255);
            dst[2] = (unsigned char)((src[2] * a + 127) / 255);
            dst[3] = (unsigned char)a;
        }
    }
}

// decoded at "cover" (or "contain") size: a 6K photo never sits in RAM at full size
static GdkPixbuf* decodeAt(const std::string& path, int fitW, int fitH, bool contain, GError** err) {
    int iw = 0, ih = 0;
    if (contain && fitW > 0 && fitH > 0) return gdk_pixbuf_new_from_file_at_size(path.c_str(), fitW, fitH, err);
    if (fitW > 0 && fitH > 0 && gdk_pixbuf_get_file_info(path.c_str(), &iw, &ih) && iw > 0 && ih > 0) {
        double s = std::min(1.0, std::max((double)fitW / iw, (double)fitH / ih));
        return gdk_pixbuf_new_from_file_at_scale(path.c_str(), (int)std::ceil(iw * s), (int)std::ceil(ih * s), TRUE,
                                                 err);
    }
    return gdk_pixbuf_new_from_file(path.c_str(), err);
}

// ... and turned upright from its EXIF orientation (camera photos), at every size
static GdkPixbuf* decodeScaled(const std::string& path, int fitW, int fitH, bool contain, GError** err) {
    GdkPixbuf* pb = decodeAt(path, fitW, fitH, contain, err);
    if (pb) {
        GdkPixbuf* o = gdk_pixbuf_apply_embedded_orientation(pb);
        g_object_unref(pb);
        pb = o;
    }
    return pb;
}

Texture Renderer::upload(int w, int h, const unsigned char* px) {
    Texture t;
    t.w = w;
    t.h = h;
    glGenTextures(1, &t.id);
    glBindTexture(GL_TEXTURE_2D, t.id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

void Renderer::streamPixels(Texture& t, int w, int h, const unsigned char* px) {
    if (t && (t.w != w || t.h != h)) dropStream(t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (!t) {
        t.w = w;
        t.h = h;
        glGenTextures(1, &t.id);
        glBindTexture(GL_TEXTURE_2D, t.id);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return;
    }
    glBindTexture(GL_TEXTURE_2D, t.id);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

void Renderer::dropStream(Texture& t) {
    if (t.id) glDeleteTextures(1, &t.id);
    t = {};
}

static std::string imageKey(const std::string& path, int fitW, int fitH, bool contain) {
    return path + "@" + std::to_string(fitW) + "x" + std::to_string(fitH) + (contain ? "c" : "");
}

Texture Renderer::loadImage(const std::string& path, int fitW, int fitH, bool contain) {
    std::string key = imageKey(path, fitW, fitH, contain);
    if (auto it = images_.find(key); it != images_.end()) return it->second;
    Texture t;
    GError* err = nullptr;
    GdkPixbuf* pb = decodeScaled(path, fitW, fitH, contain, &err);
    if (!pb) {
        fprintf(stderr, "[gfx] can't load %s: %s\n", path.c_str(), err ? err->message : "?");
        if (err) g_error_free(err);
        images_[key] = t;
        return t;
    }
    std::vector<unsigned char> buf;
    int w, h;
    toRgba(pb, w, h, buf);
    g_object_unref(pb);
    t = upload(w, h, buf.data());
    images_[key] = t;
    return t;
}

// ------------------------------------------------------------ background decoding
// freedesktop thumbnail spec: ~/.cache/thumbnails/{normal 128, large 256, x-large 512}/md5(uri).png,
// valid while its Thumb::MTime matches the file. Shared with Nautilus, Dolphin, GNOME...
static GdkPixbuf* cachedThumbnail(const std::string& path, int want) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return nullptr;
    const char* dir = want <= 128 ? "normal" : want <= 256 ? "large" : want <= 512 ? "x-large" : nullptr;
    if (!dir) return nullptr;
    int size = want <= 128 ? 128 : want <= 256 ? 256 : 512;
    gchar* uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
    if (!uri) return nullptr;
    gchar* md5 = g_compute_checksum_for_string(G_CHECKSUM_MD5, uri, -1);
    std::string base = std::string(g_get_user_cache_dir()) + "/thumbnails/" + dir;
    std::string file = base + "/" + md5 + ".png";
    std::string mtime = std::to_string((long long)st.st_mtime);
    GdkPixbuf* pb = gdk_pixbuf_new_from_file(file.c_str(), nullptr);
    if (pb) {
        const char* m = gdk_pixbuf_get_option(pb, "tEXt::Thumb::MTime");
        if (!m || mtime != m) {
            g_object_unref(pb);
            pb = nullptr;
        }
    }
    if (!pb) {   // make one: decoded at the thumbnail size, saved for next time (and for other apps)
        pb = gdk_pixbuf_new_from_file_at_size(path.c_str(), size, size, nullptr);
        if (pb) {
            GdkPixbuf* o = gdk_pixbuf_apply_embedded_orientation(pb);
            g_object_unref(pb);
            pb = o;
            int iw = 0, ih = 0;
            gdk_pixbuf_get_file_info(path.c_str(), &iw, &ih);
            // a picture smaller than the thumbnail isn't worth caching
            if (iw > size || ih > size) {
                g_mkdir_with_parents(base.c_str(), 0700);
                std::string tmp = file + "." + std::to_string(getpid()) + ".part";
                std::string w = std::to_string(iw), h = std::to_string(ih);
                if (gdk_pixbuf_save(pb, tmp.c_str(), "png", nullptr, "tEXt::Thumb::URI", uri, "tEXt::Thumb::MTime",
                                    mtime.c_str(),
                                    "tEXt::Thumb::Image::Width", w.c_str(), "tEXt::Thumb::Image::Height", h.c_str(),
                                    "tEXt::Software", "Velocity OS", nullptr))
                    rename(tmp.c_str(), file.c_str());
                else unlink(tmp.c_str());
            }
        }
    }
    g_free(md5);
    g_free(uri);
    return pb;
}

struct Renderer::ImageJobs {
    struct Job { std::string key, path; int w, h; bool contain; };
    struct Done { std::string key; int w = 0, h = 0; std::vector<unsigned char> px; };
    std::mutex m;
    std::condition_variable cv;
    std::deque<Job> queue;
    std::vector<Done> done;
    std::set<std::string> busy;   // queued or decoding
    bool stop = false;

    static void work(std::shared_ptr<ImageJobs> self) {
        for (;;) {
            Job j;
            {
                std::unique_lock<std::mutex> l(self->m);
                self->cv.wait(l, [&] { return self->stop || !self->queue.empty(); });
                if (self->stop) return;
                // newest first: what was just scrolled into view
                j = std::move(self->queue.back());
                self->queue.pop_back();
            }
            Done d;
            d.key = j.key;
            int want = std::max(j.w, j.h);
            GdkPixbuf* pb = j.w > 0 && want <= 512 ? cachedThumbnail(j.path, want) : nullptr;
            if (pb && !j.contain) {   // cover-crop size from the thumbnail
                int iw = gdk_pixbuf_get_width(pb), ih = gdk_pixbuf_get_height(pb);
                double s = std::max((double)j.w / iw, (double)j.h / ih);
                if (s < 1) {
                    GdkPixbuf* sc = gdk_pixbuf_scale_simple(pb, std::max(1, (int)std::ceil(iw * s)),
                                                            std::max(1, (int)std::ceil(ih * s)),
                                                            GDK_INTERP_BILINEAR);
                    g_object_unref(pb);
                    pb = sc;
                }
            }
            if (!pb) pb = decodeScaled(j.path, j.w, j.h, j.contain, nullptr);
            if (pb) {
                toRgba(pb, d.w, d.h, d.px);
                g_object_unref(pb);
            }
            std::lock_guard<std::mutex> l(self->m);
            self->done.push_back(std::move(d));
        }
    }
};

Texture Renderer::loadImageAsync(const std::string& path, int fitW, int fitH, bool contain) {
    std::string key = imageKey(path, fitW, fitH, contain);
    if (auto it = images_.find(key); it != images_.end()) return it->second;
    if (!jobs_) {
        jobs_ = std::make_shared<ImageJobs>();
        unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 3u);
        for (unsigned i = 0; i < n; i++) std::thread(ImageJobs::work, jobs_).detach();
    }
    std::lock_guard<std::mutex> l(jobs_->m);
    if (jobs_->busy.insert(key).second) {
        jobs_->queue.push_back({key, path, fitW, fitH, contain});
        jobs_->cv.notify_one();
    }
    return {};
}

bool Renderer::takeDecoded() {
    if (!jobs_) return false;
    std::vector<ImageJobs::Done> done;
    {
        std::lock_guard<std::mutex> l(jobs_->m);
        done.swap(jobs_->done);
        for (auto& d : done) jobs_->busy.erase(d.key);
    }
    for (auto& d : done) {
        if (d.w <= 0) {
            fprintf(stderr, "[gfx] can't load %s\n", d.key.c_str());
            images_[d.key] = {};
        } else {
            images_[d.key] = upload(d.w, d.h, d.px.data());
        }
    }
    return !done.empty();
}

bool Renderer::decoding() const {
    if (!jobs_) return false;
    std::lock_guard<std::mutex> l(jobs_->m);
    return !jobs_->busy.empty();
}

// Bakes the wallpaper for the whole screen (not just this surface) so every
// surface on the output shows the same picture at the same place.
void Renderer::bakeWallpaper() {
    wallDirty_ = false;
    float sw = sw_ > 0 ? sw_ : w_, sh = sh_ > 0 ? sh_ : h_;
    int bw = std::max(1, (int)std::lround(sw * scale_)), bh = std::max(1, (int)std::lround(sh * scale_));
    wall_.create(bw, bh);
    glBindFramebuffer(GL_FRAMEBUFFER, wall_.fbo);
    glViewport(0, 0, bw, bh);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    bool done = false;
    if (!wallPath_.empty()) {
        // the area the picture is laid out in: this screen, or the whole desktop when it spans
        Rect area{0, 0, sw, sh};
        if (wallFit_ == WallFit::Span && wallSpan_.w > 0 && wallSpan_.h > 0) area = wallSpan_;
        int aw = std::max(1, (int)std::lround(area.w * scale_)), ah = std::max(1, (int)std::lround(area.h * scale_));
        Texture t;
        switch (wallFit_) {
        case WallFit::Fit: t = loadImage(wallPath_, aw, ah, true); break;
        case WallFit::Center:
        case WallFit::Tile: t = loadImage(wallPath_); break;   // at its own size
        default: t = loadImage(wallPath_, aw, ah); break;     // covers the area
        }
        if (t) {
            glClearColor(0.11f, 0.11f, 0.12f, 1);   // what Fit / Center leave uncovered
            glClear(GL_COLOR_BUFFER_BIT);
            float o = opacity_, w = w_, h = h_, ox = ox_, oy = oy_;
            Xf xf = xf_;
            xf_ = {};
            opacity_ = 1; w_ = sw; h_ = sh; ox_ = oy_ = 0;
            auto centred = [&](float dw, float dh) {
                return Rect{area.x + (area.w - dw) / 2, area.y + (area.h - dh) / 2, dw, dh};
            };
            switch (wallFit_) {
            case WallFit::Stretch: image(area, t.id, 0); break;
            case WallFit::Fit: {
                float k = std::min(area.w / t.w, area.h / t.h);
                image(centred(t.w * k, t.h * k), t.id, 0);
                break;
            }
            case WallFit::Center: image(centred(t.w / scale_, t.h / scale_), t.id, 0); break;
            case WallFit::Tile: {
                float dw = std::max(1.f, t.w / scale_), dh = std::max(1.f, t.h / scale_);
                while ((sw / dw) * (sh / dh) > 4096) dw *= 2, dh *= 2;   // a tiny pattern: fewer, bigger tiles
                for (float y = 0; y < sh; y += dh)
                    for (float x = 0; x < sw; x += dw) image({x, y, dw, dh}, t.id, 0);
                break;
            }
            default: {   // Fill, Span: cover the area, centred
                float k = std::max(area.w / t.w, area.h / t.h);
                image(centred(t.w * k, t.h * k), t.id, 0);
                break;
            }
            }
            flush();
            opacity_ = o; w_ = w; h_ = h; ox_ = ox; oy_ = oy;
            xf_ = xf;
            done = true;
        } else {
            wallFailed_ = true;   // unreadable: the procedural scene (tried again when the path is set anew)
        }
    }
    if (!done) {
        wallpaper_.use();
        wallpaper_.set("uRes", (float)bw, (float)bh);
        fullscreen(wallpaper_);
    }
    glEnable(GL_BLEND);
    bindScene();
}

void Renderer::bindScene() {
    glBindFramebuffer(GL_FRAMEBUFFER, scene_.fbo);
    glViewport(0, 0, pw_, ph_);
    applyScissor();
}

void Renderer::beginFrame(bool transparent) {
    frame_++;
    clips_.clear();
    glassRects_.clear();
    opacity_ = 1;
    xf_ = {};
    xfs_.clear();
    bindScene();
    glClearColor(0, 0, 0, transparent ? 0.f : 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
}

void Renderer::clear(Color c) {
    flush();
    glClearColor(c.r * c.a, c.g * c.a, c.b * c.a, c.a);
    glClear(GL_COLOR_BUFFER_BIT);
}

void Renderer::endFrame() {
    flush();
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, scene_.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBlitFramebuffer(0, 0, pw_, ph_, 0, 0, pw_, ph_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Renderer::keepFrame() {
    if (pw_ <= 0 || ph_ <= 0 || !scene_.fbo) return;
    flush();
    if (kept_.w != pw_ || kept_.h != ph_ || !kept_.fbo) kept_.create(pw_, ph_);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, scene_.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, kept_.fbo);
    glBlitFramebuffer(0, 0, pw_, ph_, 0, 0, pw_, ph_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void Renderer::drawKeptFrame(float a) {
    if (!kept_.tex || kept_.w != pw_ || kept_.h != ph_ || a <= 0) return;
    flush();
    auto clips = clips_;
    Xf xf = xf_;
    float o = opacity_;
    clips_.clear();
    xf_ = {};
    bindScene();   // (the whole surface: no clip)
    opacity_ = std::min(a, 1.f);
    image({ox_, oy_, w_, h_}, kept_.tex, 0);
    flush();
    opacity_ = o;
    xf_ = xf;
    clips_ = clips;
    applyScissor();
}

void Renderer::dropKeptFrame() { kept_.destroy(); }

void Renderer::fullscreen(Program& p) {
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Renderer::quad(Program& p, const Rect& r) {
    p.set("uRect", r.x, r.y, r.w, r.h);
    p.set("uView", w_, h_);
    p.set("uOrigin", ox_, oy_);
    p.set("uXform", xf_.s, xf_.s, xf_.tx, xf_.ty);
    p.set("uScale", scale_);
    p.set("uOpacity", opacity_);
    glBindVertexArray(quadVao_);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Renderer::drawWallpaper() {
    flush();
    if (wallDirty_) bakeWallpaper();
    glDisable(GL_BLEND);
    float o = opacity_;
    opacity_ = 1;
    image({0, 0, sw_ > 0 ? sw_ : w_, sh_ > 0 ? sh_ : h_}, wall_.tex, 0);
    opacity_ = o;
    glEnable(GL_BLEND);
}

// The backdrop is blurred with a Gaussian: sigma ~6 px behind lens glass
// and 16 px behind frosted surfaces. Both are kept: a light copy at half
// resolution and a heavy one at quarter resolution, each a separable Gaussian
// pass pair; glass() blends sharp / light / heavy for any sigma in between.
void Renderer::captureBackdrop() {
    capFrame_ = frame_;
    if (lite_) return;   // glass is drawn flat: nothing samples the copies
    flush();
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    // sharp copy of the scene (clear glass, lens rim)
    glBindFramebuffer(GL_READ_FRAMEBUFFER, scene_.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, sharp_.fbo);
    glBlitFramebuffer(0, 0, pw_, ph_, 0, 0, pw_, ph_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glActiveTexture(GL_TEXTURE0);

    auto down = [&](const RenderTarget& src, RenderTarget& dst) {
        down_.use();
        down_.set("uTex", 0);
        down_.set("uOffset", 1.0f);
        down_.set("uHalfPixel", 0.5f / src.w, 0.5f / src.h);
        glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
        glViewport(0, 0, dst.w, dst.h);
        glBindTexture(GL_TEXTURE_2D, src.tex);
        fullscreen(down_);
    };
    auto blur = [&](RenderTarget& a, RenderTarget& tmp, float sigmaTexels) {
        gauss_.use();
        gauss_.set("uTex", 0);
        gauss_.set("uSigma", sigmaTexels);
        glBindFramebuffer(GL_FRAMEBUFFER, tmp.fbo);
        glViewport(0, 0, tmp.w, tmp.h);
        glBindTexture(GL_TEXTURE_2D, a.tex);
        gauss_.set("uStep", 1.0f / a.w, 0.0f);
        fullscreen(gauss_);
        glBindFramebuffer(GL_FRAMEBUFFER, a.fbo);
        glBindTexture(GL_TEXTURE_2D, tmp.tex);
        gauss_.set("uStep", 0.0f, 1.0f / tmp.h);
        fullscreen(gauss_);
    };
    // What the down-sample (~1.75 source texels^2) and the glass's B-spline read (1/3 texel^2) blur
    // already, in texels of the half / quarter copy: the Gaussians do the rest.
    constexpr float kHave = 1.75f / 4 + 1.f / 3;
    auto rest = [&](float sigmaTexels) { return std::sqrt(std::max(0.25f, sigmaTexels * sigmaTexels - kHave)); };
    // light: scene -> half -> gaussian(sigma L)
    down(scene_, halfA_);
    blur(halfA_, halfB_, rest(kLightSigma * scale_ / 2));
    // heavy: light -> quarter -> gaussian(sqrt(H^2 - L^2))
    float heavy = heavySigma();
    down(halfA_, quarterA_);
    blur(quarterA_, quarterB_, rest(std::sqrt(std::max(1.f, heavy * heavy - kLightSigma * kLightSigma)) * scale_ / 4));
    glEnable(GL_BLEND);
    bindScene();
}

void Renderer::rectGradient(const Rect& r, float radius, Color top, Color bottom) {
    flush();
    rrect_.use();
    rrect_.set("uSegMode", 0.f);
    rrect_.set("uBox", r.x, r.y, r.w, r.h);
    rrect_.set("uRadius", radius);
    rrect_.set("uColA", top.r, top.g, top.b, top.a);
    rrect_.set("uColB", bottom.r, bottom.g, bottom.b, bottom.a);
    rrect_.set("uBorder", 0.f);
    rrect_.set("uRimMode", 0.f);
    quad(rrect_, r.inset(-1));
}

void Renderer::line(float x0, float y0, float x1, float y1, float width, Color c) {
    flush();
    rrect_.use();
    rrect_.set("uSegMode", 1.f);
    rrect_.set("uSeg", x0, y0, x1, y1);
    rrect_.set("uRadius", width / 2);
    rrect_.set("uColA", c.r, c.g, c.b, c.a);
    float pad = width / 2 + 1;
    quad(rrect_, {std::min(x0, x1) - pad, std::min(y0, y1) - pad, std::fabs(x1 - x0) + 2 * pad,
                  std::fabs(y1 - y0) + 2 * pad});
    rrect_.set("uSegMode", 0.f);
}

void Renderer::rectBorder(const Rect& r, float radius, Color fill, float border, Color bc) {
    flush();
    rrect_.use();
    rrect_.set("uSegMode", 0.f);
    rrect_.set("uBox", r.x, r.y, r.w, r.h);
    rrect_.set("uRadius", radius);
    rrect_.set("uColA", fill.r, fill.g, fill.b, fill.a);
    rrect_.set("uColB", fill.r, fill.g, fill.b, fill.a);
    rrect_.set("uBorder", border);
    rrect_.set("uBorderCol", bc.r, bc.g, bc.b, bc.a);
    rrect_.set("uRimMode", 0.f);
    quad(rrect_, r.inset(-1));
}

void Renderer::rimGradient(const Rect& r, float radius, float width, Color c,
                           const float stops[4], float p1, float p2, bool diagonal) {
    flush();
    rrect_.use();
    rrect_.set("uSegMode", 0.f);
    rrect_.set("uBox", r.x, r.y, r.w, r.h);
    rrect_.set("uRadius", radius);
    rrect_.set("uColA", 0.f, 0.f, 0.f, 0.f);
    rrect_.set("uColB", 0.f, 0.f, 0.f, 0.f);
    rrect_.set("uBorder", width);
    rrect_.set("uBorderCol", c.r, c.g, c.b, c.a);
    rrect_.set("uRimMode", diagonal ? 2.f : 1.f);
    rrect_.set("uRimStops", stops[0], stops[1], stops[2], stops[3]);
    rrect_.set("uRimPos", p1, p2);
    quad(rrect_, r.inset(-1));
}

void Renderer::rim(const Rect& r, float radius, float width, Color c, float hi, float lo) {
    const float st[4] = {hi, lo, lo, hi * 0.75f};
    rimGradient(r, radius, width, c, st, 0.35f, 0.65f, false);
}

void Renderer::shadow(const Rect& r, float radius, float blur, Color c, const Rect& cut, float cutRadius) {
    flush();
    shadow_.use();
    shadow_.set("uBox", r.x, r.y, r.w, r.h);
    shadow_.set("uRadius", radius);
    shadow_.set("uBlur", blur);
    shadow_.set("uColor", c.r, c.g, c.b, c.a);
    shadow_.set("uCut", cut.x, cut.y, cut.w, cut.h);
    shadow_.set("uCutRadius", cutRadius);
    quad(shadow_, r.inset(-blur * 1.6f));
}

void Renderer::clipCorners(const Rect& r, float radius, const std::function<void()>& after) {
    float rad = std::min(radius, std::min(r.w, r.h) / 2);
    if (rad <= 0) return;
    float c = std::ceil(rad) + 1;   // a corner's box, a pixel more than the curve
    const Rect boxes[4] = {{r.x, r.y, c, c}, {r.right() - c, r.y, c, c}, {r.x, r.bottom() - c, c, c},
                           {r.right() - c, r.bottom() - c, c, c}};
    // keep what is inside the curve: scale what is there by the shape's coverage
    flush();
    glBlendFunc(GL_ZERO, GL_SRC_ALPHA);
    for (const Rect& b : boxes) {
        pushClip(b);
        rect(r, radius, Color::black(1));
        popClip();
    }
    flush();
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    if (after)
        for (const Rect& b : boxes) {
            pushClip(b);
            after();
            popClip();
        }
}

void Renderer::erase(const Rect& r, float radius) {
    flush();
    glBlendFunc(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
    rect(r, radius, Color::black(1));
    flush();
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void Renderer::glass(const Rect& r, float radius, const GlassStyle& g) {
    flush();
    if (seeThrough_) {
        // what this surface drew under the panel (its own shadow...) must not
        // show through: scale it by (1 - coverage) first
        erase(r, radius);
        // region = the rounded panel as whole-pixel rows, inside the curve
        // (outside it the surface may hold its own shadow, which is no glass)
        Rect l{r.x - ox_, r.y - oy_, r.w, r.h};
        float rad = std::min(radius, std::min(l.w, l.h) / 2);
        float top = std::ceil(l.y), bot = std::floor(l.y + l.h);
        int rows = (int)std::ceil(rad);
        auto inset = [&](float d) {   // curve inset at distance d from the edge
            float k = rad - d;
            return d >= rad ? 0.f : rad - std::sqrt(std::max(0.f, rad * rad - k * k));
        };
        auto row = [&](float y0, float y1, float dx) {
            float x0 = std::ceil(l.x + dx), x1 = std::floor(l.x + l.w - dx);
            if (y1 > y0 && x1 > x0) {
                if (!glassRects_.empty() && glassRects_.back().x == x0 && glassRects_.back().w == x1 - x0 &&
                    glassRects_.back().y + glassRects_.back().h == y0)
                    glassRects_.back().h += y1 - y0;
                else
                    glassRects_.push_back(Rect{x0, y0, x1 - x0, y1 - y0});
            }
        };
        for (int i = 0; i < rows; i++) row(top + i, std::min(top + i + 1, bot), inset(top + i - l.y));
        row(top + rows, bot - rows, 0);
        for (int i = rows - 1; i >= 0; i--)
            row(std::max(bot - i - 1, top + rows), bot - i, inset(l.y + l.h - (bot - i)));
    }
    glass_.use();
    glass_.set("uBlobN", 0);
    glass_.set("uBlurOnly", 0.f);
    glassUniforms(r, radius, g);
    quad(glass_, r.inset(-1));
}

static GlassTuning gTuning;
void setGlassTuning(const GlassTuning& t) { gTuning = t; }
const GlassTuning& glassTuning() { return gTuning; }

void Renderer::glassUniforms(const Rect& r, float radius, const GlassStyle& style) {
    // the person's glass (Appearance) over the style asked for
    const GlassTuning& t = gTuning;
    GlassStyle g = style;
    g.tintAmount = std::min(0.95f, g.tintAmount * t.tint);
    if (g.seeAmount >= 0) g.seeAmount = std::min(0.95f, g.seeAmount * t.tint);
    g.frost = std::max(0.f, g.frost * t.frost);
    g.refract = std::clamp(g.refract * t.refract, 0.f, 1.f);
    g.chroma = std::clamp(g.chroma * t.chroma, 0.f, 1.5f);
    g.veil = std::clamp(g.veil * t.veil, 0.f, 0.4f);
    g.saturation = 1 + (g.saturation - 1) * t.saturation;
    g.rim.a = std::min(1.f, g.rim.a * t.rim);
    if (!t.edges) g.edgeLight = false;
    if (t.colorAmount > 0) {   // leaning to a colour: some tint even on the clearest glass
        float k = std::clamp(t.colorAmount, 0.f, 1.f);
        g.tint = Color{g.tint.r + (t.color.r - g.tint.r) * k, g.tint.g + (t.color.g - g.tint.g) * k,
                       g.tint.b + (t.color.b - g.tint.b) * k, 1};
        g.tintAmount = std::max(g.tintAmount, 0.14f * k);
        if (g.seeAmount >= 0) g.seeAmount = std::max(g.seeAmount, 0.14f * k);
    }
    // lite: the see-through path (tint + rim, no backdrop) with a tint that covers
    bool flat = lite_ && !seeThrough_;
    glass_.set("uSee", seeThrough_ || flat ? 1.f : 0.f);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, sharp_.tex);
    glass_.set("uScene", 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, halfA_.tex);
    glass_.set("uLight", 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, quarterA_.tex);
    glass_.set("uHeavy", 2);
    glActiveTexture(GL_TEXTURE0);
    glass_.set("uSigma", g.frost * heavySigma());
    glass_.set("uLightSigma", kLightSigma);
    glass_.set("uHeavySigma", heavySigma());
    glass_.set("uRefract", g.refract);
    glass_.set("uChroma", g.chroma);
    glass_.set("uVeil", g.veil);
    glass_.set("uDark", g.dark ? 1.f : 0.f);
    glass_.set("uEdge", g.edgeLight ? 1.f : 0.f);
    glass_.set("uFbSize", (float)pw_, (float)ph_);
    glass_.set("uBox", r.x, r.y, r.w, r.h);
    glass_.set("uRadius", radius);
    float tintA = seeThrough_ && g.seeAmount >= 0 ? g.seeAmount : g.tintAmount;
    Color tint = g.tint;
    if (flat) {
        // no backdrop to veil: what the tint over a backdrop of the appearance's own colour would look
        // like, covering. (A thin white veil, as on dark controls, made a white pane by itself.)
        float a = std::clamp(tintA, 0.f, 1.f);
        Color base = g.dark ? Color{0.16f, 0.16f, 0.17f, 1} : Color{0.97f, 0.97f, 0.975f, 1};
        tint = Color{base.r + (tint.r - base.r) * a, base.g + (tint.g - base.g) * a, base.b + (tint.b - base.b) * a, 1};
        tintA = std::max(tintA, kLiteTint);
    }
    glass_.set("uTint", tint.r, tint.g, tint.b, tintA);
    glass_.set("uSaturation", g.saturation);
    glass_.set("uBrightness", g.brightness);
    glass_.set("uRimCol", g.rim.r, g.rim.g, g.rim.b, g.rim.a);
}


namespace {
float sdRound(float px, float py, const Renderer::Blob& b) {
    float rad = std::min(b.radius, std::min(b.r.w, b.r.h) / 2);
    float qx = std::fabs(px - (b.r.x + b.r.w / 2)) - b.r.w / 2 + rad;
    float qy = std::fabs(py - (b.r.y + b.r.h / 2)) - b.r.h / 2 + rad;
    float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - rad;
}
float sminf(float a, float b, float k) {
    if (k <= 0) return std::min(a, b);
    float h = std::max(k - std::fabs(a - b), 0.f) / k;
    return std::min(a, b) - h * h * k * 0.25f;
}
} // namespace

void Renderer::glassBlobs(const std::vector<Blob>& in, float k, const GlassStyle& g) {
    if (in.empty()) return;
    std::vector<Blob> blobs(in.begin(), in.begin() + std::min<size_t>(in.size(), 6));
    // bounds, grown by the neck the union can add between shapes
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (auto& b : blobs) {
        x0 = std::min(x0, b.r.x); y0 = std::min(y0, b.r.y);
        x1 = std::max(x1, b.r.right()); y1 = std::max(y1, b.r.bottom());
    }
    Rect box{x0, y0, x1 - x0, y1 - y0};
    flush();
    if (seeThrough_) {
        for (auto& b : blobs) erase(b.r, b.radius);
        // blur region: the union, row by row (surface-local). Every frame while it animates, so cheap:
        // per row only the shapes near it (a shape further than 1.5 k away can't change the union
        // there), sampled every 4 px with each crossing found to the pixel by bisection.
        int ya = (int)std::floor(y0), yb = (int)std::ceil(y1), xa = (int)std::floor(x0), xb = (int)std::ceil(x1);
        std::vector<std::pair<int, int>> prev;
        std::vector<size_t> prevIdx;
        std::vector<const Blob*> near;
        for (int y = ya; y < yb; y++) {
            const float cy = y + 0.5f;
            near.clear();
            for (auto& b : blobs)
                if (cy > b.r.y - 1.5f * k - 1 && cy < b.r.bottom() + 1.5f * k + 1) near.push_back(&b);
            std::vector<std::pair<int, int>> spans;
            if (!near.empty()) {
                auto in = [&](int x) {
                    float d = sdRound(x + 0.5f, cy, *near[0]);
                    for (size_t i = 1; i < near.size(); i++) d = sminf(d, sdRound(x + 0.5f, cy, *near[i]), k);
                    return d < 0;
                };
                const int step = 4;
                int run = -1, p = xa;
                bool was = in(p);
                if (was) run = p;
                while (p < xb - 1) {
                    int q = std::min(p + step, xb - 1);
                    bool now = in(q);
                    if (now != was) {   // the first pixel in (p, q] that is `now`
                        int lo = p, hi = q;
                        while (hi - lo > 1) {
                            int mid = (lo + hi) / 2;
                            (in(mid) == now ? hi : lo) = mid;
                        }
                        if (now) run = hi;
                        else { spans.push_back({run, hi}); run = -1; }
                        was = now;
                    }
                    p = q;
                }
                if (run >= 0) spans.push_back({run, xb});
            }
            std::vector<size_t> idx;
            for (auto& sp : spans) {
                // extend the rect above when the same span continues
                size_t hit = SIZE_MAX;
                for (size_t j = 0; j < prev.size(); j++)
                    if (prev[j] == sp) hit = prevIdx[j];
                if (hit != SIZE_MAX) { glassRects_[hit].h += 1; idx.push_back(hit); }
                else {
                    glassRects_.push_back(Rect{sp.first - ox_, y - oy_, (float)(sp.second - sp.first), 1});
                    idx.push_back(glassRects_.size() - 1);
                }
            }
            prev = spans;
            prevIdx = idx;
        }
    }
    glass_.use();
    int n = (int)blobs.size();
    glass_.set("uBlobN", n);
    glass_.set("uBlurOnly", blurOnly_ ? 1.f : 0.f);
    float thick = 1e9f;
    for (int i = 0; i < n; i++) {
        std::string a = "uBlob[" + std::to_string(i) + "]", rr = "uBlobR[" + std::to_string(i) + "]";
        glass_.set(a.c_str(), blobs[i].r.x, blobs[i].r.y, blobs[i].r.w, blobs[i].r.h);
        glass_.set(rr.c_str(), blobs[i].radius);
        if (i == 0) thick = std::min(blobs[i].r.w, blobs[i].r.h);
    }
    glass_.set("uBlobK", k);
    glass_.set("uThick", thick);
    glassUniforms(box, 0, g);
    if (blurOnly_) glBlendFunc(GL_ONE, GL_ZERO);
    quad(glass_, box.inset(-1));
    if (blurOnly_) glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void Renderer::blurShape(const Rect& r, float radius, float amount) {
    blurBlobs({{r, radius}}, 0, amount);
}

void Renderer::blurBlobs(const std::vector<Blob>& blobs, float k, float amount) {
    if (amount <= 0.01f || blobs.empty() || lite_) return;   // lite: panels just fade in
    flush();
    captureBackdrop();
    GlassStyle g;
    g.frost = std::min(amount, 1.f);
    bool see = seeThrough_;
    seeThrough_ = false;   // no blur region, no erase: only this surface's pixels
    blurOnly_ = true;
    glassBlobs(blobs, k, g);
    blurOnly_ = false;
    seeThrough_ = see;
}

void Renderer::trafficLight(const Rect& r, int kind, bool glyph) {
    flush();
    light_.use();
    light_.set("uBox", r.x, r.y, r.w, r.h);
    light_.set("uKind", kind);
    light_.set("uGlyph", glyph ? 1 : 0);
    quad(light_, r.inset(-2));
}

void Renderer::icon(const Rect& r, int id, Color mono) {
    flush();
    icon_.use();
    icon_.set("uBox", r.x, r.y, r.w, r.h);
    icon_.set("uIcon", id);
    icon_.set("uColor", mono.r, mono.g, mono.b, mono.a);
    quad(icon_, r);
}

void Renderer::image(const Rect& r, GLuint tex, float radius) {
    flush();
    image_.use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    image_.set("uTex", 0);
    image_.set("uBox", r.x, r.y, r.w, r.h);
    image_.set("uRadius", radius);
    image_.set("uMask", 0.f);
    quad(image_, r);
}

void Renderer::mask(const Rect& r, GLuint tex, Color c) {
    flush();
    image_.use();
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    image_.set("uTex", 0);
    image_.set("uBox", r.x, r.y, r.w, r.h);
    image_.set("uRadius", 0.f);
    image_.set("uMask", 1.f);
    image_.set("uTint", c.r * c.a, c.g * c.a, c.b * c.a, c.a);
    quad(image_, r);
}

void Renderer::applyScissor() {
    if (clips_.empty()) {
        glDisable(GL_SCISSOR_TEST);
        return;
    }
    const Rect& c = clips_.back();
    glEnable(GL_SCISSOR_TEST);
    int x0 = (int)((c.x - ox_) * scale_), y0 = (int)((c.y - oy_) * scale_);
    int x1 = (int)((c.x - ox_ + c.w) * scale_ + 0.999f), y1 = (int)((c.y - oy_ + c.h) * scale_ + 0.999f);
    glScissor(x0, ph_ - y1, std::max(0, x1 - x0), std::max(0, y1 - y0));
}

void Renderer::pushTransform(float s, float px, float py, float dx, float dy) {
    xfs_.push_back(xf_);
    // new(p) = cur((p - pivot) * s + pivot + d)
    Xf c = xf_;
    xf_.s = c.s * s;
    xf_.tx = c.s * (px * (1 - s) + dx) + c.tx;
    xf_.ty = c.s * (py * (1 - s) + dy) + c.ty;
}

void Renderer::popTransform() {
    if (xfs_.empty()) return;
    xf_ = xfs_.back();
    xfs_.pop_back();
}

void Renderer::pushClip(const Rect& r0) {
    flush();
    Rect r = mapRect(r0);
    clips_.push_back(clips_.empty() ? r : clips_.back().intersect(r));
    applyScissor();
}

void Renderer::popClip() {
    flush();
    if (!clips_.empty()) clips_.pop_back();
    applyScissor();
}

void Renderer::glyphQuad(float x0, float y0, float x1, float y1,
                         float u0, float v0, float u1, float v1, Color c) {
    if (transformed()) {
        x0 = x0 * xf_.s + xf_.tx; x1 = x1 * xf_.s + xf_.tx;
        y0 = y0 * xf_.s + xf_.ty; y1 = y1 * xf_.s + xf_.ty;
    }
    TV a{x0, y0, u0, v0, c.r, c.g, c.b, c.a}, b{x1, y0, u1, v0, c.r, c.g, c.b, c.a};
    TV d{x0, y1, u0, v1, c.r, c.g, c.b, c.a}, e{x1, y1, u1, v1, c.r, c.g, c.b, c.a};
    text_verts_.insert(text_verts_.end(), {a, b, d, b, e, d});
}

void Renderer::flush() {
    if (text_verts_.empty()) return;
    text_.use();
    text_.set("uView", w_, h_);
    text_.set("uOrigin", ox_, oy_);
    text_.set("uOpacity", opacity_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlas_);
    text_.set("uAtlas", 0);
    glBindVertexArray(textVao_);
    glBindBuffer(GL_ARRAY_BUFFER, textVbo_);
    glBufferData(GL_ARRAY_BUFFER, text_verts_.size() * sizeof(TV), text_verts_.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)text_verts_.size());
    text_verts_.clear();
}

bool Renderer::screenshot(const std::string& path) {
    flush();
    std::vector<unsigned char> px((size_t)pw_ * ph_ * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, scene_.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, pw_, ph_, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(f);
        return false;
    }
    png_init_io(png, f);
    png_set_IHDR(png, info, pw_, ph_, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<unsigned char> row((size_t)pw_ * 3);
    for (int y = ph_ - 1; y >= 0; y--) {              // GL rows are bottom-up
        const unsigned char* s = &px[(size_t)y * pw_ * 4];
        for (int x = 0; x < pw_; x++) {
            row[x * 3 + 0] = s[x * 4 + 0];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + 2];
        }
        png_write_row(png, row.data());
    }
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    fclose(f);
    bindScene();
    return true;
}

static bool writeRgbaPng(const std::string& path, int w, int h, const std::vector<unsigned char>& rgba) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(f);
        return false;
    }
    png_init_io(png, f);
    png_set_compression_level(png, 1);   // speed over size: it is read back at once
    png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGB_ALPHA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    for (int y = 0; y < h; y++) png_write_row(png, const_cast<unsigned char*>(&rgba[(size_t)y * w * 4]));
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    fclose(f);
    return true;
}

bool Renderer::snapshot(const std::string& path, const Rect& crop, int maxW) {
    flush();
    int x0 = std::max(0, (int)std::lround(crop.x * scale_)), y0 = std::max(0, (int)std::lround(crop.y * scale_));
    int cw = std::min(pw_ - x0, (int)std::lround(crop.w * scale_)),
        chh = std::min(ph_ - y0, (int)std::lround(crop.h * scale_));
    if (cw <= 0 || chh <= 0) return false;
    std::vector<unsigned char> px((size_t)cw * chh * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, scene_.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x0, ph_ - y0 - chh, cw, chh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    bindScene();
    int step = maxW > 0 ? std::max(1, (cw + maxW - 1) / maxW) : 1;
    int ow = cw / step, oh = chh / step;
    if (ow <= 0 || oh <= 0) return false;
    std::vector<unsigned char> out((size_t)ow * oh * 4);
    for (int oy = 0; oy < oh; oy++)
        for (int ox = 0; ox < ow; ox++) {
            unsigned acc[4] = {0, 0, 0, 0};
            for (int dy = 0; dy < step; dy++) {
                int sy = chh - 1 - (oy * step + dy);   // GL rows are bottom-up
                const unsigned char* sp = &px[((size_t)sy * cw + (size_t)ox * step) * 4];
                for (int dx = 0; dx < step; dx++)
                    for (int k = 0; k < 4; k++) acc[k] += sp[dx * 4 + k];
            }
            unsigned n = (unsigned)(step * step), a = acc[3] / n;
            unsigned char* o = &out[((size_t)oy * ow + ox) * 4];
            for (int k = 0; k < 3; k++)   // the scene is premultiplied: PNG wants straight alpha
                o[k] = (unsigned char)(a ? std::min(255u, (acc[k] / n) * 255 / a) : 0);
            o[3] = (unsigned char)a;
        }
    std::string tmp = path + ".part";
    if (!writeRgbaPng(tmp, ow, oh, out)) return false;
    return rename(tmp.c_str(), path.c_str()) == 0;
}

bool Renderer::readSceneBand(int y0, int h, int& outW, int& outH, int& outPy0, std::vector<unsigned char>& rgba) {
    flush();
    int py0 = std::clamp((int)std::round(y0 * scale_), 0, ph_);
    int py1 = std::clamp((int)std::round((y0 + h) * scale_), py0, ph_);
    int bh = py1 - py0;
    if (pw_ <= 0 || bh <= 0) return false;
    std::vector<unsigned char> tmp((size_t)pw_ * bh * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, scene_.fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, ph_ - py1, pw_, bh, GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());
    bindScene();
    rgba.resize((size_t)pw_ * bh * 4);
    for (int row = 0; row < bh; row++)
        memcpy(&rgba[(size_t)row * pw_ * 4], &tmp[(size_t)(bh - 1 - row) * pw_ * 4], (size_t)pw_ * 4);
    outW = pw_;
    outH = bh;
    outPy0 = py0;
    return true;
}

std::vector<uint32_t> Renderer::paintPixels(float w, float h, const std::function<void()>& paint, int& pw, int& ph) {
    flush();
    pw = std::min(pw_, (int)std::lround(w * scale_));
    ph = std::min(ph_, (int)std::lround(h * scale_));
    if (pw <= 0 || ph <= 0) {
        pw = ph = 0;
        return {};
    }
    auto clips = std::move(clips_);
    clips_.clear();
    float ox = ox_, oy = oy_, op = opacity_;
    Xf xf = xf_;
    xf_ = {};
    ox_ = oy_ = 0;
    opacity_ = 1;
    bindScene();
    pushClip({0, 0, w, h});
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    paint();
    flush();
    std::vector<unsigned char> px((size_t)pw * ph * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, ph_ - ph, pw, ph, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    clips_ = std::move(clips);
    ox_ = ox;
    oy_ = oy;
    opacity_ = op;
    xf_ = xf;
    applyScissor();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    std::vector<uint32_t> out((size_t)pw * ph);
    for (int y = 0; y < ph; y++) {   // GL rows are bottom-up
        const unsigned char* s = &px[(size_t)(ph - 1 - y) * pw * 4];
        uint32_t* d = &out[(size_t)y * pw];
        for (int x = 0; x < pw; x++, s += 4)
            d[x] = (uint32_t)s[3] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
    }
    return out;
}

void Renderer::dropImage(const std::string& path) {
    for (auto it = images_.begin(); it != images_.end();) {
        if (it->first.rfind(path, 0) == 0) {
            if (it->second.id) glDeleteTextures(1, &it->second.id);
            it = images_.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace gfx
