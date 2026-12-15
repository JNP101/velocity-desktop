// Quick Look: the preview window Space opens in Files.
//   velocity-files --quicklook [--follow] PATH...
// Pictures fill the window. Source code is shown with line numbers and colours (syntax.h), plain text
// and Markdown as text. Music plays with its cover, title and artist; movies play in the window
// (media.h: FFmpeg). PDFs show their first page (pdftoppm, cached). Anything else: its big icon with
// name, kind, size and date.
// The title bar has the name and "Open with <App>". Space, Esc or ⌘W close it. With --follow it
// belongs to a Files window: "show PATH" lines on stdin change what it shows, arrow keys are sent
// back as "key up|down|left|right" lines on stdout, and it closes when that window does.
#include "common.h"
#include "media.h"
#include "ops.h"
#include "syntax.h"
#include "markdown.h"
#include "sphere/appindex.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace finder {

using namespace sphere;
using namespace text;

namespace {

const float kTitleH = 38;

// a picture of a document's first page / a movie frame, made once and cached
struct Render {
    std::atomic<bool> done{false};
    std::string png;   // "" = couldn't
};

std::string cacheFor(const std::string& path, long long mtime, const char* tag) {
    std::string key = path + "@" + std::to_string(mtime) + tag;
    gchar* md5 = g_compute_checksum_for_string(G_CHECKSUM_MD5, key.c_str(), -1);
    std::string dir = std::string(g_get_user_cache_dir()) + "/velocityos/quicklook";
    g_mkdir_with_parents(dir.c_str(), 0700);
    std::string out = dir + "/" + md5 + ".png";
    g_free(md5);
    return out;
}

bool run(const std::vector<std::string>& argv) {
    std::vector<char*> a;
    for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    gint status = 1;
    GError* e = nullptr;
    bool ok = g_spawn_sync(nullptr, a.data(), nullptr,
                           (GSpawnFlags)(G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
                           nullptr, nullptr, nullptr, nullptr, &status, &e);
    if (e) g_error_free(e);
    return ok && g_spawn_check_wait_status(status, nullptr);
}

std::shared_ptr<Render> renderAsync(const FileEntry& e, bool pdf) {
    auto r = std::make_shared<Render>();
    std::string out = cacheFor(e.path, e.mtime, pdf ? "pdf" : "video");
    if (access(out.c_str(), R_OK) == 0) {
        r->png = out;
        r->done = true;
        return r;
    }
    std::string path = e.path;
    std::thread([r, out, path, pdf] {
        std::string tmp = out + ".part";
        bool ok;
        if (pdf) {   // page 1, 1400 px wide; pdftoppm adds the extension itself
            ok = run({"pdftoppm", "-png", "-f", "1", "-l", "1", "-singlefile", "-scale-to-x", "1400", "-scale-to-y",
                      "-1", path, tmp}) &&
                 rename((tmp + ".png").c_str(), out.c_str()) == 0;
        } else {      // a frame a little way in (the first is often black)
            ok = run({"ffmpeg", "-loglevel", "error", "-y", "-ss", "1", "-i", path, "-frames:v", "1", "-vf",
                      "scale='min(1600,iw)':-2", "-f", "image2", "-c:v", "png", tmp}) &&
                 rename(tmp.c_str(), out.c_str()) == 0;
            if (!ok)   // shorter than a second
                ok = run({"ffmpeg", "-loglevel", "error", "-y", "-i", path, "-frames:v", "1", "-f", "image2", "-c:v",
                          "png", tmp}) &&
                     rename(tmp.c_str(), out.c_str()) == 0;
        }
        if (ok) r->png = out;
        r->done = true;
    }).detach();
    return r;
}

bool isPdf(const FileEntry& e) { return e.type == "application/pdf"; }
bool isVideo(const FileEntry& e) { return e.type.rfind("video/", 0) == 0; }
bool isAudio(const FileEntry& e) { return e.type.rfind("audio/", 0) == 0; }
bool isPicture(const FileEntry& e) { return e.type.rfind("image/", 0) == 0 && e.type != "image/svg+xml"; }

// Text to show as text: what Files calls text, and anything else small that reads as text (no NULs,
// valid UTF-8 at the start): Makefile, .gitignore, a .conf or source file with no known type
bool showsAsText(const FileEntry& e) {
    if (isText(e)) return true;
    if (e.dir || e.app >= 0 || e.size > 2 * 1024 * 1024 || isPicture(e) || isVideo(e) || isAudio(e) || isPdf(e))
        return false;
    if (e.type.rfind("application/", 0) == 0 && e.type != "application/octet-stream" &&
        e.type != "application/x-zerosize" &&
        !syntax::detect(e.path, "", e.type))
        return false;   // a known kind of document (zip, office...)
    std::ifstream in(e.path, std::ios::binary);
    char b[8192];
    in.read(b, sizeof b);
    std::streamsize n = in.gcount();
    if (n <= 0) return e.size == 0;
    if (memchr(b, 0, (size_t)n)) return false;
    const gchar* end = nullptr;
    g_utf8_validate(b, (gssize)n, &end);
    return end && end - b >= n - 4;   // (a character cut at the end of the sample)
}

// colours of the code view (syntax::Kind), light and dark
Color codeColor(syntax::Kind k) {
    bool d = isDark();
    switch (k) {
    case syntax::Comment: return d ? Color::rgb(127, 140, 152) : Color::rgb(108, 121, 134);
    case syntax::String: return d ? Color::rgb(252, 106, 93) : Color::rgb(196, 26, 22);
    case syntax::Number: return d ? Color::rgb(208, 191, 105) : Color::rgb(28, 0, 207);
    case syntax::Keyword: return d ? Color::rgb(252, 95, 163) : Color::rgb(155, 35, 147);
    case syntax::Type: return d ? Color::rgb(93, 216, 255) : Color::rgb(11, 79, 121);
    case syntax::Function: return d ? Color::rgb(103, 183, 164) : Color::rgb(50, 109, 116);
    case syntax::Preproc: return d ? Color::rgb(253, 143, 63) : Color::rgb(100, 56, 32);
    case syntax::Tag: return d ? Color::rgb(93, 216, 255) : Color::rgb(11, 79, 121);
    case syntax::Attr: return d ? Color::rgb(208, 168, 255) : Color::rgb(130, 70, 190);
    case syntax::Added: return d ? Color::rgb(103, 214, 116) : Color::rgb(30, 130, 50);
    case syntax::Removed: return d ? Color::rgb(252, 106, 93) : Color::rgb(196, 26, 22);
    case syntax::Heading: return d ? Color::rgb(160, 160, 165) : Color::rgb(110, 110, 115);
    default: return isDark() ? Color::white(0.88f) : Color::black(0.86f);
    }
}

// the width of a piece of the monospaced grid: Thai vowels above and below and tone marks take none
int cells(const std::string& s, size_t a, size_t b) {
    int n = 0;
    for (size_t i = a; i < b && i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        uint32_t cp = len == 3 && i + 2 < s.size()
            ? ((c & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6) | ((unsigned char)s[i + 2] & 0x3F) : 0;
        bool mark = cp == 0x0E31 || (cp >= 0x0E34 && cp <= 0x0E3A) || (cp >= 0x0E47 && cp <= 0x0E4E) ||
            (cp >= 0x0300 && cp <= 0x036F);
        if (!mark) n++;
        i += len;
    }
    return n;
}

// a probe of a music or movie file, and its cover art, made off the UI thread
struct Probe {
    std::atomic<bool> done{false};
    media::Info info;
    std::string cover;   // png ("" = none)
};

class QuickLook : public FilesApp {
public:
    QuickLook(std::vector<std::string> paths, bool follow, int w, int h)
        : FilesApp(w, h), paths_(std::move(paths)), follow_(follow) {
        setMinSize(320, 220);
    }

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return kTitleH; }
    void languageChanged() override {
        if (!cur_.path.empty()) setTitle(placeName(cur_.path));
    }

    void started(const std::vector<std::string>&) override {
        show(paths_.empty() ? "" : paths_[0]);
        if (follow_) {
            fcntl(0, F_SETFL, O_NONBLOCK);
            watchFd(0, [this] { readFiles(); });
        }
    }

    bool key(const platform::InputEvent& e) override {
        bool cmd = e.ctrl || e.super;
        if (player_) {   // Return plays or pauses, J / L ten seconds back or on
            if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter || e.keysym == XKB_KEY_k) {
                togglePlay();
                return true;
            }
            if (e.keysym == XKB_KEY_j || e.keysym == XKB_KEY_l) {
                player_->seek(player_->position() + (e.keysym == XKB_KEY_j ? -10 : 10));
                if (playWanted_) player_->play();
                redraw();
                return true;
            }
        }
        if (text_ && maxScroll_ > 0) {   // the text: a page, to the start, to the end
            switch (e.keysym) {
            case XKB_KEY_Page_Down: case XKB_KEY_KP_Page_Down: scrollTo(scroll_ + page()); return true;
            case XKB_KEY_Page_Up: case XKB_KEY_KP_Page_Up: scrollTo(scroll_ - page()); return true;
            case XKB_KEY_Home: case XKB_KEY_KP_Home: scrollTo(0); return true;
            case XKB_KEY_End: case XKB_KEY_KP_End: scrollTo(maxScroll_); return true;
            case XKB_KEY_Up: if (cmd) { scrollTo(0); return true; } break;
            case XKB_KEY_Down: if (cmd) { scrollTo(maxScroll_); return true; } break;
            }
        }
        switch (e.keysym) {
        case XKB_KEY_space: case XKB_KEY_Escape: quit(); return true;
        case XKB_KEY_Up: step("up", -1); return true;
        case XKB_KEY_Down: step("down", 1); return true;
        case XKB_KEY_Left: step("left", -1); return true;
        case XKB_KEY_Right: step("right", 1); return true;
        case XKB_KEY_o: case XKB_KEY_O:
            if (cmd) openIt();
            return cmd;
        }
        return false;
    }

    void click(const std::string& part, bool) override {
        if (part == "vscroll") {   // the knob: dragged from where it was taken; the track: a page that way
            float y = mouseY();
            if (y >= barKnobY_ && y <= barKnobY_ + barKnobH_) {
                barDrag_ = true;
                barGrab_ = y - barKnobY_;
            } else {
                scrollTo(scroll_ + (y < barKnobY_ ? -1 : 1) * page());
            }
            barShownAt_ = now();
            return;
        }
        if (part == "open") openIt();
        else if (part == "media:play" || part == "media:video") togglePlay();
        else if (part == "media:bar" && player_ && player_->duration() > 0) {   // jump there; held: scrub
            scrubbing_ = true;
            scrubTo(mouseX());
        }
    }

    void drag(float x, float y) override {
        if (barDrag_) {
            float room = barTrack_.h - barKnobH_;
            if (room > 0) scrollTo((y - barGrab_ - barTrack_.y) / room * maxScroll_);
            return;
        }
        if (scrubbing_) scrubTo(x);
    }

    void release() override {
        if (barDrag_) {
            barDrag_ = false;
            barShownAt_ = now();
            animate();
        }
        if (!scrubbing_) return;
        scrubbing_ = false;
        if (player_) {
            player_->seek(scrubT_);
            if (playWanted_) player_->play();
        }
        redraw();
    }

    void scroll(const std::string&, float dy) override {
        if (maxScroll_ <= 0) return;
        scrollTo(scroll_ + dy * 2.5f);
    }

    void tick() override {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        if (r().takeDecoded()) redraw();
        if (probe_ && probe_->done && !player_ && (probe_->info.audio || probe_->info.video)) {   // ready: it plays
            // decoded at about the size shown (the window may not have its size yet, or be resizing to it)
            float sc = std::max(1.f, r().scale());
            int mw = std::clamp((int)(std::max(window().w, 960.f) * sc), 640, 1920);
            int mh = std::clamp((int)(std::max(window().h, 540.f) * sc), 360, 1200);
            player_ = std::make_unique<media::Player>(cur_.path, probe_->info, mw, mh);
            player_->play();
            playWanted_ = true;
            redraw();
        }
        if (probe_ && !probe_->done) animate();
        if (player_) {
            if (player_->playing() && player_->ended()) {   // at the end: stops there
                player_->pause();
                playWanted_ = false;
                redraw();
            }
            if (mouseX() != lastMx_ || mouseY() != lastMy_) {   // the controls show while the pointer moves
                lastMx_ = mouseX();
                lastMy_ = mouseY();
                movedAt_ = now();
                redraw();
            }
            if (player_->playing() || player_->waiting()) {
                animate();
                redraw();
            } else if (now() - movedAt_ < 3) {
                animate();
            }
        }
        if (render_ && render_->done && !renderShown_) {
            renderShown_ = true;
            redraw();
        }
        if (render_ && !render_->done) animate();   // keep ticking until the page / frame is ready
    }

    void build(ui::Node& root, bool focused) override;

    // Not the traffic lights: a preview only closes. One round button, black and white, apart from
    // the window's colours: a dark lens over pictures and movies, a quiet grey over text.
    void trafficLights(ui::Node& root, bool focused) override {
        const float d = 22;
        bool hot = hover() == "close";
        bool overPicture = overPicture_;
        ui::Node& b = layout().box().absolute(13, kTitleH / 2 + 3 - d / 2).size(d, d).hit("close");
        b.onPaint([this, hot, focused, overPicture](const Rect& f) {
            Color bg, ink;
            if (overPicture) {
                bg = Color::black(hot ? 0.62f : 0.42f);
                ink = Color::white(hot ? 1.f : focused ? 0.9f : 0.6f);
            } else if (isDark()) {
                bg = Color::white(hot ? 0.22f : 0.1f);
                ink = Color::white(hot ? 0.95f : focused ? 0.72f : 0.45f);
            } else {
                bg = Color::black(hot ? 0.16f : 0.065f);
                ink = Color::black(hot ? 0.85f : focused ? 0.62f : 0.4f);
            }
            r().rect(f, f.h / 2, bg);
            symbol(f.inset(7, 7), "xmark", ink, 0);
        });
        root.add(b);
    }

private:
    bool overPicture_ = false;   // (build: the close button is a lens over a picture)
    void show(const std::string& path) {
        cur_ = entryFor(path);
        scroll_ = 0;
        lines_.clear();
        spans_.clear();
        rows_.clear();
        shapes_.clear();
        rowsW_ = -1;
        truncated_ = false;
        lang_ = nullptr;
        text_ = false;
        render_.reset();
        renderShown_ = false;
        player_.reset();
        probe_.reset();
        r().dropStream(frameTex_);
        scrubbing_ = false;
        if (showsAsText(cur_)) {
            text_ = true;
            loadText();
            lang_ = syntax::detect(cur_.path, lines_.empty() ? "" : lines_[0], cur_.type);
            if (!markdown()) spans_ = syntax::highlight(lang_, lines_);   // (plain text: one plain span a line)
        } else if (isPdf(cur_)) {
            render_ = renderAsync(cur_, true);
        } else if (isVideo(cur_) || isAudio(cur_)) {
            if (isVideo(cur_)) render_ = renderAsync(cur_, false);   // a still to show until it plays
            auto p = std::make_shared<Probe>();
            probe_ = p;
            std::string path = cur_.path, cover = cacheFor(cur_.path, cur_.mtime, "cover");
            std::thread([p, path, cover] {
                p->info = media::probe(path);
                if (p->info.cover && (access(cover.c_str(), R_OK) == 0 || media::coverArt(path, cover)))
                    p->cover = cover;
                p->done = true;
            }).detach();
        }
        opener_.clear();
        if (!cur_.dir) {
            auto o = files::openers(cur_.path);
            if (!o.empty()) opener_ = o[0].name;
        }
        setTitle(placeName(cur_.path));
        redraw();
    }

    void loadText() {
        std::ifstream in(cur_.path, std::ios::binary);
        std::string line;
        size_t bytes = 0;
        while (std::getline(in, line)) {
            if (lines_.size() >= 5000 || bytes >= 512 * 1024) {
                truncated_ = true;
                break;
            }
            bytes += line.size() + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::string out;   // tabs to 4 spaces, control characters dropped
            for (char c : line) {
                if (c == '\t') out.append(4 - out.size() % 4, ' ');
                else if ((unsigned char)c >= 0x20 || (unsigned char)c >= 0x80) out += c;
            }
            lines_.push_back(out);
        }
        for (auto& l : lines_)
            if (!g_utf8_validate(l.c_str(), (gssize)l.size(), nullptr)) {
                gchar* fixed = g_utf8_make_valid(l.c_str(), (gssize)l.size());
                l = fixed;
                g_free(fixed);
            }
    }

    float page() const { return std::max(40.f, viewH_ - kTitleH - 60); }
    bool markdown() const { return lang_ && syntax::prose(lang_); }

    void step(const char* dir, int delta) {
        if (follow_) {   // Files moves its selection and tells us what to show
            std::string line = std::string("key ") + dir + "\n";
            if (write(1, line.data(), line.size()) < 0) quit();
            return;
        }
        if (paths_.size() < 2) return;
        idx_ = (int)((idx_ + delta + (int)paths_.size()) % (int)paths_.size());
        show(paths_[idx_]);
    }

    void readFiles() {
        char b[1024];
        ssize_t k;
        bool eof = false;
        while ((k = read(0, b, sizeof b)) > 0) in_.append(b, k);
        if (k == 0) eof = true;
        for (size_t nl; (nl = in_.find('\n')) != std::string::npos;) {
            std::string line = in_.substr(0, nl);
            in_.erase(0, nl + 1);
            if (line.rfind("show ", 0) == 0) show(line.substr(5));
        }
        if (eof) quit();   // Files closed us (or went away)
    }

    void openIt() {
        if (cur_.dir) {
            openApp("files", cur_.path);
            return;
        }
        std::string p = cur_.path;
        withToken([p](std::string token) { files::open(p, token); });
    }

    void buildGeneric(ui::Node& area);
    void buildText(ui::Node& area, const Rect& W);
    void buildMusic(ui::Node& area);
    void buildVideo(ui::Node& root, ui::Node& area, const Rect& W);
    ui::Node& mediaControls(bool overVideo, float width);

    void togglePlay() {
        if (!player_) return;
        if (player_->playing()) player_->pause();
        else player_->play();
        playWanted_ = player_->playing();
        movedAt_ = now();
        redraw();
    }
    void scrubTo(float x) {
        if (!player_ || barRect_.w <= 0) return;
        scrubT_ = std::clamp((x - barRect_.x) / barRect_.w, 0.f, 1.f) * player_->duration();   // (seeks on release)
        redraw();
    }

    std::vector<std::string> paths_;
    bool follow_ = false;
    int idx_ = 0;
    FileEntry cur_;
    std::vector<std::string> lines_;
    bool text_ = false;
    const syntax::Lang* lang_ = nullptr;
    std::vector<std::vector<syntax::Span>> spans_;
    // The text as laid out for a width: rows of runs (a piece of text in one font and colour, at x from
    // the left of the text), and shapes under them (code blocks, quote bars, rules, table lines...).
    enum { DecoCode = 1, DecoBadge = 2, DecoStrike = 4 };
    struct Run { std::string text; text::Font font = Regular; float size = 13, x = 0,
                w = 0; Color color{}; int deco = 0; };
    struct Row { float y = 0, lh = 20; int number = -1; std::vector<Run> runs; };   // number: the gutter's (code)
    enum ShapeKind { ShapeFill, ShapeBorder, ShapeSymbol, ShapeCheck };
    struct Shape { ShapeKind kind = ShapeFill; Rect r; float radius = 0; Color c{}; std::string sym; bool on = false; };
    void layoutRows(float width, float cw);
    void layoutCode(float width, float cw, bool plain);
    void layoutMarkdown(float width, float cw);
    std::vector<std::vector<Run>> wrapRuns(const md::Spans& spans, float width, text::Font font, float size,
                                           Color color);
    std::vector<Row> rows_;
    std::vector<Shape> shapes_;
    float rowsW_ = -1, docH_ = 0, column_ = 0;   // column_: the Markdown's width (centred)
    bool truncated_ = false;                      // only the start of a big file is shown
    // the overlay scroll bar (as Files'): shown while scrolling and when the pointer comes near, dragged
    // by its knob, a click on its track pages
    float barShownAt_ = -10, barGrab_ = 0, barKnobY_ = 0, barKnobH_ = 0, viewH_ = 0;
    Rect barTrack_{};
    bool barDrag_ = false;
    void scrollTo(float y) {
        scroll_ = std::clamp(y, 0.f, maxScroll_);
        barShownAt_ = now();
        animate();
        redraw();
    }
    std::shared_ptr<Probe> probe_;
    std::unique_ptr<media::Player> player_;
    bool playWanted_ = false, scrubbing_ = false;
    double scrubT_ = 0;
    gfx::Texture frameTex_;
    std::vector<unsigned char> frame_;
    Rect barRect_;
    float lastMx_ = -1, lastMy_ = -1;
    double movedAt_ = 0;
    std::shared_ptr<Render> render_;
    bool renderShown_ = false;
    std::string opener_, in_;
    float scroll_ = 0, maxScroll_ = 0;
};

void QuickLook::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    // no title bar. The content fills the window; the close button, the name
    // and "Open with" float over it. Behind text and icons the window is glass (the compositor blurs
    // the desktop behind it), else a dark panel.
    bool see = seeThrough();
    bool reading = text_ && !lines_.empty();   // text: a more solid glass, so it reads over any wallpaper
    root.onPaint([&R, see, reading](const Rect& f) {
        if (see) {
            R.erase(f, kWinR);
            R.rect(f, kWinR, isDark() ? Color{0.105f, 0.105f, 0.115f, reading ? 0.88f : 0.62f}
                                      : Color{0.97f, 0.97f, 0.975f, reading ? 0.92f : 0.7f});
        } else {
            R.rect(f, kWinR, isDark() ? Color::rgb(30, 30, 31) : Color::rgb(246, 246, 247));
        }
    });

