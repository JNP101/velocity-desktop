// velocity-compositor: screen recordings.
//
//   The screenshot bar (Super-Shift-5): Record Entire Screen / Record Selected Portion, then Record.
//   The control fifo:  record screen          the screen under the pointer
//                      record area X Y W H    a portion (layout coordinates)
//                      record stop            (also: Super-Shift-5 again, Ctrl-Super-Esc, the menu
//                                             bar's stop button)
// The frames are the scene drawn again into a buffer of our own (as screenshots are) 30 times a
// second, with the pointer on top; they are read back and handed to a thread that turns them into
// YUV 4:2:0 and H.264 (libavcodec, libx264 when it has it) and writes an MP4 file itself (no
// libavformat): ~/Videos/Screen Recordings/Screen Recording <date> at <time>.mp4. A frame the
// encoder has no room for yet is skipped (the next one lasts longer). No sound.
// The shell shows the stop button while it runs (velocity-shell --send recording start), and a
// notification when the file is written (recording saved FILE / recording failed).
#include "server.h"
#include "../sphere/i18n.h"
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#ifdef VELOCITY_RECORD
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
}
#endif

extern char** environ;

namespace sc {

namespace {

constexpr int kFps = 30;

int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string selfDir() {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return "";
    exe[n] = 0;
    std::string d = exe;
    return d.substr(0, d.rfind('/'));
}

// velocity-shell --send ARGS... (waited for: on a thread of its own)
void tellShell(std::vector<std::string> args) {
    std::thread([args = std::move(args)] {
        std::string shell = selfDir() + "/velocity-shell";
        if (access(shell.c_str(), X_OK) != 0) shell = "velocity-shell";
        std::vector<const char*> argv{shell.c_str(), "--send"};
        for (const auto& a : args) argv.push_back(a.c_str());
        argv.push_back(nullptr);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
        pid_t pid;
        if (posix_spawnp(&pid, argv[0], &fa, nullptr, (char* const*)argv.data(), environ) == 0)
            waitpid(pid, nullptr, 0);
        posix_spawn_file_actions_destroy(&fa);
    }).detach();
}

std::string videosDir() {
    if (const char* d = getenv("VELOCITY_RECORDING_DIR"); d && *d) return d;   // tests
    std::string dir;
    if (FILE* p = popen("xdg-user-dir VIDEOS 2>/dev/null", "r")) {
        char b[4096] = {};
        if (fgets(b, sizeof b, p)) dir = b;
        pclose(p);
        while (!dir.empty() && (dir.back() == '\n' || dir.back() == '/')) dir.pop_back();
    }
    const char* home = getenv("HOME");
    if (dir.empty() || (home && dir == home)) dir = std::string(home ? home : ".") + "/Videos";
    mkdir(dir.c_str(), 0755);
    return dir + "/Screen Recordings";
}

struct Frame {
    std::vector<uint32_t> px;   // ARGB8888 words, opaque
    int w = 0, h = 0;
    int64_t us = 0;             // since the recording began
};

#ifdef VELOCITY_RECORD
// ------------------------------------------------------------------ MP4, one H.264 track
// ftyp, then mdat (its size written at the end), then moov: the samples' sizes, durations, offsets
// and which are key frames. Each sample is its own chunk. No B-frames, so no ctts / edit list.
class Mp4 {
public:
    bool open(const std::string& path) {
        f_ = fopen(path.c_str(), "wb");
        if (!f_) return false;
        buf_.resize(1 << 20);
        setvbuf(f_, buf_.data(), _IOFBF, buf_.size());
        Box ftyp;
        ftyp.str("isom").u32(0x200).str("isom").str("iso2").str("avc1").str("mp41");
        put(ftyp.wrap("ftyp"));
        mdatAt_ = ftell(f_);
        unsigned char hdr[16] = {0, 0, 0, 1, 'm', 'd', 'a', 't'};   // size 1: the 64-bit size follows
        fwrite(hdr, 1, sizeof hdr, f_);
        pos_ = mdatAt_ + 16;
        return true;
    }
    // the encoder's headers (Annex B or already avcC)
    void headers(const uint8_t* d, int n) {
        if (n > 0 && d[0] == 1) {   // avcC already
            avcc_.assign(d, d + n);
            return;
        }
        forNals(d, n, [&](const uint8_t* nal, int len) {
            int t = nal[0] & 31;
            if (t == 7 && sps_.empty()) sps_.assign(nal, nal + len);
            if (t == 8 && pps_.empty()) pps_.assign(nal, nal + len);
        });
    }
    // one encoded frame (Annex B): written length-prefixed; parameter sets go to avcC
    void sample(const uint8_t* d, int n, int64_t us, bool key) {
        std::vector<uint8_t> out;
        forNals(d, n, [&](const uint8_t* nal, int len) {
            int t = nal[0] & 31;
            if (t == 7) { if (sps_.empty()) sps_.assign(nal, nal + len); return; }
            if (t == 8) { if (pps_.empty()) pps_.assign(nal, nal + len); return; }
            if (t == 9) return;   // access unit delimiters
            for (int s = 24; s >= 0; s -= 8) out.push_back((uint8_t)(len >> s));
            out.insert(out.end(), nal, nal + len);
        });
        if (out.empty()) return;
        fwrite(out.data(), 1, out.size(), f_);
        offsets_.push_back(pos_);
        sizes_.push_back((uint32_t)out.size());
        times_.push_back(us);
        if (key) keys_.push_back((uint32_t)sizes_.size());
        pos_ += out.size();
    }
    bool close(int w, int h) {
        if (!f_) return false;
        bool ok = !sizes_.empty() && (!avcc_.empty() || (!sps_.empty() && !pps_.empty()));
        if (ok) {
            uint64_t mdatSize = pos_ - mdatAt_;
            fseek(f_, mdatAt_ + 8, SEEK_SET);
            unsigned char b[8];
            for (int i = 0; i < 8; i++) b[i] = (unsigned char)(mdatSize >> (56 - 8 * i));
            fwrite(b, 1, 8, f_);
            fseek(f_, 0, SEEK_END);
            put(moov(w, h));
        }
        ok = fclose(f_) == 0 && ok;
        f_ = nullptr;
        return ok;
    }

private:
    struct Box {
        std::vector<uint8_t> b;
        Box& u8(uint32_t v) { b.push_back((uint8_t)v); return *this; }
        Box& u16(uint32_t v) { return u8(v >> 8).u8(v); }
        Box& u32(uint32_t v) { return u16(v >> 16).u16(v); }
        Box& u64(uint64_t v) { return u32((uint32_t)(v >> 32)).u32((uint32_t)v); }
        Box& str(const char* s) { while (*s) b.push_back((uint8_t)*s++); return *this; }
        Box& zero(int n) { b.insert(b.end(), n, 0); return *this; }
        Box& raw(const std::vector<uint8_t>& v) { b.insert(b.end(), v.begin(), v.end()); return *this; }
        Box& full(int version, uint32_t flags) { return u8(version).u8(flags >> 16).u16(flags); }
        Box& matrix() { return u32(0x10000).u32(0).u32(0).u32(0).u32(0x10000).u32(0).u32(0).u32(0).u32(0x40000000); }
        std::vector<uint8_t> wrap(const char* type) const {
            Box o;
            o.u32((uint32_t)b.size() + 8).str(type).raw(b);
            return o.b;
        }
    };
    template <class F> static void forNals(const uint8_t* d, int n, F&& f) {
        int i = 0, start = -1;
        auto code = [&](int at) { return at + 2 < n && d[at] == 0 && d[at + 1] == 0 &&
            (d[at + 2] == 1 || (at + 3 < n && d[at + 2] == 0 && d[at + 3] == 1)); };
        while (i < n) {
            if (code(i)) {
                int len = d[i + 2] == 1 ? 3 : 4;
                if (start >= 0) {
                    int end = i;
                    while (end > start && d[end - 1] == 0) end--;   // (trailing zero bytes)
                    if (end > start) f(d + start, end - start);
                }
                i += len;
                start = i;
            } else {
                i++;
            }
        }
        if (start >= 0 && start < n) f(d + start, n - start);
    }
    void put(const std::vector<uint8_t>& v) { fwrite(v.data(), 1, v.size(), f_); }

