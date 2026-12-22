// velocity-preview: Preview, the picture viewer.
//   velocity-preview [PICTURE | FOLDER]...
// Several pictures: a sidebar of their thumbnails. One picture: ← / → step through the other pictures
// in its folder. Zoom (⌘+ ⌘− ⌘0 ⌘9, scrolling at the pointer, double-click: fit / actual size) is
// animated and the picture is decoded again, sharper, at the size it is shown; drag pans. Rotate turns
// the view only (the file is never rewritten). Get Info (⌘I) shows size, kind, date and where it is.
// File > Open… asks the Files open panel (velocity-files --choose, what the file chooser portal runs).
#include "pictures.h"
#include "sphere/app.h"
#include "sphere/motion.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <glib.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <unistd.h>

using namespace sphere;
using namespace text;

namespace {

enum Act {
    ActOpen = 1, ActShowInFiles, ActSidebar, ActActualSize, ActFit, ActZoomIn, ActZoomOut,
    ActPrev, ActNext, ActRotateLeft, ActRotateRight, ActInspector,
};
enum Tag { TagThumb = 1, TagView = 2 };   // the decoder's slots
enum class Mode { Auto, Fit, Free };       // Auto: fit, never past 100%; Fit: fit, enlarging small pictures

const float kToolbarH = 52, kSideW = 188;
const float kThumbW = 124, kThumbH = 92, kItemH = 130;   // the sidebar's thumbnails
// Zoom In / Zoom Out stop at these (100% among them)
const float kSteps[] = {0.0625f, 0.125f, 0.25f, 0.333f, 0.5f, 0.667f, 0.75f, 1, 1.25f, 1.5f, 2, 3, 4, 6, 8, 12, 16};

Color pictureBg() { return isDark() ? Color::rgb(30, 30, 32) : Color::rgb(240, 240, 242); }

// A decoded picture on the GPU. `px` is kept so a rotation can upload it again without decoding.
struct Slot {
    GLuint tex = 0;
    int w = 0, h = 0;      // the texture, as rotated
    int rot = -1;          // the rotation baked into it
    float scale = 0;       // of the full-size picture
    std::shared_ptr<preview::Pixels> px;
    void release() {
        if (tex) glDeleteTextures(1, &tex);
        tex = 0;
        rot = -1;
        scale = 0;
        px.reset();
    }
};

struct Pic {
    std::string path;
    int fullW = 0, fullH = 0;   // upright; 0 until the first decode says
    bool scalable = false, failed = false;
    int rot = 0;                // quarter turns clockwise (the view only)
    Slot thumb, view;
    // shown size (rotation applied)
    int dispW() const { return rot % 2 ? fullH : fullW; }
    int dispH() const { return rot % 2 ? fullW : fullH; }
};

// premultiplied RGBA rows bottom-up, turned `rot` quarter turns clockwise, into a mipmapped texture
GLuint upload(const preview::Pixels& p, int rot, int& outW, int& outH) {
    const uint32_t* src = reinterpret_cast<const uint32_t*>(p.px.data());
    std::vector<uint32_t> turned;
    int W = rot % 2 ? p.h : p.w, H = rot % 2 ? p.w : p.h;
    if (rot) {
        // in top-down coordinates: destination (x, y) comes from source (sx, sy); rows are stored bottom-up
        turned.resize((size_t)W * H);
        for (int y = 0; y < H; y++) {
            uint32_t* d = turned.data() + (size_t)(H - 1 - y) * W;
            for (int x = 0; x < W; x++) {
                int sx, sy;
                if (rot == 1) { sx = y; sy = p.h - 1 - x; }
                else if (rot == 2) { sx = p.w - 1 - x; sy = p.h - 1 - y; }
                else { sx = p.w - 1 - y; sy = x; }
                d[x] = src[(size_t)(p.h - 1 - sy) * p.w + sx];
            }
        }
        src = turned.data();
    }
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, src);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    outW = W;
    outH = H;
    return t;
}

// Symbols Velocity OS Symbols (data/symbols) doesn't have yet, drawn in its style (24 px grid, white on clear)
const char* builtinSymbol(const std::string& name) {
    if (name == "minus.magnifyingglass")
        return R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="2.34 2.34 20.25 20.25" width="20.25" height="20.25">
<g fill="none" stroke="#fff" stroke-linecap="round" stroke-linejoin="round">
<circle cx="10.2" cy="10.2" r="6.6" stroke-width="2.02"/><path d="M15.2 15.2 L21 21" stroke-width="2.69"/>
<path d="M7.1 10.2 H13.3" stroke-width="1.9"/></g></svg>)";
    if (name == "rotate.left")
        return R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="2 1.5 20 21" width="20" height="21">
<g fill="none" stroke="#fff" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.9">
<rect x="3.5" y="11" width="12" height="10.5" rx="2.2"/><path d="M20 15 V10.5 A5 5 0 0 0 15 5.5 H9.5"/>
<path d="M12 3 L9.5 5.5 L12 8"/></g></svg>)";
    if (name == "rotate.right")
        return R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="2 1.5 20 21" width="20" height="21">
<g fill="none" stroke="#fff" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.9">
<rect x="8.5" y="11" width="12" height="10.5" rx="2.2"/><path d="M4 15 V10.5 A5 5 0 0 1 9 5.5 H14.5"/>
<path d="M12 3 L14.5 5.5 L12 8"/></g></svg>)";
    return nullptr;
}

// the path of `exe` next to this program, else from $PATH; "" if there is none
std::string sibling(const std::string& exe) {
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && access((self.parent_path() / exe).c_str(), X_OK) == 0) return (self.parent_path() / exe).string();
    gchar* p = g_find_program_in_path(exe.c_str());
    std::string r = p ? p : "";
    g_free(p);
    return r;
}

std::string absolute(const std::string& p) {
    std::error_code ec;
    auto a = std::filesystem::absolute(p, ec);
    return ec ? p : a.lexically_normal().string();
}

// text wrapped to `maxW`, cut between whole characters (paths have no spaces to break at)
std::vector<std::string> wrapChars(TextSystem& ts, Font f, float size, const std::string& s, float maxW,
                                   size_t maxLines) {
    std::vector<std::string> lines;
    size_t i = 0;
    while (i < s.size() && lines.size() < maxLines) {
        size_t end = i, good = i;
        while (end < s.size()) {
            size_t next = end + 1;
            while (next < s.size() && ((unsigned char)s[next] & 0xC0) == 0x80) next++;
            if (ts.measure(f, size, s.substr(i, next - i)) > maxW) break;
            good = end = next;
        }
        if (good == i) good = std::min(s.size(), i + 1);   // not even one character fits: one anyway
        if (lines.size() + 1 == maxLines && good < s.size())
            lines.push_back(ts.ellipsize(f, size, s.substr(i), maxW));
        else
            lines.push_back(s.substr(i, good - i));
        i = good;
    }
    return lines;
}