    // ---- the preview, the whole window
    std::string pic;
    if (isPicture(cur_)) pic = cur_.path;
    else if (render_ && render_->done && !render_->png.empty()) pic = render_->png;
    bool waiting = render_ && !render_->done;
    bool music = probe_ && (isAudio(cur_) || (probe_->done && probe_->info.ok && !probe_->info.video));
    bool movie = !music && player_ && player_->info().video;
    bool overPicture = (!pic.empty() && !isPdf(cur_)) || movie;
    overPicture_ = overPicture;
    // pictures, movies and the generic view move the window when dragged (there's no title bar to hold)
    ui::Node& area = L.box().grow().shrink(1).h(1).clip().hit(text_ ? "body" : "title");
    if (music) {
        if (!probe_->done) {
            area.center();
            area.add(L.label(tr("Loading…"), Regular, 13, fg(0.45f)));
        } else if (!probe_->info.ok) {
            buildGeneric(area);
        } else {
            buildMusic(area);
        }
    } else if (movie) {
        buildVideo(root, area, W);
    } else if (!pic.empty()) {
        bool video = isVideo(cur_), pdf = isPdf(cur_);
        area.onPaint([this, &R, pic, video, pdf](const Rect& f) {
            float sc = R.scale();
            Rect box = pdf ? Rect{f.x + 24, f.y + kTitleH + 6, f.w - 48, f.h - kTitleH - 24} : f;
            gfx::Texture tx = R.loadImageAsync(pic, (int)(box.w * sc), (int)(box.h * sc), true);
            if (!tx) {
                symbol({f.cx() - 12, f.cy() - 12, 24, 24}, "photo", fg(0.25f), 113);
                return;
            }
            float k = std::min(box.w / tx.w, box.h / tx.h);
            if (!pdf) k = std::min(k, 2.f / sc);   // small pictures aren't blown up past 2x
            Rect d{box.cx() - tx.w * k / 2, box.cy() - tx.h * k / 2, tx.w * k, tx.h * k};
            if (pdf) {
                R.shadow(d.offset(0, 2), 2, 10, Color::black(0.5f));
                R.rect(d, 0, Color::white());
                R.image(d, tx.id, 0);
            } else {
                // edge to edge: the window's rounded corners; letterboxed: a card
                bool edge = d.x <= f.x + 1.5f || d.y <= f.y + 1.5f;
                R.image(d, tx.id, edge ? kWinR : 8);
            }
            if (video) {   // a play badge on the frame
                Rect p{d.cx() - 32, d.cy() - 32, 64, 64};
                R.rect(p, 32, Color::black(0.45f));
                symbol(p.inset(20, 19), "play.fill", Color::white(0.95f), 0);
            }
        });
    } else if (text_) {
        buildText(area, W);
    } else if (waiting) {
        area.center();
        area.add(L.label(isPdf(cur_) ? tr("Rendering the document…") : tr("Loading the movie…"), Regular, 13,
                         fg(0.45f)));
    } else {
        buildGeneric(area);
    }
    root.add(area);
    if (movie) {   // the player's controls along the bottom, while the pointer moves or it is paused
        bool show = !player_->playing() || now() - movedAt_ < 2.5f || scrubbing_;
        if (show) {
            float cw = std::min(W.w - 28, 560.f);
            ui::Node& c = mediaControls(true, cw);
            c.absolute((W.w - cw) / 2, W.h - 58);
            root.add(c);
        }
    }

