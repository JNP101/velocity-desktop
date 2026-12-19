// velocity-media: Media Player. Music and movies, through the player Quick Look uses (src/apps/files/media.h:
// FFmpeg's ffprobe and ffmpeg programs decode, PulseAudio / PipeWire plays the sound). A movie fills the
// window, letterboxed on black, its controls on glass over it, gone while it plays and the pointer rests;
// music shows its cover (or a note), title, artist and album over the controls.
//
// Several files make a playlist (opened together, dropped on the window, or added with Open…), shown in a
// sidebar; at the end of one the next plays. Space plays and pauses, ← → skip 5 seconds (J L: 10), ↑ ↓ the
// volume, M mutes, F full screen. The volume is kept between runs (media.volume in settings.conf).
//
//   velocity-media [FILE...]
#include "../files/media.h"

#include "sphere/app.h"
#include "sphere/system.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <memory>
#include <sstream>
#include <thread>

using namespace sphere;
using namespace text;
namespace fs = std::filesystem;
namespace media = finder::media;

namespace {

enum { ActOpen = 1, ActPlayPause, ActBack, ActForward, ActPrev, ActNext, ActLouder, ActQuieter, ActMute,
       ActPlaylist, ActClearPlaylist };

constexpr float kTitleH = 38, kListW = 250, kBarH = 52;

bool isMedia(const std::string& path) {
    static const char* exts[] = {".mp3", ".flac", ".ogg", ".oga", ".opus", ".wav", ".m4a", ".aac", ".wma", ".aiff",
                                 ".aif", ".ape", ".mka", ".mp4", ".m4v", ".mkv", ".webm", ".mov", ".avi", ".wmv",
                                 ".mpg", ".mpeg", ".ogv", ".ts", ".m2ts", ".3gp", ".flv"};
    std::string e = fs::path(path).extension().string();
    for (auto& c : e) c = (char)tolower((unsigned char)c);
    for (const char* x : exts)
        if (e == x) return true;
    return false;
}

bool movieFile(const std::string& path) {   // by its extension (the playlist's icon)
    std::string e = fs::path(path).extension().string();
    for (auto& c : e) c = (char)tolower((unsigned char)c);
    for (const char* x : {".mp4", ".m4v", ".mkv", ".webm", ".mov", ".avi", ".wmv", ".mpg", ".mpeg", ".ogv", ".ts",
                          ".m2ts", ".3gp", ".flv"})
        if (e == x) return true;
    return false;
}

bool haveFfmpeg() {
    static int have = -1;
    if (have < 0) {
        have = 0;
        if (const char* p = getenv("PATH")) {
            std::istringstream in(p);
            for (std::string d; std::getline(in, d, ':');)
                if (access((d + "/ffmpeg").c_str(), X_OK) == 0 && access((d + "/ffprobe").c_str(), X_OK) == 0) have = 1;
        }
    }
    return have == 1;
}

// what ffprobe says, and the cover, found off the UI thread
struct Probe {
    std::atomic<bool> done{false};
    media::Info info;
    std::string cover;   // a PNG of the cover art, "" if none
};

class Player : public App {
public:
    Player() : App(*findApp("media"), 760, 460) { setMinSize(420, 240); }
    ~Player() override { player_.reset(); }

protected:
    void started(const std::vector<std::string>& args) override;
    void languageChanged() override { updateTitle(); }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void drag(float x, float y) override;
    void release() override;
    void scroll(const std::string& hit, float dy) override;
    bool key(const platform::InputEvent& e) override;
    bool pointer(const platform::InputEvent& e) override {
        if (e.type == platform::EventType::Motion) {
            if (now() - movedAt_ > 0.2f) redraw();   // the controls come back
            movedAt_ = now();
        }
        return false;
    }
    void tick() override;
    std::vector<Menu> menus() override;
    void action(int id) override;
    void closing(Closing) override { player_.reset(); }
    platform::DropAnswer dragOver(const platform::DragOffer& o) override {
        for (auto& m : o.mimes)
            if (m == "text/uri-list") return {platform::DndCopy, platform::DndCopy, "text/uri-list"};
        return {};
    }
    void drop(float, float, uint32_t, const std::string&, const std::string& data) override;

private:
    std::vector<std::string> list_;     // the playlist
    int cur_ = -1;
    std::shared_ptr<Probe> probe_;
    std::unique_ptr<media::Player> player_;
    bool wantPlay_ = true;
    int decodedW_ = 0, decodedH_ = 0;   // the frames' size the player decodes (made again when the window grows)
    float sizeChangedAt_ = -1;
    std::vector<unsigned char> frame_;
    gfx::Texture frameTex_;
    float movedAt_ = 0;
    bool listShown_ = false;
    float listScroll_ = 0, listMax_ = 0;
    // scrubbing the time, dragging the volume
    enum Drag { DragNone, DragTime, DragVolume } drag_ = DragNone;
    double scrubT_ = 0;
    Rect barRect_, volRect_;
    float volume_ = 1;
    bool muted_ = false;
    std::string error_;

