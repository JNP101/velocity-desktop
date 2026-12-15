// velocity-camera: Camera, Velocity OS's Photo Booth.
// A live, mirrored preview of a webcam (V4L2, capture.h), a round shutter button (Space, ⌘T) with an
// optional 3-2-1 countdown and a white flash, photos saved as PNG in Pictures/Camera (photos.h), and a
// strip of them along the bottom: click opens one in Preview, right-click shows it in Files or moves it
// to the Trash. Cameras come and go while it runs (inotify on /dev); one that is busy, not allowed or
// pulled out is explained in the window. VELOCITY_CAMERA_TEST=1 gives it a synthetic camera (capture.h).
#include "capture.h"
#include "photos.h"
#include "sphere/app.h"
#include "sphere/appindex.h"

#include <gio/gio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <fcntl.h>
#include <cstring>
#include <filesystem>
#include <sys/inotify.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace sphere;
using namespace text;

namespace {

enum Act {
    ActTake = 1, ActCountdown, ActMirror, ActOpen, ActShowInFiles, ActTrash, ActShowFolder, ActRetry, ActPrivacy,
    ActDevice = 100,   // + index into the device list
};

constexpr float kCountdown = 3;      // seconds
constexpr float kFlash = 0.7f;       // seconds the white flash takes to fade
constexpr float kToolbarH = 52, kShutterRowH = 84, kStripH = 92;
constexpr float kThumbW = 114, kThumbH = 64, kThumbGap = 8;
const Color kRed = Color::rgb(255, 59, 48);

bool thaiMark(uint32_t c) { return c == 0x0E31 || (c >= 0x0E34 && c <= 0x0E3A) || (c >= 0x0E47 && c <= 0x0E4E); }

// velocity-<id> next to this program, or on $PATH
bool haveProgram(const std::string& name) {
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && access((self.parent_path() / name).c_str(), X_OK) == 0) return true;
    const char* path = getenv("PATH");
    std::string p = path ? path : "/usr/bin:/bin";
    for (size_t a = 0; a <= p.size();) {
        size_t b = p.find(':', a);
        if (b == std::string::npos) b = p.size();
        if (b > a && access((p.substr(a, b - a) + "/" + name).c_str(), X_OK) == 0) return true;
        a = b + 1;
    }
    return false;
}

// The freedesktop sound theme's shutter, as velocity-screenshot plays its own; nothing if it isn't there.
// Double fork: no zombie to collect, and the UI never waits for the sound.
void playShutter() {
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
            execlp("canberra-gtk-play", "canberra-gtk-play", "-i", "camera-shutter", "-d", "Camera", (char*)nullptr);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0) waitpid(pid, nullptr, 0);
}

class CameraApp : public App {
public:
    CameraApp() : App(*findApp("camera"), 960, 754) { setMinSize(560, 460); }
    ~CameraApp() override {
        cap_.stop();
        if (inotify_ >= 0) close(inotify_);
    }

protected:
    void started(const std::vector<std::string>&) override;
    void tick() override;
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    void scroll(const std::string& hit, float dy) override;
    std::vector<Menu> menus() override;
    void action(int id) override;

private:
    // ---- the camera
    cam::Capture cap_;
    std::vector<cam::Device> devices_;
    std::string devPath_;              // the one chosen (it stays chosen while it's away)
    std::vector<std::string> vanished_;   // unplugged, until a scan no longer lists them
    cam::State state_ = cam::State::Off;
    std::string lostName_;             // "“…” was disconnected." on the no-camera screen
    bool testGone_ = false;            // the test camera was "unplugged" (VELOCITY_CAMERA_TEST_UNPLUG)
    int inotify_ = -1;
    float rescanAt_ = -1;
    std::string devSig_;               // cam::deviceSignature() at the last scan
    void rescan();
    void startDevice(const cam::Device& d);
    void onCapture();
    const cam::Device* current() const;
    std::string deviceName(const cam::Device& d) const { return d.test() ? tr(d.name) : d.name; }
    bool live() const { return state_ == cam::State::Streaming && frame_.w > 0; }

    // ---- the preview: the newest frame and our own texture of it
    cam::Frame frame_;
    GLuint tex_ = 0;
    int texW_ = 0, texH_ = 0;
    bool texDirty_ = false;
    void uploadFrame();

    // ---- taking photos
    bool mirror_ = true, countdownOn_ = true;
    float countStart_ = -1;            // >= 0 while counting down
    float flashAt_ = -10;
    void shutter();                    // the button: starts, or cancels, a photo
    void capture();
    photos::Saver saver_;
    std::vector<std::string> photos_, pending_;   // on disk (newest first); being written
    std::string selected_;
    float stripScroll_ = 0, stripMax_ = 0;
    void onSaved();
    void openPhoto(const std::string& path);
    void trashPhoto(const std::string& path);
    const std::string& target() const { return selected_.empty() && !photos_.empty() ? photos_.front() : selected_; }
    void savePrefs();