    // ---- the controls, floating over the content
    float sideW = 48;   // the close button's room (the title stays centred)
    std::string openLabel = cur_.dir ? tr("Open in Files") : opener_.empty() ? "" : trf("Open with %1", opener_);
    float ow = openLabel.empty() ? 0 : ts().measure(Medium, 12, openLabel) + 26;
    float side = std::max(sideW, openLabel.empty() ? 0.f : ow + 12);
    ui::Node& top = L.box().absolute(0, 0).size(W.w, kTitleH + 6).row().align(YGAlignCenter)
                        .padEdge(YGEdgeLeft, side).padEdge(YGEdgeRight, 8).hit("title");
    bool scrolled = scroll_ > 0;
    top.onPaint([&R, overPicture, scrolled, see](const Rect& f) {
        if (overPicture) {
            // a soft shade so the name and the close button read over any picture
            R.rectGradient({f.x, f.y, f.w, f.h + 22}, kWinR, Color::black(0.42f), Color::black(0));
        } else if (scrolled) {
            // text scrolls away under the controls
            Color c = isDark() ? (see ? Color{0.105f, 0.105f, 0.115f, 0.9f} : Color::rgb(30, 30, 31))
                               : (see ? Color{0.97f, 0.97f, 0.975f, 0.92f} : Color::rgb(246, 246, 247));
            Color c0 = c;
            c0.a = 0;
            // solid behind the controls, then fading: no half-hidden text under the close button
            R.rect({f.x, f.y, f.w, f.h - 6}, kWinR, c);
            R.rectGradient({f.x, f.y + f.h - 6, f.w, 20}, 0, c, c0);
        }
        R.captureBackdrop();   // the glass button refracts what is under it
    });
    std::string title = ts().ellipsize(Semibold, 13, placeName(cur_.path), std::max(60.f, W.w - 2 * side - 16));
    ui::Node& t = L.label(title, Semibold, 13,
                          overPicture ? Color::white(focused ? 0.95f : 0.55f) : focused ? kInk : kInk2, 1).grow()
        .shrink(1);
    top.add(t);
    if (!openLabel.empty()) {
        bool hot = hover() == "open";
        ui::Node& b = L.box().h(28).w(ow).center().hit("open");
        bool clear = overPicture || isDark();   // over a picture: a dark lens, white text
        b.onPaint([&R, hot, clear](const Rect& f) {
            if (!clear) { capsule(R, f, hot); return; }
            bool st = R.seeThrough();
            R.setSeeThrough(false);   // a lens over the picture, not a window onto the desktop
            gfx::GlassStyle g = liquidGlass();
            g.tint = Color::black();
            g.tintAmount = hot ? 0.16f : 0.26f;
            g.frost = 0.6f;
            g.refract = 0.5f;
            g.chroma = 0.6f;
            R.glass(f, f.h / 2, g);
            R.setSeeThrough(st);
        });
        b.add(L.label(openLabel, Medium, 12, clear ? Color::white(0.95f) : kInk));
        top.add(b);
    } else {
        top.padEdge(YGEdgeRight, side);
    }
    root.add(top);
}

