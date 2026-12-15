// velocity-screenshot: saves the screen as a PNG on wlroots compositors (labwc,
// sway...) through wlr-screencopy.
//
//   velocity-screenshot              ~/Pictures/Screenshots/Screenshot <date> at <time>.png
//   velocity-screenshot FILE.png
//   velocity-screenshot --each PREFIX   one picture per screen: PREFIX<output name>.png ("eDP-1")
// Prints the file written. Several outputs: side by side in one picture.
#include "wlr-screencopy-unstable-v1-client-protocol.h"

#include "sphere/i18n.h"

#include <png.h>
#include <wayland-client.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace {

struct Shot {
    wl_output* output = nullptr;
    std::string name;   // "eDP-1" (wl_output 4)
    int transform = 0;  // the screen's turn (Displays: rotate-180...): its buffer is drawn turned
    // the picture as you see the screen
    uint32_t uw() const { return transform & 1 ? h : w; }
    uint32_t uh() const { return transform & 1 ? w : h; }
    zwlr_screencopy_frame_v1* frame = nullptr;
    uint32_t format = 0, w = 0, h = 0, stride = 0;
    bool yInvert = false, ready = false, failed = false, bufferDone = false;
    void* data = nullptr;
    size_t size = 0;
    wl_buffer* buffer = nullptr;
};

wl_shm* gShm = nullptr;
zwlr_screencopy_manager_v1* gMgr = nullptr;
std::vector<Shot> gShots;

// wl_output: only its name matters here
void o_geometry(void*, wl_output* o, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t t) {
    for (auto& s : gShots)
        if (s.output == o) s.transform = t;
}
void o_mode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {}
void o_done(void*, wl_output*) {}
void o_scale(void*, wl_output*, int32_t) {}
void o_name(void* d, wl_output* o, const char* name) {
    for (auto& s : gShots)
        if (s.output == o) s.name = name ? name : "";
    (void)d;
}
void o_description(void*, wl_output*, const char*) {}
const wl_output_listener kOutput = {o_geometry, o_mode, o_done, o_scale, o_name, o_description};

void reg_global(void*, wl_registry* r, uint32_t name, const char* iface, uint32_t ver) {
    if (!strcmp(iface, wl_shm_interface.name)) gShm = (wl_shm*)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name))
        gMgr = (zwlr_screencopy_manager_v1*)wl_registry_bind(r, name, &zwlr_screencopy_manager_v1_interface,
                                                             std::min(ver, 3u));
    else if (!strcmp(iface, wl_output_interface.name)) {
        Shot s;
        s.output = (wl_output*)wl_registry_bind(r, name, &wl_output_interface, std::min(ver, 4u));
        wl_output_add_listener(s.output, &kOutput, nullptr);   // (name: version 4)
        gShots.push_back(s);
    }
}
void reg_remove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kReg = {reg_global, reg_remove};

void f_buffer(void* d, zwlr_screencopy_frame_v1*, uint32_t format, uint32_t w, uint32_t h, uint32_t stride) {
    Shot* s = static_cast<Shot*>(d);
    if (s->w) return;   // the first (shm) offer
    s->format = format, s->w = w, s->h = h, s->stride = stride;
}
void f_flags(void* d, zwlr_screencopy_frame_v1*, uint32_t flags) {
    static_cast<Shot*>(d)->yInvert = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
}
void f_ready(void* d, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t) { static_cast<Shot*>(d)->ready = true; }
void f_failed(void* d, zwlr_screencopy_frame_v1*) { static_cast<Shot*>(d)->failed = true; }
void f_damage(void*, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t, uint32_t) {}
void f_dmabuf(void*, zwlr_screencopy_frame_v1*, uint32_t, uint32_t, uint32_t) {}
void f_done(void* d, zwlr_screencopy_frame_v1*) { static_cast<Shot*>(d)->bufferDone = true; }
const zwlr_screencopy_frame_v1_listener kFrame = {f_buffer, f_flags, f_ready, f_failed, f_damage, f_dmabuf, f_done};