class Preview : public App {
public:
    Preview(int w, int h) : App(*findApp("preview"), w, h) { setMinSize(480, 320); }

protected:
    void started(const std::vector<std::string>& args) override {
        GLint maxTex = 4096;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
        maxSide_ = std::min(12288, (int)maxTex);   // a texture's limit, and a memory one
        chooser_ = sibling("velocity-files");
        watchFd(dec_.fd(), [this] { decoded(); });
        open(args);
    }
    void languageChanged() override { showTitle(); }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void drag(float x, float y) override;
    // a finger on the picture moves it (pans), as the mouse does; elsewhere it scrolls
    bool touchScrolls(const std::string& hit, float dx, float dy) override {
        return hit != "pic" && App::touchScrolls(hit, dx, dy);
    }
    void release() override;
    void scroll(const std::string& hit, float dy) override;
    bool key(const platform::InputEvent& e) override;
    std::vector<Menu> menus() override;
    void action(int id) override;
    platform::DropAnswer dragOver(const platform::DragOffer& o) override;
    void dragLeave() override { dropping_ = false; }
    void drop(float x, float y, uint32_t action, const std::string& mime, const std::string& data) override;

private:
    // ---- the pictures
    std::vector<Pic> pics_;
    int cur_ = -1;
    std::vector<preview::AnimFrame> gifFrames_;
    size_t gifIdx_ = 0;
    double gifNextT_ = 0;
    bool folderMode_ = false;   // one picture given: the list is its folder
    preview::Decoder dec_;
    int maxSide_ = 4096;
    Pic* current() { return cur_ >= 0 && cur_ < (int)pics_.size() ? &pics_[cur_] : nullptr; }
    void open(const std::vector<std::string>& args);
    void show(int i);
    void step(int delta);
    void showTitle();
    void decoded();
    void place(Pic& p, Slot& s, const preview::Decoder::Result& r);
    void rotate(int quarter);
    void wantView(Pic& p, float zoom);
    void wantThumb(Pic& p);
    void trim();

    // ---- zoom and pan: the picture's centre sits at the view's centre + (ox, oy), zoom = window px per picture px
    Mode mode_ = Mode::Auto;
    float zoom_ = 1, ox_ = 0, oy_ = 0;      // shown now
    float tz_ = 1, tox_ = 0, toy_ = 0;      // where it is going
    struct {
        bool on = false;
        float z0, z1, x0, x1, y0, y1, dur;
        double t0;
    } anim_{};
    Rect view_;            // where a fitted picture goes (window coordinates), from the last frame
    float lastZoomAt_ = -10;
    float fitZoom() const;
    float modeZoom(Mode m) const { return m == Mode::Auto ? std::min(fitZoom(), 1.f) : fitZoom(); }
    float minZoom() const { return std::min(0.05f, std::min(fitZoom(), 1.f) / 4); }
    float maxZoom() const { return std::max(16.f, fitZoom()); }
    void clampPan(float z, float& x, float& y) const;
    void settle();
    void animateTo(float z, float x, float y, float dur);
    void zoomAt(float z, float px, float py, float dur);   // px, py: the fixed point, from the view's centre
    void zoomStep(int dir);
    void toMode(Mode m);
    void toggleFit(float px, float py);
    bool pannable() const;
    // dragging the picture
    bool panning_ = false;
    float panX0_ = 0, panY0_ = 0, panOx_ = 0, panOy_ = 0;

    // ---- sidebar
    bool sideShown_ = false;
    motion::Tween side_;
    float sideScroll_ = 0, sideMax_ = 0;
    Rect sideList_;
    void toggleSidebar();
    void revealInSidebar();
    void paintSidebar(const Rect& f, bool focused);

    // ---- Get Info
    bool inspector_ = false;
    float inspectorAt_ = -10;
    preview::Facts facts_;
    std::string factsFor_;
    void buildInspector(ui::Node& root);

    // ---- File > Open…: the Files open panel
    std::string chooser_;
    int chooserFd_ = -1;
    std::string chooserOut_;
    void openPanel();
    void chooserRead();

    bool dropping_ = false;

    // ---- drawing
    void paintPicture(const Rect& area);
    void drawClipped(const Rect& d, GLuint tex, const Rect& area);
    void glyph(const Rect& box, const std::string& name, Color c);
    std::map<std::string, gfx::Texture> glyphs_;
    void buildEmpty(ui::Node& area);
    void buildToolbar(ui::Node& root, float areaX, bool focused);
};

// ======================================================================= the pictures

void Preview::open(const std::vector<std::string>& args) {
    for (auto& p : pics_) {
        p.thumb.release();
        p.view.release();
    }
    pics_.clear();
    cur_ = -1;
    std::vector<std::string> paths;
    std::error_code ec;
    for (auto& a : args) paths.push_back(absolute(a));
    int first = 0;
    if (paths.size() == 1) {
        // one picture: the others in its folder come with it, for ← and →
        folderMode_ = true;
        bool dir = std::filesystem::is_directory(paths[0], ec);
        auto all = preview::picturesIn(paths[0]);
        if (!dir) {
            auto it = std::find(all.begin(), all.end(), paths[0]);
            if (it == all.end()) {   // not a picture by its name (or gone): shown alone, to say so
                all = {paths[0]};
                it = all.begin();
            }
            first = (int)(it - all.begin());
        }
        paths = all;
    } else {
        folderMode_ = false;
        std::vector<std::string> flat;
        for (auto& p : paths) {
            if (std::filesystem::is_directory(p, ec))
                for (auto& q : preview::picturesIn(p)) flat.push_back(q);
            else flat.push_back(p);
        }
        paths = flat;
    }
    for (auto& p : paths) pics_.push_back(Pic{p});
    sideShown_ = !folderMode_ && pics_.size() > 1;
    side_.snap(sideShown_ ? 1 : 0);
    sideScroll_ = 0;
    show(pics_.empty() ? -1 : first);
}

void Preview::show(int i) {
    if (i < 0 || i >= (int)pics_.size()) i = pics_.empty() ? -1 : std::clamp(i, 0, (int)pics_.size() - 1);
    cur_ = i;
    mode_ = Mode::Auto;
    anim_.on = false;
    gifFrames_.clear();
    gifIdx_ = 0;
    gifNextT_ = 0;
    ox_ = oy_ = tox_ = toy_ = 0;
    panning_ = false;
    showTitle();
    trim();
    revealInSidebar();
    redraw();
}

void Preview::step(int delta) {
    if (pics_.size() < 2) return;
    int n = (int)pics_.size();
    show(((cur_ + delta) % n + n) % n);
}

void Preview::showTitle() {
    Pic* p = current();
    setTitle(p ? preview::baseName(p->path) : tr(desc().name));
}

