#include "shell/cliphist.h"

#include "wlr-data-control-unstable-v1-client-protocol.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace shell {

namespace {

constexpr size_t kMaxItems = 40, kMaxImages = 12;
constexpr size_t kMaxText = 1 << 20, kMaxPng = 48 << 20;   // what is kept, at most
const char* kTextMimes[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING"};

double steady() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

#define CH(d) static_cast<ClipHistory*>(d)

void offerMime(void* d, zwlr_data_control_offer_v1* o, const char* mime) { CH(d)->onOfferMime(o, mime); }
const zwlr_data_control_offer_v1_listener kOffer = {offerMime};

void devDataOffer(void* d, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1* o) { CH(d)->onDataOffer(o); }
void devSelection(void* d, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1* o) { CH(d)->onSelection(o); }
void devFinished(void* d, zwlr_data_control_device_v1*) { CH(d)->onFinished(); }
void devPrimary(void* d, zwlr_data_control_device_v1*, zwlr_data_control_offer_v1* o) { CH(d)->onPrimary(o); }
const zwlr_data_control_device_v1_listener kDevice = {devDataOffer, devSelection, devFinished, devPrimary};

void srcSend(void* d, zwlr_data_control_source_v1* s, const char* mime, int32_t fd) { CH(d)->onSend(s, mime, fd); }
void srcCancelled(void* d, zwlr_data_control_source_v1* s) { CH(d)->onCancelled(s); }
const zwlr_data_control_source_v1_listener kSource = {srcSend, srcCancelled};

void regGlobal(void* d, wl_registry* r, uint32_t name, const char* iface, uint32_t version) {
    CH(d)->onGlobal(r, name, iface, version);
}
void regRemove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kRegistry = {regGlobal, regRemove};

// a PNG's size, from its header
void pngSize(const std::vector<unsigned char>& p, int& w, int& h) {
    w = h = 0;
    if (p.size() < 24 || memcmp(p.data(), "\x89PNG", 4) != 0) return;
    auto be = [&](size_t i) { return (int)((p[i] << 24) | (p[i + 1] << 16) | (p[i + 2] << 8) | p[i + 3]); };
    w = be(16);
    h = be(20);
}

// writes all of it to fd (then closes it), on a thread: the reader may be slow
void writeAll(int fd, std::shared_ptr<std::vector<unsigned char>> data) {
    std::thread([fd, data] {
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        size_t off = 0;
        while (data && off < data->size()) {
            ssize_t n = write(fd, data->data() + off, data->size() - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            off += (size_t)n;
        }
        close(fd);
    }).detach();
}

} // namespace

ClipHistory::~ClipHistory() {
    for (auto& s : sources_) zwlr_data_control_source_v1_destroy(s.s);
    for (auto& o : offers_) zwlr_data_control_offer_v1_destroy(o.o);
    if (device_) zwlr_data_control_device_v1_destroy(device_);
    if (mgr_) zwlr_data_control_manager_v1_destroy(mgr_);
    if (seat_) wl_seat_destroy(seat_);
    if (reg_) wl_registry_destroy(reg_);
    std::string dir = thumbDir();   // the thumbnails
    for (auto& it : items_)
        if (it.image) unlink(it.text.c_str());
    rmdir(dir.c_str());
}

bool ClipHistory::start(wl_display* dpy) {
    if (getenv("VELOCITY_NO_CLIPHIST")) return false;
    dpy_ = dpy;
    reg_ = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg_, &kRegistry, this);
    wl_display_roundtrip(dpy);
    if (!mgr_ || !seat_) {
        fprintf(stderr, "[shell] clipboard history: the compositor has no wlr-data-control\n");
        return false;
    }
    device_ = zwlr_data_control_manager_v1_get_data_device(mgr_, seat_);
    zwlr_data_control_device_v1_add_listener(device_, &kDevice, this);
    return true;
}

void ClipHistory::onGlobal(wl_registry* r, uint32_t name, const char* iface, uint32_t version) {
    if (!strcmp(iface, zwlr_data_control_manager_v1_interface.name) && !mgr_)
        mgr_ = (zwlr_data_control_manager_v1*)wl_registry_bind(r, name, &zwlr_data_control_manager_v1_interface,
                                                               std::min(version, 2u));
    else if (!strcmp(iface, wl_seat_interface.name) && !seat_)   // (the first seat: the only one here)
        seat_ = (wl_seat*)wl_registry_bind(r, name, &wl_seat_interface, 1);
}

std::string ClipHistory::thumbDir() {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    return std::string(rt && *rt ? rt : "/tmp") + "/velocity-clipboard";
}

// ---------------------------------------------------------------------------------- reading

void ClipHistory::onDataOffer(zwlr_data_control_offer_v1* o) {
    offers_.push_back({o, {}});
    zwlr_data_control_offer_v1_add_listener(o, &kOffer, this);
}

void ClipHistory::onOfferMime(zwlr_data_control_offer_v1* o, const char* mime) {
    for (auto& of : offers_)
        if (of.o == o) of.mimes.push_back(mime);
}

// the middle-click selection (text selected, not copied) isn't kept: its offer goes at once. Out of
// offers_ too: data_offer put it there, and destroying it there a second time (at the next copy) was a
// use after free that took the shell down
void ClipHistory::onPrimary(zwlr_data_control_offer_v1* o) {
    if (!o) return;
    for (auto it = offers_.begin(); it != offers_.end(); ++it)
        if (it->o == o) {
            offers_.erase(it);
            break;
        }
    zwlr_data_control_offer_v1_destroy(o);
}

void ClipHistory::onSelection(zwlr_data_control_offer_v1* o) {
    // the offers before this one are gone
    std::vector<std::string> mimes;
    for (auto it = offers_.begin(); it != offers_.end();) {
        if (it->o == o) {
            mimes = it->mimes;
            ++it;
        } else {
            zwlr_data_control_offer_v1_destroy(it->o);
            it = offers_.erase(it);
        }
    }
    if (getenv("VELOCITY_CLIP_DEBUG")) {
        std::string ms;
        for (auto& m : mimes) ms += " " + m;
        fprintf(stderr, "[clip] selection %p self %d:%s\n", (void*)o, selfSet_, ms.c_str());
    }
    emptySince_ = o ? -1 : steady();
    if (!o) return;   // nobody holds the clipboard: poll() offers what it held again (its app quit) in a moment
    if (selfSet_) {   // ours, just set
        selfSet_ = false;
        return;
    }
    heldIsTop_ = false;
    auto has = [&](const char* m) { return std::find(mimes.begin(), mimes.end(), m) != mimes.end(); };
    if (has("x-kde-passwordManagerHint")) return;   // a password: not kept
    const char* mime = nullptr;
    bool image = false;
    for (const char* m : kTextMimes)
        if (has(m)) {
            mime = m;
            break;
        }
    if (!mime && has("image/png")) {
        mime = "image/png";
        image = true;
    }
    if (!mime) return;
    int fd[2];
    if (pipe2(fd, O_CLOEXEC) != 0) return;
    zwlr_data_control_offer_v1_receive(o, mime, fd[1]);
    close(fd[1]);
    wl_display_flush(dpy_);
    auto inbox = inbox_;
    std::thread([inbox, image, rfd = fd[0]] {
        // a few seconds at most: an app that never answers doesn't hold a thread
        int fl = fcntl(rfd, F_GETFL);
        if (fl >= 0) fcntl(rfd, F_SETFL, fl | O_NONBLOCK);
        auto data = std::make_shared<std::vector<unsigned char>>();
        size_t cap = image ? kMaxPng : kMaxText;
        bool over = false;
        double t0 = steady();
        unsigned char buf[65536];
        for (;;) {
            ssize_t n = read(rfd, buf, sizeof buf);
            if (n > 0) {
                if (data->size() + (size_t)n > cap) {
                    over = true;
                    break;
                }
                data->insert(data->end(), buf, buf + n);
                continue;
            }
            if (n == 0) break;
            if (errno == EINTR) continue;
            if (errno != EAGAIN || steady() - t0 > 4) {
                over = true;
                break;
            }
            usleep(5000);
        }
        close(rfd);
        if (over || data->empty()) return;
        Read r{image, {}, nullptr};
        if (image) r.png = data;
        else r.text.assign(data->begin(), data->end());
        std::lock_guard<std::mutex> l(inbox->m);
        inbox->reads.push_back(std::move(r));
    }).detach();
}

void ClipHistory::onFinished() {
    if (device_) zwlr_data_control_device_v1_destroy(device_);
    device_ = nullptr;
}

bool ClipHistory::poll() {
    // the clipboard has been empty for a moment: its app quit (an app that copies something new empties
    // it first, for an instant: not then, or what it copies would be overwritten)
    if (emptySince_ >= 0 && steady() - emptySince_ > 0.3) {
        emptySince_ = -1;
        if (heldIsTop_ && !items_.empty()) offerItem(items_.front());
    }
    std::vector<Read> reads;
    {
        std::lock_guard<std::mutex> l(inbox_->m);
        reads.swap(inbox_->reads);
    }
    for (auto& r : reads) add(std::move(r));
    return !reads.empty();
}

void ClipHistory::add(Read r) {
    if (!r.image) {   // only spaces: not worth keeping
        if (r.text.find_first_not_of(" \t\r\n") == std::string::npos) return;
    }
    // the same again: it goes back to the top
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        bool same = r.image ? it->image && it->png && *it->png == *r.png : !it->image && it->text == r.text;
        if (!same) continue;
        Item keep = *it;
        items_.erase(it);
        keep.time = steady();
        items_.push_front(keep);
        heldIsTop_ = true;
        return;
    }
    Item it;
    it.id = nextId_++;
    it.time = steady();
    it.image = r.image;
    if (r.image) {
        it.png = r.png;
        pngSize(*r.png, it.w, it.h);
        std::string dir = thumbDir();
        mkdir(dir.c_str(), 0700);
        it.text = dir + "/" + std::to_string(getpid()) + "-" + std::to_string(it.id) + ".png";
        FILE* f = fopen(it.text.c_str(), "wb");
        if (!f) return;
        fchmod(fileno(f), 0600);
        bool ok = fwrite(r.png->data(), 1, r.png->size(), f) == r.png->size();
        if (fclose(f) != 0 || !ok) {
            unlink(it.text.c_str());
            return;
        }
    } else {
        it.text = std::move(r.text);
    }
    items_.push_front(std::move(it));
    heldIsTop_ = true;
    // at most kMaxItems, and kMaxImages pictures (the oldest go)
    size_t images = 0;
    for (auto i = items_.begin(); i != items_.end();) {
        bool img = i->image;
        if (img) images++;
        if ((size_t)(i - items_.begin()) >= kMaxItems || (img && images > kMaxImages)) {
            if (img) unlink(i->text.c_str());
            i = items_.erase(i);
        } else {
            ++i;
        }
    }
}