    const media::Info* info() const { return probe_ && probe_->done ? &probe_->info : nullptr; }
    bool isVideo() const { return info() && info()->video; }
    void add(const std::vector<std::string>& paths, bool playFirst);
    void play(int i);
    void startPlayer(double at, bool playing);
    void togglePlay();
    void skip(double by);
    void setVolume(float v);
    void updateTitle();
    bool controlsShown() const {
        return !player_ || !player_->playing() || !isVideo() || now() - movedAt_ < 2.5f || drag_ != DragNone ||
               listShown_;
    }
    void pick();
    ui::Node& controls(float width, bool overVideo);
};

// ------------------------------------------------------------------------------------- playing

void Player::started(const std::vector<std::string>& args) {
    media::setSoundName("Media Player", "Media Player");
    if (settings().str("media.volume").size()) volume_ = std::clamp(settings().num("media.volume"), 0.f, 1.f);
    std::vector<std::string> paths;
    for (auto& a : args) {
        std::string p = a;
        if (g_str_has_prefix(a.c_str(), "file://")) {
            gchar* f = g_filename_from_uri(a.c_str(), nullptr, nullptr);
            p = f ? f : "";
            g_free(f);
        }
        if (!p.empty()) paths.push_back(fs::absolute(p).lexically_normal().string());
    }
    add(paths, true);
    updateTitle();
    movedAt_ = now();
}

void Player::updateTitle() {
    if (cur_ < 0 || cur_ >= (int)list_.size()) {
        setTitle(tr("Media Player"));
        return;
    }
    const media::Info* in = info();
    setTitle(in && !in->title.empty() ? in->title : fs::path(list_[cur_]).filename().string());
}

void Player::add(const std::vector<std::string>& paths, bool playFirst) {
    int first = (int)list_.size();
    for (auto& p : paths) {
        std::error_code ec;
        if (fs::is_directory(p, ec)) {   // a folder: what plays in it, by name
            std::vector<std::string> in;
            for (auto& e : fs::directory_iterator(p, fs::directory_options::skip_permission_denied, ec))
                if (e.is_regular_file(ec) && isMedia(e.path().string())) in.push_back(e.path().string());
            std::sort(in.begin(), in.end());
            list_.insert(list_.end(), in.begin(), in.end());
        } else {
            list_.push_back(p);
        }
    }
    if (first == 0 && list_.size() > 1) listShown_ = true;   // opened together: the playlist shows
    if ((playFirst || cur_ < 0) && first < (int)list_.size()) play(first);
    redraw();
}

void Player::play(int i) {
    if (i < 0 || i >= (int)list_.size()) return;
    player_.reset();
    r().dropStream(frameTex_);
    frame_.clear();
    error_.clear();
    cur_ = i;
    wantPlay_ = true;
    if (!haveFfmpeg()) {
        error_ = tr("FFmpeg isn't installed. Install the ffmpeg package to play music and movies.");
        probe_.reset();
        redraw();
        return;
    }
    auto p = std::make_shared<Probe>();
    probe_ = p;
    std::string path = list_[i];
    std::string cache = (getenv("XDG_CACHE_HOME") && *getenv("XDG_CACHE_HOME") ? std::string(getenv("XDG_CACHE_HOME"))
                                                                              : sysinfo::homeDir() + "/.cache") +
        "/velocityos/media";
    std::thread([p, path, cache] {
        p->info = media::probe(path);
        if (p->info.ok && p->info.cover && !p->info.video) {
            std::error_code ec;
            fs::create_directories(cache, ec);
            std::string png = cache + "/cover-" + std::to_string(std::hash<std::string>()(path)) + ".png";
            if (access(png.c_str(), R_OK) == 0 || media::coverArt(path, png)) p->cover = png;
        }
        p->done = true;
    }).detach();
    updateTitle();
    redraw();
}

// the player for the probed file, from `at` seconds; frames no bigger than the window shows them
void Player::startPlayer(double at, bool playing) {
    const media::Info* in = info();
    if (!in) return;
    float sc = r().scale();
    int mw = (int)(window().w * sc), mh = (int)(window().h * sc);
    player_ = std::make_unique<media::Player>(list_[cur_], *in, std::max(mw, 320), std::max(mh, 180));
    decodedW_ = mw;
    decodedH_ = mh;
    player_->setVolume(muted_ ? 0 : volume_);
    if (at > 0) player_->seek(at);
    if (playing) player_->play();
}

void Player::togglePlay() {
    if (!player_) return;
    if (player_->playing()) player_->pause();
    else player_->play();
    wantPlay_ = player_->playing();
    movedAt_ = now();
    redraw();
}

void Player::skip(double by) {
    if (!player_) return;
    player_->seek(player_->position() + by);
    if (wantPlay_) player_->play();
    movedAt_ = now();
    redraw();
}

void Player::setVolume(float v) {
    volume_ = std::clamp(v, 0.f, 1.f);
    muted_ = false;
    if (player_) player_->setVolume(volume_);
    settings().set("media.volume", volume_);
    saveSettings();
    redraw();
}

void Player::tick() {
    sys::pump();
    if (r().takeDecoded()) redraw();
    if (probe_ && probe_->done && !player_ && error_.empty()) {   // probed: play it
        const media::Info& in = probe_->info;
        if (!in.ok || (!in.audio && !in.video)) {
            error_ = trf("“%1” can't be played.", fs::path(list_[cur_]).filename().string());
        } else {
            if (in.video && !fs::path(list_[cur_]).empty()) {   // the window takes the movie's shape
                float k = std::min({1.f, 960.f / in.w, 600.f / in.h});
                resizeWindow(std::max(480, (int)(in.w * k)) + (listShown_ ? (int)kListW : 0), std::max(270, (int)(in.h * k)));
            }
            startPlayer(0, wantPlay_);
        }
        updateTitle();
        redraw();
    }
    if (player_) {
        if (player_->playing() && player_->ended()) {   // the next one, or stop at the end
            if (cur_ + 1 < (int)list_.size()) {
                play(cur_ + 1);
                return;
            }
            player_->pause();
            wantPlay_ = false;
            redraw();
        }
        // the window grew a lot (full screen): frames decoded bigger, from where it is
        if (isVideo()) {
            float sc = r().scale();
            int mw = (int)(window().w * sc), mh = (int)(window().h * sc);
            bool grew = mw > decodedW_ * 1.3f || mh > decodedH_ * 1.3f;
            bool room = info()->w > decodedW_ * 1.1f || info()->h > decodedH_ * 1.1f;
            if (grew && room && drag_ == DragNone) {
                if (sizeChangedAt_ < 0) sizeChangedAt_ = now();
                else if (now() - sizeChangedAt_ > 0.5f) {
                    sizeChangedAt_ = -1;
                    double at = player_->position();
                    bool playing = player_->playing();
                    player_.reset();
                    startPlayer(at, playing);
                }
            } else {
                sizeChangedAt_ = -1;
            }
        }
        if (player_ && (player_->playing() || player_->waiting())) animate();
    }
    if (isVideo() && player_ && player_->playing() && now() - movedAt_ < 3) animate();   // the controls fade
}

void Player::drop(float, float, uint32_t, const std::string&, const std::string& data) {
    std::istringstream in(data);
    std::vector<std::string> paths;
    for (std::string l; std::getline(in, l);) {
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (l.rfind("file://", 0) != 0) continue;
        if (gchar* p = g_filename_from_uri(l.c_str(), nullptr, nullptr)) {
            paths.push_back(p);
            g_free(p);
        }
    }
    // dropped on an empty player, or with nothing playing: plays; else joins the playlist
    bool idle = !player_ || !player_->playing();
    add(paths, idle);
    if (list_.size() > 1) listShown_ = true;
}

void Player::pick() {
    bool ok = sys::pickFiles(tr("Open"), {"audio/*", "video/*"}, sysinfo::homeDir(), true,
                             [this](std::vector<std::string> files) {
                                 if (files.empty()) return;
                                 bool idle = !player_ || !player_->playing();
                                 add(files, idle);
                             });
    if (!ok) error_ = tr("No file chooser: install xdg-desktop-portal-gtk, or drop files on the window.");
    redraw();
}

// ------------------------------------------------------------------------------------- building

// prev, play / pause, next, the time, the bar, the time left, the volume, the playlist. Over a movie: on
// a dark lens, in white
ui::Node& Player::controls(float width, bool overVideo) {
    auto& L = layout();
    auto& R = r();
    ui::Node& row = L.box().row().size(width, overVideo ? 48 : 40).align(YGAlignCenter).gap(8).pad(overVideo ? 12 : 0, 0);
    if (overVideo)
        row.onPaint([&R](const Rect& f) {
            bool st = R.seeThrough();
            R.setSeeThrough(false);
            gfx::GlassStyle g = liquidGlass();
            g.tint = Color::black();
            g.tintAmount = 0.38f;
            g.frost = 0.7f;
            g.refract = 0.4f;
            R.glass(f, f.h / 2, g);
            R.setSeeThrough(st);
        });
    Color ink = overVideo ? Color::white(0.95f) : kInk;
    Color dim = overVideo ? Color::white(0.7f) : fg(0.55f);
    bool many = list_.size() > 1;
    auto btn = [&](const std::string& hit, const std::string& sym, float s, bool on, bool big) {
        bool hot = hover() == hit && on;
        ui::Node& b = L.box().size(big ? 34 : 28, big ? 34 : 28).shrink(0);
        if (on) b.hit(hit);
        b.onPaint([this, &R, sym, s, on, hot, big, overVideo, ink](const Rect& f) {
            if (big && !overVideo) R.rect(f, f.h / 2, hot ? accentHot() : kAccent);
            else if (hot) R.rect(f, f.h / 2, overVideo ? Color::white(0.14f) : fg(0.09f));
            Color c = big && !overVideo ? Color::white() : on ? ink : ink.alpha(0.3f);
            float k = (f.w - s) / 2;
            symbol(f.inset(k + (sym == "play.fill" ? 1 : 0), k), sym, c, 0);
        });
        row.add(b);
    };
    bool playing = player_ && player_->playing();
    if (many) btn("c:prev", "backward.fill", 13, cur_ > 0 || (player_ && player_->position() > 3), false);
    btn("c:play", playing ? "pause.fill" : "play.fill", 12, player_ != nullptr, true);
    if (many) btn("c:next", "forward.fill", 13, cur_ + 1 < (int)list_.size(), false);
    double dur = player_ ? player_->duration() : 0;
    double pos = drag_ == DragTime ? scrubT_ : player_ ? player_->position() : 0;
    row.add(L.label(media::clock(pos), Regular, 11, dim, 2).w(dur >= 3600 ? 52 : 38).shrink(0));
    ui::Node& bar = L.box().grow().shrink(1).h(24).hit("c:bar");
    bool hotBar = hover() == "c:bar" || drag_ == DragTime;
    float frac = dur > 0 ? (float)std::clamp(pos / dur, 0.0, 1.0) : 0.f;
    bar.onPaint([this, &R, frac, hotBar, overVideo](const Rect& f) {
        barRect_ = f;
        Rect track{f.x, f.cy() - 2, f.w, 4};
        R.rect(track, 2, overVideo ? Color::white(0.28f) : fg(0.14f));
        R.rect({track.x, track.y, std::max(4.f, track.w * frac), track.h}, 2, overVideo ? Color::white(0.92f) : kAccent);
        if (hotBar) {
            float x = track.x + track.w * frac;
            R.rect({x - 6, f.cy() - 6, 12, 12}, 6, Color::white());
            R.rectBorder({x - 6, f.cy() - 6, 12, 12}, 6, Color::black(0), 0.5f, Color::black(0.25f));
        }
    });
    row.add(bar);
    row.add(L.label(dur > 0 ? "-" + media::clock(std::max(0.0, dur - pos)) : "--:--", Regular, 11, dim)
                .w(dur >= 3600 ? 56 : 42).shrink(0));
    // the volume: the speaker (mutes) and a short slider
    float v = muted_ ? 0 : volume_;
    btn("c:mute", v <= 0 ? "speaker.slash.fill" : v < 0.34f ? "speaker.wave.1.fill" : v < 0.67f ? "speaker.wave.2.fill"
                                                                                             : "speaker.wave.3.fill",
        14, true, false);
    if (width > 460) {
        ui::Node& vol = L.box().size(70, 24).shrink(0).hit("c:vol");
        bool hotVol = hover() == "c:vol" || drag_ == DragVolume;
        vol.onPaint([this, &R, v, hotVol, overVideo](const Rect& f) {
            volRect_ = f;
            Rect track{f.x, f.cy() - 2, f.w, 4};
            R.rect(track, 2, overVideo ? Color::white(0.28f) : fg(0.14f));
            R.rect({track.x, track.y, std::max(4.f, track.w * v), track.h}, 2, overVideo ? Color::white(0.92f) : fg(0.6f));
            if (hotVol) {
                float x = track.x + track.w * v;
                R.rect({x - 5, f.cy() - 5, 10, 10}, 5, Color::white());
            }
        });
        row.add(vol);
    }
    btn("c:list", "list.bullet", 13, true, false);
    if (listShown_) {   // lit while the playlist shows
        ui::Node* last = row.kids.empty() ? nullptr : row.kids.back();
        if (last) {
            auto paint = last->paint;
            last->onPaint([&R, paint, overVideo](const Rect& f) {
                R.rect(f, f.h / 2, overVideo ? Color::white(0.2f) : kAccent.alpha(0.2f));
                if (paint) paint(f);
            });
        }
    }
    return row;
}

void Player::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const bool video = isVideo() && error_.empty();
    const float mainW = W.w - (listShown_ ? kListW : 0);
    root.onPaint([&R, video](const Rect& f) { R.rect(f, kWinR, video ? Color::black() : kContent); });