// what is far from the current picture gives its big texture back
void Preview::trim() {
    for (int i = 0; i < (int)pics_.size(); i++)
        if (std::abs(i - cur_) > 1) pics_[i].view.release();
    // thumbnails are small, but a folder of thousands isn't: keep those near the sidebar's view
    int kept = 0;
    for (auto& p : pics_) kept += p.thumb.tex != 0;
    if (kept <= 400) return;
    int firstShown = (int)(sideScroll_ / kItemH);
    for (int i = 0; i < (int)pics_.size(); i++)
        if (i < firstShown - 60 || i > firstShown + 80) pics_[i].thumb.release();
}

// The view's picture at `zoom`: decoded at the size it is shown (a little more, so zooming a bit further
// stays sharp), never past the full size except for vector pictures.
void Preview::wantView(Pic& p, float zoom) {
    if (p.failed) return;
    float sc = r().scale();
    if (p.fullW <= 0) {   // size not known yet: about the view's size, whatever the picture's shape
        int side = (int)std::ceil(std::max(view_.w, view_.h) * sc);
        if (!p.view.tex && !dec_.pending(p.path, TagView))
            dec_.request(p.path, TagView, 1, std::max(64, std::min(side, maxSide_)));
        return;
    }
    float need = zoom * sc;
    if (!p.scalable) need = std::min(need, 1.f);
    float capped = std::min(need, (float)maxSide_ / std::max(p.fullW, p.fullH));
    if (p.view.tex && p.view.scale >= capped * 0.98f) return;
    if (dec_.pending(p.path, TagView)) return;
    float ask = need >= 0.6f && !p.scalable ? 1.f : need * 1.4f;
    dec_.request(p.path, TagView, ask, maxSide_);
}

void Preview::wantThumb(Pic& p) {
    if (p.failed || p.thumb.tex || dec_.pending(p.path, TagThumb)) return;
    int side = (int)std::ceil(kThumbW * r().scale());
    dec_.request(p.path, TagThumb, 1, side);
}

void Preview::place(Pic& p, Slot& s, const preview::Decoder::Result& res) {
    s.release();
    s.px = res.pixels;
    s.scale = res.scale;
    s.rot = p.rot;
    s.tex = upload(*s.px, p.rot, s.w, s.h);
}

void Preview::decoded() {
    for (auto& res : dec_.take()) {
        for (int i = 0; i < (int)pics_.size(); i++) {
            Pic& p = pics_[i];
            if (p.path != res.path) continue;
            if (res.failed) {
                p.failed = true;
                continue;
            }
            p.fullW = res.fullW;
            p.fullH = res.fullH;
            p.scalable = res.scalable;
            if (res.tag == TagThumb) place(p, p.thumb, res);
            else if (std::abs(i - cur_) <= 1 && (!p.view.tex || res.scale > p.view.scale)) {
                place(p, p.view, res);
                if (i == cur_) {
                    gifFrames_ = res.frames;
                    gifIdx_ = 0;
                    gifNextT_ = gifFrames_.size() > 1 ? motion::now() + gifFrames_[0].delayMs / 1000.0 : 0;
                }
            }
        }
    }
    redraw();
}

// Rotation is the view's: the decoded pixels are uploaded again, turned (no decoding, no file change).
void Preview::rotate(int quarter) {
    Pic* p = current();
    if (!p || p->failed) return;
    p->rot = (p->rot + quarter + 4) % 4;
    for (Slot* s : {&p->thumb, &p->view})
        if (s->px) {
            GLuint old = s->tex;
            s->tex = upload(*s->px, p->rot, s->w, s->h);
            s->rot = p->rot;
            if (old) glDeleteTextures(1, &old);
        }
    if (mode_ == Mode::Free) {   // the same zoom, centred again
        anim_.on = false;
        ox_ = oy_ = tox_ = toy_ = 0;
        clampPan(zoom_, ox_, oy_);
    }
    redraw();
}

// ======================================================================= zoom and pan

float Preview::fitZoom() const {
    const Pic* p = cur_ >= 0 && cur_ < (int)pics_.size() ? &pics_[cur_] : nullptr;
    if (!p || p->dispW() <= 0 || view_.w <= 0 || view_.h <= 0) return 1;
    return std::min(view_.w / p->dispW(), view_.h / p->dispH());
}

// a picture smaller than the view stays centred; a bigger one can't leave a gap at its edges
void Preview::clampPan(float z, float& x, float& y) const {
    const Pic* p = cur_ >= 0 && cur_ < (int)pics_.size() ? &pics_[cur_] : nullptr;
    if (!p || p->dispW() <= 0) {
        x = y = 0;
        return;
    }
    float mx = std::max(0.f, (p->dispW() * z - view_.w) / 2), my = std::max(0.f, (p->dispH() * z - view_.h) / 2);
    x = std::clamp(x, -mx, mx);
    y = std::clamp(y, -my, my);
}

bool Preview::pannable() const {
    const Pic* p = cur_ >= 0 && cur_ < (int)pics_.size() ? &pics_[cur_] : nullptr;
    return p && p->dispW() > 0 && (p->dispW() * zoom_ > view_.w + 0.5f || p->dispH() * zoom_ > view_.h + 0.5f);
}

// this frame's zoom and pan: the running animation, else the mode's (fitting follows the window's size)
void Preview::settle() {
    if (gifFrames_.size() > 1 && current()) {
        double nowT = motion::now();
        if (nowT >= gifNextT_) {
            Pic* p = current();
            gifIdx_ = (gifIdx_ + 1) % gifFrames_.size();
            GLuint old = p->view.tex;
            p->view.px = gifFrames_[gifIdx_].pixels;
            p->view.tex = upload(*p->view.px, p->rot, p->view.w, p->view.h);
            if (old) glDeleteTextures(1, &old);
            gifNextT_ = nowT + gifFrames_[gifIdx_].delayMs / 1000.0;
        }
        animate();
    }
    if (anim_.on) {
        float t = (float)((motion::now() - anim_.t0) / std::max(anim_.dur, 1e-3f));
        float e = motion::easeOut(t);
        zoom_ = std::exp(motion::lerp(std::log(anim_.z0), std::log(anim_.z1), e));   // even steps to the eye
        ox_ = motion::lerp(anim_.x0, anim_.x1, e);
        oy_ = motion::lerp(anim_.y0, anim_.y1, e);
        if (t >= 1) anim_.on = false;
        else animate();
        if (anim_.on) return;
    }
    if (mode_ != Mode::Free) {
        zoom_ = tz_ = modeZoom(mode_);
        ox_ = oy_ = tox_ = toy_ = 0;
    } else {
        clampPan(zoom_, ox_, oy_);
        if (!anim_.on) {
            tz_ = zoom_;
            tox_ = ox_;
            toy_ = oy_;
        }
    }
}

void Preview::animateTo(float z, float x, float y, float dur) {
    tz_ = z;
    tox_ = x;
    toy_ = y;
    if (motion::reduceMotion()) dur = 0;
    anim_ = {true, zoom_, z, ox_, x, oy_, y, dur * motion::slow(), motion::now()};
    lastZoomAt_ = now();
    animate();
    redraw();
}