    // ---- popups (as Activity Monitor's)
    struct CItem { std::string label; int act = 0; bool disabled = false, sep = false, checked = false; };
    struct { bool open = false; float x = 0, y = 0; std::vector<CItem> items; } menu_;
    struct { bool open = false; std::string title, msg; } alert_;
    Presence alertShown_;
    void openMenu(float x, float y, std::vector<CItem> items) {
        menu_ = {true, x, y, std::move(items)};
        redraw();
    }
    void alert(const std::string& title, const std::string& msg) {
        alert_ = {true, title, msg};
        menu_.open = false;
        redraw();
    }

    // ---- drawing
    void buildToolbar(ui::Node& root);
    void buildPreview(ui::Node& col);
    void buildStateView(ui::Node& card);
    void buildShutterRow(ui::Node& col);
    void buildStrip(ui::Node& col);
    void buildMenu(ui::Node& root);
    void buildAlert(ui::Node& root);
    void glassButton(ui::Node& parent, const std::string& label, const std::string& hid);
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);
};

// ======================================================================= the camera

void CameraApp::started(const std::vector<std::string>&) {
    mirror_ = !settings().flag("camera.mirror.off");
    countdownOn_ = !settings().flag("camera.countdown.off");
    cap_.setMirror(mirror_);
    watchFd(cap_.fd(), [this] { onCapture(); });
    watchFd(saver_.fd(), [this] { onSaved(); });

    // hot-plug: udev creates /dev/videoN (then sets its permissions: IN_ATTRIB) and removes it
    inotify_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_ >= 0 && inotify_add_watch(inotify_, "/dev", IN_CREATE | IN_DELETE | IN_ATTRIB) >= 0) {
        watchFd(inotify_, [this] {
            alignas(inotify_event) char buf[4096];
            ssize_t n;
            bool video = false;
            while ((n = read(inotify_, buf, sizeof buf)) > 0)
                for (char* p = buf; p < buf + n;) {
                    auto* ev = (inotify_event*)p;
                    if (ev->len && !strncmp(ev->name, "video", 5)) video = true;
                    p += sizeof(inotify_event) + ev->len;
                }
            // a camera makes several nodes and udev needs a moment for their permissions: scan once, a bit later
            // (and only if something really changed: our own opening of the nodes mustn't loop back here)
            if (video) rescanAt_ = now() + 0.4f;
        });
    }
    photos_ = photos::list();
    devPath_ = settings().str("camera.device");
    rescan();
}

void CameraApp::tick() {
    if (rescanAt_ >= 0 && now() >= rescanAt_) {
        rescanAt_ = -1;
        if (std::string sig = cam::deviceSignature(); sig != devSig_) rescan();
    }
    if (countStart_ >= 0 && now() - countStart_ >= kCountdown) {
        countStart_ = -1;
        capture();
    }
    // the countdown and the flash move with the clock, not with input: draw them while they last
    // (redraw, not animate: frames keep coming at the camera's pace anyway, and a headless screenshot
    // may be taken in the middle of a countdown)
    if (countStart_ >= 0 || now() - flashAt_ < kFlash + 0.05f) redraw();
    if (r().takeDecoded()) redraw();   // thumbnails
}

const cam::Device* CameraApp::current() const {
    for (auto& d : devices_)
        if (d.path == devPath_) return &d;
    return nullptr;
}

// Reads the device list again and starts a camera if none is running: the chosen one if it's there,
// else a newly plugged one, else the first.
void CameraApp::rescan() {
    auto old = devices_;
    devSig_ = cam::deviceSignature();
    devices_ = cam::listDevices();
    if (testGone_)
        devices_.erase(std::remove_if(devices_.begin(), devices_.end(), [](auto& d) { return d.test(); }), devices_.end());
    // a camera that was pulled out may still be listed for a moment: not until it has really gone
    vanished_.erase(std::remove_if(vanished_.begin(), vanished_.end(),
                                   [&](auto& p) { return std::none_of(devices_.begin(), devices_.end(), [&](auto& d) { return d.path == p; }); }),
                    vanished_.end());
    auto usable = [&](const cam::Device& d) { return std::find(vanished_.begin(), vanished_.end(), d.path) == vanished_.end(); };
    using cam::State;
    bool running = state_ == State::Streaming || state_ == State::Opening || state_ == State::Stalled;
    if (running && current()) {
        redraw();
        return;
    }
    const cam::Device* pick = nullptr;
    if (const cam::Device* c = current(); c && usable(*c)) pick = c;
    for (auto& d : devices_)
        if (!pick && usable(d) && std::none_of(old.begin(), old.end(), [&](auto& o) { return o.path == d.path; })) pick = &d;
    for (auto& d : devices_)
        if (!pick && usable(d)) pick = &d;
    if (pick) startDevice(*pick);
    else if (!running) {
        cap_.stop();
        state_ = State::Off;
        frame_.w = 0;
    }
    redraw();
}