    ui::Node& area = L.box().absolute(0, 0).size(mainW, W.h).hit("area");
    root.add(area);
    const bool shown = controlsShown();
    if (cur_ < 0 || !error_.empty()) {   // nothing open (or it can't be played): what to do
        std::string msg = !error_.empty() ? error_ : tr("Drop music or movies here, or open them.");
        auto& ts_ = ts();
        std::vector<std::string> lines;
        {
            std::string cur;
            std::istringstream in(msg);
            for (std::string w; in >> w;) {
                std::string t = cur.empty() ? w : cur + " " + w;
                if (!cur.empty() && ts_.measure(Regular, 14, t) > mainW - 80) {
                    lines.push_back(cur);
                    cur = w;
                } else {
                    cur = t;
                }
            }
            if (!cur.empty()) lines.push_back(cur);
        }
        ui::Node& c = L.box().absolute(0, 0).size(mainW, W.h).column().center().gap(10);
        ui::Node& ic = L.box().size(64, 64);
        bool err = !error_.empty();
        ic.onPaint([this, &R, err](const Rect& f) {
            R.rect(f, 16, kAccent.alpha(0.14f));
            symbol(f.inset(16), err ? "exclamationmark.triangle.fill" : "play.fill", kAccent, 0);
        });
        c.add(ic);
        for (auto& l : lines) c.add(L.label(l, Regular, 14, fg(0.6f), 1).h(20));
        std::string label = tr("Open…");
        bool hot = hover() == "open";
        ui::Node& b = L.box().size(ts().measure(Medium, 13, label) + 40, 30).margin(YGEdgeTop, 6).center().hit("open");
        b.onPaint([&R, hot, focused](const Rect& f) {
            R.rect(f, f.h / 2, focused ? (hot ? accentHot() : kAccent) : fg(0.16f));
        });
        b.add(L.label(label, Medium, 13, focused ? Color::white() : kInk));
        c.add(b);
        root.add(c);
    } else if (!info()) {   // still finding out what it is
        ui::Node& s = L.box().absolute(mainW / 2 - 14, W.h / 2 - 14).size(28, 28);
        s.onPaint([this](const Rect& f) { spinner(f, fg(0.6f)); });
        root.add(s);
        animate();
    } else if (video) {   // the movie, letterboxed
        area.onPaint([this, &R](const Rect& f) {
            int w = 0, h = 0;
            if (player_ && player_->frame(frame_, w, h)) R.streamPixels(frameTex_, w, h, frame_.data());
            if (frameTex_) {
                gfx::Texture t = frameTex_;
                float k = std::min(f.w / t.w, f.h / t.h);
                Rect d{f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k};
                bool edge = d.x <= f.x + 1.5f || d.y <= f.y + 1.5f;
                R.image(d, t.id, edge ? kWinR : 0);
            }
            if (player_ && player_->waiting())
                sphere::spinner(R, {f.cx() - 14, f.cy() - 14, 28, 28}, Color::white(0.85f), now());
        });
        if (shown) {
            float cw = std::min(mainW - 32, 720.f);
            ui::Node& c = controls(cw, true);
            ui::Node& holder = L.box().absolute((mainW - cw) / 2, W.h - 48 - 16).size(cw, 48);
            holder.add(c);
            root.add(holder);
            // the title over the top, as the window's title bar is the movie
            std::string t = fs::path(list_[cur_]).filename().string();
            if (!info()->title.empty()) t = info()->title;
            ui::Node& tt = L.box().absolute(0, 0).size(mainW, 44);
            tt.onPaint([this, &R, t](const Rect& f) {
                R.rectGradient(f, kWinR, Color::black(0.55f), Color::black(0));
                // after the traffic lights, level with them
                float x = titleX();
                std::string s = ts().ellipsize(Medium, 13, t, f.w - x - 16);
                ts().draw(R, Medium, 13, f.x + x, std::round(f.y + 26 - ts().lineHeight(Medium, 13) / 2), s,
                          Color::white(0.9f));
            });
            root.add(tt);
        }
    } else {   // music: the cover, what it is, the controls
        const media::Info& in = *info();
        std::string cover = probe_->cover;
        float side = std::clamp(std::min(W.h - kTitleH - 110, mainW * 0.4f), 90.f, 260.f);
        bool wide = mainW > side + 320;
        ui::Node& c = L.box().absolute(0, kTitleH).size(mainW, W.h - kTitleH).padEdge(YGEdgeBottom, 10)
                          .pad(28, 18).gap(wide ? 26 : 12).align(YGAlignCenter).justify(YGJustifyCenter);
        if (wide) c.row();
        else c.column();
        ui::Node& art = L.box().size(side, side).shrink(0);
        std::string fallback = fs::path(list_[cur_]).filename().string();
        art.onPaint([this, &R, cover](const Rect& f) {
            if (!cover.empty()) {
                float sc = R.scale();
                if (gfx::Texture t = R.loadImageAsync(cover, (int)(f.w * sc), (int)(f.h * sc), true)) {
                    float k = std::min(f.w / t.w, f.h / t.h);
                    Rect d{f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k};
                    R.shadow(d.offset(0, 4), 12, 20, Color::black(0.35f));
                    R.image(d, t.id, 12);
                    return;
                }
            }
            R.rectGradient(f, 16, kAccent.alpha(0.55f), kAccent.alpha(0.25f));
            symbol(f.inset(f.w * 0.3f), "music.note", Color::white(0.9f), 0);
        });
        c.add(art);
        float colW = wide ? std::clamp(mainW - side - 56 - 26, 200.f, 460.f) : std::min(mainW - 56, 460.f);
        ui::Node& col = L.box().column().w(colW).shrink(1).gap(4);
        std::string title = in.title.empty() ? fallback : in.title;
        int align = wide ? 0 : 1;
        col.add(L.label(ts().ellipsize(Semibold, 20, title, colW), Semibold, 20, kInk, align).h(26));
        if (!in.artist.empty())
            col.add(L.label(ts().ellipsize(Regular, 14, in.artist, colW), Regular, 14, fg(0.7f), align).h(19));
        if (!in.album.empty())
            col.add(L.label(ts().ellipsize(Regular, 13, in.album, colW), Regular, 13, fg(0.5f), align).h(18));
        if (list_.size() > 1)
            col.add(L.label(trf("%1 of %2", cur_ + 1, list_.size()), Regular, 11, fg(0.4f), align).h(16));
        col.add(L.box().h(8));
        if (player_) {
            col.add(controls(colW, false));
            if (player_->silent())
                col.add(L.label(tr("No sound output"), Regular, 11, fg(0.45f), align).h(16));
        }
        c.add(col);
        root.add(c);
    }
    if (!video || shown) root.add(L.box().absolute(0, 0).size(mainW, kTitleH).hit("title"));