    std::vector<uint8_t> moov(int w, int h) {
        const uint32_t ts = 90000;
        size_t n = sizes_.size();
        std::vector<uint32_t> dur(n);
        for (size_t i = 0; i < n; i++) {
            int64_t d = i + 1 < n ? times_[i + 1] - times_[i] : 1000000 / kFps;
            dur[i] = (uint32_t)std::max<int64_t>(1, d * ts / 1000000);
        }
        uint64_t total = 0;
        for (uint32_t d : dur) total += d;
        uint32_t ms = (uint32_t)(total * 1000 / ts);

        Box avcc;
        if (!avcc_.empty()) {
            avcc.raw(avcc_);
        } else {
            avcc.u8(1).u8(sps_[1]).u8(sps_[2]).u8(sps_[3]).u8(0xFF).u8(0xE1).u16((uint32_t)sps_.size()).raw(sps_);
            avcc.u8(1).u16((uint32_t)pps_.size()).raw(pps_);
            // 4:2:0, 8 bits
            if (sps_[1] != 66 && sps_[1] != 77 && sps_[1] != 88) avcc.u8(0xFD).u8(0xF8).u8(0xF8).u8(0);
        }
        Box avc1;
        avc1.zero(6).u16(1).zero(16).u16(w).u16(h).u32(0x480000).u32(0x480000).u32(0).u16(1).zero(32).u16(0x18)
            .u16(0xFFFF);
        avc1.raw(avcc.wrap("avcC"));
        Box colr;   // BT.709, limited range
        colr.str("nclx").u16(1).u16(1).u16(1).u8(0);
        avc1.raw(colr.wrap("colr"));
        Box stsd;
        stsd.full(0, 0).u32(1).raw(avc1.wrap("avc1"));

        Box stts;
        std::vector<std::pair<uint32_t, uint32_t>> runs;
        for (uint32_t d : dur) {
            if (!runs.empty() && runs.back().second == d) runs.back().first++;
            else runs.push_back({1, d});
        }
        stts.full(0, 0).u32((uint32_t)runs.size());
        for (auto& r : runs) stts.u32(r.first).u32(r.second);
        Box stss;
        stss.full(0, 0).u32((uint32_t)keys_.size());
        for (uint32_t k : keys_) stss.u32(k);
        Box stsc;
        stsc.full(0, 0).u32(1).u32(1).u32(1).u32(1);
        Box stsz;
        stsz.full(0, 0).u32(0).u32((uint32_t)n);
        for (uint32_t s : sizes_) stsz.u32(s);
        Box co64;
        co64.full(0, 0).u32((uint32_t)n);
        for (uint64_t o : offsets_) co64.u64(o);
        Box stbl;
        stbl.raw(stsd.wrap("stsd")).raw(stts.wrap("stts")).raw(stss.wrap("stss")).raw(stsc.wrap("stsc"))
            .raw(stsz.wrap("stsz")).raw(co64.wrap("co64"));

        Box vmhd, url, dref, dinf, minf;
        vmhd.full(0, 1).zero(8);
        url.full(0, 1);
        dref.full(0, 0).u32(1).raw(url.wrap("url "));
        dinf.raw(dref.wrap("dref"));
        minf.raw(vmhd.wrap("vmhd")).raw(dinf.wrap("dinf")).raw(stbl.wrap("stbl"));
        Box mdhd, hdlr, mdia;
        mdhd.full(0, 0).u32(0).u32(0).u32(ts).u32((uint32_t)total).u16(0x55C4).u16(0);   // "und"
        hdlr.full(0, 0).u32(0).str("vide").zero(12).str("VideoHandler").u8(0);
        mdia.raw(mdhd.wrap("mdhd")).raw(hdlr.wrap("hdlr")).raw(minf.wrap("minf"));
        Box tkhd, trak;
        tkhd.full(0, 3).u32(0).u32(0).u32(1).u32(0).u32(ms).zero(8).u16(0).u16(0).u16(0).u16(0).matrix()
            .u32((uint32_t)w << 16).u32((uint32_t)h << 16);
        trak.raw(tkhd.wrap("tkhd")).raw(mdia.wrap("mdia"));
        Box mvhd, moovB;
        mvhd.full(0, 0).u32(0).u32(0).u32(1000).u32(ms).u32(0x10000).u16(0x100).zero(10).matrix().zero(24).u32(2);
        moovB.raw(mvhd.wrap("mvhd")).raw(trak.wrap("trak"));
        return moovB.wrap("moov");
    }