bool makeBuffer(Shot& s) {
    s.size = (size_t)s.stride * s.h;
    int fd = memfd_create("velocity-screenshot", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, (off_t)s.size) < 0) { close(fd); return false; }
    s.data = mmap(nullptr, s.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (s.data == MAP_FAILED) { close(fd); s.data = nullptr; return false; }
    wl_shm_pool* pool = wl_shm_create_pool(gShm, fd, (int32_t)s.size);
    s.buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)s.w, (int32_t)s.h, (int32_t)s.stride, s.format);
    wl_shm_pool_destroy(pool);
    close(fd);
    return true;
}

// one pixel of the picture as you see the screen (x, y in uw() x uh()), as RGBA
inline void pixel(const Shot& s, uint32_t ux, uint32_t uy, unsigned char* out) {
    // where it is in the buffer, drawn turned by the screen's transform (wl_output_transform)
    const uint32_t W = s.w, H = s.h;
    uint32_t x = ux, y = uy;
    switch (s.transform) {
    case WL_OUTPUT_TRANSFORM_90: x = uy, y = H - 1 - ux; break;
    case WL_OUTPUT_TRANSFORM_180: x = W - 1 - ux, y = H - 1 - uy; break;
    case WL_OUTPUT_TRANSFORM_270: x = W - 1 - uy, y = ux; break;
    case WL_OUTPUT_TRANSFORM_FLIPPED: x = W - 1 - ux; break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_90: x = W - 1 - uy, y = H - 1 - ux; break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_180: y = H - 1 - uy; break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_270: x = uy, y = ux; break;
    default: break;
    }
    uint32_t row = s.yInvert ? s.h - 1 - y : y;
    // 24-bit buffers: some GL drivers (NVIDIA) read back fastest as RGB, and wlroots offers that
    bool packed = s.format == WL_SHM_FORMAT_RGB888 || s.format == WL_SHM_FORMAT_BGR888;
    const unsigned char* p = (const unsigned char*)s.data + (size_t)row * s.stride + x * (packed ? 3 : 4);
    switch (s.format) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:   // little-endian B G R A
    case WL_SHM_FORMAT_RGB888:     // little-endian B G R
        out[0] = p[2], out[1] = p[1], out[2] = p[0];
        break;
    default:                       // ABGR / XBGR: R G B A
        out[0] = p[0], out[1] = p[1], out[2] = p[2];
        break;
    }
    out[3] = 255;
}

// W and H are never changed after setjmp, so longjmp can't leave them stale
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclobbered"
bool writePng(const std::string& path, const std::vector<Shot>& shots) {
    const uint32_t W = [&] { uint32_t w = 0; for (auto& s : shots) w += s.uw(); return w; }();
    const uint32_t H = [&] { uint32_t h = 0; for (auto& s : shots) h = std::max(h, s.uh()); return h; }();
    FILE* f = fopen((path + ".part").c_str(), "wb");
    if (!f) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png_create_info_struct(png);
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(f);
        return false;
    }
    png_init_io(png, f);
    png_set_compression_level(png, 3);
    png_set_IHDR(png, info, W, H, 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    std::vector<unsigned char> row(W * 4);
    for (uint32_t y = 0; y < H; y++) {
        std::fill(row.begin(), row.end(), 0);
        uint32_t x0 = 0;
        for (auto& s : shots) {
            if (y < s.uh())
                for (uint32_t x = 0; x < s.uw(); x++) pixel(s, x, y, &row[(x0 + x) * 4]);
            x0 += s.uw();
        }
        png_write_row(png, row.data());
    }
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    fclose(f);
    return rename((path + ".part").c_str(), path.c_str()) == 0;
}
#pragma GCC diagnostic pop