void Preview::zoomAt(float z, float px, float py, float dur) {
    if (!current() || current()->dispW() <= 0) return;
    z = std::clamp(z, minZoom(), maxZoom());
    // the picture point under (px, py) stays there: from where the zoom is going, so quick
    // scrolls add up instead of restarting from the frame on screen
    float k = z / tz_;
    float x = px - (px - tox_) * k, y = py - (py - toy_) * k;
    clampPan(z, x, y);
    mode_ = Mode::Free;
    animateTo(z, x, y, dur);
}

void Preview::zoomStep(int dir) {
    float z = tz_, next = dir > 0 ? maxZoom() : minZoom();
    if (dir > 0) {
        for (float s : kSteps)
            if (s > z * 1.02f) { next = s; break; }
    } else {
        for (float s : kSteps)
            if (s < z / 1.02f) next = s;
    }
    // past the fitted size on the way, stop there too (it is where a picture looks whole)
    float f = fitZoom();
    if ((dir > 0 && f > z * 1.02f && f < next) || (dir < 0 && f < z / 1.02f && f > next)) next = f;
    zoomAt(next, 0, 0, 0.24f);
}

void Preview::toMode(Mode m) {
    if (!current()) return;
    mode_ = m;
    animateTo(modeZoom(m), 0, 0, 0.26f);
}

// double-click, ⌘0 / ⌘9 as a pair: the whole picture <-> its pixels one to one, at the pointer
void Preview::toggleFit(float px, float py) {
    if (!current()) return;
    bool fitted = mode_ != Mode::Free || std::fabs(tz_ - fitZoom()) < 0.01f * fitZoom();
    if (fitted && std::fabs(tz_ - 1) > 0.01f) zoomAt(1, px, py, 0.3f);
    else if (fitted) toMode(Mode::Fit);   // a small picture, already at 100%: fill the window
    else toMode(Mode::Auto);
}

// ======================================================================= sidebar

void Preview::toggleSidebar() {
    if (pics_.empty()) return;
    sideShown_ = !sideShown_;
    side_.go(sideShown_ ? 1 : 0, motion::kMove, motion::kQuick);
    if (sideShown_) revealInSidebar();
    animate();
    redraw();
}

void Preview::revealInSidebar() {
    if (cur_ < 0 || sideList_.h <= 0) return;
    float top = 6 + cur_ * kItemH, bottom = top + kItemH;
    if (top < sideScroll_) sideScroll_ = top;
    else if (bottom > sideScroll_ + sideList_.h) sideScroll_ = bottom - sideList_.h;
    sideScroll_ = std::clamp(sideScroll_, 0.f, std::max(0.f, sideMax_));
}

void Preview::paintSidebar(const Rect& f, bool focused) {
    auto& R = r();
    sideList_ = f;
    sideMax_ = std::max(0.f, pics_.size() * kItemH + 12 - f.h);
    sideScroll_ = std::clamp(sideScroll_, 0.f, sideMax_);
    R.pushClip(f);
    float y0 = f.y + 6 - sideScroll_;
    int first = std::max(0, (int)std::floor((f.y - y0) / kItemH));
    int last = std::min((int)pics_.size(), (int)std::ceil((f.bottom() - y0) / kItemH) + 1);
    for (int i = first; i < last; i++) {
        Pic& p = pics_[i];
        Rect item{f.x, y0 + i * kItemH, f.w, kItemH};
        Rect box{item.cx() - kThumbW / 2, item.y + 8, kThumbW, kThumbH};
        bool sel = i == cur_;
        if (sel) R.rect(box.inset(-6), 10, fg(isDark() ? 0.13f : 0.09f));
        wantThumb(p);
        if (dec_.pending(p.path, TagThumb)) animate();   // until it arrives
        Slot& s = p.thumb;
        if (s.tex && s.rot == p.rot) {
            float k = std::min(box.w / s.w, box.h / s.h);
            Rect d{box.cx() - s.w * k / 2, box.cy() - s.h * k / 2, s.w * k, s.h * k};
            if (!s.px || !s.px->alpha) R.shadow(d.offset(0, 1), 2, 4, Color::black(isDark() ? 0.45f : 0.18f));
            R.image(d, s.tex, 2);
        } else {
            symbol({box.cx() - 11, box.cy() - 9, 22, 18}, p.failed ? "exclamationmark.triangle.fill" : "photo",
                   fg(0.25f), 113);
        }
        // the name under it; the selected one in a pill, blue in the focused window (as Files selects)
        std::string name = ts().ellipsize(Regular, 11, preview::baseName(p.path), f.w - 28);
        float tw = ts().measure(Regular, 11, name);
        Rect pill{item.cx() - tw / 2 - 7, box.bottom() + 8, tw + 14, 17};
        if (sel) R.rect(pill, 8.5f, focused ? kAccent : fg(0.16f));
        ts().drawIn(R, Regular, 11, pill, name, sel && focused ? Color::white() : sel ? kInk : fg(0.7f), 1);
    }
    R.popClip();
}

// ======================================================================= File > Open…

void Preview::openPanel() {
    if (chooser_.empty() || chooserFd_ >= 0) return;
    std::string filter = tr("Pictures") + "\t1\timage/*";
    std::vector<std::string> argv = {chooser_, "--choose", "open", "--multiple", "--title", tr("Open"), "--filter",
                                     filter};
    if (Pic* p = current()) argv.insert(argv.end(), {"--folder", preview::parentOf(p->path)});
    std::vector<char*> a;
    for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    GError* err = nullptr;
    int out = -1;
    if (!g_spawn_async_with_pipes(nullptr, a.data(), nullptr, G_SPAWN_DEFAULT, nullptr, nullptr, nullptr, nullptr, &out,
                                  nullptr, &err)) {
        fprintf(stderr, "[preview] can't start %s: %s\n", chooser_.c_str(), err ? err->message : "?");
        if (err) g_error_free(err);
        return;
    }
    chooserFd_ = out;
    chooserOut_.clear();
    watchFd(out, [this] { chooserRead(); });
}

// The panel prints "ok", then a file:// URI a line, or "cancel"; it closes its end when done.
void Preview::chooserRead() {
    char b[4096];
    ssize_t n;
    while ((n = read(chooserFd_, b, sizeof b)) > 0) chooserOut_.append(b, (size_t)n);
    if (n < 0 && errno == EINTR) return;
    if (n < 0 && errno == EAGAIN) return;
    unwatchFd(chooserFd_);
    close(chooserFd_);
    chooserFd_ = -1;
    std::vector<std::string> paths;
    bool ok = false;
    size_t pos = 0;
    while (pos < chooserOut_.size()) {
        size_t nl = chooserOut_.find('\n', pos);
        std::string line = chooserOut_.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? chooserOut_.size() : nl + 1;
        if (line == "ok") ok = true;
        else if (ok && line.rfind("file://", 0) == 0)
            if (gchar* f = g_filename_from_uri(line.c_str(), nullptr, nullptr)) {
                paths.push_back(f);
                g_free(f);
            }
    }
    if (!paths.empty()) open(paths);
    redraw();
}