    // the playlist
    if (listShown_) {
        ui::Node& side = L.box().absolute(mainW, 0).size(kListW, W.h).clip().hit("list");
        side.onPaint([&R](const Rect& f) {
            R.rect(f, 0, isDark() ? Color::rgb(30, 30, 32) : Color::rgb(240, 240, 242));
            R.rect({f.x, f.y, 1, f.h}, 0, kLine);
        });
        ui::Node& head = L.box().absolute(16, 12).size(kListW - 32, 22);
        head.add(L.label(trn("%1 item", "%1 items", (long long)list_.size()), Semibold, 12, fg(0.55f)));
        side.add(head);
        const float rowH = 40, top = 44;
        listMax_ = std::max(0.f, list_.size() * rowH + top + 10 - W.h);
        listScroll_ = std::clamp(listScroll_, 0.f, listMax_);
        for (size_t i = 0; i < list_.size(); i++) {
            float y = top + i * rowH - listScroll_;
            if (y + rowH < 0 || y > W.h) continue;
            std::string hid = "item:" + std::to_string(i);
            bool cur = (int)i == cur_, hot = hover() == hid;
            std::string name = fs::path(list_[i]).filename().string();
            ui::Node& n = L.box().absolute(8, y).size(kListW - 16, rowH - 2).hit(hid);
            bool playing = cur && player_ && player_->playing(), movie = movieFile(list_[i]);
            n.onPaint([this, &R, name, cur, hot, playing, movie, focused](const Rect& f) {
                if (cur) R.rect(f, 8, focused ? kAccent : fg(0.14f));
                else if (hot) R.rect(f, 8, kHover);
                Color ink = cur && focused ? Color::white() : kInk;
                Rect ic{f.x + 8, f.cy() - 8, 16, 16};
                symbol(ic, cur ? (playing ? "speaker.wave.2.fill" : "pause.fill") : movie ? "film" : "music.note",
                       cur && focused ? Color::white() : fg(0.45f), 0);
                ts().draw(R, Regular, 12.5f, f.x + 32, f.cy() - 8.5f, ts().ellipsize(Regular, 12.5f, name, f.w - 40), ink);
            });
            side.add(n);
        }
        root.add(side);
    }
}