// Anything Quick Look can't show: its icon, big, and what it is.
void QuickLook::buildGeneric(ui::Node& area) {
    auto& L = layout();
    area.row().align(YGAlignCenter).justify(YGJustifyCenter).pad(36, 24).padEdge(YGEdgeTop, kTitleH).gap(26);
    ui::Node& ic = L.box().size(160, 160);
    ic.onPaint([this](const Rect& f) { drawIcon(cur_, f, true, false); });
    area.add(ic);
    ui::Node& col = L.box().column().shrink(1).gap(6);
    col.add(L.label(ts().ellipsize(Semibold, 22, placeName(cur_.path), 320), Semibold, 22, kInk).h(28));
    std::string kind = files::kindName(cur_.type);
    if (cur_.dir) {
        std::error_code ec;
        size_t n = 0;
        for (auto it = std::filesystem::directory_iterator(cur_.path, ec); !ec &&
             it != std::filesystem::directory_iterator(); it.increment(ec)) n++;
        kind += " – " + trn("%1 item", "%1 items", (long long)n);
    } else {
        kind += " – " + humanBytes(cur_.size);
    }
    col.add(L.label(kind, Regular, 13, fg(0.62f)).h(18));
    col.add(L.label(trf("Last modified %1", dateOf(cur_.mtime)), Regular, 13, fg(0.62f)).h(18));
    area.add(col);
}

// ---- text: source code on the monospaced grid (line numbers, colours), plain text on the grid too (its
// columns line up), Markdown set as a document
namespace {

// the bytes [from, to) of a line on one row of the grid, and the cells it is pushed right by
struct GridRow { size_t from, to; int hang; };

// a line broken into rows of at most `cols` cells: at a space or after punctuation when one is near
// the end, else between characters. Rows after the first start `hang` cells in (the line's indent, a
// little more for code) so a wrapped line reads as one.
std::vector<GridRow> gridRows(const std::string& s, int cols, bool code) {
    std::vector<GridRow> out;
    int indent = 0;
    while (indent < (int)s.size() && s[indent] == ' ') indent++;
    int hang = std::min(indent + (code ? 4 : 0), cols / 2);
    size_t i = 0;
    do {
        int avail = out.empty() ? cols : cols - hang;
        size_t start = i, lastBreak = 0;
        int n = 0, nAtBreak = 0;
        while (i < s.size()) {
            unsigned char c = (unsigned char)s[i];
            size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            int w = cells(s, i, i + len);
            if (n + w > avail && n > 0) break;
            n += w;
            i += len;
            if (c == ' ' || c == ',' || c == ';' || c == '(' || c == '[' || c == '{' || c == '/' || c == '-' ||
                c == '.') {
                lastBreak = i;
                nAtBreak = n;
            }
        }
        // a word cut: back to the last break, if that keeps most of the row
        if (i < s.size() && lastBreak > start && nAtBreak * 10 >= avail * 6) i = lastBreak;
        out.push_back({start, std::min(i, s.size()), out.empty() ? 0 : hang});
        if (!out.empty() && out.size() > 1) {   // a continuation doesn't start with the spaces it broke at
            GridRow& r = out.back();
            while (r.from < r.to && s[r.from] == ' ') r.from++;
        }
    } while (i < s.size());
    return out;
}

// Markdown code blocks are coloured by their fence's language ("```cpp")
const syntax::Lang* fenceLang(std::string tag) {
    for (char& c : tag) c = (char)std::tolower((unsigned char)c);
    static const std::pair<const char*, const char*> alias[] = {
        {"c++", "cpp"}, {"cxx", "cpp"}, {"shell", "sh"}, {"bash", "sh"}, {"zsh", "sh"}, {"console", "sh"},
        {"python", "py"}, {"python3", "py"}, {"javascript", "js"}, {"typescript", "ts"}, {"rust", "rs"},
        {"golang", "go"}, {"ruby", "rb"}, {"yml", "yaml"}, {"markdown", "md"}, {"kotlin", "kt"}, {"csharp", "cs"},
        {"c#", "cs"}, {"objective-c", "m"}, {"perl", "pl"}, {"html", "html"}, {"diff", "diff"}, {"patch", "diff"}};
    for (auto& a : alias)
        if (tag == a.first) tag = a.second;
    if (tag.empty()) return nullptr;
    const syntax::Lang* l = syntax::detect("x." + tag, "", "");
    if (!l) l = syntax::detect(tag, "", "");   // Makefile, Dockerfile, CMakeLists.txt
    return l && !syntax::prose(l) ? l : nullptr;
}

const char* calloutSymbol(md::Callout c) {
    switch (c) {
    case md::Note: return "info.circle";
    case md::Tip: return "bolt.fill";
    case md::Important: return "exclamationmark.bubble.fill";
    case md::Warning: return "exclamationmark.triangle.fill";
    case md::Caution: return "exclamationmark.shield.fill";
    default: return "";
    }
}

Color calloutColor(md::Callout c) {
    bool d = isDark();
    switch (c) {
    case md::Note: return d ? Color::rgb(88, 166, 255) : Color::rgb(9, 105, 218);
    case md::Tip: return d ? Color::rgb(63, 185, 80) : Color::rgb(26, 127, 55);
    case md::Important: return d ? Color::rgb(171, 125, 248) : Color::rgb(130, 80, 223);
    case md::Warning: return d ? Color::rgb(210, 153, 34) : Color::rgb(154, 103, 0);
    case md::Caution: return d ? Color::rgb(248, 81, 73) : Color::rgb(207, 34, 46);
    default: return fg(0.2f);
    }
}

std::string calloutTitle(md::Callout c) {
    switch (c) {
    case md::Note: return tr("Note");
    case md::Tip: return tr("Tip");
    case md::Important: return tr("Important");
    case md::Warning: return tr("Warning");
    case md::Caution: return tr("Caution");
    default: return "";
    }
}

} // namespace

