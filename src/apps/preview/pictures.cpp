#include "pictures.h"
#include "sphere/i18n.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace preview {

namespace fs = std::filesystem;

// ------------------------------------------------------------------ files

static const std::set<std::string>& pictureTypes() {
    static const std::set<std::string> types = [] {
        std::set<std::string> t;
        GSList* list = gdk_pixbuf_get_formats();
        for (GSList* l = list; l; l = l->next) {
            auto* f = static_cast<GdkPixbufFormat*>(l->data);
            if (gdk_pixbuf_format_is_disabled(f)) continue;
            gchar** mimes = gdk_pixbuf_format_get_mime_types(f);
            for (gchar** m = mimes; m && *m; m++) t.insert(*m);
            g_strfreev(mimes);
        }
        g_slist_free(list);
        return t;
    }();
    return types;
}

bool isPicture(const std::string& path) {
    gboolean uncertain = FALSE;
    gchar* ct = g_content_type_guess(path.c_str(), nullptr, 0, &uncertain);
    bool yes = false;
    if (ct) {   // (GIO calls even .png "uncertain" from the name alone: the name is all we go by here)
        gchar* mime = g_content_type_get_mime_type(ct);
        const auto& t = pictureTypes();
        yes = mime && t.count(mime);
        // aliases ("image/jpg" for "image/jpeg"): ask GIO whether it is one of them
        for (auto it = t.begin(); !yes && it != t.end(); ++it) yes = g_content_type_is_a(ct, it->c_str());
        g_free(mime);
    }
    g_free(ct);
    return yes;
}

std::string baseName(const std::string& path) {
    size_t s = path.find_last_of('/');
    return s == std::string::npos ? path : path.substr(s + 1);
}

std::string parentOf(const std::string& path) {
    size_t s = path.find_last_of('/');
    if (s == std::string::npos) return ".";
    return s == 0 ? "/" : path.substr(0, s);
}

std::vector<std::string> picturesIn(const std::string& folderOrFile) {
    std::error_code ec;
    std::string dir = fs::is_directory(folderOrFile, ec) ? folderOrFile : parentOf(folderOrFile);
    std::vector<std::pair<std::string, std::string>> found;   // sort key, path
    for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::string name = it->path().filename().string();
        if (name.empty() || name[0] == '.') continue;   // hidden
        if (!it->is_regular_file(ec) || !isPicture(name)) continue;
        gchar* key = g_utf8_collate_key_for_filename(name.c_str(), -1);
        found.push_back({key, it->path().string()});
        g_free(key);
    }
    std::sort(found.begin(), found.end());
    std::vector<std::string> out;
    for (auto& f : found) out.push_back(f.second);
    return out;
}

Facts facts(const std::string& path) {
    Facts f;
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return f;
    f.size = (long long)st.st_size;
    f.mtime = (long long)st.st_mtime;
    GdkPixbufFormat* fmt = gdk_pixbuf_get_file_info(path.c_str(), &f.w, &f.h);
    if (fmt) {   // what the file really is (its first bytes), not what its name says
        gchar** mimes = gdk_pixbuf_format_get_mime_types(fmt);
        if (mimes && *mimes) f.type = *mimes;
        g_strfreev(mimes);
    }
    if (f.type.empty()) {
        gboolean uncertain = FALSE;
        gchar* ct = g_content_type_guess(path.c_str(), nullptr, 0, &uncertain);
        gchar* mime = ct ? g_content_type_get_mime_type(ct) : nullptr;
        f.type = mime ? mime : "application/octet-stream";
        g_free(mime);
        g_free(ct);
    }
    f.ok = fmt != nullptr;
    return f;
}

std::string kindName(const std::string& mime) {
    gchar* ct = g_content_type_from_mime_type(mime.c_str());
    gchar* d = ct ? g_content_type_get_description(ct) : nullptr;
    std::string r = d ? d : "";
    g_free(d);
    g_free(ct);
    if (!r.empty()) r[0] = (char)toupper((unsigned char)r[0]);
    return r.empty() ? tr("Picture") : r;
}

// as Files writes them (src/apps/files/common.cpp), so both apps say the same
std::string humanBytes(long long b) {
    if (b <= 0) return tr("Zero bytes");
    if (b < 1000) return trn("%1 byte", "%1 bytes", b);
    double v = (double)b;
    const char* units[] = {"bytes", "KB", "MB", "GB", "TB"};
    int u = 0;
    while (v >= 1000 && u < 4) {
        v /= 1000;
        u++;
    }
    char buf[32];
    snprintf(buf, sizeof buf, "%.1f %s", v, units[u]);
    return buf;
}