// ------------------------------------------------------------------------------------- input

void Player::click(const std::string& hit, bool dbl) {
    movedAt_ = now();
    if (hit == "open") pick();
    else if (hit == "c:play") togglePlay();
    else if (hit == "c:prev") action(ActPrev);
    else if (hit == "c:next") action(ActNext);
    else if (hit == "c:mute") action(ActMute);
    else if (hit == "c:list") action(ActPlaylist);
    else if (hit == "c:bar" && player_ && player_->duration() > 0) {
        drag_ = DragTime;
        drag(mouseX(), mouseY());
    } else if (hit == "c:vol") {
        drag_ = DragVolume;
        drag(mouseX(), mouseY());
    } else if (hit.rfind("item:", 0) == 0) {
        int i = atoi(hit.c_str() + 5);
        if (dbl || i != cur_) play(i);
    } else if (hit == "area" && isVideo()) {
        if (dbl) baseAction(ActFullscreen);
        else togglePlay();
    }
    redraw();
}

void Player::drag(float x, float y) {
    if (drag_ == DragTime && barRect_.w > 0 && player_) {
        scrubT_ = std::clamp((x - barRect_.x) / barRect_.w, 0.f, 1.f) * player_->duration();   // (seeks on release)
    } else if (drag_ == DragVolume && volRect_.w > 0) {
        volume_ = std::clamp((x - volRect_.x) / volRect_.w, 0.f, 1.f);
        muted_ = false;
        if (player_) player_->setVolume(volume_);
    }
    redraw();
}