void QuickLook::layoutRows(float width, float cw) {
    rows_.clear();
    shapes_.clear();
    rowsW_ = width;
    if (markdown()) layoutMarkdown(width, cw);
    else layoutCode(width, cw, lang_ == nullptr || syntax::monospaced(lang_));
    docH_ = rows_.empty() ? 0 : rows_.back().y + rows_.back().lh;
    for (const Shape& sh : shapes_) docH_ = std::max(docH_, sh.r.bottom());
}

void QuickLook::layoutCode(float width, float cw, bool plain) {
    const float fs = 12, lh = 17;
    int cols = std::max(10, (int)(width / std::max(1.f, cw)));
    float y = 0;
    for (size_t li = 0; li < lines_.size(); li++) {
        const std::string& s = lines_[li];
        for (const GridRow& g : gridRows(s, cols, !plain)) {
            Row row;
            row.y = y;
            row.lh = lh;
            if (g.hang == 0 && g.from == 0) row.number = (int)li;
            if (li < spans_.size())
                for (const auto& sp : spans_[li]) {
                    int a = std::max(sp.from, (int)g.from), b = std::min(sp.to, (int)g.to);
                    if (b <= a) continue;
                    Run r;
                    r.text = s.substr(a, b - a);
                    r.font = Mono;
                    r.size = fs;
                    r.x = (g.hang + cells(s, g.from, a)) * cw;
                    r.w = (cells(s, a, b) + 1) * cw;
                    r.color = plain ? fg(0.86f) : codeColor(sp.kind);
                    row.runs.push_back(std::move(r));
                }
            rows_.push_back(std::move(row));
            y += lh;
        }
    }
}

// spans set in lines no wider than width: at spaces, else (Thai, long words) where wrapText would
std::vector<std::vector<QuickLook::Run>> QuickLook::wrapRuns(const md::Spans& spans, float width, text::Font font,
                                                             float size, Color color) {
    std::vector<std::vector<Run>> lines(1);
    float x = 0;
    auto trimEnd = [&] {   // a line doesn't end in spaces
        auto& l = lines.back();
        while (!l.empty()) {
            Run& r = l.back();
            if (r.deco & (DecoCode | DecoBadge)) break;
            size_t e = r.text.find_last_not_of(' ');
            if (e == std::string::npos) {
                x = r.x;
                l.pop_back();
                continue;
            }
            if (e + 1 < r.text.size()) {
                r.text.erase(e + 1);
                r.w = ts().measure(r.font, r.size, r.text);
            }
            break;
        }
    };
    auto newLine = [&] {
        trimEnd();
        lines.emplace_back();
        x = 0;
    };
    for (const md::Span& sp : spans) {
        if (sp.text == "\n") {
            newLine();
            continue;
        }
        Run proto;
        proto.font = font;
        proto.size = size;
        proto.color = color;
        if (sp.style & md::Bold) proto.font = font == Regular ? Semibold : Bold;
        if (sp.style & md::Code) {
            proto.font = Mono;
            proto.size = size - 1.5f;
            proto.deco |= DecoCode;
        }
        if (sp.style & md::Badge) {
            proto.font = Medium;
            proto.size = size - 2;
            proto.deco |= DecoBadge;
        }
        if (sp.style & md::Strike) proto.deco |= DecoStrike;
        if (sp.style & md::Link) proto.color = isDark() ? Color{0.45f, 0.68f, 1.f, 1} : kAccent;
        float pad = (proto.deco & DecoBadge) ? 14 : (proto.deco & DecoCode) ? 8 : 0;   // a capsule's room
        // the pieces: words with the spaces after them; code and badges whole (unless too long)
        std::vector<std::string> toks;
        if (proto.deco & (DecoCode | DecoBadge) && ts().measure(proto.font, proto.size, sp.text) + pad <= width) {
            toks.push_back(sp.text);
        } else {
            size_t p = 0;
            while (p < sp.text.size()) {
                size_t e = sp.text.find(' ', p);
                e = e == std::string::npos ? sp.text.size() : sp.text.find_first_not_of(' ', e);
                if (e == std::string::npos) e = sp.text.size();
                toks.push_back(sp.text.substr(p, e - p));
                p = e;
            }
        }
        for (std::string tok : toks) {
            while (!tok.empty()) {
                if (x == 0 && !(proto.deco & DecoCode)) {   // no spaces at a line's start
                    size_t k = tok.find_first_not_of(' ');
                    if (k == std::string::npos) break;
                    tok.erase(0, k);
                }
                std::string word = tok.substr(0, tok.find_last_not_of(' ') + 1);
                float ww = ts().measure(proto.font, proto.size, word) + pad;
                if (x + ww > width && x > 0 && ww <= width * 0.3f) {   // a short word: on the next line
                    newLine();
                    continue;
                }
                std::string piece = tok;
                if (x + ww > width) {   // too long for what is left: as much as fits here, the rest after
                    auto parts = wrapText(proto.font, proto.size, word, std::max(8.f, width - x - pad));
                    if (parts.empty() || parts[0].empty() ||
                        (x > 0 && ts().measure(proto.font, proto.size, parts[0]) + pad > width - x)) {
                        newLine();
                        continue;
                    }
                    piece = parts[0];
                    tok = tok.substr(std::min(tok.size(), piece.size()));
                } else {
                    tok.clear();
                }
                float pw = ts().measure(proto.font, proto.size, piece) + pad;
                auto& l = lines.back();
                if (!l.empty() && l.back().font == proto.font && l.back().size == proto.size &&
                    l.back().deco == proto.deco &&
                    !(proto.deco & (DecoCode | DecoBadge)) && l.back().color.r == proto.color.r &&
                        l.back().color.b == proto.color.b) {
                    l.back().text += piece;   // more of the same run
                    l.back().w = ts().measure(proto.font, proto.size, l.back().text);
                } else {
                    Run r = proto;
                    r.text = piece;
                    r.x = x;
                    r.w = pw;
                    l.push_back(std::move(r));
                }
                x = l.back().x + l.back().w;
                if (proto.deco & DecoBadge) x += 4;   // badges side by side: a little apart
                if (!tok.empty()) newLine();
            }
        }
    }
    trimEnd();
    if (lines.size() > 1 && lines.back().empty()) lines.pop_back();
    return lines;
}