    FILE* f_ = nullptr;
    std::vector<char> buf_;
    long mdatAt_ = 0;
    uint64_t pos_ = 0;
    std::vector<uint8_t> sps_, pps_, avcc_;
    std::vector<uint64_t> offsets_;
    std::vector<uint32_t> sizes_, keys_;
    std::vector<int64_t> times_;
};

// ------------------------------------------------------------------ the encoder (its own thread)
// BT.709, limited range: what players assume for HD video
void toYuv420(const Frame& f, AVFrame* yuv) {
    const int w = yuv->width, h = yuv->height;
    for (int y = 0; y < h; y += 2) {
        const uint32_t* r0 = f.px.data() + (size_t)y * f.w;
        const uint32_t* r1 = r0 + f.w;
        uint8_t* y0 = yuv->data[0] + (size_t)y * yuv->linesize[0];
        uint8_t* y1 = y0 + yuv->linesize[0];
        uint8_t* u = yuv->data[1] + (size_t)(y / 2) * yuv->linesize[1];
        uint8_t* v = yuv->data[2] + (size_t)(y / 2) * yuv->linesize[2];
        for (int x = 0; x < w; x += 2) {
            int sr = 0, sg = 0, sb = 0;
            const uint32_t q[4] = {r0[x], r0[x + 1], r1[x], r1[x + 1]};
            uint8_t* dst[4] = {y0 + x, y0 + x + 1, y1 + x, y1 + x + 1};
            for (int i = 0; i < 4; i++) {
                int r = (q[i] >> 16) & 255, g = (q[i] >> 8) & 255, b = q[i] & 255;
                *dst[i] = (uint8_t)(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8));
                sr += r, sg += g, sb += b;
            }
            sr = (sr + 2) >> 2, sg = (sg + 2) >> 2, sb = (sb + 2) >> 2;
            u[x / 2] = (uint8_t)std::clamp(128 + ((-26 * sr - 87 * sg + 112 * sb + 128) >> 8), 16, 240);
            v[x / 2] = (uint8_t)std::clamp(128 + ((112 * sr - 102 * sg - 10 * sb + 128) >> 8), 16, 240);
        }
    }
}
#endif

class Encoder {
public:
    // false: there's no room for it now (the frame is skipped)
    bool push(Frame&& f) {
        std::lock_guard<std::mutex> l(m_);
        if (q_.size() >= 3) return false;
        q_.push_back(std::move(f));
        cv_.notify_one();
        return true;
    }
    void start(std::string path) {
        path_ = std::move(path);
        th_ = std::thread([this] { run(); });
    }
    // no more frames: the thread finishes the file, tells the shell and deletes this
    void finish() {
        th_.detach();   // (first: once told, the thread may end and delete this at any time)
        std::lock_guard<std::mutex> l(m_);
        done_ = true;
        cv_.notify_one();
    }

private:
    void run() {
        std::string tmp = path_ + ".part";
        bool ok = encode(tmp);
        if (ok && rename(tmp.c_str(), path_.c_str()) == 0) {
            fprintf(stderr, "[compositor] recording: %s\n", path_.c_str());
            tellShell({"recording", "saved", path_});
        } else {
            unlink(tmp.c_str());
            fprintf(stderr, "[compositor] recording: nothing written (%s)\n", path_.c_str());
            tellShell({"recording", "failed"});
        }
        delete this;
    }
    bool next(Frame& f) {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait(l, [&] { return !q_.empty() || done_; });
        if (q_.empty()) return false;
        f = std::move(q_.front());
        q_.pop_front();
        return true;
    }
#ifdef VELOCITY_RECORD
    bool encode(const std::string& tmp) {
        Frame f;
        if (!next(f)) return false;
        const int w = f.w & ~1, h = f.h & ~1;
        if (w < 2 || h < 2) return false;
        const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
        if (!codec) codec = avcodec_find_encoder(AV_CODEC_ID_H264);
        if (!codec) {
            fprintf(stderr, "[compositor] recording: libavcodec has no H.264 encoder\n");
            while (next(f)) {}
            return false;
        }
        AVCodecContext* c = avcodec_alloc_context3(codec);
        c->width = w;
        c->height = h;
        c->time_base = {1, 1000000};
        c->framerate = {kFps, 1};
        c->pix_fmt = AV_PIX_FMT_YUV420P;
        c->gop_size = kFps * 2;
        c->max_b_frames = 0;
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        c->color_range = AVCOL_RANGE_MPEG;
        c->colorspace = AVCOL_SPC_BT709;
        c->color_primaries = AVCOL_PRI_BT709;
        c->color_trc = AVCOL_TRC_BT709;
        c->thread_count = 0;
        av_opt_set(c->priv_data, "preset", "veryfast", 0);
        av_opt_set(c->priv_data, "crf", "21", 0);
        Mp4 mp4;
        AVFrame* yuv = av_frame_alloc();
        AVPacket* pkt = av_packet_alloc();
        bool ok = avcodec_open2(c, codec, nullptr) == 0 && mp4.open(tmp);
        if (ok) {
            mp4.headers(c->extradata, c->extradata_size);
            yuv->format = AV_PIX_FMT_YUV420P;
            yuv->width = w;
            yuv->height = h;
            ok = av_frame_get_buffer(yuv, 0) == 0;
        }
        auto drain = [&] {
            while (avcodec_receive_packet(c, pkt) == 0) {
                mp4.sample(pkt->data, pkt->size, pkt->pts, pkt->flags & AV_PKT_FLAG_KEY);
                av_packet_unref(pkt);
            }
        };
        int64_t last = -1;
        int frames = 0;
        do {
            if (!ok) continue;   // (the frames still come off the queue)
            if (f.w < w || f.h < h || f.us <= last) continue;   // (a screen made smaller mid-way)
            if (av_frame_make_writable(yuv) < 0) continue;
            toYuv420(f, yuv);
            yuv->pts = last = f.us;
            if (avcodec_send_frame(c, yuv) == 0) frames++;
            drain();
        } while (next(f));
        if (ok) {
            avcodec_send_frame(c, nullptr);
            drain();
        }
        ok = mp4.close(w, h) && ok && frames > 0;
        av_packet_free(&pkt);
        av_frame_free(&yuv);
        avcodec_free_context(&c);
        fprintf(stderr, "[compositor] recording: %d frames, %dx%d, %s\n", frames, w, h, codec->name);
        return ok;
    }
#else
    bool encode(const std::string&) {
        Frame f;
        while (next(f)) {}
        fprintf(stderr, "[compositor] recording: built without libavcodec\n");
        return false;
    }
#endif