void Player::release() {
    if (drag_ == DragTime && player_) {
        player_->seek(scrubT_);
        if (wantPlay_) player_->play();
    } else if (drag_ == DragVolume) {
        setVolume(volume_);
    }
    drag_ = DragNone;
    redraw();
}

void Player::scroll(const std::string& hit, float dy) {
    if (hit == "list" || hit.rfind("item:", 0) == 0) {
        listScroll_ = std::clamp(listScroll_ + dy, 0.f, listMax_);
    } else if (hit == "c:vol" || hit == "c:mute") {
        setVolume((muted_ ? 0 : volume_) - dy / 400);
    }
    redraw();
}

bool Player::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    movedAt_ = now();
    const bool cmd = e.super || e.ctrl;
    auto is = [&](uint32_t a, uint32_t b) { return e.keysym == a || e.keysym == b; };
    if (cmd) {
        if (is(XKB_KEY_o, XKB_KEY_O)) { action(ActOpen); return true; }
        if (e.keysym == XKB_KEY_Right) { action(ActNext); return true; }
        if (e.keysym == XKB_KEY_Left) { action(ActPrev); return true; }
        if (e.keysym == XKB_KEY_Up) { action(ActLouder); return true; }
        if (e.keysym == XKB_KEY_Down) { action(ActQuieter); return true; }
        if (is(XKB_KEY_l, XKB_KEY_L) && e.alt) { action(ActPlaylist); return true; }
        return false;
    }
    switch (e.keysym) {
    case XKB_KEY_space: case XKB_KEY_k: case XKB_KEY_K: action(ActPlayPause); return true;
    case XKB_KEY_Left: skip(e.shift ? -30 : -5); return true;
    case XKB_KEY_Right: skip(e.shift ? 30 : 5); return true;
    case XKB_KEY_j: case XKB_KEY_J: action(ActBack); return true;
    case XKB_KEY_l: case XKB_KEY_L: action(ActForward); return true;
    case XKB_KEY_Up: action(ActLouder); return true;
    case XKB_KEY_Down: action(ActQuieter); return true;
    case XKB_KEY_m: case XKB_KEY_M: action(ActMute); return true;
    case XKB_KEY_f: case XKB_KEY_F: baseAction(ActFullscreen); return true;
    case XKB_KEY_Home: if (player_) { player_->seek(0); if (wantPlay_) player_->play(); } return true;
    }
    return false;
}