// ---------------------------------------------------------------------------------- writing

void ClipHistory::offerItem(const Item& it) {
    if (!mgr_ || !device_) return;
    zwlr_data_control_source_v1* s = zwlr_data_control_manager_v1_create_data_source(mgr_);
    zwlr_data_control_source_v1_add_listener(s, &kSource, this);
    if (it.image) {
        zwlr_data_control_source_v1_offer(s, "image/png");
    } else {
        for (const char* m : kTextMimes) zwlr_data_control_source_v1_offer(s, m);
    }
    sources_.push_back({s, it.image, it.image ? "" : it.text, it.png});
    selfSet_ = true;
    heldIsTop_ = true;
    zwlr_data_control_device_v1_set_selection(device_, s);
    wl_display_flush(dpy_);
}

void ClipHistory::copy(uint64_t id) {
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->id != id) continue;
        Item keep = *it;
        items_.erase(it);
        keep.time = steady();
        items_.push_front(keep);
        offerItem(items_.front());
        return;
    }
}

void ClipHistory::copyText(const std::string& s) {
    Read r{false, s, nullptr};
    add(r);
    if (!items_.empty()) offerItem(items_.front());
}

void ClipHistory::copyPng(std::shared_ptr<std::vector<unsigned char>> png) {
    if (!png || png->empty()) return;
    add({true, {}, png});
    if (!items_.empty() && items_.front().image) offerItem(items_.front());
}