// ======================================================================= input

void Preview::click(const std::string& hit, bool dbl) {
    if (inspector_ && hit != "inspector" && hit != "tb:info") {
        inspector_ = false;
        if (hit == "pic") return;   // a click outside closes it, nothing more
    }
    float px = mouseX() - view_.cx(), py = mouseY() - view_.cy();
    if (hit == "pic") {
        if (dbl) {
            toggleFit(px, py);
        } else if (pannable()) {
            panning_ = true;
            anim_.on = false;
            mode_ = Mode::Free;
            panX0_ = mouseX();
            panY0_ = mouseY();
            panOx_ = ox_;
            panOy_ = oy_;
            setPointerCursor("grabbing");
        }
    } else if (hit == "side") {
        int i = (int)std::floor((mouseY() - sideList_.y - 6 + sideScroll_) / kItemH);
        if (i >= 0 && i < (int)pics_.size() && i != cur_) show(i);
    } else if (hit == "tb:sidebar") {
        toggleSidebar();
    } else if (hit == "tb:zoomout") {
        zoomStep(-1);
    } else if (hit == "tb:zoomin") {
        zoomStep(1);
    } else if (hit == "tb:percent") {
        toggleFit(0, 0);
    } else if (hit == "tb:rotate") {
        rotate(-1);
    } else if (hit == "tb:info") {
        action(ActInspector);
    } else if (hit == "open") {
        openPanel();
    }
    redraw();
}

void Preview::drag(float x, float y) {
    if (!panning_) return;
    ox_ = panOx_ + (x - panX0_);
    oy_ = panOy_ + (y - panY0_);
    clampPan(zoom_, ox_, oy_);
    tox_ = ox_;
    toy_ = oy_;
    tz_ = zoom_;
    redraw();
}

void Preview::release() {
    if (panning_) setPointerCursor("default");
    panning_ = false;
}

// Scrolling over the picture zooms at the pointer (as a pinch would: the point under it stays put);
// over the sidebar it scrolls the thumbnails.
void Preview::scroll(const std::string& hit, float dy) {
    if (hit == "side") {
        sideScroll_ = std::clamp(sideScroll_ + dy * 2.5f, 0.f, sideMax_);
        redraw();
        return;
    }
    if (hit != "pic" || !current()) return;
    zoomAt(tz_ * std::exp(-dy * 0.012f), mouseX() - view_.cx(), mouseY() - view_.cy(), 0.14f);
}

bool Preview::key(const platform::InputEvent& e) {
    bool cmd = e.ctrl || e.super;
    uint32_t k = e.latin ? e.latin : e.keysym;   // ⌘ shortcuts by the key's place on a Thai layout too
    if (k >= 'A' && k <= 'Z') k += 'a' - 'A';
    if (cmd) {
        switch (k) {
        case 's': if (e.alt) { toggleSidebar(); return true; } return false;
        case 'o': action(ActOpen); return true;
        case 'i': action(ActInspector); return true;
        case 'l': action(ActRotateLeft); return true;
        case 'r': action(ActRotateRight); return true;
        case '0': action(ActActualSize); return true;
        case '9': action(ActFit); return true;
        case '=': case '+': case XKB_KEY_KP_Add: action(ActZoomIn); return true;
        case '-': case XKB_KEY_KP_Subtract: action(ActZoomOut); return true;
        }
        return false;
    }
    switch (e.keysym) {
    case XKB_KEY_Left: case XKB_KEY_Up: case XKB_KEY_Page_Up: step(-1); return true;
    case XKB_KEY_Right: case XKB_KEY_Down: case XKB_KEY_Page_Down: step(1); return true;
    case XKB_KEY_Home: show(0); return true;
    case XKB_KEY_End: show((int)pics_.size() - 1); return true;
    case XKB_KEY_Escape:
        if (inspector_) inspector_ = false;
        else if (mode_ == Mode::Free) toMode(Mode::Auto);
        redraw();
        return true;
    // no text to type into: + and - zoom without ⌘ too
    case XKB_KEY_plus: case XKB_KEY_equal: case XKB_KEY_KP_Add: action(ActZoomIn); return true;
    case XKB_KEY_minus: case XKB_KEY_KP_Subtract: action(ActZoomOut); return true;
    }
    return false;
}

std::vector<Menu> Preview::menus() {
    auto sep = separator();
    auto item = [](const std::string& l, const std::string& k, int a, bool disabled = false) {
        return MenuEntry{l, k, a, false, disabled};
    };
    bool any = current() != nullptr, ok = any && !current()->failed, many = pics_.size() > 1;
    return {
        {tr("File"), {item(tr("Open…"), "⌘O", ActOpen, chooser_.empty()), sep,
                      item(tr("Show in Files"), "", ActShowInFiles, !any), sep, item(tr("Close"), "⌘W", ActClose)}},
        {trc("menu", "View"), {item(sideShown_ ? tr("Hide Sidebar") : tr("Show Sidebar"), "⌥⌘S", ActSidebar, !any), sep,
                               item(tr("Actual Size"), "⌘0", ActActualSize, !ok),
                                   item(tr("Zoom to Fit"), "⌘9", ActFit, !ok),
                               item(tr("Zoom In"), "⌘+", ActZoomIn, !ok), item(tr("Zoom Out"), "⌘−", ActZoomOut, !ok)}},
        {tr("Go"), {item(tr("Previous"), "←", ActPrev, !many), item(tr("Next"), "→", ActNext, !many)}},
        {tr("Tools"), {item(tr("Rotate Left"), "⌘L", ActRotateLeft, !ok),
                       item(tr("Rotate Right"), "⌘R", ActRotateRight, !ok), sep,
                       item(inspector_ ? tr("Hide Inspector") : tr("Show Inspector"), "⌘I", ActInspector, !any)}},
    };
}

void Preview::action(int id) {
    switch (id) {
    case ActOpen: openPanel(); break;
    case ActShowInFiles:
        if (Pic* p = current()) openApp("files", preview::parentOf(p->path));
        break;
    case ActSidebar: toggleSidebar(); break;
    case ActActualSize: zoomAt(1, 0, 0, 0.3f); break;
    case ActFit: toMode(Mode::Fit); break;
    case ActZoomIn: zoomStep(1); break;
    case ActZoomOut: zoomStep(-1); break;
    case ActPrev: step(-1); break;
    case ActNext: step(1); break;
    case ActRotateLeft: rotate(-1); break;
    case ActRotateRight: rotate(1); break;
    case ActInspector:
        if (current()) {
            inspector_ = !inspector_;
            inspectorAt_ = now();
            animate();
        }
        break;
    }
    redraw();
}

platform::DropAnswer Preview::dragOver(const platform::DragOffer& o) {
    dropping_ = std::find(o.mimes.begin(), o.mimes.end(), "text/uri-list") != o.mimes.end();
    if (!dropping_) return {};
    return {platform::DndCopy, platform::DndCopy, "text/uri-list"};
}