void CameraApp::startDevice(const cam::Device& d) {
    countStart_ = -1;
    devPath_ = d.path;
    frame_.w = 0;
    cap_.setMirror(mirror_);
    cap_.start(d);
    state_ = cam::State::Opening;
    fprintf(stderr, "[camera] using %s (%s)\n", d.path.c_str(), d.name.c_str());
}

void CameraApp::onCapture() {
    cap_.wake();
    if (cap_.take(frame_)) texDirty_ = true;
    cam::State st = cap_.state();
    if (st == state_) {
        redraw();
        return;
    }
    state_ = st;
    using cam::State;
    if (st == State::Streaming) lostName_.clear();
    if (st != State::Streaming && st != State::Stalled) {
        frame_.w = 0;
        countStart_ = -1;
    }
    if (st == State::Unplugged) {
        // pulled out mid-stream (or gone by the time we opened it): back to whatever else is there
        if (const cam::Device* d = current()) {
            lostName_ = deviceName(*d);
            if (d->test()) testGone_ = true;
            else vanished_.push_back(d->path);
        }
        cap_.stop();
        state_ = State::Off;
        rescan();
    }
    redraw();
}

void CameraApp::uploadFrame() {
    if (!texDirty_ || frame_.w <= 0) return;
    texDirty_ = false;
    r().flush();   // batched text draws with the atlas bound
    if (!tex_) {
        glGenTextures(1, &tex_);
        glBindTexture(GL_TEXTURE_2D, tex_);
        // no mipmaps (they'd be rebuilt 30 times a second): plain linear filtering
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (frame_.w != texW_ || frame_.h != texH_) {
        texW_ = frame_.w;
        texH_ = frame_.h;
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, texW_, texH_, 0, GL_RGBA, GL_UNSIGNED_BYTE, frame_.px.data());
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, texW_, texH_, GL_RGBA, GL_UNSIGNED_BYTE, frame_.px.data());
    }
}

// ======================================================================= photos

void CameraApp::shutter() {
    if (countStart_ >= 0) {   // pressed again while counting: never mind
        countStart_ = -1;
        redraw();
        return;
    }
    if (!live()) return;
    if (countdownOn_) countStart_ = now();
    else capture();
    redraw();
}

void CameraApp::capture() {
    if (!live()) return;
    flashAt_ = now();
    playShutter();
    // the picture as it is on screen (mirrored when the preview is), written on the saver's thread
    std::string path = photos::newPath(pending_);
    pending_.insert(pending_.begin(), path);
    saver_.save(frame_, path);
    stripScroll_ = 0;
    redraw();
}

void CameraApp::onSaved() {
    for (auto& d : saver_.done()) {
        pending_.erase(std::remove(pending_.begin(), pending_.end(), d.path), pending_.end());
        if (d.ok) photos_.insert(photos_.begin(), d.path);
        else alert(tr("The photo couldn't be saved."), trf("“%1” couldn't be written: %2", d.path, d.error));
    }
    redraw();
}

void CameraApp::openPhoto(const std::string& path) {
    selected_ = path;
    // Preview when it's installed, else whatever the system opens pictures with
    withToken([path](std::string token) {
        if (haveProgram("velocity-preview") && launch("preview", {path}, token)) return;
        gchar* uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
        if (uri) {
            if (!apps::openUri(uri, token)) fprintf(stderr, "[camera] nothing opens %s\n", path.c_str());
            g_free(uri);
        }
    });
}

void CameraApp::trashPhoto(const std::string& path) {
    std::string err;
    if (!photos::trash(path, err)) {
        alert(tr("The photo couldn't be moved to the Trash."), err);
        return;
    }
    auto it = std::find(photos_.begin(), photos_.end(), path);
    // the selection moves to the next photo, as in Files
    if (selected_ == path) selected_ = it != photos_.end() && it + 1 != photos_.end() ? *(it + 1) : "";
    if (it != photos_.end()) photos_.erase(it);
    r().dropImage(path);
    redraw();
}

void CameraApp::savePrefs() {
    settings().load();   // what the shell or another app changed meanwhile stays
    settings().setFlag("camera.mirror.off", !mirror_);
    settings().setFlag("camera.countdown.off", !countdownOn_);
    settings().setStr("camera.device", devPath_);
    saveSettings();
}

// ======================================================================= input