std::vector<Menu> Player::menus() {
    auto item = [](std::string l, std::string sc, int a, bool dis = false, bool chk = false) {
        MenuEntry e{std::move(l), std::move(sc), a};
        e.disabled = dis;
        e.checked = chk;
        return e;
    };
    bool playing = player_ && player_->playing();
    bool many = list_.size() > 1;
    return {{tr("File"), {item(tr("Open…"), "⌘O", ActOpen), separator(),
                          item(tr("Clear Playlist"), "", ActClearPlaylist, list_.size() < 2)}},
            {tr("Playback"),
             {item(playing ? tr("Pause") : tr("Play"), "Space", ActPlayPause, !player_), separator(),
              item(tr("Skip Back 10 Seconds"), "J", ActBack, !player_),
              item(tr("Skip Forward 10 Seconds"), "L", ActForward, !player_), separator(),
              item(tr("Previous"), "⌘←", ActPrev, !many || cur_ <= 0),
              item(tr("Next"), "⌘→", ActNext, !many || cur_ + 1 >= (int)list_.size()), separator(),
              item(tr("Louder"), "↑", ActLouder), item(tr("Quieter"), "↓", ActQuieter),
              item(tr("Mute"), "M", ActMute, false, muted_)}},
            {trc("menu", "View"), {item(listShown_ ? tr("Hide Playlist") : tr("Show Playlist"), "⌥⌘L", ActPlaylist)}}};
}