void QuickLook::layoutMarkdown(float width, float cw) {
    std::vector<md::Block> blocks = md::parse(lines_);
    const float W = std::min(width, 760.f);
    column_ = W;
    float y = 0;
    const md::Block* prev = nullptr;
    // the bars (and tints) of the quotes next to each other: drawn once the run's extent is known
    struct QuoteRun { int id; float y0, y1; md::Callout c; };
    std::vector<QuoteRun> quotes;
    auto put = [&](const std::vector<std::vector<Run>>& lines, float x, float lh) {
        for (const auto& l : lines) {
            Row row;
            row.y = y;
            row.lh = lh;
            for (Run r : l) {
                r.x += x;
                row.runs.push_back(std::move(r));
            }
            rows_.push_back(std::move(row));
            y += lh;
        }
    };
    const Color ink = fg(0.88f), dim = fg(0.6f);
    for (const md::Block& b : blocks) {
        // the space before it
        float gap = prev == nullptr ? 0 : 12;
        if (b.kind == md::Heading) gap = prev ? (b.level <= 2 ? 22 : 16) : 0;
        else if (b.kind == md::Item && prev && prev->kind == md::Item) gap = b.tight ? 4 : 8;
        else if (b.kind == md::Quote && prev && prev->kind == md::Quote && prev->quoteRun == b.quoteRun) gap = 8;
        else if (prev && prev->kind == md::Heading) gap = 8;
        // a quote (a callout's tint reaches 6 px out) apart from what is around it
        if (prev && ((b.kind == md::Quote) != (prev->kind == md::Quote) ||
                     (b.kind == md::Quote && prev->quoteRun != b.quoteRun)))
            gap = std::max(gap, (b.kind == md::Quote && b.callout) || (prev->kind == md::Quote && prev->callout) ? 22.f
                           : 14.f);
        y += gap;
        switch (b.kind) {
        case md::Para: put(wrapRuns(b.spans, W, Regular, 13.5f, ink), 0, 21); break;
        case md::Heading: {
            static const float size[] = {0, 24, 19, 16, 14, 13.5f, 13};
            static const float lh[] = {0, 32, 27, 23, 21, 20, 20};
            int lv = std::clamp(b.level, 1, 6);
            put(wrapRuns(b.spans, W, lv == 1 ? Bold : Semibold, size[lv], lv == 6 ? dim : fg(0.95f)), 0, lh[lv]);
            if (lv <= 2) {   // a hairline under the big ones
                y += 6;
                shapes_.push_back({ShapeFill, {0, y, W, 1}, 0, fg(0.12f)});
                y += 1;
            }
            break;
        }
        case md::Item: {
            float indent = b.level * 22.f;
            float mw = b.marker == "•" ? 18 : std::max(22.f, ts().measure(Regular, 13.5f, b.marker) + 8);
            if (b.task >= 0) mw = 24;
            float top = y;
            auto lines = wrapRuns(b.spans, std::max(60.f, W - indent - mw), Regular, 13.5f, b.task == 1 ? dim : ink);
            put(lines, indent + mw, 21);
            if (b.task >= 0) {
                shapes_.push_back({ShapeCheck, {indent + 1, top + 4, 13, 13}, 3.5f, kAccent, "", b.task == 1});
            } else {
                static const char* bullets[] = {"•", "◦", "▪"};
                Row& first = rows_[rows_.size() - lines.size()];
                Run m;
                m.text = b.marker == "•" ? bullets[b.level % 3] : b.marker;
                m.font = Regular;
                m.size = 13.5f;
                m.color = fg(0.5f);
                m.w = mw - 6;
                m.x = indent + (b.marker == "•" ? 3 : 0);
                first.runs.insert(first.runs.begin(), std::move(m));
            }
            break;
        }
        case md::Quote: {
            float top = y;
            if (b.title) {
                Color c = calloutColor(b.callout);
                shapes_.push_back({ShapeSymbol, {16, y + 3, 15, 15}, 0, c, calloutSymbol(b.callout)});
                put({{Run{calloutTitle(b.callout), Semibold, 13.5f, 0, 0, c, 0}}}, 38, 21);
            } else {
                put(wrapRuns(b.spans, W - 32, Regular, 13.5f, b.callout ? ink : fg(0.68f)), b.callout ? 16 : 16, 21);
            }
            if (!quotes.empty() && quotes.back().id == b.quoteRun) quotes.back().y1 = y;
            else quotes.push_back({b.quoteRun, top, y, b.callout});
            break;
        }
        case md::CodeBlock: {
            const syntax::Lang* l = fenceLang(b.lang);
            auto spans = syntax::highlight(l, b.code);
            const float padX = 14, padY = 10, lh = 18;
            float top = y;
            shapes_.push_back({ShapeFill, {0, top, W, 0}, 8, fg(isDark() ? 0.06f : 0.045f)});
            size_t box = shapes_.size() - 1;
            y += padY;
            if (!b.lang.empty() && l) {   // the language, small, top right
                std::string name = syntax::name(l);
                Row tag;
                tag.y = top + 6;
                tag.lh = 14;
                float tw = ts().measure(Medium, 10.5f, name);
                tag.runs.push_back(Run{name, Medium, 10.5f, W - padX - tw, tw, fg(0.38f), 0});
                rows_.push_back(std::move(tag));
            }
            int cols = std::max(10, (int)((W - 2 * padX) / std::max(1.f, cw)));
            for (size_t li = 0; li < b.code.size(); li++) {
                const std::string& s = b.code[li];
                for (const GridRow& g : gridRows(s, cols, l != nullptr)) {
                    Row row;
                    row.y = y;
                    row.lh = lh;
                    for (const auto& sp : spans[li]) {
                        int a = std::max(sp.from, (int)g.from), e = std::min(sp.to, (int)g.to);
                        if (e <= a) continue;
                        row.runs.push_back(Run{s.substr(a, e - a), Mono, 12, padX + (g.hang + cells(s, g.from, a)) * cw,
                                               (cells(s, a, e) + 1) * cw, l ? codeColor(sp.kind) : fg(0.84f), 0});
                    }
                    rows_.push_back(std::move(row));
                    y += lh;
                }
            }
            if (b.code.empty()) y += lh;
            y += padY;
            shapes_[box].r.h = y - top;
            break;
        }
        case md::Rule:
            y += 8;
            shapes_.push_back({ShapeFill, {0, y, W, 1}, 0, fg(0.14f)});
            y += 9;
            break;
        case md::Table: {
            size_t cols = b.align.size();
            if (cols == 0 || b.rows.empty()) break;
            const float cellPad = 10, lh = 20;
            // each column as wide as its widest cell; squeezed (and wrapped) when they don't all fit
            std::vector<float> want(cols, 40);
            for (size_t ri = 0; ri < b.rows.size(); ri++)
                for (size_t c = 0; c < cols; c++) {
                    float w = 0;
                    for (const auto& sp : b.rows[ri][c])
                        w += ts().measure((sp.style & md::Bold) || ri == 0 ? Semibold : Regular, 13, sp.text);
                    want[c] = std::max(want[c], std::min(w, 420.f) + 2 * cellPad + 2);
                }
            float sum = 0;
            for (float w : want) sum += w;
            std::vector<float> colW = want;
            if (sum > W) {   // the narrow ones keep their width; the wide ones share what is left
                float fair = W / cols, fixed = 0, wide = 0;
                for (float w : want) (w <= fair ? fixed : wide) += w;
                for (size_t c = 0; c < cols; c++)
                    if (want[c] > fair) colW[c] = std::max(48.f, want[c] / wide * (W - fixed));
                sum = 0;
                for (float w : colW) sum += w;
            }
            float tableW = std::min(sum, W), top = y;
            for (size_t ri = 0; ri < b.rows.size(); ri++) {
                std::vector<std::vector<std::vector<Run>>> cells;
                size_t n = 1;
                for (size_t c = 0; c < cols; c++) {
                    cells.push_back(wrapRuns(b.rows[ri][c], colW[c] - 2 * cellPad, ri == 0 ? Semibold : Regular, 13,
                                             ri == 0 ? fg(0.95f) : ink));
                    n = std::max(n, cells.back().size());
                }
                float rowTop = y, rowH = n * lh + 12;
                if (ri == 0) shapes_.push_back({ShapeFill, {0, rowTop, tableW, rowH}, 0, fg(0.05f)});
                else shapes_.push_back({ShapeFill, {0, rowTop, tableW, 1}, 0, fg(0.1f)});
                for (size_t k = 0; k < n; k++) {
                    Row row;
                    row.y = rowTop + 6 + k * lh;
                    row.lh = lh;
                    float cx = 0;
                    for (size_t c = 0; c < cols; c++) {
                        if (k < cells[c].size()) {
                            const auto& line = cells[c][k];
                            float lw = line.empty() ? 0 : line.back().x + line.back().w;
                            float room = colW[c] - 2 * cellPad;
                            float off = b.align[c] == 1 ? (room - lw) / 2 : b.align[c] == 2 ? room - lw : 0;
                            for (Run r : line) {
                                r.x += cx + cellPad + std::max(0.f, off);
                                row.runs.push_back(std::move(r));
                            }
                        }
                        cx += colW[c];
                    }
                    rows_.push_back(std::move(row));
                }
                y = rowTop + rowH;
            }
            float cx = 0;
            for (size_t c = 0; c + 1 < cols; c++) {   // the lines between the columns
                cx += colW[c];
                shapes_.push_back({ShapeFill, {cx, top, 1, y - top}, 0, fg(0.1f)});
            }
            shapes_.push_back({ShapeBorder, {0, top, tableW, y - top}, 6, fg(0.14f)});
            break;
        }
        }
        prev = &b;
    }
    for (const QuoteRun& q : quotes) {   // under the text: a callout's tint, the bar
        if (q.c != md::NoCallout) {
            Color t = calloutColor(q.c);
            t.a = 0.08f;
            shapes_.insert(shapes_.begin(), {ShapeFill, {0, q.y0 - 6, W, q.y1 - q.y0 + 12}, 6, t});
        }
        shapes_.push_back({ShapeFill, {0, q.y0 - (q.c ? 6 : 0), 3, q.y1 - q.y0 + (q.c ? 12 : 0)}, 1.5f,
                           q.c ? calloutColor(q.c) : fg(0.2f)});
    }
}