void CameraApp::click(const std::string& part, bool dbl) {
    if (alert_.open) {
        if (part == "alert:ok") alert_.open = false;
        redraw();
        return;
    }
    if (menu_.open) {
        menu_.open = false;
        if (part.rfind("cm:", 0) == 0) {
            size_t i = std::stoul(part.substr(3));
            if (i < menu_.items.size() && !menu_.items[i].disabled && menu_.items[i].act) action(menu_.items[i].act);
        }
        redraw();
        if (part.rfind("rclick:", 0) != 0) return;
    }
    if (part.rfind("rclick:photo:", 0) == 0) {
        size_t i = std::stoul(part.substr(13));
        if (i < photos_.size()) {
            selected_ = photos_[i];
            openMenu(mouseX(), mouseY(), {{tr("Open"), ActOpen}, {"", 0, false, true}, {tr("Show in Files"), ActShowInFiles},
                                          {"", 0, false, true}, {tr("Move to Trash"), ActTrash}});
        }
    } else if (part.rfind("photo:", 0) == 0) {
        size_t i = std::stoul(part.substr(6));
        if (i < photos_.size()) openPhoto(photos_[i]);
    } else if (part == "shutter") {
        shutter();
    } else if (part == "countdown") {
        action(ActCountdown);
    } else if (part == "folder") {
        action(ActShowFolder);
    } else if (part == "devices") {
        std::vector<CItem> items;
        for (size_t i = 0; i < devices_.size(); i++)
            items.push_back({deviceName(devices_[i]), ActDevice + (int)i, false, false, devices_[i].path == devPath_ && state_ != cam::State::Off});
        if (items.empty()) items.push_back({tr("No Camera Connected"), 0, true});
        items.push_back({"", 0, false, true});
        items.push_back({tr("Mirror"), ActMirror, false, false, mirror_});
        openMenu(mouseX() - 40, mouseY() + 18, items);
    } else if (part == "retry") {
        action(ActRetry);
    } else if (part == "privacy") {
        action(ActPrivacy);
    }
    redraw();
}

bool CameraApp::key(const platform::InputEvent& e) {
    bool cmd = e.ctrl || e.super;
    uint32_t k = e.latin ? e.latin : e.keysym;
    if (alert_.open) {
        if (e.keysym == XKB_KEY_Escape || e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) alert_.open = false;
        redraw();
        return true;
    }
    if (menu_.open && e.keysym == XKB_KEY_Escape) {
        menu_.open = false;
        redraw();
        return true;
    }
    if (cmd) {
        switch (k) {
        case 't': case 'T': action(ActTake); return true;
        case 'o': case 'O': action(ActOpen); return true;
        case XKB_KEY_BackSpace: case XKB_KEY_Delete: action(ActTrash); return true;
        default: return false;
        }
    }
    auto it = std::find(photos_.begin(), photos_.end(), selected_);
    long i = it == photos_.end() ? -1 : it - photos_.begin();
    switch (e.keysym) {
    case XKB_KEY_space: shutter(); return true;
    case XKB_KEY_Escape:
        if (countStart_ >= 0) countStart_ = -1;
        else selected_.clear();
        redraw();
        return true;
    case XKB_KEY_Left: case XKB_KEY_Right:
        if (photos_.empty()) return false;
        i = e.keysym == XKB_KEY_Left ? std::max(0L, i - 1) : std::min((long)photos_.size() - 1, i + 1);
        selected_ = photos_[i];
        // keep it in view
        stripScroll_ = std::clamp(stripScroll_, i * (kThumbW + kThumbGap) - (window().w - 24 - kThumbW), i * (kThumbW + kThumbGap));
        stripScroll_ = std::clamp(stripScroll_, 0.f, stripMax_);
        redraw();
        return true;
    case XKB_KEY_Return: case XKB_KEY_KP_Enter:
        if (!selected_.empty()) openPhoto(selected_);
        return true;
    }
    return false;
}

void CameraApp::scroll(const std::string& hit, float dy) {
    if (hit.rfind("photo:", 0) == 0 || hit == "strip") {
        stripScroll_ = std::clamp(stripScroll_ + dy * 2.5f, 0.f, stripMax_);
        redraw();
    }
}

std::vector<Menu> CameraApp::menus() {
    auto item = [](std::string l, std::string k, int a, bool disabled = false, bool checked = false) {
        MenuEntry m{l, k, a, false, disabled};
        m.checked = checked;
        return m;
    };
    bool any = !target().empty();
    std::vector<MenuEntry> file = {item(tr("Take Photo"), "⌘T", ActTake, !live()), separator(),
                                   item(tr("Open"), "⌘O", ActOpen, !any), item(tr("Show in Files"), "", ActShowInFiles, !any),
                                   item(tr("Move to Trash"), "⌘⌫", ActTrash, !any), separator(),
                                   item(tr("Show Photos Folder"), "", ActShowFolder)};
    std::vector<MenuEntry> view = {item(tr("Mirror"), "", ActMirror, false, mirror_),
                                   item(tr("3-Second Countdown"), "", ActCountdown, false, countdownOn_)};
    // the cameras: a menu of their own, as FaceTime's Video menu ("Camera" is already the app's name)
    std::vector<MenuEntry> video;
    for (size_t i = 0; i < devices_.size(); i++)
        video.push_back(item(deviceName(devices_[i]), "", ActDevice + (int)i, false, devices_[i].path == devPath_ && state_ != cam::State::Off));
    if (video.empty()) video.push_back(item(tr("No Camera Connected"), "", 0, true));
    return {{tr("File"), file}, {trc("menu", "View"), view}, {tr("Video"), video}};
}

