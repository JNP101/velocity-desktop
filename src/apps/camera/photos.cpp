#include "photos.h"

#include "sphere/i18n.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>
#include <png.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <sys/eventfd.h>
#include <unistd.h>
#include <utility>

namespace fs = std::filesystem;

namespace photos {

std::string folder() {
    std::string home = sysinfo::homeDir();
    // GLib reads $XDG_CONFIG_HOME/user-dirs.dirs as xdg-user-dir does, without starting a process
    const char* pics = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    std::string dir = pics && *pics ? pics : "";
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    // unset, or set to the home folder itself (xdg-user-dirs' way of turning a folder off)
    if (dir.empty() || dir == home) dir = home + "/Pictures";
    return dir + "/Camera";
}

std::vector<std::string> list() {
    std::vector<std::pair<fs::file_time_type, std::string>> found;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(folder(), ec)) {
        std::string ext = e.path().extension().string();
        for (auto& c : ext) c = (char)tolower((unsigned char)c);
        if (ext != ".png" && ext != ".jpg" && ext != ".jpeg") continue;
        if (!e.is_regular_file(ec)) continue;
        found.push_back({e.last_write_time(ec), e.path().string()});
    }
    std::sort(found.begin(), found.end(), [](auto& a, auto& b) {
        return a.first != b.first ? a.first > b.first : a.second > b.second;
    });
    std::vector<std::string> out;
    for (auto& f : found) out.push_back(f.second);
    return out;
}

std::string newPath(const std::vector<std::string>& pending) {
    time_t t = time(nullptr);
    tm lt{};
    localtime_r(&t, &lt);
    // named as velocity-screenshot names its pictures, in the user's language
    std::string base = folder() + "/" + i18n::strftime(tr("Photo %Y-%m-%d at %H.%M.%S"), lt);
    auto taken = [&](const std::string& p) {
        std::error_code ec;
        return fs::exists(p, ec) || std::find(pending.begin(), pending.end(), p) != pending.end();
    };
    std::string p = base + ".png";
    for (int n = 2; taken(p); n++) p = base + " " + std::to_string(n) + ".png";
    return p;
}

// `rows` stays the same from setjmp to longjmp, so -Wclobbered's worry doesn't apply
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wclobbered"
bool savePng(const cam::Frame& f, const std::string& path, std::string& error) {
    if (f.w <= 0 || f.h <= 0 || f.px.size() < (size_t)f.w * f.h * 4) {
        error = "no picture";
        return false;
    }
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::string part = path + ".part";
    FILE* out = fopen(part.c_str(), "wb");
    if (!out) {
        error = strerror(errno);
        return false;
    }
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    std::vector<uint8_t> row((size_t)f.w * 3);
    if (!png || !info || setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(out);
        unlink(part.c_str());
        error = "PNG encoder error";
        return false;
    }
    png_init_io(png, out);
    png_set_compression_level(png, 3);   // photos barely shrink further; saving stays quick
    png_set_IHDR(png, info, (png_uint_32)f.w, (png_uint_32)f.h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    for (int y = 0; y < f.h; y++) {
        // the frame is bottom-up (a GL texture's order): the PNG's first row is its last
        const uint8_t* s = f.px.data() + (size_t)(f.h - 1 - y) * f.w * 4;
        for (int x = 0; x < f.w; x++) {
            row[x * 3 + 0] = s[x * 4 + 0];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + 2];
        }
        png_write_row(png, row.data());
    }
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    bool ok = fflush(out) == 0 && fsync(fileno(out)) == 0;
    ok = fclose(out) == 0 && ok;
    if (!ok || rename(part.c_str(), path.c_str()) != 0) {
        error = strerror(errno);
        unlink(part.c_str());
        return false;
    }
    return true;
}
#pragma GCC diagnostic pop

bool trash(const std::string& path, std::string& error) {
    GFile* f = g_file_new_for_path(path.c_str());
    GError* e = nullptr;
    bool ok = g_file_trash(f, nullptr, &e);
    if (!ok) error = e ? e->message : "?";
    if (e) g_error_free(e);
    g_object_unref(f);
    return ok;
}

// ================================================================ saver
Saver::Saver() : fd_(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) { thread_ = std::thread(&Saver::run, this); }

Saver::~Saver() {
    {
        std::lock_guard<std::mutex> l(m_);
        quit_ = true;
    }
    cv_.notify_all();
    thread_.join();   // after the queue is empty: see run()
    close(fd_);
}

void Saver::save(cam::Frame f, std::string path) {
    {
        std::lock_guard<std::mutex> l(m_);
        queue_.emplace_back(std::move(f), std::move(path));
    }
    cv_.notify_one();
}

bool Saver::busy() {
    std::lock_guard<std::mutex> l(m_);
    return working_ || !queue_.empty();
}

std::vector<Saver::Done> Saver::done() {
    uint64_t v;
    while (read(fd_, &v, sizeof v) > 0) {}
    std::lock_guard<std::mutex> l(m_);
    return std::exchange(done_, {});
}

void Saver::run() {
    std::unique_lock<std::mutex> l(m_);
    for (;;) {
        cv_.wait(l, [&] { return quit_ || !queue_.empty(); });
        if (queue_.empty()) return;   // quitting, and nothing left to write
        auto job = std::move(queue_.front());
        queue_.pop_front();
        working_ = true;
        l.unlock();
        Done d;
        d.path = job.second;
        d.ok = savePng(job.first, d.path, d.error);
        if (!d.ok) fprintf(stderr, "[camera] can't save %s: %s\n", d.path.c_str(), d.error.c_str());
        l.lock();
        working_ = false;
        done_.push_back(std::move(d));
        uint64_t one = 1;
        if (write(fd_, &one, sizeof one) < 0) {}
    }
}

} // namespace photos