std::string dateOf(long long t) {
    if (t <= 0) return "--";
    time_t tt = (time_t)t, nowt = time(nullptr);
    std::tm a{}, b{};
    localtime_r(&tt, &a);
    localtime_r(&nowt, &b);
    std::string hm = i18n::strftime("%H:%M", a);
    long days = (long)(b.tm_year - a.tm_year) * 366 + (b.tm_yday - a.tm_yday);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) return trf("Today at %1", hm);
    if (days == 1) return trf("Yesterday at %1", hm);
    return i18n::strftime(tr("%b %-d, %Y at %H:%M"), a);
}

// ------------------------------------------------------------------ decoding

Decoder::Decoder() : s_(std::make_shared<Shared>()) {
    efd_ = s_->efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    // two threads: a big photo decoding doesn't hold up the sidebar's thumbnails for long
    for (int i = 0; i < 2; i++) std::thread(work, s_).detach();
}

Decoder::~Decoder() {
    {
        std::lock_guard<std::mutex> l(s_->m);
        s_->stop = true;
        s_->queue.clear();
    }
    s_->cv.notify_all();
    // the threads may still be decoding: they hold s_ (and the eventfd) until they see `stop`
}

Decoder::Shared::~Shared() {
    if (efd >= 0) close(efd);
}

static std::string busyKey(const std::string& path, int tag) { return std::to_string(tag) + ":" + path; }

void Decoder::request(const std::string& path, int tag, float scale, int maxSide) {
    std::lock_guard<std::mutex> l(s_->m);
    std::string key = busyKey(path, tag);
    if (s_->busy.count(key)) {
        // asked again (a sharper view while the first is still queued): the newer wish wins
        for (auto& j : s_->queue)
            if (j.tag == tag && j.path == path) {
                j.scale = scale;
                j.maxSide = maxSide;
            }
        return;
    }
    s_->busy.insert(key);
    s_->queue.push_back({path, tag, scale, maxSide});
    s_->cv.notify_one();
}

bool Decoder::pending(const std::string& path, int tag) const {
    std::lock_guard<std::mutex> l(s_->m);
    return s_->busy.count(busyKey(path, tag)) > 0;
}

std::vector<Decoder::Result> Decoder::take() {
    uint64_t n;
    while (read(efd_, &n, sizeof n) > 0) {}
    std::vector<Result> out;
    std::lock_guard<std::mutex> l(s_->m);
    out.swap(s_->done);
    for (auto& r : out) s_->busy.erase(busyKey(r.path, r.tag));
    return out;
}

void Decoder::work(std::shared_ptr<Shared> s) {
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> l(s->m);
            s->cv.wait(l, [&] { return s->stop || !s->queue.empty(); });
            if (s->stop) return;
            j = std::move(s->queue.back());   // newest first
            s->queue.pop_back();
        }
        Result r = decode(j);
        {
            std::lock_guard<std::mutex> l(s->m);
            if (s->stop) return;
            s->done.push_back(std::move(r));
        }
        uint64_t one = 1;
        if (write(s->efd, &one, sizeof one) < 0) {}
    }
}

// premultiplied RGBA, rows bottom-up (the image shader samples with a flipped v)
static std::shared_ptr<Pixels> toPixels(GdkPixbuf* pb) {
    auto p = std::make_shared<Pixels>();
    p->w = gdk_pixbuf_get_width(pb);
    p->h = gdk_pixbuf_get_height(pb);
    int n = gdk_pixbuf_get_n_channels(pb), stride = gdk_pixbuf_get_rowstride(pb);
    bool alpha = gdk_pixbuf_get_has_alpha(pb);
    p->alpha = alpha;
    const guchar* src0 = gdk_pixbuf_read_pixels(pb);
    p->px.resize((size_t)p->w * p->h * 4);
    for (int y = 0; y < p->h; y++) {
        const guchar* src = src0 + (size_t)y * stride;
        uint8_t* dst = p->px.data() + (size_t)(p->h - 1 - y) * p->w * 4;
        for (int x = 0; x < p->w; x++, src += n, dst += 4) {
            unsigned a = alpha ? src[3] : 255;
            dst[0] = (uint8_t)((src[0] * a + 127) / 255);
            dst[1] = (uint8_t)((src[1] * a + 127) / 255);
            dst[2] = (uint8_t)((src[2] * a + 127) / 255);
            dst[3] = (uint8_t)a;
        }
    }
    return p;
}

