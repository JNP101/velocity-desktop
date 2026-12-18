#include "media.h"

#include <pulse/simple.h>
#include <pulse/error.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

namespace finder::media {

namespace {

double steady() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// runs argv with its output down a pipe (stdin and stderr: /dev/null); the pid, -1 if it couldn't
pid_t spawnPipe(const std::vector<std::string>& argv, int& fd) {
    std::vector<char*> a;
    for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        dup2(nul, 0);
        dup2(nul, 2);
        dup2(p[1], 1);
        execvp(a[0], a.data());
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return -1;
    }
    fd = p[0];
    return pid;
}

std::string output(const std::vector<std::string>& argv) {
    int fd = -1;
    pid_t pid = spawnPipe(argv, fd);
    if (pid < 0) return "";
    std::string out;
    char b[4096];
    ssize_t k;
    while ((k = read(fd, b, sizeof b)) > 0 && out.size() < (1 << 20)) out.append(b, (size_t)k);
    close(fd);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? out : "";
}

// ffprobe's "flat" values: "x" with \" \\ \n escapes
std::string unquote(std::string v) {
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
    std::string o;
    for (size_t i = 0; i < v.size(); i++) {
        if (v[i] == '\\' && i + 1 < v.size()) {
            char c = v[++i];
            o += c == 'n' ? '\n' : c == 't' ? '\t' : c;
        } else {
            o += v[i];
        }
    }
    return o;
}

double rate(const std::string& r) {   // "30000/1001"
    size_t s = r.find('/');
    double a = atof(r.c_str()), b = s == std::string::npos ? 1 : atof(r.c_str() + s + 1);
    return b > 0 ? a / b : 0;
}

bool readAll(int fd, unsigned char* p, size_t n, const std::atomic<bool>& stop) {
    size_t got = 0;
    while (got < n && !stop) {
        ssize_t k = read(fd, p + got, n - got);
        if (k <= 0) return false;
        got += (size_t)k;
    }
    return got == n;
}

const int kRate = 48000;
const char* gSoundApp = "Files";
const char* gSoundStream = "Quick Look";

} // namespace

void setSoundName(const char* app, const char* stream) {
    gSoundApp = app;
    gSoundStream = stream;
}