// pictures dropped on the window: shown as if they had been opened
void Preview::drop(float, float, uint32_t, const std::string&, const std::string& data) {
    dropping_ = false;
    std::vector<std::string> paths;
    gchar** uris = g_uri_list_extract_uris(data.c_str());
    for (gchar** u = uris; u && *u; u++)
        if (gchar* f = g_filename_from_uri(*u, nullptr, nullptr)) {
            paths.push_back(f);
            g_free(f);
        }
    g_strfreev(uris);
    if (!paths.empty()) open(paths);
}

// ======================================================================= drawing

// Velocity OS Symbols when it has the symbol, else Preview's own drawing of it, else the personal set
void Preview::glyph(const Rect& box, const std::string& name, Color c) {
    const char* svg = builtinSymbol(name);
    std::string ours = icons().symbolDir().empty() ? "" : icons().symbolDir() + "/" + name + ".svg";
    if (!svg || (!ours.empty() && access(ours.c_str(), R_OK) == 0)) {
        symbol(box, name, c, 0);
        return;
    }
    float sc = r().scale();
    int px = (int)std::lround(std::min(box.w, box.h) * sc);
    std::string key = name + "@" + std::to_string(px);
    auto it = glyphs_.find(key);
    if (it == glyphs_.end()) {
        gfx::Texture t;
        GdkPixbufLoader* ld = gdk_pixbuf_loader_new_with_mime_type("image/svg+xml", nullptr);
        if (ld) {
            gdk_pixbuf_loader_set_size(ld, px, px);
            bool ok = gdk_pixbuf_loader_write(ld, (const guchar*)svg, strlen(svg), nullptr);
            ok = gdk_pixbuf_loader_close(ld, nullptr) && ok;
            GdkPixbuf* pb = ok ? gdk_pixbuf_loader_get_pixbuf(ld) : nullptr;
            if (pb) {
                preview::Pixels p;
                p.w = gdk_pixbuf_get_width(pb);
                p.h = gdk_pixbuf_get_height(pb);
                p.px.resize((size_t)p.w * p.h * 4);
                int n = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
                const guchar* src0 = gdk_pixbuf_read_pixels(pb);
                for (int y = 0; y < p.h; y++)   // only the alpha matters to mask()
                    for (int x = 0; x < p.w; x++) {
                        uint8_t a = n == 4 ? src0[(size_t)y * stride + x * 4 + 3] : 255;
                        uint8_t* d = p.px.data() + ((size_t)(p.h - 1 - y) * p.w + x) * 4;
                        d[0] = d[1] = d[2] = d[3] = a;
                    }
                t.id = upload(p, 0, t.w, t.h);
            }
            g_object_unref(ld);
        }
        it = glyphs_.emplace(key, t).first;
    }
    const gfx::Texture& t = it->second;
    if (!t) return symbol(box, name, c, 0);
    float tw = t.w / sc, th = t.h / sc;
    float x = std::round((box.cx() - tw / 2) * sc) / sc, y = std::round((box.cy() - th / 2) * sc) / sc;
    r().mask({x, y, tw, th}, t.id, c);
}

// The picture drawn only inside the window's rounded shape: clipped row by row through the
// corners' curves (the renderer clips to rectangles), one rectangle for the rest.
void Preview::drawClipped(const Rect& d, GLuint tex, const Rect& area) {
    auto& R = r();
    const Rect W = window();
    Rect vis = d.intersect(area);
    if (vis.w <= 0 || vis.h <= 0) return;
    float rad = kWinR;
    auto inset = [&](float dy) {   // how far the window's curve is in from its side, dy px from the top / bottom
        float k = rad - dy;
        return dy >= rad ? 0.f : rad - std::sqrt(std::max(0.f, rad * rad - k * k));
    };
    std::vector<Rect> rows;
    // only the rows that meet a corner need cutting
    if (vis.y < W.y + rad || vis.bottom() > W.bottom() - rad) {
        float step = 1 / R.scale();
        for (float y = 0; y < rad; y += step) {
            float dx = std::ceil(inset(y + step / 2) * R.scale()) / R.scale();
            rows.push_back({W.x + dx, W.y + y, W.w - 2 * dx, step});
            rows.push_back({W.x + dx, W.bottom() - y - step, W.w - 2 * dx, step});
        }
        rows.push_back({W.x, W.y + rad, W.w, W.h - 2 * rad});
    } else {
        rows.push_back(W);
    }
    for (auto& row : rows) {
        Rect c = row.intersect(vis);
        if (c.w <= 0 || c.h <= 0) continue;
        R.pushClip(c);
        R.image(d, tex, 0);
        R.popClip();
    }
}

void Preview::paintPicture(const Rect& area) {
    auto& R = r();
    Pic* p = current();
    if (!p || p->failed) return;
    if (!anim_.on && !panning_) wantView(*p, zoom_);
    // the neighbours, ready for ← and →
    for (int d : {1, -1}) {
        int n = cur_ + d;
        if (n >= 0 && n < (int)pics_.size() && n != cur_) {
            Pic& q = pics_[n];
            if (!q.view.tex && !q.failed && !dec_.pending(q.path, TagView) && !dec_.pending(p->path, TagView)) {
                float z = q.fullW > 0
                    ? std::min(1.f, std::min(view_.w / (q.rot % 2 ? q.fullH : q.fullW),
                                             view_.h / (q.rot % 2 ? q.fullW : q.fullH))) : 1;
                if (q.fullW > 0) wantView(q, z);
                else dec_.request(q.path, TagView, 1,
                                  std::max(64,
                                           std::min((int)std::ceil(std::max(view_.w, view_.h) * R.scale()), maxSide_)));
            }
        }
    }
    // the sharpest texture there is for the rotation shown: the view's, else the thumbnail, blown up
    const Slot* s = p->view.tex && p->view.rot == p->rot ? &p->view : p->thumb.tex && p->thumb.rot == p->rot
        ? &p->thumb : nullptr;
    if (!s) {
        wantThumb(*p);
        if (dec_.pending(p->path, TagView) || dec_.pending(p->path, TagThumb)) animate();   // until it arrives
        return;
    }
    float dw = p->dispW() > 0 ? p->dispW() : s->w, dh = p->dispH() > 0 ? p->dispH() : s->h;
    float w = dw * zoom_, h = dh * zoom_;
    Rect d{view_.cx() + ox_ - w / 2, view_.cy() + oy_ - h / 2, w, h};
    // a picture that sits inside the view gets a soft shadow, as paper on the table
    if ((!s->px || !s->px->alpha) && d.x > area.x + 2 && d.right() < area.right() - 2 && d.y > area.y + 2 &&
        d.bottom() < area.bottom() - 2)
        R.shadow(d.offset(0, 2), 1, 10, Color::black(isDark() ? 0.45f : 0.16f));
    drawClipped(d, s->tex, area);
    if (dec_.pending(p->path, TagView)) animate();   // the sharper one is on its way
}