Decoder::Result Decoder::decode(const Job& j) {
    Result r;
    r.path = j.path;
    r.tag = j.tag;
    int iw = 0, ih = 0;
    GdkPixbufFormat* fmt = gdk_pixbuf_get_file_info(j.path.c_str(), &iw, &ih);
    if (!fmt) {
        r.failed = true;
        return r;
    }
    r.scalable = gdk_pixbuf_format_is_scalable(fmt);
    // Animated GIF/WebP playback for the main view (tag != 0)
    if (j.tag != 0) {
        GdkPixbufAnimation* anim = gdk_pixbuf_animation_new_from_file(j.path.c_str(), nullptr);
        if (anim && !gdk_pixbuf_animation_is_static_image(anim)) {
            G_GNUC_BEGIN_IGNORE_DEPRECATIONS
            GTimeVal tv{0, 0};
            GdkPixbufAnimationIter* it = gdk_pixbuf_animation_get_iter(anim, &tv);
            G_GNUC_END_IGNORE_DEPRECATIONS
            int totalMs = 0;
            for (int f = 0; f < 120 && totalMs < 15000 && it; f++) {
                GdkPixbuf* fpb = gdk_pixbuf_animation_iter_get_pixbuf(it);
                if (!fpb) break;
                int fw = gdk_pixbuf_get_width(fpb), fh = gdk_pixbuf_get_height(fpb);
                if (f == 0) { r.fullW = fw; r.fullH = fh; }
                GdkPixbuf* scaled = nullptr;
                double s = std::min(1.0, (double)j.maxSide / std::max(1, std::max(fw, fh)));
                if (s < 0.999) {
                    scaled = gdk_pixbuf_scale_simple(fpb, std::max(1, (int)std::lround(fw * s)),
                                                     std::max(1, (int)std::lround(fh * s)), GDK_INTERP_BILINEAR);
                }
                int delay = gdk_pixbuf_animation_iter_get_delay_time(it);
                bool stop = delay < 0;
                delay = std::clamp(delay < 0 ? 100 : delay, 20, 2000);
                r.frames.push_back({toPixels(scaled ? scaled : fpb), delay});
                if (scaled) g_object_unref(scaled);
                if (stop) break;
                totalMs += delay;
                G_GNUC_BEGIN_IGNORE_DEPRECATIONS
                g_time_val_add(&tv, (glong)delay * 1000);
                gdk_pixbuf_animation_iter_advance(it, &tv);
                G_GNUC_END_IGNORE_DEPRECATIONS
            }
            if (it) g_object_unref(it);
            if (!r.frames.empty()) {
                r.pixels = r.frames[0].pixels;
                r.scale = (float)r.pixels->w / (float)std::max(1, r.fullW);
                g_object_unref(anim);
                return r;
            }
        }
        if (anim) g_object_unref(anim);
    }
    GdkPixbuf* pb = nullptr;
    if (iw > 0 && ih > 0) {
        // decoded straight at the size asked for: JPEG's decoder scales by 1/2, 1/4, 1/8 as it reads,
        // so a 6000 px photo shown at 1500 px never exists at full size
        double s = r.scalable ? j.scale : std::min(1.0, (double)j.scale);
        s = std::min(s, (double)j.maxSide / std::max(iw, ih));
        int tw = std::max(1, (int)std::lround(iw * s)), th = std::max(1, (int)std::lround(ih * s));
        if (tw == iw && th == ih) pb = gdk_pixbuf_new_from_file(j.path.c_str(), nullptr);
        else pb = gdk_pixbuf_new_from_file_at_scale(j.path.c_str(), tw, th, FALSE, nullptr);
    } else {   // a format that can't tell its size without decoding
        pb = gdk_pixbuf_new_from_file(j.path.c_str(), nullptr);
        if (pb) {
            iw = gdk_pixbuf_get_width(pb);
            ih = gdk_pixbuf_get_height(pb);
        }
    }
    if (!pb) {
        r.failed = true;
        return r;
    }
    // camera photos stored sideways, with an EXIF note to turn them (5..8 also swap width and height)
    const gchar* o = gdk_pixbuf_get_option(pb, "orientation");
    bool swap = o && atoi(o) >= 5 && atoi(o) <= 8;
    GdkPixbuf* up = gdk_pixbuf_apply_embedded_orientation(pb);
    g_object_unref(pb);
    if (!up) {
        r.failed = true;
        return r;
    }
    r.fullW = swap ? ih : iw;
    r.fullH = swap ? iw : ih;
    r.pixels = toPixels(up);
    g_object_unref(up);
    r.scale = (float)r.pixels->w / (float)std::max(1, r.fullW);
    return r;
}

} // namespace preview