    std::string path_;
    std::thread th_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Frame> q_;
    bool done_ = false;
};

} // namespace

// ================================================================== the recording
struct Recording {
    wlr_box box{};                  // layout coordinates
    float scale = 1;
    int bw = 0, bh = 0;             // its pixels
    int64_t t0 = 0, lastUs = 0;
    int frames = 0, skipped = 0;
    wlr_scene_tree* tree = nullptr;     // the portion's outline (never in the video)
    wl_event_source* timer = nullptr;
    wlr_buffer* buf = nullptr;
    Encoder* enc = nullptr;
    // the pointer as an xcursor image, kept while its name stays the same
    std::string curKey;
    wlr_texture* curTex = nullptr;
    double curW = 0, curH = 0, curHx = 0, curHy = 0;   // layout pixels
};

static void dropCursor(Recording* r) {
    if (r->curTex) wlr_texture_destroy(r->curTex);
    r->curTex = nullptr;
    r->curKey.clear();
}

// the pointer, drawn over the frame: a client's cursor surface or a named xcursor
static void drawPointer(Server* s, Recording* r, wlr_render_pass* pass, float kx, float ky) {
    if (s->cursorHidden) return;
    wlr_texture* tex = nullptr;
    double w = 0, h = 0, hx = 0, hy = 0;
    if (s->cursorSurf) {
        tex = wlr_surface_get_texture(s->cursorSurf);
        if (!tex) return;
        w = s->cursorSurf->current.width;
        h = s->cursorSurf->current.height;
        hx = s->cursorHotX;
        hy = s->cursorHotY;
    } else {
        int k = std::max(1, (int)std::ceil(r->scale));
        std::string key = (s->cursorXName.empty() ? "default" : s->cursorXName) + "@" + std::to_string(k);
        if (key != r->curKey) {
            dropCursor(r);
            r->curKey = key;
            wlr_xcursor_manager_load(s->xcursor, k);
            wlr_xcursor* xc = wlr_xcursor_manager_get_xcursor(s->xcursor,
                                                              s->cursorXName.empty() ? "default"
                                                              : s->cursorXName.c_str(), k);
            if (!xc) xc = wlr_xcursor_manager_get_xcursor(s->xcursor, "default", k);
            if (xc && xc->image_count > 0) {
                wlr_xcursor_image* img = xc->images[0];
                r->curTex = wlr_texture_from_pixels(s->renderer, DRM_FORMAT_ARGB8888, img->width * 4, img->width,
                                                    img->height, img->buffer);
                r->curW = (double)img->width / k;
                r->curH = (double)img->height / k;
                r->curHx = (double)img->hotspot_x / k;
                r->curHy = (double)img->hotspot_y / k;
            }
        }
        tex = r->curTex;
        w = r->curW, h = r->curH, hx = r->curHx, hy = r->curHy;
    }
    if (!tex || w <= 0 || h <= 0) return;
    double x = s->cursor->x - hx - r->box.x, y = s->cursor->y - hy - r->box.y;
    if (x + w < 0 || y + h < 0 || x > r->box.width || y > r->box.height) return;
    wlr_render_texture_options o{};
    o.texture = tex;
    o.dst_box = {(int)std::lround(x * kx), (int)std::lround(y * ky), (int)std::lround(w * kx),
                 (int)std::lround(h * ky)};
    o.filter_mode = WLR_SCALE_FILTER_BILINEAR;
    wlr_render_pass_add_texture(pass, &o);
}