void QuickLook::buildText(ui::Node& area, const Rect& W) {
    auto& L = layout();
    auto& R = r();
    bool md = markdown();
    bool numbers = !md && lang_ && !syntax::monospaced(lang_);
    const float pad = md ? 28 : 18, top = kTitleH + (md ? 14 : 8), fs = 12, bottom = 44;
    float cw = ts().measure(Mono, fs, "M");
    int digits = (int)std::to_string(std::max<size_t>(1, lines_.size())).size();
    float gutter = numbers ? std::max(2, digits) * cw + 16 : 0;
    float width = W.w - 2 * pad - gutter - 8;
    if (rowsW_ != width) layoutRows(width, cw);
    viewH_ = W.h;
    maxScroll_ = std::max(0.f, docH_ + top + bottom - W.h);
    scroll_ = std::clamp(scroll_, 0.f, maxScroll_);
    if (lines_.empty()) {
        area.center();
        area.add(L.label(tr("(empty document)"), Regular, 13, fg(0.35f)));
        return;
    }
    area.onPaint([this, &R, md, numbers, pad, top, fs, gutter](const Rect& f) {
        float y0 = f.y + top - scroll_;
        float x0 = md ? f.x + std::max(pad, (f.w - column_) / 2) : f.x + pad + gutter;
        // (clip() holds in the children, not this node's own drawing.) Nothing under the window's
        // controls: the text scrolls away below them
        R.pushClip({f.x, f.y + kTitleH, f.w, f.h - kTitleH});
        if (numbers) R.rect({x0 - 9, f.y + top - 6, 1, f.h - top}, 0, fg(0.08f));   // the gutter's rule
        for (const Shape& sh : shapes_) {
            Rect r{x0 + sh.r.x, y0 + sh.r.y, sh.r.w, sh.r.h};
            if (r.bottom() < f.y || r.y > f.bottom()) continue;
            switch (sh.kind) {
            case ShapeFill: R.rect(r, sh.radius, sh.c); break;
            case ShapeBorder: R.rectBorder(r, sh.radius, Color::black(0), 1.f, sh.c); break;
            case ShapeSymbol: symbol(r, sh.sym, sh.c, 0); break;
            case ShapeCheck:
                if (sh.on) {
                    R.rect(r, sh.radius, sh.c);
                    symbol(r.inset(2.5f, 2.5f), "checkmark", Color::white(), 0);
                } else {
                    R.rectBorder(r, sh.radius, Color::black(0), 1.2f, fg(0.35f));
                }
                break;
            }
        }
        // the first row in view
        auto it = std::upper_bound(rows_.begin(), rows_.end(), f.y - y0, [](float v, const Row& r) {
            return v < r.y + r.lh;
        });
        if (md) it = rows_.begin();   // (a code block's language tag sits out of order: few rows anyway)
        for (; it != rows_.end(); ++it) {
            const Row& row = *it;
            float y = y0 + row.y;
            if (y > f.bottom()) {
                if (md) continue;
                break;
            }
            if (y + row.lh < f.y) continue;
            if (row.number >= 0)
                ts().drawIn(R, Mono, fs - 1, {f.x + pad, y, gutter - 18, row.lh}, std::to_string(row.number + 1),
                            fg(0.3f), 2);
            for (const Run& run : row.runs) {
                Rect b{x0 + run.x, y, run.w, row.lh};
                if (run.deco & DecoCode) {
                    R.rect({b.x, b.y + 2, b.w, b.h - 4}, 4, fg(isDark() ? 0.1f : 0.07f));
                    b = b.inset(4, 0);
                } else if (run.deco & DecoBadge) {
                    R.rect({b.x, b.y + 2.5f, b.w, b.h - 5}, (b.h - 5) / 2, fg(isDark() ? 0.12f : 0.08f));
                    b = b.inset(7, 0);
                }
                ts().drawIn(R, run.font, run.size, b, run.text, run.color, 0);
                if (run.deco & DecoStrike) R.rect({b.x, b.cy(), b.w, 1}, 0, run.color);
            }
        }
        // the text fades out under the label at the bottom
        Color c = isDark() ? (seeThrough() ? Color{0.105f, 0.105f, 0.115f, 0.88f} : Color::rgb(30, 30, 31))
                           : (seeThrough() ? Color{0.97f, 0.97f, 0.975f, 0.92f} : Color::rgb(246, 246, 247));
        Color c0 = c;
        c0.a = 0;
        R.rectGradient({f.x, f.bottom() - 46, f.w, 46}, 0, c0, c);
        R.popClip();
    });

    // the overlay scroll bar, over the right edge (only when there is something to scroll)
    if (maxScroll_ > 0) {
        ui::Node& bar = L.box().absolute(W.w - 16, top - 6).size(16, W.h - (top - 6) - 6).hit("vscroll");
        bar.onPaint([this, &R](const Rect& f) {
            barTrack_ = f.inset(0, 3);
            float view = viewH_, total = view + maxScroll_;
            barKnobH_ = std::max(28.f, barTrack_.h * view / std::max(1.f, total));
            barKnobY_ = barTrack_.y + (barTrack_.h - barKnobH_) * (maxScroll_ > 0 ? scroll_ / maxScroll_ : 0);
            bool hot = hover() == "vscroll" || barDrag_;
            bool near = mouseX() >= f.x - 24 && mouseX() <= f.right() + 2 && mouseY() >= f.y && mouseY() <= f.bottom();
            float since = now() - barShownAt_;
            float a = hot || near ? 1.f : since < 0.9f ? 1.f : std::max(0.f, 1 - (since - 0.9f) / 0.3f);
            if (a > 0 && !hot && !near) animate();   // fading out
            if (a <= 0) return;
            float w = hot ? 9 : 6;
            if (hot) R.rect({f.x + 1, barTrack_.y, f.w - 2, barTrack_.h}, 7, fg(0.06f * a));   // the track
            R.rect({f.right() - w - 3.5f, barKnobY_, w, barKnobH_}, w / 2, fg((hot ? 0.48f : 0.36f) * a));
        });
        area.add(bar);
    }

    // what it is, small, at the bottom: the language and how long; the end shown of a big file isn't the end
    std::string info = std::string(md ? tr("Markdown") : lang_ ? syntax::name(lang_) : tr("Plain Text")) + "  ·  " +
                       trn("%1 line", "%1 lines", (long long)lines_.size());
    if (truncated_) info += "  ·  " + tr("only the start is shown");
    float iw = ts().measure(Medium, 11, info) + 20;
    ui::Node& foot = L.box().absolute((W.w - iw) / 2, W.h - 30).size(iw, 20).center();
    bool atEnd = scroll_ >= maxScroll_ - 1;
    foot.onPaint([&R, atEnd](const Rect& f) {
        R.rect(f, f.h / 2, isDark() ? Color{0.17f, 0.17f, 0.18f, atEnd ? 0.96f : 0.9f}
               : Color{1, 1, 1, atEnd ? 0.97f : 0.92f});
        R.rectBorder(f, f.h / 2, Color::black(0), 1.f, fg(0.08f));
    });
    foot.add(L.label(info, Medium, 11, fg(0.55f)));
    area.add(foot);
}