void Player::action(int id) {
    switch (id) {
    case ActOpen: pick(); break;
    case ActPlayPause: togglePlay(); break;
    case ActBack: skip(-10); break;
    case ActForward: skip(10); break;
    case ActPrev:
        if (player_ && player_->position() > 3) {   // the start of this one first
            player_->seek(0);
            if (wantPlay_) player_->play();
        } else if (cur_ > 0) {
            play(cur_ - 1);
        }
        break;
    case ActNext: if (cur_ + 1 < (int)list_.size()) play(cur_ + 1); break;
    case ActLouder: setVolume((muted_ ? 0 : volume_) + 0.1f); break;
    case ActQuieter: setVolume((muted_ ? 0 : volume_) - 0.1f); break;
    case ActMute:
        muted_ = !muted_;
        if (player_) player_->setVolume(muted_ ? 0 : volume_);
        break;
    case ActPlaylist:
        listShown_ = !listShown_;
        resizeWindow((int)window().w + (listShown_ ? (int)kListW : -(int)kListW), (int)window().h);
        break;
    case ActClearPlaylist:   // all but what plays
        if (cur_ >= 0 && cur_ < (int)list_.size()) {
            list_ = {list_[cur_]};
            cur_ = 0;
        }
        break;
    }
    redraw();
}

} // namespace

int main(int argc, char** argv) {
    Player app;
    return app.run(argc, argv);
}