void ClipHistory::remove(uint64_t id) {
    for (auto it = items_.begin(); it != items_.end(); ++it) {
        if (it->id != id) continue;
        if (it == items_.begin()) heldIsTop_ = false;   // (the clipboard keeps it, but won't be offered again)
        if (it->image) unlink(it->text.c_str());
        items_.erase(it);
        return;
    }
}

void ClipHistory::clear() {
    for (auto& it : items_)
        if (it.image) unlink(it.text.c_str());
    items_.clear();
    heldIsTop_ = false;
    if (device_) {
        zwlr_data_control_device_v1_set_selection(device_, nullptr);
        wl_display_flush(dpy_);
    }
}

void ClipHistory::onSend(zwlr_data_control_source_v1* s, const char*, int fd) {
    for (auto& src : sources_) {
        if (src.s != s) continue;
        writeAll(fd, src.image ? src.png
                 : std::make_shared<std::vector<unsigned char>>(src.text.begin(), src.text.end()));
        return;
    }
    close(fd);
}

void ClipHistory::onCancelled(zwlr_data_control_source_v1* s) {   // something else holds the clipboard now
    for (auto it = sources_.begin(); it != sources_.end(); ++it)
        if (it->s == s) {
            sources_.erase(it);
            break;
        }
    zwlr_data_control_source_v1_destroy(s);
}

} // namespace shell