// ---- music: the cover, the title, artist and album, and the player
void QuickLook::buildMusic(ui::Node& area) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const media::Info& in = probe_->info;
    area.row().align(YGAlignCenter).justify(YGJustifyCenter).pad(28, 22).padEdge(YGEdgeTop, kTitleH).gap(26);
    float side = std::clamp(W.h - kTitleH - 60, 120.f, 220.f);
    ui::Node& art = L.box().size(side, side).shrink(0);
    std::string cover = probe_->cover;
    art.onPaint([this, &R, cover](const Rect& f) {
        if (!cover.empty()) {
            float sc = R.scale();
            if (gfx::Texture t = R.loadImageAsync(cover, (int)(f.w * sc), (int)(f.h * sc), true)) {
                float k = std::min(f.w / t.w, f.h / t.h);
                Rect d{f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k};
                R.shadow(d.offset(0, 4), 10, 18, Color::black(0.35f));
                R.image(d, t.id, 10);
                return;
            }
        }
        drawIcon(cur_, f, true, false);
    });
    area.add(art);
    float colW = std::clamp(W.w - side - 56 - 26, 160.f, 380.f);
    ui::Node& col = L.box().column().w(colW).shrink(1).gap(4);
    std::string title = in.title.empty() ? placeName(cur_.path) : in.title;
    col.add(L.label(ts().ellipsize(Semibold, 20, title, colW), Semibold, 20, kInk).h(26));
    if (!in.artist.empty()) col.add(L.label(ts().ellipsize(Regular, 14, in.artist, colW), Regular, 14, fg(0.7f)).h(19));
    if (!in.album.empty()) col.add(L.label(ts().ellipsize(Regular, 13, in.album, colW), Regular, 13, fg(0.5f)).h(18));
    col.add(L.box().h(10));
    if (player_) {
        col.add(mediaControls(false, colW));
        if (player_->silent())
            col.add(L.label(tr("No sound output"), Regular, 11, fg(0.45f)).h(16).margin(YGEdgeLeft, 4));
    }
    area.add(col);
}

// ---- a movie: its frames, letterboxed in the window
void QuickLook::buildVideo(ui::Node&, ui::Node& area, const Rect&) {
    auto& R = r();
    area.hit("media:video");
    std::string poster = render_ && render_->done ? render_->png : "";
    area.onPaint([this, &R, poster](const Rect& f) {
        R.rect(f, kWinR, Color::black());
        int w = 0, h = 0;
        if (player_->frame(frame_, w, h)) R.streamPixels(frameTex_, w, h, frame_.data());
        gfx::Texture t = frameTex_;
        if (!t && !poster.empty()) t = R.loadImageAsync(poster, (int)(f.w * R.scale()), (int)(f.h * R.scale()), true);
        if (t) {
            float k = std::min(f.w / t.w, f.h / t.h);
            Rect d{f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k};
            bool edge = d.x <= f.x + 1.5f || d.y <= f.y + 1.5f;
            R.image(d, t.id, edge ? kWinR : 0);
        }
        if (player_->waiting()) sphere::spinner(R, {f.cx() - 14, f.cy() - 14, 28, 28}, Color::white(0.85f), now());
    });
}

// play / pause, the time, the bar to scrub, the time left. Over a movie: a dark lens with white on it
ui::Node& QuickLook::mediaControls(bool overVideo, float width) {
    auto& L = layout();
    auto& R = r();
    ui::Node& row = L.box().row().size(width, overVideo ? 44 : 34).align(YGAlignCenter).gap(10)
        .pad(overVideo ? 10 : 0, 0);
    if (overVideo)
        row.onPaint([&R](const Rect& f) {
            bool st = R.seeThrough();
            R.setSeeThrough(false);
            gfx::GlassStyle g = liquidGlass();
            g.tint = Color::black();
            g.tintAmount = 0.34f;
            g.frost = 0.7f;
            g.refract = 0.4f;
            R.glass(f, f.h / 2, g);
            R.setSeeThrough(st);
        });
    Color ink = overVideo ? Color::white(0.95f) : kInk;
    Color dim = overVideo ? Color::white(0.7f) : fg(0.55f);
    bool playing = player_->playing();
    bool hotPlay = hover() == "media:play";
    ui::Node& pb = L.box().size(30, 30).shrink(0).hit("media:play");
    pb.onPaint([this, &R, playing, hotPlay, overVideo, ink](const Rect& f) {
        if (!overVideo) R.rect(f, f.h / 2, hotPlay ? Color{kAccent.r, kAccent.g, kAccent.b, 0.85f} : kAccent);
        else if (hotPlay) R.rect(f, f.h / 2, Color::white(0.14f));
        Color c = overVideo ? ink : Color::white();
        if (playing) symbol(f.inset(9.5f, 9), "pause.fill", c, 0);
        else symbol(Rect{f.x + 10.5f, f.y + 9, 11, 12}, "play.fill", c, 0);
    });
    row.add(pb);
    double dur = player_->duration();
    double pos = scrubbing_ ? scrubT_ : player_->position();
    row.add(L.label(media::clock(pos), Regular, 11, dim, 2).w(dur >= 3600 ? 52 : 38).shrink(0));
    ui::Node& bar = L.box().grow().shrink(1).h(22).hit("media:bar");
    bool hotBar = hover() == "media:bar" || scrubbing_;
    float frac = dur > 0 ? (float)std::clamp(pos / dur, 0.0, 1.0) : 0.f;
    bar.onPaint([this, &R, frac, hotBar, overVideo](const Rect& f) {
        barRect_ = f;
        Rect track{f.x, f.cy() - 2, f.w, 4};
        R.rect(track, 2, overVideo ? Color::white(0.28f) : fg(0.14f));
        R.rect({track.x, track.y, std::max(4.f, track.w * frac), track.h}, 2,
               overVideo ? Color::white(0.92f) : kAccent);
        if (hotBar) {
            float x = track.x + track.w * frac;
            R.rect({x - 6, f.cy() - 6, 12, 12}, 6, Color::white());
            R.rectBorder({x - 6, f.cy() - 6, 12, 12}, 6, Color::black(0), 0.5f, Color::black(0.25f));
        }
    });
    row.add(bar);
    row.add(L.label(dur > 0 ? "-" + media::clock(std::max(0.0, dur - pos)) : "--:--", Regular, 11, dim)
            .w(dur >= 3600 ? 56 : 42).shrink(0));
    return row;
}

// window size for the first item: pictures get their own shape
void sizeFor(const std::string& path, int& w, int& h) {
    FileEntry e = entryFor(path);
    w = 560;
    h = 340;
    if (isAudio(e)) {
        w = 640;
        h = 300;
    } else if (showsAsText(e)) {
        w = 760;
        h = 640;
    } else if (isPdf(e)) {
        w = 640;
        h = 820;
    } else if (isVideo(e)) {
        w = 960;
        h = 540;
    } else if (isPicture(e)) {
        int iw = 0, ih = 0;
        if (gdk_pixbuf_get_file_info(path.c_str(), &iw, &ih) && iw > 0 && ih > 0) {
            float k = std::min({1100.f / iw, 760.f / ih, 2.f});
            w = std::max(360, (int)(iw * k));
            h = std::max(240, (int)(ih * k));
        }
    }
}

} // namespace

int runQuickLook(int argc, char** argv) {
    std::vector<std::string> paths;
    std::vector<char*> rest = {argv[0]};
    bool follow = false;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--follow")) follow = true;
        else if (argv[i][0] == '-' && argv[i][1] == '-') {
            rest.push_back(argv[i]);   // --scale, --screenshot...: App's own options
            if (i + 1 < argc && strcmp(argv[i], "--no-icons") && strcmp(argv[i], "--bare")) rest.push_back(argv[++i]);
        } else paths.push_back(argv[i]);
    }
    if (paths.empty()) {
        fprintf(stderr, "usage: velocity-files --quicklook [--follow] PATH...\n");
        return 1;
    }
    int w, h;
    sizeFor(paths[0], w, h);
    QuickLook ql(paths, follow, w, h);
    return ql.run((int)rest.size(), rest.data());
}

} // namespace finder