void Preview::buildEmpty(ui::Node& area) {
    auto& L = layout();
    area.column().center().gap(6).padEdge(YGEdgeTop, kToolbarH);
    Pic* p = current();
    bool failed = p && p->failed;
    ui::Node& ic = L.box().size(56, 46).margin(YGEdgeBottom, 8);
    ic.onPaint([this, failed](const Rect& f) {
        symbol(f, failed ? "exclamationmark.triangle.fill" : "photo", fg(0.28f), 113);
    });
    area.add(ic);
    if (failed) {
        std::string name = preview::baseName(p->path);
        area.add(L.label(ts().ellipsize(Semibold, 15, trf("“%1” couldn't be opened.", name), view_.w - 40), Semibold,
                         15, kInk, 1));
        area.add(L.label(tr("It may be damaged, or in a format Preview doesn't know."), Regular, 12.5f, kInk2, 1));
        return;
    }
    area.add(L.label(tr("No Picture Open"), Semibold, 15, kInk, 1));
    area.add(L.label(chooser_.empty() ? tr("Drop pictures here to see them.")
                     : tr("Choose File > Open…, or drop pictures here."),
                     Regular, 12.5f, kInk2, 1));
    if (!chooser_.empty()) {
        bool hot = hover() == "open";
        auto& R = r();
        ui::Node& b = L.box().h(28).pad(16, 0).center().margin(YGEdgeTop, 12).hit("open");
        b.onPaint([&R, hot](const Rect& f) { glassControl(R, f, f.h / 2, hot); });
        b.add(L.label(tr("Open…"), Medium, 13, kInk));
        area.add(b);
    }
}

void Preview::buildToolbar(ui::Node& root, float areaX, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    Pic* p = current();
    bool ok = p && !p->failed;

    auto button = [&](ui::Node& cap, const std::string& hid, const std::string& sym, bool en, bool on = false) {
        bool hot = hover() == hid && en;
        ui::Node& b = L.box().size(38, 30).center().hit(en ? hid : "");
        b.onPaint([this, &R, sym, en, hot, on](const Rect& f) {
            if (on) R.rect(f, 15, fg(0.16f));
            else if (hot) R.rect(f, 15, fg(0.09f));
            glyph(f.inset(11, 8), sym, fg(en ? 0.92f : 0.30f));
        });
        cap.add(b);
    };
    auto capsuleBox = [&]() -> ui::Node& {
        ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
        c.onPaint([&R](const Rect& f) { capsule(R, f); });
        return c;
    };

    // the sidebar button, beside the window's lights (over the sidebar when it shows)
    {
        ui::Node& c = capsuleBox().absolute(84, (kToolbarH - 36) / 2);
        button(c, "tb:sidebar", "sidebar.left", !pics_.empty(), sideShown_);
        root.add(c);
    }

    float x0 = std::max(84.f + 44 + 10, areaX + 14);
    ui::Node& tb = L.box().absolute(x0, 0).size(W.w - x0, kToolbarH).row().align(YGAlignCenter).gap(10)
        .padEdge(YGEdgeRight, 12).hit("title");
    // the name, and where it is in the list / its size
    {
        ui::Node& t = L.box().column().grow().shrink(1).justify(YGJustifyCenter);
        float maxW = std::max(40.f, W.w - x0 - 300);
        std::string name = p ? preview::baseName(p->path) : tr(desc().name);
        t.add(L.label(ts().ellipsize(kTitleFont, 14, name, maxW), kTitleFont, 14, focused ? kInk : kInk2));
        std::string sub;
        if (pics_.size() > 1) sub = trf("%1 of %2", cur_ + 1, pics_.size());
        if (p && p->fullW > 0)
            sub += (sub.empty() ? "" : "  ·  ") + std::to_string(p->dispW()) + " × " + std::to_string(p->dispH());
        if (!sub.empty()) t.add(L.label(ts().ellipsize(Regular, 11, sub, maxW), Regular, 11, kInk2));
        tb.add(t);
    }
    {
        ui::Node& c = capsuleBox();
        button(c, "tb:info", "info.circle", p != nullptr, inspector_);
        tb.add(c);
    }
    {
        ui::Node& c = capsuleBox();
        button(c, "tb:zoomout", "minus.magnifyingglass", ok && tz_ > minZoom() * 1.01f);
        // the zoom as a percentage: a click fits the picture, or shows it at actual size
        std::string pct = ok ? std::to_string((int)std::lround(zoom_ * 100)) + "%" : "–";
        bool hot = hover() == "tb:percent" && ok;
        ui::Node& lb = L.box().size(50, 30).center().hit(ok ? "tb:percent" : "");
        lb.onPaint([&R, hot](const Rect& f) {
            if (hot) R.rect(f, 15, fg(0.09f));
        });
        lb.add(L.label(pct, Medium, 12, ok ? kInk : fg(0.3f), 1));
        c.add(lb);
        button(c, "tb:zoomin", "plus.magnifyingglass", ok && tz_ < maxZoom() * 0.99f);
        tb.add(c);
    }
    {
        ui::Node& c = capsuleBox();
        button(c, "tb:rotate", "rotate.left", ok);
        tb.add(c);
    }
    root.add(tb);
}