static bool grabFrame(Server* s, Recording* r, Frame& f) {
    std::vector<SceneItem> items;
    wlr_scene_node_raise_to_top(&r->tree->node);   // our outline is never in it (nor is what's above it)
    sceneWalk(&s->scene->tree.node, 0, 0, &r->tree->node, items);
    wlr_render_pass* pass = wlr_renderer_begin_buffer_pass(s->renderer, r->buf, nullptr);
    if (!pass) return false;
    wlr_render_rect_options clear{};
    clear.box = {0, 0, r->bw, r->bh};
    clear.color = {0, 0, 0, 1};
    clear.blend_mode = WLR_RENDER_BLEND_MODE_NONE;
    wlr_render_pass_add_rect(pass, &clear);
    float kx = (float)r->bw / r->box.width, ky = (float)r->bh / r->box.height;
    sceneRender(s, pass, items, r->box.x, r->box.y, kx, ky);
    drawPointer(s, r, pass, kx, ky);
    wlr_render_pass_submit(pass);
    dropTempTextures(s);
    wlr_texture* tex = wlr_texture_from_buffer(s->renderer, r->buf);
    if (!tex) return false;
    f.w = r->bw;
    f.h = r->bh;
    f.px.resize((size_t)f.w * f.h);
    wlr_texture_read_pixels_options ro{};
    ro.data = f.px.data();
    ro.format = DRM_FORMAT_ARGB8888;
    ro.stride = (uint32_t)f.w * 4;
    bool ok = wlr_texture_read_pixels(tex, &ro);
    wlr_texture_destroy(tex);
    return ok;
}