void CameraApp::action(int id) {
    menu_.open = false;
    if (id >= ActDevice && id < ActDevice + (int)devices_.size()) {
        lostName_.clear();
        startDevice(devices_[id - ActDevice]);
        savePrefs();
        redraw();
        return;
    }
    switch (id) {
    case ActTake: shutter(); break;
    case ActCountdown:
        countdownOn_ = !countdownOn_;
        if (!countdownOn_) countStart_ = -1;
        savePrefs();
        break;
    case ActMirror:
        mirror_ = !mirror_;
        cap_.setMirror(mirror_);   // from the next frame on
        savePrefs();
        break;
    case ActOpen:
        if (!target().empty()) openPhoto(target());
        break;
    case ActShowInFiles:
        if (!target().empty()) openApp("files", target());   // Files shows a file selected in its folder
        break;
    case ActTrash:
        if (!target().empty()) trashPhoto(target());
        break;
    case ActShowFolder: {
        std::error_code ec;
        std::filesystem::create_directories(photos::folder(), ec);
        openApp("files", photos::folder());
        break;
    }
    case ActRetry:
        if (const cam::Device* d = current()) startDevice(*d);
        else rescan();
        break;
    case ActPrivacy:
        withToken([](std::string token) { launch("settings", {"settings://privacy/camera"}, token); });
        break;
    }
    redraw();
}

// ======================================================================= drawing

std::vector<std::string> CameraApp::wrap(const std::string& s, Font f, float size, float maxW) {
    // as Activity Monitor's: words, and Thai (no spaces) cut between letters, marks kept with theirs
    std::vector<std::string> lines;
    std::string cur;
    size_t q = 0;
    while (q <= s.size()) {
        size_t sp = s.find(' ', q);
        std::string word = s.substr(q, sp == std::string::npos ? std::string::npos : sp - q);
        auto prevCut = [&word](size_t cut) {
            while (cut > 0) {
                cut--;
                while (cut > 0 && ((unsigned char)word[cut] & 0xC0) == 0x80) cut--;
                size_t k = cut;
                if (!thaiMark(text::nextCodepoint(word, k))) break;
            }
            return cut;
        };
        while (ts().measure(f, size, word) > maxW && word.size() > 1) {
            size_t cut = prevCut(word.size());
            while (cut > 0 && ts().measure(f, size, word.substr(0, cut)) > maxW) cut = prevCut(cut);
            if (cut == 0 || cut >= word.size()) break;
            if (!cur.empty()) {
                lines.push_back(cur);
                cur.clear();
            }
            lines.push_back(word.substr(0, cut));
            word = word.substr(cut);
        }
        std::string trial = cur.empty() ? word : cur + " " + word;
        if (!cur.empty() && ts().measure(f, size, trial) > maxW) {
            lines.push_back(cur);
            cur = word;
        } else cur = trial;
        if (sp == std::string::npos) break;
        q = sp + 1;
    }
    if (!cur.empty() || lines.empty()) lines.push_back(cur);
    return lines;
}

void CameraApp::build(ui::Node& root, bool) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.column().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });
    root.add(L.box().absolute(0, 0).size(W.w, kToolbarH).hit("title"));
    buildToolbar(root);
    buildPreview(root);
    buildShutterRow(root);
    buildStrip(root);
    // the flash: the whole window goes white and fades back
    float ft = now() - flashAt_;
    if (ft >= 0 && ft < kFlash) {
        float a = 1 - easeOut(ft / kFlash);
        ui::Node& flash = L.box().absolute(0, 0).size(W.w, W.h);
        flash.onPaint([&R, a](const Rect& f) { R.rect(f, kWinR, Color::white(a)); });
        root.add(flash);
    }
    if (menu_.open) buildMenu(root);
    if ((alertShown_ = presence("alert", alert_.open)).visible) buildAlert(root);
}