void Preview::buildInspector(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    Pic* p = current();
    if (!p) return;
    if (factsFor_ != p->path) {   // read once per picture (a stat and the header)
        facts_ = preview::facts(p->path);
        factsFor_ = p->path;
    }
    const float cardW = 300, keyW = 92, valW = cardW - 32 - keyW - 10;
    float t = now() - inspectorAt_;
    auto st = motion::panelIn(t);
    if (st.opacity < 1) animate();
    ui::Node& card = L.box().absolute(W.w - cardW - 12, kToolbarH + 4).w(cardW).column().pad(16, 14).gap(3)
        .hit("inspector");
    card.fade(st.opacity);   // the whole card, its contents too
    card.onPaint([&R](const Rect& f) {
        popoverGlass(R, f, 18);
        // over a bright photo the glass alone reads poorly: a veil of the panel's colour
        R.rect(f, 18, isDark() ? Color{0.16f, 0.16f, 0.17f, 0.7f} : Color{0.975f, 0.975f, 0.98f, 0.78f});
        popoverBorder(R, f, 18);
    });
    {
        ui::Node& head = L.box().row().h(36).gap(10).align(YGAlignCenter).margin(YGEdgeBottom, 8);
        Slot* s = p->thumb.tex && p->thumb.rot == p->rot ? &p->thumb : p->view.tex && p->view.rot == p->rot ? &p->view
            : nullptr;
        GLuint tex = s ? s->tex : 0;
        float tw = s ? s->w : 1, th = s ? s->h : 1;
        ui::Node& ic = L.box().size(36, 36);
        ic.onPaint([this, &R, tex, tw, th](const Rect& f) {
            if (!tex) return symbol(f.inset(4), "photo", fg(0.4f), 113);
            float k = std::min(f.w / tw, f.h / th);
            R.image({f.cx() - tw * k / 2, f.cy() - th * k / 2, tw * k, th * k}, tex, 3);
        });
        head.add(ic);
        ui::Node& names = L.box().column().shrink(1);
        names.add(L.label(ts().ellipsize(Bold, 13, preview::baseName(p->path), cardW - 32 - 46), Bold, 13, kInk));
        names.add(L.label(ts().ellipsize(Regular, 11, preview::kindName(facts_.type), cardW - 32 - 46), Regular, 11,
                          kInk2));
        head.add(names);
        card.add(head);
    }
    auto line = [&](const std::string& k, const std::string& v, size_t maxLines = 1) {
        auto vs = wrapChars(ts(), Regular, 12, v.empty() ? "—" : v, valW, maxLines);
        for (size_t i = 0; i < vs.size(); i++) {
            ui::Node& row = L.box().row().h(17).align(YGAlignCenter).gap(10);
            row.add(L.label(i ? "" : k, Regular, 12, kInk2, 2).w(keyW));
            row.add(L.label(vs[i], Regular, 12, kInk).grow().shrink(1));
            card.add(row);
        }
    };
    int w = p->fullW > 0 ? p->fullW : facts_.w, h = p->fullW > 0 ? p->fullH : facts_.h;
    line(tr("Dimensions:"), w > 0 ? trf("%1 × %2 pixels", w, h) : "");
    line(tr("Size:"), facts_.ok || facts_.size ? preview::humanBytes(facts_.size) : "");
    line(tr("Kind:"), preview::kindName(facts_.type), 2);
    line(tr("Modified:"), preview::dateOf(facts_.mtime), 2);
    line(tr("Where:"), preview::parentOf(p->path), 4);
    if (p->rot) line(tr("Rotation:"), trf("%1° (not saved)", p->rot * 90));
    root.add(card);
}

void Preview::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    Color bg = pictureBg();
    root.onPaint([&R, bg](const Rect& f) { R.rect(f, kWinR, bg); });

    // the sidebar slides in from the left; the picture's area is what it leaves
    float sideT = side_.value();
    if (side_.running()) animate();
    float sideW = kSideW * sideT;
    float areaX = sideW;
    Rect area{W.x + areaX, W.y, W.w - areaX, W.h};
    view_ = {area.x + 14, W.y + kToolbarH + 4, area.w - 28, W.h - kToolbarH - 18};
    settle();

    // ---- the picture (or what to say instead)
    ui::Node& pic = L.box().absolute(areaX, 0).size(W.w - areaX, W.h).hit("pic");
    Pic* p = current();
    if (!p || p->failed) {
        buildEmpty(pic);
    } else {
        pic.onPaint([this](const Rect& f) { paintPicture(f); });
    }
    if (dropping_) pic.onPaintAfter([&R](const Rect& f) {
        R.rectBorder(f.inset(6), kWinR - 6, Color::black(0), 3, kAccent);
    });
    root.add(pic);

    // ---- the sidebar: a pane of thumbnails flush with the window's left edge, under its lights
    if (sideW > 0.5f) {
        // (sliding: a column as wide as what is left of it, clipped there, the pane full width inside it)
        ui::Node& clip = L.box().absolute(0, 0).size(sideW, W.h).clip();
        ui::Node& outer = L.box().absolute(sideW - kSideW, 0).size(kSideW, W.h).pad(kSideInset);
        ui::Node& panel = L.box().grow().column().padEdge(YGEdgeTop, kToolbarH - kSideInset);
        bool see = seeThrough();
        panel.onPaint([&R, &clip, focused, see](const Rect& f) {
            // the pane's rounded corners stay on the window's: it starts at the window's edge, not past it
            Rect g = f;
            float d = clip.frame.x - (f.x - kSideInset);
            if (d > 0) {
                g.x += d;
                g.w -= d;
            }
            if (g.w + 2 * kSideInset > 0) sidebarPanel(R, g, focused, see);
        });
        ui::Node& list = L.box().grow().hit("side");
        list.onPaint([this, focused](const Rect& f) { paintSidebar(f, focused); });
        panel.add(list);
        outer.add(panel);
        clip.add(outer);
        root.add(clip);
    }

    // ---- the toolbar floats over the picture, which fades out under it (the scroll edge)
    ui::Node& band = L.box().absolute(areaX, 0).size(W.w - areaX, kToolbarH + 10);
    bool roundLeft = sideW < kSideInset;
    band.onPaint([&R, bg, roundLeft](const Rect& f) {
        if (roundLeft) {   // the window's top-left corner is the band's too
            float solid = kWinR;
            R.pushClip({f.x, f.y, f.w, solid});
            R.rect({f.x, f.y, f.w, solid + kWinR}, kWinR, bg);
            R.popClip();
            R.rectGradient({f.x, f.y + solid, f.w, f.h - solid}, 0, bg, bg.alpha(0));
        } else {
            scrollEdge(R, f, bg, 0);
        }
        R.captureBackdrop();   // the capsules refract the picture under them
    });
    root.add(band);
    root.add(L.box().absolute(0, 0).size(W.w, kToolbarH).hit("title"));
    buildToolbar(root, areaX, focused);
    if (inspector_ && p) buildInspector(root);
}

} // namespace

// The window takes the first picture's shape (its size, within reason), as Preview's does.
static void windowSize(int argc, char** argv, int& w, int& h) {
    w = 880;
    h = 620;
    std::vector<std::string> files;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--scale" || a == "--screenshot" || a == "--frames" || a == "--script" || a == "--icons" ||
            a == "--blur") i++;
        else if (a.rfind("--", 0) != 0) files.push_back(a);
    }
    if (files.empty()) return;
    int iw = 0, ih = 0;
    if (!gdk_pixbuf_get_file_info(files[0].c_str(), &iw, &ih) || iw <= 0 || ih <= 0) return;
    // a sideways camera photo: its EXIF says so (a tiny decode reads it; JPEG decodes 1/8 size fast)
    gchar* ct = g_content_type_guess(files[0].c_str(), nullptr, 0, nullptr);
    if (ct && g_content_type_is_a(ct, "image/jpeg"))
        if (GdkPixbuf* pb = gdk_pixbuf_new_from_file_at_size(files[0].c_str(), 64, 64, nullptr)) {
            const gchar* o = gdk_pixbuf_get_option(pb, "orientation");
            if (o && atoi(o) >= 5 && atoi(o) <= 8) std::swap(iw, ih);
            g_object_unref(pb);
        }
    g_free(ct);
    float side = files.size() > 1 ? kSideW : 0;
    float k = std::min({1100.f / iw, 760.f / ih, 1.f});
    w = std::clamp((int)(iw * k + 28 + side), 560, 1300);
    h = std::clamp((int)(ih * k + kToolbarH + 18), 380, 900);
}

int main(int argc, char** argv) {
    int w, h;
    windowSize(argc, argv, w, h);
    Preview app(w, h);
    return app.run(argc, argv);
}