static int recordTick(void* data) {
    auto* s = static_cast<Server*>(data);
    Recording* r = s->rec;
    if (!r) return 0;
    int64_t t = nowUs() - r->t0;
    const int64_t period = 1000000 / kFps;
    if (r->frames + r->skipped > 0 && t - r->lastUs < period * 3 / 4) {   // (woken early: wait for the grid)
        wl_event_source_timer_update(r->timer, (int)((r->lastUs + period - t + 999) / 1000));
        return 0;
    }
    r->lastUs = t;
    Frame f;
    f.us = t;
    if (grabFrame(s, r, f)) {
        if (r->enc->push(std::move(f))) r->frames++;
        else r->skipped++;
    }
    // the next frame on the 1/30 s grid (a timer that fires a little early is caught above)
    int64_t next = (t / period + 1) * period;
    wl_event_source_timer_update(r->timer, std::max(1, (int)((next - (nowUs() - r->t0) + 999) / 1000)));
    return 0;
}

void Server::recordStart(const wlr_box& box, float scale) {
    if (rec) return;
    wlr_box L{};
    wlr_output_layout_get_box(layout, nullptr, &L);
    wlr_box c;
    if (!wlr_box_intersection(&c, &box, &L) || c.width < 16 || c.height < 16) return;
    const wlr_drm_format* fmt = argbFormat(this);
    int bw = std::min(7680, (int)std::lround(c.width * scale)) & ~1,
        bh = std::min(4320, (int)std::lround(c.height * scale)) & ~1;
    wlr_buffer* buf = fmt ? wlr_allocator_create_buffer(allocator, bw, bh, fmt) : nullptr;
    if (!buf) {
        fprintf(stderr, "[compositor] recording: no buffer for %dx%d\n", bw, bh);
        tellShell({"recording", "failed"});
        return;
    }
    i18n::reload();
    time_t now = time(nullptr);
    tm lt{};
    localtime_r(&now, &lt);
    std::string dir = videosDir();
    mkdir(dir.c_str(), 0755);
    std::string path = dir + "/" + i18n::strftime(tr("Screen Recording %Y-%m-%d at %H.%M.%S"), lt) + ".mp4";

    auto* r = new Recording;
    rec = r;
    r->box = c;
    r->scale = scale;
    r->bw = bw;
    r->bh = bh;
    r->buf = buf;
    r->tree = wlr_scene_tree_create(&scene->tree);
    // a portion: a thin outline just outside it, so you see what is recorded
    wlr_box full = outputAt(c.x + c.width / 2.0, c.y + c.height / 2.0)
        ? outputAt(c.x + c.width / 2.0, c.y + c.height / 2.0)->full : L;
    if (c.x > full.x || c.y > full.y || c.width < full.width || c.height < full.height) {
        const float edge[4] = {1, 1, 1, 0.75f};
        wlr_box e[4] = {{c.x - 1, c.y - 1, c.width + 2, 1}, {c.x - 1, c.y + c.height, c.width + 2, 1},
                        {c.x - 1, c.y, 1, c.height}, {c.x + c.width, c.y, 1, c.height}};
        for (const wlr_box& b : e) {
            wlr_scene_rect* rr = wlr_scene_rect_create(r->tree, b.width, b.height, edge);
            wlr_scene_node_set_position(&rr->node, b.x, b.y);
        }
    }
    r->enc = new Encoder;
    r->enc->start(path);
    r->t0 = nowUs();
    r->timer = wl_event_loop_add_timer(loop, recordTick, this);
    wl_event_source_timer_update(r->timer, 1);
    fprintf(stderr, "[compositor] recording %dx%d+%d+%d at %.2fx (%dx%d) to %s\n", c.width, c.height, c.x, c.y, scale,
            bw, bh, path.c_str());
    tellShell({"recording", "start"});
}