std::string defaultPath() {
    std::string dir;
    if (FILE* p = popen("xdg-user-dir PICTURES 2>/dev/null", "r")) {
        char b[4096] = {};
        if (fgets(b, sizeof b, p)) dir = b;
        pclose(p);
        while (!dir.empty() && (dir.back() == '\n' || dir.back() == '/')) dir.pop_back();
    }
    if (dir.empty()) dir = std::string(getenv("HOME") ? getenv("HOME") : ".") + "/Pictures";
    dir += "/Screenshots";
    mkdir(dir.substr(0, dir.rfind('/')).c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    time_t t = time(nullptr);
    tm lt{};
    localtime_r(&t, &lt);
    // as the compositor names them (src/compositor/screenshot.cpp), in the user's language
    return dir + "/" + i18n::strftime(tr("Screenshot %Y-%m-%d at %H.%M.%S"), lt) + ".png";
}

// The shell flashes the screen and shows a notification that opens the picture
// (and the shutter sound plays, when the desktop has one).
void tellShell(const std::string& path) {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) return;
    exe[n] = 0;
    std::string dir(exe);
    dir = dir.substr(0, dir.rfind('/'));
    std::string shell = dir + "/velocity-shell";
    if (access(shell.c_str(), X_OK) != 0) shell = "velocity-shell";
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
            execlp(shell.c_str(), shell.c_str(), "--send", "screenshot", path.c_str(), (char*)nullptr);
            _exit(127);
        }
        if (fork() == 0) {
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
            execlp("canberra-gtk-play", "canberra-gtk-play", "-i", "screen-capture", (char*)nullptr);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0) waitpid(pid, nullptr, 0);
}

} // namespace

int main(int argc, char** argv) {
    std::string each = argc > 2 && !strcmp(argv[1], "--each") ? argv[2] : "";
    std::string path = !each.empty() ? "" : argc > 1 ? argv[1] : defaultPath();
    wl_display* dpy = wl_display_connect(nullptr);
    if (!dpy) { fprintf(stderr, "velocity-screenshot: no Wayland display\n"); return 1; }
    wl_registry* reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &kReg, nullptr);
    wl_display_roundtrip(dpy);
    wl_display_roundtrip(dpy);   // the outputs' names
    if (!gMgr || !gShm || gShots.empty()) {
        fprintf(stderr, "velocity-screenshot: the compositor has no wlr-screencopy\n");
        return 1;
    }
    for (auto& s : gShots) {
        s.frame = zwlr_screencopy_manager_v1_capture_output(gMgr, 0, s.output);
        zwlr_screencopy_frame_v1_add_listener(s.frame, &kFrame, &s);
    }
    // version 3 ends the buffer offers with buffer_done; older ones send only "buffer"
    bool v3 = zwlr_screencopy_manager_v1_get_version(gMgr) >= 3;
    for (auto& s : gShots)
        while (!s.failed && (v3 ? !s.bufferDone : !s.w) && wl_display_dispatch(dpy) >= 0) {}
    for (auto& s : gShots) {
        if (s.failed || !s.w || !makeBuffer(s)) { fprintf(stderr, "velocity-screenshot: capture failed\n"); return 1; }
        zwlr_screencopy_frame_v1_copy(s.frame, s.buffer);
    }
    for (auto& s : gShots)
        while (!s.ready && !s.failed && wl_display_dispatch(dpy) >= 0) {}
    for (auto& s : gShots)
        if (s.failed) { fprintf(stderr, "velocity-screenshot: capture failed\n"); return 1; }
    if (!each.empty()) {
        for (size_t i = 0; i < gShots.size(); i++) {
            std::string p = each + (gShots[i].name.empty() ? std::to_string(i) : gShots[i].name) + ".png";
            if (!writePng(p, {gShots[i]})) {
                fprintf(stderr, "velocity-screenshot: cannot write %s\n", p.c_str());
                return 1;
            }
            printf("%s\n", p.c_str());
        }
        return 0;
    }
    if (!writePng(path, gShots)) { fprintf(stderr, "velocity-screenshot: cannot write %s\n", path.c_str()); return 1; }
    printf("%s\n", path.c_str());
    if (argc <= 1) tellShell(path);   // a file named on the command line (scripts, tests): quietly
    return 0;
}