void CameraApp::buildToolbar(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    ui::Node& tb = L.box().row().h(kToolbarH).padEdge(YGEdgeLeft, 84).padEdge(YGEdgeRight, 12).gap(10).align(YGAlignCenter).hit("title");
    tb.onPaint([&R](const Rect&) { R.captureBackdrop(); });   // the capsules are lenses over the window
    {
        ui::Node& t = L.box().column().shrink(1).justify(YGJustifyCenter);
        t.add(L.label(tr("Camera"), kTitleFont, 15, kInk));
        size_t n = photos_.size() + pending_.size();
        t.add(L.label(n ? trn("%1 photo", "%1 photos", (long long)n) : tr("No Photos"), Regular, 11, kInk2));
        tb.add(t);
    }
    tb.add(L.spacer());
    // the camera chooser
    {
        const cam::Device* d = current();
        std::string name = d ? deviceName(*d) : devices_.empty() ? tr("No Camera") : tr("Choose a Camera");
        name = ts().ellipsize(Medium, 12.5f, name, 220);
        bool hot = hover() == "devices";
        ui::Node& c = L.box().row().h(36).pad(14, 0).gap(8).align(YGAlignCenter).hit("devices");
        c.onPaint([&R, hot](const Rect& f) { capsule(R, f, hot); });
        ui::Node& ic = L.box().size(18, 14);
        ic.onPaint([this](const Rect& f) { symbol(f, "video", fg(0.85f), 112); });
        c.add(ic);
        c.add(L.label(name, Medium, 12.5f, kInk));
        ui::Node& ch = L.box().size(9, 9);
        ch.onPaint([this](const Rect& f) { symbol(f, "chevron.down", kInk2, 108); });
        c.add(ch);
        tb.add(c);
    }
    root.add(tb);
}

void CameraApp::buildPreview(ui::Node& col) {
    auto& L = layout();
    auto& R = r();
    ui::Node& wrapBox = L.box().grow().shrink(1).pad(12, 0);
    ui::Node& card = L.box().grow().center().clip();
    card.onPaint([this, &R](const Rect& f) {
        R.rect(f, 14, Color::rgb(14, 14, 16));
        if (!live()) return;
        uploadFrame();
        if (!tex_) return;
        // the whole picture, as large as fits (what is seen is what is saved)
        float k = std::min(f.w / texW_, f.h / texH_);
        Rect v{f.cx() - texW_ * k / 2, f.cy() - texH_ * k / 2, texW_ * k, texH_ * k};
        R.image(v, tex_, 14);
    });
    if (!live()) buildStateView(card);
    // the countdown: 3, 2, 1, each one landing with a little bounce
    if (countStart_ >= 0) {
        float t = std::max(0.f, now() - countStart_);
        int n = std::max(1, (int)kCountdown - (int)std::floor(t));
        float p = t - std::floor(t), s = 1.f + 0.18f * (1 - easeOut(std::min(1.f, p * 3)));
        ui::Node& o = L.box().floating().pin(YGEdgeLeft, 0).pin(YGEdgeTop, 0).wPct(100).hPct(100);
        o.onPaint([this, &R, n, s](const Rect& f) {
            float d = 132 * s;
            Rect c{f.cx() - d / 2, f.cy() - d / 2, d, d};
            R.shadow(c.offset(0, 6), d / 2, 24, Color::black(0.35f));
            R.rect(c, d / 2, Color::black(0.42f));
            R.rectBorder(c, d / 2, Color::black(0), 2, Color::white(0.55f));
            ts().drawIn(R, Bold, 72 * s, c.offset(0, -2), std::to_string(n), Color::white(), 1);
        });
        card.add(o);
    }
    wrapBox.add(card);
    col.add(wrapBox);
}

// What the preview says when there is no picture: no camera, busy, not allowed, unplugged...
void CameraApp::buildStateView(ui::Node& card) {
    auto& L = layout();
    using cam::State;
    const cam::Device* d = current();
    std::string name = d ? deviceName(*d) : "";
    std::string sym, title, hint, button, buttonHit;
    int glyph = 112;
    if (state_ == State::Opening) {
        title = trf("Starting “%1”…", name);
        sym = "video";
    } else if (devices_.empty() || state_ == State::Off) {
        sym = "video";
        title = tr("No Camera Connected");
        hint = lostName_.empty() ? tr("Connect a camera to your computer. It appears here as soon as it is plugged in.")
                                 : trf("“%1” was disconnected. Connect a camera to your computer to continue.", lostName_);
    } else {
        sym = "exclamationmark.triangle.fill";
        glyph = 106;
        button = tr("Try Again");
        buttonHit = "retry";
        switch (state_) {
        case State::Busy:
            title = tr("The Camera Is in Use");
            hint = trf("Another app is using “%1”. Quit that app, then try again.", name);
            break;
        case State::NoAccess:
            sym = "lock.fill";
            glyph = 131;
            title = tr("Camera Access Denied");
            hint = trf("You don't have permission to use “%1”. An administrator can add you to the “video” group.", name);
            break;
        case State::PrivacyOff:
            sym = "hand.raised.fill";
            glyph = 133;
            title = tr("Camera Access Is Turned Off");
            hint = tr("This app isn't allowed to use the camera. You can allow it in System Settings ▸ Privacy & Security ▸ Camera.");
            button = tr("Open Privacy & Security");
            buttonHit = "privacy";
            break;
        case State::Unsupported:
            title = tr("This Camera Isn't Supported");
            hint = trf("“%1” doesn't offer a picture format Camera can show (YUYV).", name);
            button.clear();
            break;
        case State::Stalled:
            title = tr("The Camera Isn't Sending Pictures");
            hint = trf("“%1” is on but sends nothing. If it has a privacy shutter or switch, open it.", name);
            break;
        default:
            title = tr("The Camera Couldn't Be Started");
            hint = cap_.detail();
            break;
        }
    }
    ui::Node& box = L.box().column().align(YGAlignCenter).gap(6).w(440);
    ui::Node& ic = L.box().size(56, 44).margin(YGEdgeBottom, 6);
    ic.onPaint([this, sym, glyph](const Rect& f) { symbol(f, sym, Color::white(0.45f), glyph); });
    box.add(ic);
    box.add(L.label(title, Semibold, 17, Color::white(0.92f), 1));
    if (!hint.empty())
        for (auto& l : wrap(hint, Regular, 12.5f, 420)) box.add(L.label(l, Regular, 12.5f, Color::white(0.6f), 1).h(17));
    if (!button.empty()) {
        box.add(L.box().h(8));
        glassButton(box, button, buttonHit);
    }
    card.add(box);
}