Info probe(const std::string& path) {
    Info in;
    std::string out = output({"ffprobe", "-v", "error", "-of", "flat", "-show_entries",
                              "format=duration:format_tags:stream=codec_type,width,height,avg_frame_rate:"
                              "stream_disposition=attached_pic:stream_tags:stream_side_data=rotation",
                              path});
    if (out.empty()) return in;
    in.ok = true;
    struct S { std::string type; int w = 0, h = 0; double fps = 0; bool pic = false; int rot = 0; };
    std::vector<S> streams;
    std::istringstream ls(out);
    std::string line;
    while (std::getline(ls, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = unquote(line.substr(eq + 1));
        auto tag = [&](const std::string& key) {   // the tags we show (any case: TITLE in FLAC, title in MP3)
            std::string t = key.substr(key.rfind('.') + 1);
            std::transform(t.begin(), t.end(), t.begin(), ::tolower);
            if (t == "title" && in.title.empty()) in.title = v;
            else if ((t == "artist" || t == "album_artist") && in.artist.empty()) in.artist = v;
            else if (t == "album" && in.album.empty()) in.album = v;
        };
        if (k == "format.duration") in.duration = atof(v.c_str());
        else if (k.rfind("format.tags.", 0) == 0) tag(k);
        else if (k.rfind("streams.stream.", 0) == 0) {
            size_t a = 15, b = k.find('.', a);
            if (b == std::string::npos) continue;
            size_t i = (size_t)atoi(k.substr(a, b - a).c_str());
            if (i > 64) continue;
            if (streams.size() <= i) streams.resize(i + 1);
            S& s = streams[i];
            std::string f = k.substr(b + 1);
            if (f == "codec_type") s.type = v;
            else if (f == "width") s.w = atoi(v.c_str());
            else if (f == "height") s.h = atoi(v.c_str());
            else if (f == "avg_frame_rate") s.fps = rate(v);
            else if (f == "disposition.attached_pic") s.pic = v == "1";
            else if (f.find("rotation") != std::string::npos) s.rot = atoi(v.c_str());
            else if (f.rfind("tags.", 0) == 0) tag(k);
        }
    }
    for (auto& s : streams) {
        if (s.type == "audio") in.audio = true;
        if (s.type == "video" && s.pic) in.cover = true;
        if (s.type == "video" && !s.pic && !in.video && s.w > 0 && s.h > 0) {
            in.video = true;
            bool turned = std::abs(s.rot) % 180 == 90;   // ffmpeg turns it upright when decoding
            in.w = turned ? s.h : s.w;
            in.h = turned ? s.w : s.h;
            in.fps = s.fps;
        }
    }
    return in;
}

bool coverArt(const std::string& path, const std::string& png) {
    std::string tmp = png + ".part";
    std::string r = output({"ffmpeg", "-nostdin", "-loglevel", "error", "-y", "-i", path, "-an", "-map", "0:v:0",
                            "-frames:v", "1",
                            "-vf", "scale='min(1000,iw)':-2", "-f", "image2", "-c:v", "png", tmp});
    (void)r;
    if (access(tmp.c_str(), R_OK) != 0) return false;
    return rename(tmp.c_str(), png.c_str()) == 0;
}

std::string clock(double t) {
    long s = std::max(0L, (long)std::floor(t + 0.0001));
    char b[32];
    if (s >= 3600) snprintf(b, sizeof b, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else snprintf(b, sizeof b, "%ld:%02ld", s / 60, s % 60);
    return b;
}

// ---------------------------------------------------------------- the player
struct Player::Run {
    std::atomic<bool> stop{false};
    double t0 = 0;
    pid_t vpid = -1, apid = -1;
    int vfd = -1, afd = -1;
    std::thread vt, at;
    std::mutex m;
    std::condition_variable cv;
    struct Frame { double pts; std::vector<unsigned char> px; };
    std::deque<Frame> q;
    std::atomic<bool> videoDone{false}, audioDone{false}, gotFrame{false};
};

Player::Player(std::string path, const Info& info, int maxW, int maxH) : path_(std::move(path)), info_(info) {
    if (info_.video) {   // decoded no bigger than shown (an even size, as the scaler likes)
        double k = std::min({1.0, (double)maxW / info_.w, (double)maxH / info_.h});
        fw_ = std::max(2, (int)(info_.w * k) & ~1);
        fh_ = std::max(2, (int)(info_.h * k) & ~1);
        fps_ = std::clamp(info_.fps > 0 ? info_.fps : 30.0, 1.0, 60.0);
    }
    start(0);
}

Player::~Player() {
    stopRun();
    if (pulse_) pa_simple_free(static_cast<pa_simple*>(pulse_));
}

double Player::now() const { return steady(); }

void Player::markReady() {
    std::lock_guard<std::mutex> l(clockM_);
    ready_ = true;
    if (playing_ && !running_) {
        running_ = true;
        wall_ = now();
    }
}

double Player::position() const {
    std::lock_guard<std::mutex> l(clockM_);
    double p = running_ ? base_ + (now() - wall_) : base_;
    return info_.duration > 0 ? std::min(p, info_.duration) : p;
}

bool Player::ended() const {
    if (info_.duration > 0 && position() >= info_.duration - 0.03) return true;
    // ran out early (the duration was a guess): every stream that plays has run dry. Music with no
    // sound out has none (the clock alone keeps it going): its duration ends it
    auto r = run_;
    bool sound = info_.audio && !noSound_;
    if (!r || !ready_ || (!info_.video && !sound)) return false;
    if ((info_.video && !r->videoDone) || (sound && !r->audioDone)) return false;
    std::lock_guard<std::mutex> l(r->m);
    return r->q.empty() && position() > 0.5;
}

bool Player::waiting() const { return playing_ && !ready_; }

void Player::play() {
    if (ended()) seek(0);
    std::lock_guard<std::mutex> l(clockM_);
    playing_ = true;
    if (ready_ && !running_) {
        running_ = true;
        wall_ = now();
    }
    if (run_) run_->cv.notify_all();
}

void Player::pause() {
    std::lock_guard<std::mutex> l(clockM_);
    if (running_) base_ += now() - wall_;
    if (info_.duration > 0) base_ = std::min(base_, info_.duration);
    running_ = false;
    playing_ = false;
}

void Player::seek(double t) {
    if (info_.duration > 0) t = std::clamp(t, 0.0, std::max(0.0, info_.duration - 0.05));
    stopRun();
    {
        std::lock_guard<std::mutex> l(clockM_);
        base_ = t;
        running_ = false;
        ready_ = false;
    }
    start(t);
}

void Player::start(double t) {
    auto r = std::make_shared<Run>();
    r->t0 = t;
    char ss[32];
    snprintf(ss, sizeof ss, "%.3f", t);
    if (info_.video) {
        char vf[96], fr[32];
        // (bottom row first, as the renderer's textures are: image_fs.glsl reads them upside down)
        snprintf(vf, sizeof vf, "scale=%d:%d:flags=bilinear,vflip", fw_, fh_);
        snprintf(fr, sizeof fr, "%.4f", fps_);
        r->vpid = spawnPipe({"ffmpeg", "-nostdin", "-loglevel", "error", "-ss", ss, "-i", path_, "-map", "0:v:0", "-an",
                             "-sn",
                             "-vf", vf, "-r", fr, "-pix_fmt", "rgba", "-f", "rawvideo", "-"},
                            r->vfd);
        if (r->vpid > 0) r->vt = std::thread([this, r] { videoLoop(r); });
        else r->videoDone = true;
    }
    if (info_.audio && !noSound_) {
        r->apid = spawnPipe({"ffmpeg", "-nostdin", "-loglevel", "error", "-ss", ss, "-i", path_, "-map", "0:a:0", "-vn",
                             "-sn",
                             "-ac", "2", "-ar", std::to_string(kRate), "-f", "s16le", "-"},
                            r->afd);
        if (r->apid > 0) r->at = std::thread([this, r] { audioLoop(r); });
        else r->audioDone = true;
    }
    if (r->vpid <= 0 && r->apid <= 0) markReady();   // nothing to wait for: the clock alone
    run_ = r;
}

void Player::stopRun() {
    auto r = run_;
    run_.reset();
    if (!r) return;
    r->stop = true;
    r->cv.notify_all();
    for (pid_t p : {r->vpid, r->apid})
        if (p > 0) kill(p, SIGKILL);
    if (r->vt.joinable()) r->vt.join();
    if (r->at.joinable()) r->at.join();
    for (pid_t p : {r->vpid, r->apid})
        if (p > 0) waitpid(p, nullptr, 0);
    for (int fd : {r->vfd, r->afd})
        if (fd >= 0) close(fd);
}

void Player::videoLoop(std::shared_ptr<Run> r) {
    size_t n = (size_t)fw_ * fh_ * 4;
    for (long i = 0; !r->stop; i++) {
        Run::Frame f;
        f.pts = r->t0 + i / fps_;
        f.px.resize(n);
        if (!readAll(r->vfd, f.px.data(), n, r->stop)) break;
        {
            std::unique_lock<std::mutex> l(r->m);
            r->cv.wait(l, [&] { return r->stop || r->q.size() < 8; });   // a few ahead, no more
            if (r->stop) break;
            r->q.push_back(std::move(f));
        }
        // the picture alone starts the clock (with sound, the sound does). Whichever of this and the
        // sound giving up comes second starts it (gotFrame / audioDone)
        r->gotFrame = true;
        if (!ready_ && (!info_.audio || noSound_ || r->apid <= 0 || r->audioDone)) markReady();
    }
    r->videoDone = true;
}

void Player::audioLoop(std::shared_ptr<Run> r) {
    pa_simple* pa = nullptr;
    {
        std::lock_guard<std::mutex> l(pulseM_);
        if (!pulse_ && !noSound_) {
            pa_sample_spec ss{PA_SAMPLE_S16LE, (uint32_t)kRate, 2};
            pa_buffer_attr at;
            at.maxlength = (uint32_t)-1;
            at.tlength = (uint32_t)pa_usec_to_bytes(90 * 1000, &ss);   // ~90 ms queued: pause and seek answer quickly
            at.prebuf = (uint32_t)-1;
            at.minreq = (uint32_t)-1;
            at.fragsize = (uint32_t)-1;
            int err = 0;
            pulse_ = pa_simple_new(nullptr, gSoundApp, PA_STREAM_PLAYBACK, nullptr, gSoundStream, &ss, nullptr, &at,
                                   &err);
            if (!pulse_) {
                fprintf(stderr, "[quicklook] no sound: %s\n", pa_strerror(err));
                noSound_ = true;
            }
        }
        pa = static_cast<pa_simple*>(pulse_);
        if (pa) pa_simple_flush(pa, nullptr);   // what an earlier position left queued
    }
    if (!pa) {   // the picture keeps the time
        r->audioDone = true;
        if (!info_.video || r->gotFrame || r->videoDone) markReady();
        return;
    }
    std::vector<unsigned char> b(kRate / 25 * 4);   // 40 ms
    bool first = true;
    while (!r->stop) {
        {
            std::unique_lock<std::mutex> l(r->m);
            r->cv.wait(l, [&] { return r->stop || playing_; });
        }
        if (r->stop) break;
        ssize_t k = read(r->afd, b.data(), b.size());
        if (k <= 0) break;
        if (k & 3) {   // whole frames only
            size_t more = 4 - (k & 3);
            if (!readAll(r->afd, b.data() + k, more, r->stop)) break;
            k += (ssize_t)more;
        }
        if (first) {
            first = false;
            markReady();
        }
        if (float v = volume_; v < 0.999f) {   // quieter: each sample scaled (a curve, as ears hear it)
            float g = v * v;
            int16_t* smp = reinterpret_cast<int16_t*>(b.data());
            for (ssize_t i = 0; i < k / 2; i++) smp[i] = (int16_t)std::lround(smp[i] * g);
        }
        if (pa_simple_write(pa, b.data(), (size_t)k, nullptr) < 0) break;
    }
    r->audioDone = true;
}

bool Player::frame(std::vector<unsigned char>& px, int& w, int& h) {
    auto r = run_;
    if (!r || !info_.video) return false;
    double pos = position();
    std::lock_guard<std::mutex> l(r->m);
    bool got = false;
    // the newest frame that is due; the ones before it are skipped
    while (!r->q.empty() && r->q.front().pts <= pos + 0.5 / fps_) {
        px.swap(r->q.front().px);
        r->q.pop_front();
        got = true;
    }
    if (got) {
        w = fw_;
        h = fh_;
        r->cv.notify_all();
    }
    return got;
}

} // namespace finder::media