void Server::recordStop() {
    Recording* r = rec;
    if (!r) return;
    rec = nullptr;
    wl_event_source_remove(r->timer);
    wlr_scene_node_destroy(&r->tree->node);
    dropCursor(r);
    wlr_buffer_drop(r->buf);
    fprintf(stderr, "[compositor] recording stopped: %d frames, %d skipped, %.1f s\n", r->frames, r->skipped,
            (nowUs() - r->t0) / 1e6);
    r->enc->finish();   // the file is finished on its thread, then the shell is told
    delete r;
    for (Output* o : outputs) wlr_output_schedule_frame(o->out);
}

// the control fifo: "record screen" / "record area X Y W H" / "record stop" / "record toggle"
void Server::recordLine(const char* line) {
    while (*line == ' ') line++;
    if (!strcmp(line, "stop")) return recordStop();
    if (!strcmp(line, "toggle") && rec) return recordStop();
    if (rec) return;
    int x, y, w, h;
    if (!strncmp(line, "area ", 5) && sscanf(line + 5, "%d %d %d %d", &x, &y, &w, &h) == 4) {
        Output* o = outputAt(x + w / 2.0, y + h / 2.0);
        recordStart({x, y, w, h}, o ? o->out->scale : maxScale());
        return;
    }
    // "screen" / "toggle": the screen under the pointer
    if (Output* o = outputAt(cursor->x, cursor->y)) recordStart(o->full, o->out->scale);
}

void Server::recordScreensChanged() {
    if (!rec) return;
    wlr_box L{};
    wlr_output_layout_get_box(layout, nullptr, &L);
    wlr_box c;
    if (!wlr_box_intersection(&c, &rec->box, &L) || c.width != rec->box.width || c.height != rec->box.height)
        recordStop();
}

} // namespace sc