void CameraApp::glassButton(ui::Node& parent, const std::string& label, const std::string& hid) {
    auto& L = layout();
    auto& R = r();
    bool hot = hover() == hid;
    ui::Node& b = L.box().h(30).pad(16, 0).center().hit(hid);
    b.onPaint([&R, hot](const Rect& f) { R.rect(f, 15, Color::white(hot ? 0.26f : 0.18f)); });
    b.add(L.label(label, Medium, 13, Color::white()));
    parent.add(b);
}

void CameraApp::buildShutterRow(ui::Node& col) {
    auto& L = layout();
    auto& R = r();
    ui::Node& row = L.box().row().h(kShutterRowH).pad(12, 0).align(YGAlignCenter);
    row.onPaint([&R](const Rect&) { R.captureBackdrop(); });
    // left: the countdown switch
    {
        ui::Node& left = L.box().row().grow();
        YGNodeStyleSetFlexBasis(left.yg, 0);   // both sides the same width: the shutter stays in the middle
        bool on = countdownOn_, hot = hover() == "countdown";
        ui::Node& b = L.box().row().h(34).pad(14, 0).gap(7).align(YGAlignCenter).hit("countdown");
        b.onPaint([&R, on, hot](const Rect& f) {
            if (on) R.rect(f, f.h / 2, hot ? Color::rgb(30, 120, 255) : kAccent);
            else capsule(R, f, hot);
        });
        ui::Node& ic = L.box().size(15, 15);
        ic.onPaint([this, on](const Rect& f) { symbol(f, "clock.fill", on ? Color::white() : fg(0.85f), 0); });
        b.add(ic);
        b.add(L.label(tr("3-Second Countdown"), Medium, 12.5f, on ? Color::white() : kInk));
        left.add(b);
        row.add(left);
    }
    // the shutter: a red button in a ring, as Photo Booth's
    {
        bool en = live() || countStart_ >= 0, hot = hover() == "shutter" && en, counting = countStart_ >= 0;
        ui::Node& s = L.box().size(64, 64).hit(en ? "shutter" : "");
        s.onPaint([this, &R, en, hot, counting](const Rect& f) {
            R.rectBorder(f, f.w / 2, Color::black(0), 3, fg(en ? 0.85f : 0.25f));
            Rect in = f.inset(6);
            Color c = !en ? fg(0.14f) : hot ? Color::rgb(255, 92, 82) : kRed;
            R.rect(in, in.w / 2, c);
            if (counting) symbol(in.inset(17), "xmark", Color::white(), 118);
            else symbol({in.cx() - 12, in.cy() - 9.5f, 24, 19}, "camera.fill", en ? Color::white() : fg(0.35f), 0);
        });
        row.add(s);
    }
    // right: the photos folder
    {
        ui::Node& right = L.box().row().grow().justify(YGJustifyFlexEnd);
        YGNodeStyleSetFlexBasis(right.yg, 0);
        bool hot = hover() == "folder";
        ui::Node& b = L.box().size(34, 34).hit("folder");
        b.onPaint([this, &R, hot](const Rect& f) {
            capsule(R, f, hot);
            symbol(f.inset(9, 10), "folder.fill", fg(0.85f), 105);
        });
        right.add(b);
        row.add(right);
    }
    col.add(row);
}

