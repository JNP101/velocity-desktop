#include "capture.h"

#include "sphere/i18n.h"

#include <gio/gio.h>
#include <linux/videodev2.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cam {

namespace {

const char* testSetting() {
    const char* v = getenv("VELOCITY_CAMERA_TEST");
    return v && *v && strcmp(v, "0") != 0 ? v : nullptr;
}

// ioctl that survives signals (the V4L2 docs ask for this)
int xioctl(int fd, unsigned long req, void* arg) {
    int r;
    do r = ioctl(fd, req, arg);
    while (r < 0 && errno == EINTR);
    return r;
}

std::string sysfs(const std::string& node, const char* file) {
    std::ifstream f("/sys/class/video4linux/" + node + "/" + file);
    std::string s;
    std::getline(f, s);
    return s;
}

State stateFor(int err) {
    switch (err) {
    case EBUSY: return State::Busy;
    case EACCES: case EPERM: return State::NoAccess;
    case ENODEV: case ENOENT: case ENXIO: return State::Unplugged;
    default: return State::Failed;
    }
}

// System Settings ▸ Privacy & Security ▸ Camera lists xdg-desktop-portal's permission store (table
// "devices", id "camera"). Only sandboxed apps go through the portal, but if the store has an entry for
// us that says no, the user asked for this app not to see the camera: honour it. No entry = allowed
// (a host app, as every other program that opens /dev/video*). Called on the capture thread.
bool privacyDenied() {
    static GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return false;
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_sync(
        bus, "org.freedesktop.impl.portal.PermissionStore", "/org/freedesktop/impl/portal/PermissionStore",
        "org.freedesktop.impl.portal.PermissionStore", "Lookup", g_variant_new("(ss)", "devices", "camera"),
        G_VARIANT_TYPE("(a{sas}v)"), G_DBUS_CALL_FLAGS_NONE, 500, nullptr, &e);
    if (!r) {   // no store, or nobody was ever asked: nothing to honour
        if (e) g_error_free(e);
        return false;
    }
    bool denied = false;
    GVariant* perms = g_variant_get_child_value(r, 0);
    GVariant* mine = g_variant_lookup_value(perms, "org.velocityos.camera", G_VARIANT_TYPE("as"));
    if (mine) {
        gsize n = 0;
        const gchar** v = g_variant_get_strv(mine, &n);
        denied = n > 0 && strcmp(v[0], "no") == 0;
        g_free(v);
        g_variant_unref(mine);
    }
    g_variant_unref(perms);
    g_variant_unref(r);
    return denied;
}

// ------------------------------------------------------------ format choice
struct Mode {
    int w = 0, h = 0;
    double fps = 0;
};

double bestFps(int fd, uint32_t fourcc, int w, int h) {
    v4l2_frmivalenum iv{};
    iv.pixel_format = fourcc;
    iv.width = (uint32_t)w;
    iv.height = (uint32_t)h;
    double best = 0;
    for (iv.index = 0; xioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &iv) == 0; iv.index++) {
        // discrete: each interval; stepwise / continuous: the first answer holds the shortest one
        const v4l2_fract& f = iv.type == V4L2_FRMIVAL_TYPE_DISCRETE ? iv.discrete : iv.stepwise.min;
        if (f.numerator) best = std::max(best, (double)f.denominator / f.numerator);
        if (iv.type != V4L2_FRMIVAL_TYPE_DISCRETE) break;
    }
    return best > 0 ? best : 30;   // drivers that don't say: assume the usual
}

// The YUYV size to ask for: about 720p. YUYV is uncompressed, so over USB 2 a camera often manages
// 1280×720 only at 5-10 fps; then a smaller size that moves smoothly is the better preview. So: the
// largest size up to 1280×720 that gives at least 15 fps; failing that, the fastest one.
bool chooseMode(int fd, Mode& out) {
    bool yuyv = false;
    v4l2_fmtdesc fd_{};
    fd_.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (fd_.index = 0; xioctl(fd, VIDIOC_ENUM_FMT, &fd_) == 0; fd_.index++)
        if (fd_.pixelformat == V4L2_PIX_FMT_YUYV) yuyv = true;
    if (!yuyv) return false;

    std::vector<Mode> modes;
    v4l2_frmsizeenum fs{};
    fs.pixel_format = V4L2_PIX_FMT_YUYV;
    for (fs.index = 0; xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) == 0; fs.index++) {
        if (fs.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
            // any size in a range: ask for 720p and let S_FMT round it to what the camera can do
            int w = std::clamp(1280, (int)fs.stepwise.min_width, (int)fs.stepwise.max_width);
            int h = std::clamp(720, (int)fs.stepwise.min_height, (int)fs.stepwise.max_height);
            modes.push_back({w, h, bestFps(fd, fs.pixel_format, w, h)});
            break;
        }
        int w = (int)fs.discrete.width, h = (int)fs.discrete.height;
        modes.push_back({w, h, bestFps(fd, fs.pixel_format, w, h)});
    }
    if (modes.empty()) {   // the driver doesn't enumerate: S_FMT will adjust
        out = {1280, 720, 30};
        return true;
    }
    const long cap = 1280L * 720;
    const Mode* best = nullptr;
    for (const Mode& m : modes) {
        long a = (long)m.w * m.h;
        if (a > cap || m.fps < 15) continue;
        if (!best || a > (long)best->w * best->h || (a == (long)best->w * best->h && m.fps > best->fps)) best = &m;
    }
    if (!best)
        for (const Mode& m : modes)   // all too slow or too big: the fastest, then the smallest
            if (!best || m.fps > best->fps || (m.fps == best->fps && (long)m.w * m.h < (long)best->w * best->h))
                best = &m;
    out = *best;
    return true;
}

// Owns an open, mmap'd, streaming device; undoes it all when it goes out of scope.
struct Stream {
    int fd = -1;
    struct Buf { void* p = MAP_FAILED; size_t len = 0; };
    std::vector<Buf> bufs;
    bool on = false;
    ~Stream() {
        if (on) {
            int t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            xioctl(fd, VIDIOC_STREAMOFF, &t);
        }
        for (auto& b : bufs)
            if (b.p != MAP_FAILED) munmap(b.p, b.len);
        if (fd >= 0) {
            // give the buffers back to the driver before closing (some want it explicitly)
            v4l2_requestbuffers rb{};
            rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            rb.memory = V4L2_MEMORY_MMAP;
            rb.count = 0;
            if (!bufs.empty()) xioctl(fd, VIDIOC_REQBUFS, &rb);
            close(fd);
        }
    }
};

// ------------------------------------------------------------ test picture
// 5×7 glyphs for the test camera's clock: one byte per row, the low 5 bits, leftmost pixel = bit 4
const uint8_t kGlyphs[][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},   // 0
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},   // 1
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},   // 2
    {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},   // 3
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},   // 4
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},   // 5
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},   // 6
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},   // 7
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},   // 8
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},   // 9
    {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00},   // :
};

struct Rgb { int r, g, b; };

// The synthetic picture at time t (seconds): a slowly turning two-colour gradient, a ball going round,
// an "L" in the top-left corner (so mirroring shows) and the time of day, drawn into RGB rows.
class TestPicture {
public:
    TestPicture(int w, int h) : w_(w), h_(h), rgb_((size_t)w * h * 3) {}