void CameraApp::buildStrip(ui::Node& col) {
    auto& L = layout();
    auto& R = r();
    ui::Node& strip = L.box().h(kStripH).pad(12, 0).padEdge(YGEdgeBottom, 14).hit("strip");
    ui::Node& area = L.box().grow().clip().hit("strip");
    area.onPaint([&R](const Rect& f) { R.rect(f, 12, fg(0.045f)); });
    size_t n = pending_.size() + photos_.size();
    float stripW = window().w - 24;
    stripMax_ = std::max(0.f, n * (kThumbW + kThumbGap) + kThumbGap - stripW);
    stripScroll_ = std::clamp(stripScroll_, 0.f, stripMax_);
    if (n == 0) {
        area.center().add(L.label(tr("The photos you take appear here."), Regular, 12.5f, fg(0.4f)));
    } else {
        float sc = R.scale();
        for (size_t k = 0; k < n; k++) {
            float x = kThumbGap + k * (kThumbW + kThumbGap) - stripScroll_;
            if (x + kThumbW < 0 || x > stripW) continue;
            bool pend = k < pending_.size();
            size_t i = k - pending_.size();
            std::string path = pend ? pending_[k] : photos_[i];
            bool sel = !pend && path == selected_, hot = !pend && hover() == "photo:" + std::to_string(i);
            ui::Node& t = L.box().absolute(x, (kStripH - 14 - kThumbH) / 2).size(kThumbW, kThumbH);
            if (!pend) t.hit("photo:" + std::to_string(i));
            t.onPaint([this, &R, path, pend, sel, hot, sc](const Rect& f) {
                R.rect(f, 8, fg(0.08f));
                if (!pend) {
                    // decoded off the UI thread at the slot's size, the whole photo fitted in
                    gfx::Texture tx = R.loadImageAsync(path, (int)(f.w * sc), (int)(f.h * sc), true);
                    if (tx) {
                        float k = std::min(f.w / tx.w, f.h / tx.h);
                        R.image({f.cx() - tx.w * k / 2, f.cy() - tx.h * k / 2, tx.w * k, tx.h * k}, tx.id, 8);
                    }
                    if (hot) R.rect(f, 8, Color::white(0.12f));
                }
                if (sel) R.rectBorder(f.inset(-3), 11, Color::black(0), 2.5f, kAccent);
            });
            area.add(t);
        }
    }
    strip.add(area);
    col.add(strip);
}

void CameraApp::buildMenu(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.add(L.box().absolute(0, 0).size(W.w, W.h).hit("dismiss"));
    const float itemH = 22, sepH = 11;
    float w = 0, h = 12;
    for (auto& c : menu_.items) {
        if (!c.sep) w = std::max(w, ts().measure(Regular, 13, c.label));
        h += c.sep ? sepH : itemH;
    }
    w = std::max(w + 52, 180.f);
    float x = std::clamp(menu_.x - W.x, 8.f, W.w - w - 8);
    float y = menu_.y - W.y;
    if (y + h > W.h - 8) y = std::max(8.f, y - h);
    ui::Node& menu = L.box().absolute(x, y).size(w, h).column().pad(6);
    menu.onPaint([&R](const Rect& f) { popoverGlass(R, f, kMenuR); });
    for (size_t i = 0; i < menu_.items.size(); i++) {
        const CItem& c = menu_.items[i];
        if (c.sep) {
            ui::Node& s = L.box().h(sepH);
            s.onPaint([&R](const Rect& f) { R.rect({f.x + 10, f.cy(), f.w - 20, 1}, 0, fg(0.12f)); });
            menu.add(s);
            continue;
        }
        std::string hid = c.disabled ? "" : "cm:" + std::to_string(i);
        bool hot = !hid.empty() && hover() == hid, checked = c.checked;
        ui::Node& it = L.box().row().h(itemH).align(YGAlignCenter).hit(hid.empty() ? "dismiss" : hid);
        it.onPaint([this, &R, hot, checked](const Rect& f) {
            if (hot) R.rect(f, kMenuHiR, kMenuAccent);
            if (checked) symbol({f.x + 7, f.cy() - 5.5f, 12, 11}, "checkmark", hot ? Color::white() : kInk, 0);
        });
        it.add(L.box().w(24));
        it.add(L.label(c.label, Regular, 13, c.disabled ? fg(0.3f) : hot ? Color::white() : kInk));
        menu.add(it);
    }
    root.add(menu);
}

void CameraApp::buildAlert(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("dismiss-alert").fade(alertShown_.alpha).inert(!alertShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    ui::Node& card = L.box().column().w(360).pad(20, 18).gap(6);
    card.zoom(alertShown_.zoom);
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    for (auto& l : wrap(alert_.title, Bold, 13.5f, 320)) card.add(L.label(l, Bold, 13.5f, kInk).h(18));
    if (!alert_.msg.empty())
        for (auto& l : wrap(alert_.msg, Regular, 12, 320)) card.add(L.label(l, Regular, 12, fg(0.75f)).h(16));
    ui::Node& btns = L.box().row().justify(YGJustifyFlexEnd).margin(YGEdgeTop, 12);
    bool hot = hover() == "alert:ok";
    ui::Node& b = L.box().h(26).pad(18, 0).center().hit("alert:ok");
    b.onPaint([&R, hot](const Rect& f) { R.rect(f, 8, hot ? Color::rgb(30, 120, 255) : kAccent); });
    b.add(L.label(tr("OK"), Medium, 13, Color::white()));
    btns.add(b);
    card.add(btns);
    dim.add(card);
    root.add(dim);
}

} // namespace

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    CameraApp app;
    return app.run(argc, argv);
}