    const uint8_t* paint(double t) {
        auto hue = [](double a) {   // a colour wheel, soft (no pure primaries)
            return Rgb{(int)(150 + 90 * std::cos(a)), (int)(150 + 90 * std::cos(a - 2.094)),
                       (int)(150 + 90 * std::cos(a + 2.094))};
        };
        Rgb a = hue(t * 0.35), b = hue(t * 0.35 + 2.4);
        // the gradient runs from the top-left to the bottom-right: k = 0..1024
        for (int y = 0; y < h_; y++) {
            uint8_t* row = &rgb_[(size_t)y * w_ * 3];
            int ky = y * 400 / h_;
            for (int x = 0; x < w_; x++) {
                int k = x * 624 / w_ + ky;
                row[x * 3 + 0] = (uint8_t)(a.r + (b.r - a.r) * k / 1024);
                row[x * 3 + 1] = (uint8_t)(a.g + (b.g - a.g) * k / 1024);
                row[x * 3 + 2] = (uint8_t)(a.b + (b.b - a.b) * k / 1024);
            }
        }
        // the ball: a Lissajous path, so it never repeats too soon
        double cx = w_ * (0.5 + 0.33 * std::sin(t * 0.9)), cy = h_ * (0.45 + 0.25 * std::sin(t * 1.3 + 0.6));
        disc(cx, cy, h_ * 0.13, {255, 248, 235});
        disc(cx - h_ * 0.035, cy - h_ * 0.035, h_ * 0.04, {255, 255, 255});
        // orientation marker
        int u = h_ / 60;
        box(u * 3, u * 3, u * 2, u * 9, {30, 30, 40});
        box(u * 3, u * 10, u * 6, u * 2, {30, 30, 40});
        // the clock
        time_t now = time(nullptr);
        tm lt{};
        localtime_r(&now, &lt);
        char s[16];
        snprintf(s, sizeof s, "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
        int scale = std::max(2, h_ / 72), textW = (int)strlen(s) * 6 * scale - scale;
        int tx = (w_ - textW) / 2, ty = h_ - 7 * scale - h_ / 12;
        box(tx - 2 * scale, ty - 2 * scale, textW + 4 * scale, 11 * scale, {20, 20, 28});
        for (size_t i = 0; s[i]; i++) {
            int g = s[i] == ':' ? 10 : s[i] - '0';
            for (int gy = 0; gy < 7; gy++)
                for (int gx = 0; gx < 5; gx++)
                    if (kGlyphs[g][gy] & (0x10 >> gx))
                        box(tx + ((int)i * 6 + gx) * scale, ty + gy * scale, scale, scale, {250, 250, 250});
        }
        return rgb_.data();
    }

private:
    void box(int x0, int y0, int w, int h, Rgb c) {
        for (int y = std::max(0, y0); y < std::min(h_, y0 + h); y++)
            for (int x = std::max(0, x0); x < std::min(w_, x0 + w); x++) set(x, y, c, 1);
    }
    void disc(double cx, double cy, double r, Rgb c) {
        for (int y = std::max(0, (int)(cy - r - 1)); y < std::min(h_, (int)(cy + r + 2)); y++)
            for (int x = std::max(0, (int)(cx - r - 1)); x < std::min(w_, (int)(cx + r + 2)); x++) {
                double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
                double cover = std::clamp(r - d + 0.5, 0.0, 1.0);   // a smooth edge
                if (cover > 0) set(x, y, c, cover);
            }
    }
    void set(int x, int y, Rgb c, double a) {
        uint8_t* p = &rgb_[((size_t)y * w_ + x) * 3];
        p[0] = (uint8_t)(p[0] + (c.r - p[0]) * a);
        p[1] = (uint8_t)(p[1] + (c.g - p[1]) * a);
        p[2] = (uint8_t)(p[2] + (c.b - p[2]) * a);
    }
    int w_, h_;
    std::vector<uint8_t> rgb_;
};

// RGB rows to YUYV, BT.601 limited range: what a UVC camera would send
void rgbToYuyv(const uint8_t* rgb, int w, int h, uint8_t* out) {
    for (int y = 0; y < h; y++) {
        const uint8_t* s = rgb + (size_t)y * w * 3;
        uint8_t* d = out + (size_t)y * w * 2;
        for (int x = 0; x < w; x += 2, s += 6, d += 4) {
            int r0 = s[0], g0 = s[1], b0 = s[2], r1 = s[3], g1 = s[4], b1 = s[5];
            int r = (r0 + r1) / 2, g = (g0 + g1) / 2, b = (b0 + b1) / 2;
            d[0] = (uint8_t)(((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16);
            d[1] = (uint8_t)(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            d[2] = (uint8_t)(((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16);
            d[3] = (uint8_t)(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
    }
}

uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

} // namespace

// ================================================================ devices
bool testMode() { return testSetting() != nullptr; }

std::vector<Device> listDevices() {
    std::vector<Device> out;
    if (testMode()) out.push_back({"test:", N_("Test Camera"), "test"});
    // /dev/video0, video1, ... in number order (readdir's order is arbitrary)
    std::vector<int> nums;
    if (DIR* d = opendir("/dev")) {
        while (dirent* e = readdir(d)) {
            int n;
            char tail;
            if (sscanf(e->d_name, "video%d%c", &n, &tail) == 1 && n >= 0) nums.push_back(n);
        }
        closedir(d);
    }
    std::sort(nums.begin(), nums.end());
    for (int n : nums) {
        std::string node = "video" + std::to_string(n), path = "/dev/" + node;
        int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            // Can't look inside (no permission yet: udev may still be setting it up, or the user isn't in
            // the "video" group). A UVC camera has a capture node and a metadata node; sysfs's index 0 is
            // the first of a device's nodes, the capture one. List that, so opening it can say why it fails.
            if ((errno == EACCES || errno == EPERM || errno == EBUSY) && sysfs(node, "index") == "0") {
                std::string name = sysfs(node, "name");
                out.push_back({path, name.empty() ? node : name, ""});
            }
            continue;
        }
        v4l2_capability cap{};
        if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            // the node's own capabilities (device_caps), not the whole device's
            uint32_t c = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
            if ((c & V4L2_CAP_VIDEO_CAPTURE) && (c & V4L2_CAP_STREAMING))
                out.push_back({path, std::string((const char*)cap.card,
                                                 strnlen((const char*)cap.card, sizeof cap.card)),
                               std::string((const char*)cap.bus_info,
                                           strnlen((const char*)cap.bus_info, sizeof cap.bus_info))});
        }
        close(fd);
    }
    return out;
}

std::string deviceSignature() {
    std::vector<std::string> nodes;
    if (DIR* d = opendir("/dev")) {
        while (dirent* e = readdir(d)) {
            if (strncmp(e->d_name, "video", 5) != 0) continue;
            struct stat st;
            if (stat(("/dev/" + std::string(e->d_name)).c_str(), &st) != 0) continue;
            char b[128];
            snprintf(b, sizeof b, "%s:%lx:%o:%u:%u;", e->d_name, (unsigned long)st.st_rdev, (unsigned)st.st_mode,
                     (unsigned)st.st_uid,
                     (unsigned)st.st_gid);
            nodes.push_back(b);
        }
        closedir(d);
    }
    std::sort(nodes.begin(), nodes.end());   // readdir's order doesn't matter, only the set
    std::string sig;
    for (auto& n : nodes) sig += n;
    return sig;
}

// ================================================================ capture
Capture::Capture() {
    wakeFd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    stopFd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
}

Capture::~Capture() {
    stop();
    close(wakeFd_);
    close(stopFd_);
}

void Capture::wake() {
    uint64_t v;
    while (read(wakeFd_, &v, sizeof v) > 0) {}
}

void Capture::start(const Device& d) {
    stop();
    uint64_t v;
    while (read(stopFd_, &v, sizeof v) > 0) {}
    stop_ = false;
    dev_ = d;
    setState(State::Opening);
    thread_ = std::thread(&Capture::run, this, d);
}

void Capture::stop() {
    if (!thread_.joinable()) return;
    stop_ = true;
    uint64_t one = 1;
    if (write(stopFd_, &one, sizeof one) < 0) {}
    thread_.join();
    std::lock_guard<std::mutex> l(m_);
    state_ = State::Off;
    fresh_ = false;
}

bool Capture::take(Frame& out) {
    std::lock_guard<std::mutex> l(m_);
    if (!fresh_) return false;
    std::swap(out, latest_);
    fresh_ = false;
    return true;
}

State Capture::state() const {
    std::lock_guard<std::mutex> l(m_);
    return state_;
}

std::string Capture::detail() const {
    std::lock_guard<std::mutex> l(m_);
    return detail_;
}

void Capture::setState(State s, const std::string& detail) {
    {
        std::lock_guard<std::mutex> l(m_);
        if (s == state_ && detail == detail_) return;
        state_ = s;
        detail_ = detail;
    }
    uint64_t one = 1;
    if (write(wakeFd_, &one, sizeof one) < 0) {}
}

void Capture::publish() {
    {
        std::lock_guard<std::mutex> l(m_);
        std::swap(work_, latest_);   // the UI's old buffer comes back as the next one to fill
        latest_.seq = ++seq_;
        fresh_ = true;
    }
    uint64_t one = 1;
    if (write(wakeFd_, &one, sizeof one) < 0) {}
}

bool Capture::sleepFor(int ms) {
    pollfd p{stopFd_, POLLIN, 0};
    poll(&p, 1, std::max(0, ms));
    return !stopping();
}

void Capture::run(Device d) {
    if (d.test()) runTest(d);
    else runV4l2(d);
}

// The V4L2 streaming I/O dance (https://docs.kernel.org/userspace-api/media/v4l/mmap.html):
// open, check it captures, choose and set a format, ask for buffers, mmap and queue them, STREAMON;
// then each time poll() says a buffer is full: DQBUF it, convert it, QBUF it back.
// Errors map to states the window explains; ENODEV at any point means the camera was unplugged.
void Capture::runV4l2(const Device& d) {
    if (privacyDenied()) {
        setState(State::PrivacyOff);
        return;
    }
    Stream s;
    auto fail = [&](const char* what) {
        int err = errno;
        State st = stateFor(err);
        fprintf(stderr, "[camera] %s: %s: %s\n", d.path.c_str(), what, strerror(err));
        setState(st, st == State::Failed ? std::string(what) + ": " + strerror(err) : "");
    };
    // non-blocking: DQBUF must never wait (we poll() first, and poll() also watches stopFd_)
    s.fd = open(d.path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (s.fd < 0) return fail("open");

    v4l2_capability cap{};
    if (xioctl(s.fd, VIDIOC_QUERYCAP, &cap) < 0) return fail("VIDIOC_QUERYCAP");
    uint32_t c = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    if (!(c & V4L2_CAP_VIDEO_CAPTURE) || !(c & V4L2_CAP_STREAMING)) {
        setState(State::Unsupported);
        return;
    }

    Mode mode;
    if (!chooseMode(s.fd, mode)) {
        setState(State::Unsupported);
        return;
    }
    v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = (uint32_t)mode.w;
    fmt.fmt.pix.height = (uint32_t)mode.h;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_ANY;
    // EBUSY here is the usual sign that another program is streaming from the camera
    if (xioctl(s.fd, VIDIOC_S_FMT, &fmt) < 0) return fail("VIDIOC_S_FMT");
    if (fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUYV) {   // the driver may answer with another format
        setState(State::Unsupported);
        return;
    }
    // the size the driver settled on (it rounds), and its line length (it may pad lines)
    int w = (int)fmt.fmt.pix.width & ~1, h = (int)fmt.fmt.pix.height;
    int stride = std::max((int)fmt.fmt.pix.bytesperline, w * 2);
    if (w <= 0 || h <= 0) {
        setState(State::Unsupported);
        return;
    }

    // ask for the frame rate (best effort: plenty of drivers ignore or lack S_PARM)
    v4l2_streamparm parm{};
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(s.fd, VIDIOC_G_PARM, &parm) == 0 && (parm.parm.capture.capability & V4L2_CAP_TIMEPERFRAME)) {
        parm.parm.capture.timeperframe = {1, (uint32_t)std::lround(std::min(mode.fps, 30.0))};
        xioctl(s.fd, VIDIOC_S_PARM, &parm);
    }

    // 4 buffers: one being filled, one with us, the rest queued so a slow frame doesn't drop the next
    v4l2_requestbuffers rb{};
    rb.count = 4;
    rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    rb.memory = V4L2_MEMORY_MMAP;
    if (xioctl(s.fd, VIDIOC_REQBUFS, &rb) < 0) return fail("VIDIOC_REQBUFS");
    if (rb.count < 2) {
        errno = ENOMEM;
        return fail("VIDIOC_REQBUFS");
    }
    s.bufs.resize(rb.count);
    for (uint32_t i = 0; i < rb.count; i++) {
        v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        if (xioctl(s.fd, VIDIOC_QUERYBUF, &b) < 0) return fail("VIDIOC_QUERYBUF");
        s.bufs[i].len = b.length;
        s.bufs[i].p = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, b.m.offset);
        if (s.bufs[i].p == MAP_FAILED) return fail("mmap");
        if (xioctl(s.fd, VIDIOC_QBUF, &b) < 0) return fail("VIDIOC_QBUF");
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(s.fd, VIDIOC_STREAMON, &type) < 0) return fail("VIDIOC_STREAMON");
    s.on = true;

    char desc[96];
    snprintf(desc, sizeof desc, "%dx%d YUYV, %.0f fps", w, h, mode.fps);
    fprintf(stderr, "[camera] %s (%s): %s\n", d.path.c_str(), d.name.c_str(), desc);

    pollfd p[2] = {{s.fd, POLLIN, 0}, {stopFd_, POLLIN, 0}};
    int quiet = 0;      // seconds without a picture
    int ioErrors = 0;   // EIO in a row
    while (!stopping()) {
        int n = poll(p, 2, 1000);
        if (n < 0) {
            if (errno == EINTR) continue;
            return fail("poll");
        }
        if (p[1].revents) break;   // stop()
        if (n == 0) {
            // UVC cameras take a second to start; one that stays silent is stuck (or its shutter is shut)
            if (++quiet >= 5) setState(State::Stalled);
            continue;
        }
        v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        if (xioctl(s.fd, VIDIOC_DQBUF, &b) < 0) {
            int err = errno;
            bool gone = access(d.path.c_str(), F_OK) != 0;   // the node goes with the USB cable
            if (err == EAGAIN && !gone) {
                // POLLERR / POLLHUP without a buffer: wait a little rather than spin on poll()
                if (p[0].revents & (POLLERR | POLLHUP)) sleepFor(50);
                continue;
            }
            // EIO is "signal lost" for a moment (or a device on its way out): a few are tolerated
            if (err == EIO && !gone && ++ioErrors < 30) {
                sleepFor(30);
                continue;
            }
            errno = gone ? ENODEV : err;
            return fail("VIDIOC_DQBUF");
        }
        quiet = 0;
        ioErrors = 0;
        // drivers that leave bytesused at 0 mean the whole buffer
        uint32_t used = b.bytesused ? b.bytesused : b.length;
        // a buffer flagged bad (a USB hiccup) or short is skipped, not shown half-drawn
        if (!(b.flags & V4L2_BUF_FLAG_ERROR) && b.index < s.bufs.size() &&
            used >= (uint32_t)(stride * (h - 1) + w * 2)) {
            yuyvToFrame((const uint8_t*)s.bufs[b.index].p, w, h, stride, mirror_, work_);
            publish();
            setState(State::Streaming, desc);
        }
        if (xioctl(s.fd, VIDIOC_QBUF, &b) < 0) return fail("VIDIOC_QBUF");
    }
}

// The synthetic camera: 1280×720 YUYV at 30 fps through the same conversion and hand-over.
void Capture::runTest(const Device& d) {
    std::string mode = testSetting() ? testSetting() : "1";
    const char* unplug = getenv("VELOCITY_CAMERA_TEST_UNPLUG");
    double unplugAfter = unplug ? atof(unplug) : 0;
    if (!sleepFor(150)) return;   // as a real camera takes a moment
    if (mode == "busy") return setState(State::Busy);
    if (mode == "noaccess") return setState(State::NoAccess);
    if (mode == "privacy") return setState(State::PrivacyOff);

    const int w = 1280, h = 720;
    TestPicture pic(w, h);
    std::vector<uint8_t> yuyv((size_t)w * h * 2);
    using clock = std::chrono::steady_clock;
    auto t0 = clock::now();
    for (int frame = 0; !stopping(); frame++) {
        double t = std::chrono::duration<double>(clock::now() - t0).count();
        if (unplugAfter > 0 && t >= unplugAfter) {
            fprintf(stderr, "[camera] test camera: unplugged (VELOCITY_CAMERA_TEST_UNPLUG)\n");
            return setState(State::Unplugged);
        }
        rgbToYuyv(pic.paint(t), w, h, yuyv.data());
        yuyvToFrame(yuyv.data(), w, h, w * 2, mirror_, work_);
        publish();
        setState(State::Streaming, "1280x720 YUYV, 30 fps (test)");
        auto next = t0 + std::chrono::microseconds((long long)(frame + 1) * 33333);
        int ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(next - clock::now()).count();
        if (!sleepFor(ms)) break;
    }
    (void)d;
}

// ================================================================ conversion
void yuyvToFrame(const uint8_t* src, int w, int h, int stride, bool mirror, Frame& out) {
    out.w = w;
    out.h = h;
    out.px.resize((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
        const uint8_t* s = src + (size_t)y * stride;
        uint8_t* row = out.px.data() + (size_t)(h - 1 - y) * w * 4;   // bottom-up
        for (int x = 0; x < w; x += 2, s += 4) {
            // BT.601, limited range (16..235): integer form of R = 1.164(Y-16) + 1.596(V-128) ...
            int d = s[1] - 128, e = s[3] - 128;
            int cr = 409 * e + 128, cg = -100 * d - 208 * e + 128, cb = 516 * d + 128;
            for (int k = 0; k < 2; k++) {
                int c = 298 * (s[k * 2] - 16);
                int dx = mirror ? w - 1 - (x + k) : x + k;
                uint8_t* p = row + (size_t)dx * 4;
                p[0] = clamp8((c + cr) >> 8);
                p[1] = clamp8((c + cg) >> 8);
                p[2] = clamp8((c + cb) >> 8);
                p[3] = 255;
            }
        }
    }
}

} // namespace cam
