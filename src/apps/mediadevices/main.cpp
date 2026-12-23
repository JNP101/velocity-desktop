// velocity-mediadevices: Media Device Manager. The computer's sound cards, MIDI devices, cameras and
// capture cards, each with its maker and model and everything the kernel tells about it, in three tabs:
//   Audio               the sound server (default devices, sample rate and buffer size), every ALSA
//                       card (hw:N): codecs, PCMs, the mixer, and its outputs and inputs with volume,
//                       mute, port and profile; Bluetooth audio; virtual devices made here
//                       (Multi-Output Device, Virtual Cable, Loopback)
//   MIDI                the sequencer's devices and programs, their ports and connections (made and
//                       undone here), a test note, what the selected one plays (a monitor); virtual
//                       MIDI ports (velocity-mediadevices --virtual-midi, a user service)
//   Cameras & Capture   the V4L2 devices: webcams, built-in MIPI cameras, capture cards, virtual
//                       cameras; formats, sizes and frame rates, inputs and signal; the controls,
//                       changed here; a preview
// Devices coming and going show up by themselves (inotify on /dev, the sequencer's announcements).
//
//   velocity-mediadevices [audio|midi|video]
#include "devices.h"

#include "../camera/capture.h"
#include "sphere/app.h"
#include "sphere/system.h"

#include <sys/inotify.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

using namespace sphere;
using namespace text;

namespace {

enum { ActCopy = 1, ActCopyDevice, ActRefresh, ActPreview, ActClearMidi, ActTab = 20, ActAdd = 40 };

constexpr float kToolbarH = 52, kSideW = 250, kPadX = 24;
constexpr float kSize = 12, kLineH = 16, kRowPadY = 6, kHeadH = 30, kButtonW = 74;
constexpr int kMaxLines = 16;
const char* kTabNames[] = {N_("Audio"), N_("MIDI"), N_("Cameras & Capture")};
const char* kTabArgs[] = {"audio", "midi", "video"};
const char* kTabSyms[] = {"speaker.wave.2.fill", "pianokeys", "web.camera"};

class MediaDevices : public App {
public:
    MediaDevices() : App(*findApp("mediadevices"), 1000, 660) { setMinSize(740, 460); }
    ~MediaDevices() override {
        if (inotify_ >= 0) close(inotify_);
    }

protected:
    void started(const std::vector<std::string>& args) override;
    void languageChanged() override {
        setTitle(tr("Media Device Manager"));
        refreshAll();
    }
    void tick() override;
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void scroll(const std::string& hit, float dy) override;
    void drag(float x, float y) override;
    void release() override;
    bool key(const platform::InputEvent& e) override;
    std::vector<Menu> menus() override;
    void action(int id) override;

private:
    int tab_ = mdev::TAudio;
    std::vector<mdev::Device> lists_[mdev::TabCount];
    std::string sel_[mdev::TabCount];
    int rowSel_ = -1;   // group << 16 | row
    float sideScroll_ = 0, sideMax_ = 0, mainScroll_ = 0, mainMax_ = 0;
    std::vector<mdev::Group> shown_;   // the groups as last laid out (with the MIDI activity)
    std::string status_;               // a line under the header (what "Use" did)

    int inotify_ = -1;
    float rescanAt_ = -1;

    // a menu over the window: a Choice row's options (control set) or a button's items
    struct Popup {
        bool open = false;
        std::vector<mdev::Act> items;
        std::string control;
        Rect anchor;
        int sel = -1;
    };
    Popup popup_;
    float popupScroll_ = 0, popupMax_ = 0;
    std::map<std::string, Rect> rects_;   // the controls as last painted, by hit (for menus and sliders)
    std::string drag_;                    // the slider being moved: its hit
    std::string pendingSel_;              // a device just made, to show once the scan finds it
    float pendingUntil_ = 0;
    float lastPoll_ = 0;
    std::string polledDevices_, polledState_;

    mdev::MidiMonitor midi_;
    bool midiOk_ = false;
    uint64_t midiSeen_ = 0;

    // the preview (Cameras & Capture)
    cam::Capture cap_;
    std::string previewKey_;
    cam::Frame frame_;
    bool texDirty_ = false;
    GLuint tex_ = 0;
    int texW_ = 0, texH_ = 0;

    mdev::Device* current() {
        for (auto& d : lists_[tab_])
            if (d.key == sel_[tab_]) return &d;
        return nullptr;
    }
    void ensureDescribed() {
        if (mdev::Device* d = current(); d && !d->described) mdev::describe((mdev::Tab)tab_, *d);
    }
    void rescan(int t);
    void refreshAll();
    void select(const std::string& key);
    void setTab(int t);
    void step(int d);
    void listenMidi();
    void stopPreview();
    void startPreview();
    void onCapture();
    void uploadFrame();
    void useAlsa(const std::string& a);
    const mdev::Row* rowOf(const std::string& hit, size_t skip);
    void perform(const mdev::Act& a, const std::string& hit);
    void runCommand(const std::string& a);
    void setControl(const mdev::Row& row, float level, const std::string& choice);
    void afterChange(const std::string& select);
    void openPopup(std::vector<mdev::Act> items, const std::string& control, const Rect& anchor);
    void buildPopup(ui::Node& root);
    std::string deviceText();
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);
    void buildSidebar(ui::Node& root, bool focused);
    void buildToolbar(ui::Node& tb);
    void buildMain(ui::Node& view, float width, float height, bool focused);
};

// ------------------------------------------------------------------------------------- the lists

void MediaDevices::started(const std::vector<std::string>& args) {
    setTitle(tr("Media Device Manager"));
    for (int t = 0; t < mdev::TabCount; t++)
        if (!args.empty() && args[0] == kTabArgs[t]) tab_ = t;

    midiOk_ = midi_.open();
    if (midiOk_)
        watchFd(midi_.fd(), [this] {
            if (midi_.drain()) rescanAt_ = now() + 0.3f;   // a client or port came or went
            if (tab_ == mdev::TMidi && midi_.count() != midiSeen_) {
                midiSeen_ = midi_.count();
                redraw();
            }
        });
    watchFd(cap_.fd(), [this] { onCapture(); });

    // hot-plug: udev makes and removes /dev/video*, /dev/media*, /dev/snd/*
    inotify_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_ >= 0) {
        inotify_add_watch(inotify_, "/dev", IN_CREATE | IN_DELETE);
        inotify_add_watch(inotify_, "/dev/snd", IN_CREATE | IN_DELETE);
        watchFd(inotify_, [this] {
            alignas(inotify_event) char buf[4096];
            ssize_t n;
            bool media = false;
            while ((n = read(inotify_, buf, sizeof buf)) > 0)
                for (char* p = buf; p < buf + n;) {
                    auto* ev = (inotify_event*)p;
                    std::string name = ev->len ? ev->name : "";
                    if (name.rfind("video", 0) == 0 || name.rfind("media", 0) == 0 || name.rfind("pcm", 0) == 0 ||
                        name.rfind("control", 0) == 0 || name.rfind("midi", 0) == 0 || name == "snd" ||
                        name.rfind("v4l-subdev", 0) == 0)
                        media = true;
                    p += sizeof(inotify_event) + ev->len;
                }
            // a device makes several nodes and udev needs a moment for their permissions: once, a bit later
            if (media) rescanAt_ = now() + 0.6f;
        });
    }
    refreshAll();
}

void MediaDevices::tick() {
    if (rescanAt_ >= 0 && now() >= rescanAt_) {
        rescanAt_ = -1;
        refreshAll();
    }
    // the sound server changes by itself (another app's volume, headphones plugged in): every 2 s, while
    // nothing is being moved here
    if (tab_ == mdev::TAudio && drag_.empty() && !popup_.open && !dialogOpen() && now() - lastPoll_ > 2) {
        lastPoll_ = now();
        std::string devices, state;
        mdev::audioPoll(devices, state);
        if (devices != polledDevices_ && !polledDevices_.empty()) {
            rescan(mdev::TAudio);
            ensureDescribed();
            redraw();
        } else if (state != polledState_ && !polledState_.empty()) {
            if (mdev::Device* d = current()) {
                mdev::describe(mdev::TAudio, *d);
                redraw();
            }
        }
        polledDevices_ = devices;
        polledState_ = state;
    }
}

void MediaDevices::rescan(int t) {
    lists_[t] = mdev::scan((mdev::Tab)t);
    if (t == tab_ && !pendingSel_.empty()) {
        for (auto& d : lists_[t])
            if (d.key == pendingSel_) {
                sel_[t] = pendingSel_;
                pendingSel_.clear();
            }
        if (now() > pendingUntil_) pendingSel_.clear();
    }
    bool still = false;
    for (auto& d : lists_[t]) still = still || d.key == sel_[t];
    if (!still) sel_[t] = lists_[t].empty() ? "" : lists_[t][0].key;
}

void MediaDevices::refreshAll() {
    for (int t = 0; t < mdev::TabCount; t++) rescan(t);
    ensureDescribed();
    if (!previewKey_.empty()) {
        bool there = false;
        for (auto& d : lists_[mdev::TVideo]) there = there || (d.key == previewKey_ && !d.capturePath.empty());
        if (!there) stopPreview();
    }
    listenMidi();
    redraw();
}

void MediaDevices::select(const std::string& key) {
    if (key == sel_[tab_]) return;
    sel_[tab_] = key;
    rowSel_ = -1;
    mainScroll_ = 0;
    status_.clear();
    if (tab_ == mdev::TVideo && previewKey_ != key) stopPreview();
    ensureDescribed();
    listenMidi();
    redraw();
}

void MediaDevices::setTab(int t) {
    if (t < 0 || t >= mdev::TabCount || t == tab_) return;
    tab_ = t;
    rowSel_ = -1;
    mainScroll_ = 0;
    sideScroll_ = 0;
    status_.clear();
    if (tab_ != mdev::TVideo) stopPreview();
    ensureDescribed();
    listenMidi();
    redraw();
}

void MediaDevices::step(int d) {
    auto& l = lists_[tab_];
    if (l.empty()) return;
    int i = 0;
    for (size_t k = 0; k < l.size(); k++)
        if (l[k].key == sel_[tab_]) i = (int)k;
    select(l[std::clamp(i + d, 0, (int)l.size() - 1)].key);
}

// the monitor listens to the device shown on the MIDI tab, to nothing elsewhere
void MediaDevices::listenMidi() {
    if (!midiOk_) return;
    const mdev::Device* d = tab_ == mdev::TMidi ? current() : nullptr;
    midi_.listen(d ? d->sources : std::vector<std::pair<int, int>>{});
}

// ------------------------------------------------------------------------------------- the preview

void MediaDevices::startPreview() {
    mdev::Device* d = current();
    if (!d || d->capturePath.empty()) return;
    cam::Device cd;
    cd.path = d->capturePath;
    cd.name = d->captureName;
    cd.bus = d->captureBus;
    previewKey_ = d->key;
    frame_.w = 0;
    cap_.setMirror(false);
    cap_.start(cd);
    redraw();
}

void MediaDevices::stopPreview() {
    if (previewKey_.empty()) return;
    cap_.stop();
    previewKey_.clear();
    frame_.w = 0;
    redraw();
}

void MediaDevices::onCapture() {
    cap_.wake();
    if (cap_.take(frame_)) texDirty_ = true;
    if (cap_.state() == cam::State::Unplugged) {
        cap_.stop();
        rescanAt_ = now() + 0.3f;
    }
    redraw();
}

void MediaDevices::uploadFrame() {
    if (!texDirty_ || frame_.w <= 0) return;
    texDirty_ = false;
    r().flush();
    if (!tex_) {
        glGenTextures(1, &tex_);
        glBindTexture(GL_TEXTURE_2D, tex_);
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

// ------------------------------------------------------------------------------------- building

void MediaDevices::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.row().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });
    root.add(L.box().absolute(0, 0).size(W.w, kToolbarH).hit("title"));
    buildSidebar(root, focused);

    ui::Node& content = L.box().column().grow().shrink(1);
    ui::Node& stack = L.box().grow().shrink(1);
    ui::Node& view = L.box().absolute(0, 0).wPct(100).hPct(100).clip().hit("main");
    buildMain(view, W.w - kSideW, W.h, focused);
    stack.add(view);
    ui::Node& overlay = L.box().absolute(0, 0).wPct(100).h(kToolbarH).column();
    overlay.onPaint([&R](const Rect& f) {
        scrollEdge(R, {f.x, f.y, f.w, f.h + 8}, kContent, 0);
        R.captureBackdrop();
    });
    ui::Node& tb = L.box().row().h(kToolbarH).padEdge(YGEdgeLeft, 14).padEdge(YGEdgeRight, 12).gap(10)
                       .align(YGAlignCenter).hit("title");
    buildToolbar(tb);
    overlay.add(tb);
    stack.add(overlay);
    content.add(stack);
    root.add(content);
    if (popup_.open) buildPopup(root);
}

void MediaDevices::buildPopup(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.add(L.box().absolute(0, 0).size(W.w, W.h).hit("dismiss"));
    const float itemH = 24;
    float w = 0;
    for (auto& o : popup_.items) w = std::max(w, ts().measure(Regular, 13, o.label));
    w = std::min(std::max(w + 48, popup_.anchor.w + 14), W.w - 16);
    float full = popup_.items.size() * itemH + 12;
    float h = std::min(full, W.h - 16);
    popupMax_ = full - h;
    // a choice opens with the chosen item over the button, a button's menu under it
    float want = popup_.control.empty() ? popup_.anchor.bottom() + 4 : popup_.anchor.y - 6 - std::max(0, popup_.sel) * itemH;
    float y = std::clamp(want, W.y + 8, W.bottom() - h - 8);
    if (popupScroll_ < 0) popupScroll_ = popup_.control.empty() ? 0 : std::clamp(y - want, 0.f, popupMax_);
    float x = std::clamp(popup_.control.empty() ? popup_.anchor.right() - w : popup_.anchor.x - 24, W.x + 8,
                         W.right() - w - 8);
    ui::Node& menu = L.box().absolute(x - W.x, y - W.y).size(w, h).column().pad(6).clip();
    ui::Node& items = L.box().column().shrink(0).margin(YGEdgeTop, -popupScroll_);
    menu.onPaint([&R](const Rect& f) { popoverGlass(R, f, kMenuR); });
    for (size_t i = 0; i < popup_.items.size(); i++) {
        std::string hid = "opt:" + std::to_string(i);
        bool hot = hover() == hid, sel = popup_.items[i].checked;
        ui::Node& it = L.box().row().h(itemH).align(YGAlignCenter).hit(hid);
        it.onPaint([this, &R, hot, sel](const Rect& f) {
            if (hot) R.rect(f, kMenuHiR, kMenuAccent);
            if (sel) symbol({f.x + 7, f.cy() - 5.5f, 12, 11}, "checkmark", hot ? Color::white() : kInk, 0);
        });
        it.add(L.box().w(24));
        Color c = hot ? Color::white() : popup_.items[i].destructive ? Color::rgb(255, 92, 80) : kInk;
        it.add(L.label(ts().ellipsize(Regular, 13, popup_.items[i].label, w - 40), Regular, 13, c));
        items.add(it);
    }
    menu.add(items);
    root.add(menu);
}

void MediaDevices::buildSidebar(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    ui::Node& outer = L.box().w(kSideW).pad(kSideInset);
    ui::Node& panel = L.box().column().grow().shrink(1).padEdge(YGEdgeTop, kToolbarH - kSideInset);
    bool see = seeThrough();
    panel.onPaint([&R, focused, see](const Rect& f) { sidebarPanel(R, f, focused, see); });
    ui::Node& sv = L.box().column().grow().shrink(1).clip().hit("sidebar");
    sideScroll_ = std::min(sideScroll_, sideMax_);
    ui::Node& side = L.box().column().shift(0, -std::round(sideScroll_)).pad(6, 0).padEdge(YGEdgeBottom, 8);
    int section = -1;
    for (const auto& d : lists_[tab_]) {
        if (d.section != section) {
            ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter)
                               .margin(YGEdgeTop, section < 0 ? 2 : 13);
            section = d.section;
            hd.add(L.label(mdev::sectionName(section), Semibold, 11, fg(0.38f)));
            side.add(hd);
        }
        std::string hid = "side:" + d.key;
        bool sel = sel_[tab_] == d.key, hot = hover() == hid, white = sel && focused;
        ui::Node& row = L.box().row().h(44).pad(8, 0).gap(9).align(YGAlignCenter).hit(hid);
        row.onPaint([&R, sel, hot, focused](const Rect& f) {
            Rect r = f.inset(0, 1);
            if (sel) R.rect(r, 10, focused ? Color{kAccent.r, kAccent.g, kAccent.b, 0.9f} : fg(0.12f));
            else if (hot) R.rect(r, 10, kHover);
        });
        ui::Node& ic = L.box().size(20, 20);
        std::string sym = d.sym;
        ic.onPaint([this, sym, white](const Rect& f) { symbol(f.inset(0.5f), sym, white ? Color::white() : kAccent, 0); });
        row.add(ic);
        ui::Node& txt = L.box().column().grow().shrink(1).justify(YGJustifyCenter);
        txt.add(L.label(d.name, Medium, 13, white ? Color::white() : kInk).shrink(1));
        std::string second = d.vendor.empty() ? d.line : d.line.empty() ? d.vendor : d.vendor + " · " + d.line;
        if (!second.empty())
            txt.add(L.label(second, Regular, 11, white ? Color::white(0.8f) : kInk2).shrink(1));
        row.add(txt);
        side.add(row);
    }
    if (lists_[tab_].empty()) {
        static const char* none[] = {N_("No sound cards"), N_("No MIDI devices"), N_("No cameras or capture cards")};
        ui::Node& e = L.box().h(60).center();
        e.add(L.label(tr(none[tab_]), Regular, 12, kInk2));
        side.add(e);
    }
    sv.add(side);
    sv.onPaintAfter([this, &side](const Rect& f) {
        sideMax_ = std::max(0.f, side.frame.h - f.h);
        if (sideScroll_ > sideMax_) {
            sideScroll_ = sideMax_;
            redraw();
        }
    });
    panel.add(sv);
    outer.add(panel);
    root.add(outer);
}

void MediaDevices::buildToolbar(ui::Node& tb) {
    auto& L = layout();
    auto& R = r();
    ui::Node& title = L.box().column().grow().shrink(1).justify(YGJustifyCenter);
    YGNodeStyleSetFlexBasis(title.yg, 0);   // as wide as the right side: the tabs stay in the middle
    title.add(L.label(tr("Media Device Manager"), kTitleFont, 15, kInk).shrink(1));
    int n = (int)lists_[tab_].size();
    title.add(L.label(trn("%1 device", "%1 devices", n), Regular, 11, kInk2).shrink(1));
    tb.add(title);
    // the tabs
    ui::Node& seg = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    seg.onPaint([&R](const Rect& f) { capsule(R, f); });
    for (int t = 0; t < mdev::TabCount; t++) {
        std::string hid = "tab:" + std::to_string(t);
        bool on = tab_ == t, hot = hover() == hid;
        const std::string& name = tr(kTabNames[t]);
        float w = ts().measure(Medium, 12.5f, name) + 48;
        ui::Node& b = L.box().row().size(w, 30).center().gap(6).hit(hid);
        b.onPaint([&R, on, hot](const Rect& f) {
            if (on) R.rect(f, 15, fg(0.16f));
            else if (hot) R.rect(f, 15, fg(0.08f));
        });
        ui::Node& ic = L.box().size(14, 14);
        std::string sym = kTabSyms[t];
        ic.onPaint([this, sym, on](const Rect& f) { symbol(f, sym, on ? kInk : fg(0.7f), 0); });
        b.add(ic);
        b.add(L.label(name, on ? Semibold : Medium, 12.5f, on ? kInk : fg(0.75f)));
        seg.add(b);
    }
    tb.add(seg);
    ui::Node& right = L.box().row().grow().shrink(1).justify(YGJustifyFlexEnd);
    YGNodeStyleSetFlexBasis(right.yg, 0);
    ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    c.onPaint([&R](const Rect& f) { capsule(R, f); });
    std::vector<std::pair<const char*, const char*>> tools;
    if (!mdev::addMenu((mdev::Tab)tab_).empty()) tools.push_back({"tb:add", "plus"});
    tools.push_back({"tb:copy", "doc.on.doc"});
    tools.push_back({"tb:refresh", "arrow.clockwise"});
    for (auto [hid, sym] : tools) {
        std::string h = hid, s = sym;
        bool hot = hover() == h;
        ui::Node& b = L.box().size(40, 30).center().hit(h);
        b.onPaint([this, &R, h, s, hot](const Rect& f) {
            rects_[h] = f;
            if (hot) R.rect(f, 15, fg(0.09f));
            symbol(f.inset(11, 7.5f), s, fg(0.92f), 0);
        });
        c.add(b);
    }
    right.add(c);
    tb.add(right);
}

// words in lines no wider than maxW; "\n" starts a new line
std::vector<std::string> MediaDevices::wrap(const std::string& s, Font f, float size, float maxW) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t nl = s.find('\n', start);
        std::string para = s.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        std::string cur;
        size_t i = 0;
        bool any = false;
        while (i <= para.size()) {
            size_t sp = para.find(' ', i);
            std::string word = para.substr(i, sp == std::string::npos ? std::string::npos : sp - i);
            // a word wider than the line (a long device name): broken where it reaches the edge
            while (ts().measure(f, size, word) > maxW && word.size() > 1) {
                if (!cur.empty()) {
                    out.push_back(cur);
                    any = true;
                    cur.clear();
                }
                size_t cut = 1;
                for (size_t k = 1; k <= word.size(); k++) {
                    if (k < word.size() && ((unsigned char)word[k] & 0xC0) == 0x80) continue;   // inside a character
                    if (ts().measure(f, size, word.substr(0, k)) > maxW) break;
                    cut = k;
                }
                out.push_back(word.substr(0, cut));
                any = true;
                word.erase(0, cut);
            }
            std::string trial = cur.empty() ? word : cur + " " + word;
            if (!cur.empty() && ts().measure(f, size, trial) > maxW) {
                out.push_back(cur);
                any = true;
                cur = word;
            } else {
                cur = trial;
            }
            if (sp == std::string::npos) break;
            i = sp + 1;
        }
        if (!cur.empty() || !any) out.push_back(cur);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

void MediaDevices::buildMain(ui::Node& view, float width, float height, bool focused) {
    auto& L = layout();
    auto& R = r();
    const float x = kPadX, w = std::max(240.f, width - 2 * kPadX);
    mainScroll_ = std::clamp(mainScroll_, 0.f, mainMax_);
    const float top = mainScroll_, bottom = mainScroll_ + height;
    auto place = [&](float y, float h) -> ui::Node* {
        if (y + h < top - 40 || y > bottom + 40) return nullptr;
        ui::Node& n = L.box().absolute(x, y - mainScroll_).size(w, h);
        view.add(n);
        return &n;
    };
    float y = kToolbarH + 16;
    mdev::Device* d = current();
    shown_.clear();
    if (!d) {
        static const char* none[] = {
            N_("No sound cards were found. ALSA lists none: the sound driver may not be loaded."),
            N_("No MIDI devices are connected. Plug in a MIDI keyboard or interface and it shows up here."),
            N_("No cameras or capture cards are connected.")};
        auto lines = wrap(tr(none[tab_]), Regular, 13, w - 40);
        if (ui::Node* n = place(height / 2 - 60, 80 + lines.size() * 18)) {
            std::string sym = kTabSyms[tab_];
            n->onPaint([this, &R, lines, sym](const Rect& f) {
                symbol({f.cx() - 18, f.y, 36, 36}, sym, fg(0.3f), 0);
                for (size_t i = 0; i < lines.size(); i++) {
                    float tw = ts().measure(Regular, 13, lines[i]);
                    ts().draw(R, Regular, 13, f.cx() - tw / 2, f.y + 52 + i * 18, lines[i], kInk2);
                }
            });
        }
        mainMax_ = 0;
        return;
    }

    // the header: the device, its maker, and what can be done with it
    std::vector<std::pair<std::string, std::string>> buttons;   // hit, label
    if (tab_ == mdev::TVideo && !d->capturePath.empty())
        buttons.push_back({"btn:preview", previewKey_ == d->key ? tr("Stop Preview") : tr("Preview")});
    if (tab_ == mdev::TMidi && !d->sources.empty() && midiOk_) buttons.push_back({"btn:clearmidi", tr("Clear Activity")});
    if (ui::Node* n = place(y, 52)) {
        std::string sym = d->sym, name = d->name;
        std::string sub = d->vendor.empty() ? d->line : d->line.empty() ? d->vendor : d->vendor + " · " + d->line;
        float bw = 0;
        for (auto& b : buttons) bw += ts().measure(Medium, 12.5f, b.second) + 30 + 8;
        n->onPaint([this, &R, sym, name, sub, bw](const Rect& f) {
            Rect ic{f.x, f.y + 2, 48, 48};
            R.rect(ic, 12, kAccent.alpha(0.14f));
            symbol(ic.inset(11), sym, kAccent, 0);
            float tw = f.w - 62 - bw - 8;
            ts().draw(R, kTitleFont, 20, f.x + 62, f.y + (sub.empty() ? 13 : 4), ts().ellipsize(kTitleFont, 20, name, tw), kInk);
            ts().draw(R, Regular, 12.5f, f.x + 62, f.y + 31, ts().ellipsize(Regular, 12.5f, sub, tw), kInk2);
        });
        float bx = x + w;
        for (auto it = buttons.rbegin(); it != buttons.rend(); ++it) {
            float bwid = ts().measure(Medium, 12.5f, it->second) + 30;
            bx -= bwid;
            std::string hid = it->first, label = it->second;
            bool hot = hover() == hid;
            ui::Node& b = L.box().absolute(bx, y + 12 - mainScroll_).size(bwid, 28).hit(hid);
            b.onPaint([this, &R, label, hot](const Rect& f) {
                glassControl(R, f, 14, hot);
                float tw = ts().measure(Medium, 12.5f, label);
                ts().draw(R, Medium, 12.5f, f.cx() - tw / 2, f.y + 6, label, kInk);
            });
            view.add(b);
            bx -= 8;
        }
    }
    y += 52 + 12;
    if (!status_.empty()) {
        auto lines = wrap(status_, Regular, 12, w - 8);
        if (ui::Node* n = place(y, lines.size() * 16))
            n->onPaint([this, &R, lines](const Rect& f) {
                for (size_t i = 0; i < lines.size(); i++)
                    ts().draw(R, Regular, 12, f.x + 4, f.y + i * 16, lines[i], Color::rgb(255, 120, 110));
            });
        y += lines.size() * 16 + 8;
    }
    y += 8;

    // the preview
    if (tab_ == mdev::TVideo && previewKey_ == d->key) {
        float ph = std::min(w * 9 / 16, 380.f);
        if (ui::Node* n = place(y, ph)) {
            n->clip();
            n->onPaint([this, &R](const Rect& f) {
                R.rect(f, 14, Color::rgb(10, 10, 12));
                cam::State st = cap_.state();
                if ((st == cam::State::Streaming || st == cam::State::Stalled) && frame_.w > 0) {
                    uploadFrame();
                    if (tex_) {
                        float k = std::min(f.w / texW_, f.h / texH_);
                        R.image({f.cx() - texW_ * k / 2, f.cy() - texH_ * k / 2, texW_ * k, texH_ * k}, tex_, 14);
                    }
                    std::string info = cap_.detail();   // "1280x720 YUYV, 30 fps"
                    if (info.empty()) info = std::to_string(frame_.w) + "×" + std::to_string(frame_.h);
                    float tw = ts().measure(Medium, 11, info);
                    Rect pill{f.x + 10, f.bottom() - 30, tw + 18, 20};
                    R.rect(pill, 10, Color{0, 0, 0, 0.55f});
                    ts().draw(R, Medium, 11, pill.x + 9, pill.y + 3, info, Color::white(0.9f));
                    return;
                }
                std::string msg;
                switch (st) {
                case cam::State::Opening: msg = tr("Opening…"); break;
                case cam::State::Busy: msg = tr("Another app is using this device."); break;
                case cam::State::NoAccess: msg = tr("No permission to open this device."); break;
                case cam::State::PrivacyOff: msg = tr("Camera access is turned off in Privacy & Security."); break;
                case cam::State::Unsupported:
                    msg = tr("The preview shows YUYV video only, and this device doesn't offer it.");
                    break;
                case cam::State::Unplugged: msg = tr("The device was disconnected."); break;
                case cam::State::Failed: msg = trf("The device failed: %1", cap_.detail()); break;
                default: msg = tr("Waiting for a picture…"); break;
                }
                float tw = ts().measure(Regular, 13, msg);
                ts().draw(R, Regular, 13, f.cx() - tw / 2, f.cy() - 8, msg, Color::white(0.6f));
            });
        }
        y += ph + 22;
    }

    // the groups; on the MIDI tab the activity comes right after the device
    shown_ = d->groups;
    if (tab_ == mdev::TMidi && !d->sources.empty() && midiOk_) {
        mdev::Group act{tr("Activity"), trf("%1 events", (long long)midi_.count()), {}};
        int k = 0;
        for (const auto& e : midi_.events()) {
            if (k++ >= 40) break;
            char t[32];
            snprintf(t, sizeof t, "%.3f", e.t);
            // the port only when there is more than one to tell apart
            mdev::Row r{t, d->sources.size() > 1 ? e.text + "   ·   " + e.port : e.text};
            r.mono = true;
            act.rows.push_back(r);
        }
        if (act.rows.empty()) act.rows.push_back({"", tr("Play a note or move a control on the device: it shows up here.")});
        shown_.insert(shown_.begin() + std::min<size_t>(1, shown_.size()), act);
    }
    const float labelW = std::clamp(w * 0.30f, 120.f, 220.f), valueX = 14 + labelW + 16;
    auto actW = [this](const mdev::Act& a) { return ts().measure(Medium, 12, a.label) + 26; };
    for (size_t gi = 0; gi < shown_.size(); gi++) {
        const auto& g = shown_[gi];
        if (!g.title.empty()) {
            if (ui::Node* n = place(y, kHeadH - 6)) {
                std::string t = g.title, det = g.detail;
                n->onPaint([this, &R, t, det](const Rect& f) {
                    float dw = det.empty() ? 0 : std::min(f.w * 0.4f, ts().measure(Regular, 12, det));
                    ts().draw(R, Semibold, 13, f.x + 4, f.y + 3, ts().ellipsize(Semibold, 13, t, f.w - dw - 20), kInk);
                    if (!det.empty())
                        ts().draw(R, Regular, 12, f.right() - 4 - dw, f.y + 4, ts().ellipsize(Regular, 12, det, dw), kInk2);
                });
            }
            y += kHeadH;
        }
        // each row: what its buttons (or badge) take on the right, and its value in lines
        std::vector<std::vector<std::string>> vals;
        std::vector<float> rightW;
        float boxH = 4;
        for (const auto& row : g.rows) {
            float rw = 0;
            for (const auto& a : row.acts) rw += actW(a) + 6;
            if (!row.badge.empty()) rw += ts().measure(Semibold, 11, row.badge) + 16 + 6;
            if (rw > 0) rw += 4;
            rightW.push_back(rw);
            // a row without a label: its text from the left edge
            float vx = row.label.empty() && row.kind == mdev::Row::Text ? 14 : valueX;
            float valueW = std::max(60.f, w - vx - 14 - rw);
            std::string text = row.value;
            if (row.kind == mdev::Row::Slider || row.kind == mdev::Row::Choice) text.clear();   // beside the control
            if (row.kind == mdev::Row::Text && text.empty()) text = "—";
            vals.push_back(text.empty() ? std::vector<std::string>{""} : wrap(text, row.mono ? Mono : Regular, kSize, valueW));
            if (vals.back().size() > (size_t)kMaxLines) vals.back().resize(kMaxLines);
            boxH += vals.back().size() * kLineH + 2 * kRowPadY;
        }
        boxH += 4;
        if (ui::Node* n = place(y, boxH)) n->onPaint([&R](const Rect& f) { R.rect(f, 12, fg(0.045f)); });
        float ry = y + 4;
        for (size_t ri = 0; ri < g.rows.size(); ri++) {
            const auto& row = g.rows[ri];
            float rh = vals[ri].size() * kLineH + 2 * kRowPadY;
            int id = (int)gi << 16 | (int)ri;
            std::string sid = std::to_string(id);
            if (ui::Node* n = place(ry, rh)) {
                n->hit("row:" + sid);
                bool sel = rowSel_ == id, last = ri + 1 == g.rows.size();
                std::string label = row.label, badge = row.badge;
                bool mono = row.mono, en = row.enabled;
                float vx = row.label.empty() && row.kind == mdev::Row::Text ? 14 : valueX;
                float textX = row.kind == mdev::Row::Toggle ? valueX + 48 : vx;
                if (row.kind == mdev::Row::Slider) textX = -1;   // drawn by the slider
                std::vector<std::string> v = vals[ri];
                float rw = rightW[ri];
                n->onPaint([this, &R, label, v, sel, last, focused, labelW, textX, mono, badge, en, rw](const Rect& f) {
                    if (sel) R.rect(f.inset(4, 0), 8, focused ? kAccent.alpha(0.9f) : fg(0.12f));
                    else if (!last) R.rect({f.x + 14, f.bottom() - 0.5f, f.w - 28, 1}, 0, kLine);
                    Color lc = sel && focused ? Color::white(0.85f) : kInk2, vc = sel && focused ? Color::white() : kInk;
                    if (!en) vc = vc.alpha(0.45f);
                    Font lf = mono ? Mono : Medium;
                    ts().draw(R, lf, kSize, f.x + 14, f.y + kRowPadY, ts().ellipsize(lf, kSize, label, labelW), lc);
                    if (textX >= 0)
                        for (size_t i = 0; i < v.size(); i++)
                            ts().draw(R, mono ? Mono : Regular, kSize, f.x + textX, f.y + kRowPadY + i * kLineH, v[i], vc);
                    if (!badge.empty()) {
                        float bw = ts().measure(Semibold, 11, badge) + 16;
                        Rect b{f.right() - 14 - bw, f.y + kRowPadY - 1, bw, 18};
                        if (rw > bw + 10) b.x = f.right() - 10 - rw;   // left of the buttons
                        R.rect(b, 9, sel && focused ? Color::white(0.25f) : kAccent.alpha(0.18f));
                        ts().draw(R, Semibold, 11, b.x + 8, b.y + 2.5f, badge, sel && focused ? Color::white() : kAccent);
                    }
                });
                const float cy = ry + kRowPadY + kLineH / 2 - mainScroll_;   // the first line's middle, in the view
                const float right = x + w - 14 - rw + (rw > 0 ? 4 : 0);
                if (row.kind == mdev::Row::Slider) {
                    std::string hid = "sld:" + sid, txt = row.value;
                    float tw = 46;
                    ui::Node& t = L.box().absolute(x + valueX - 4, cy - 11).size(std::max(40.f, right - (x + valueX) - tw - 6), 22);
                    if (en) t.hit(hid);
                    float lv = std::clamp(row.level, 0.f, 1.f);
                    t.onPaint([this, &R, hid, lv, en, txt, tw](const Rect& f) {
                        rects_[hid] = f;
                        Rect tr{f.x + 4, f.cy() - 2, f.w - 8, 4};
                        R.rect(tr, 2, fg(0.15f));
                        Rect knob{f.x + (f.w - 20) * lv, f.cy() - 7, 20, 14};
                        R.rect({tr.x, tr.y, knob.cx() - tr.x, tr.h}, 2, en ? kAccent : fg(0.3f));
                        R.shadow(knob.offset(0, 1), 7, 4, Color::black(0.3f));
                        R.rect(knob, 7, Color::white(en ? 1 : 0.7f));
                        ts().draw(R, Regular, kSize, f.right() + 8, f.cy() - 8, ts().ellipsize(Regular, kSize, txt, tw), en ? kInk : kInk2);
                    });
                    view.add(t);
                } else if (row.kind == mdev::Row::Toggle) {
                    std::string hid = "tog:" + sid;
                    ui::Node& t = L.box().absolute(x + valueX, cy - 10).size(40, 20);
                    if (en) t.hit(hid);
                    bool on = row.on;
                    t.onPaint([&R, on, en](const Rect& f) {
                        const float TW = 36, TH = 16;
                        Rect tr{f.x, f.cy() - TH / 2, TW, TH};
                        Color c = on ? kAccent : fg(0.18f);
                        if (!en) c.a *= 0.5f;
                        R.rect(tr, TH / 2, c);
                        Rect k{tr.x + 2 + (on ? TW - 24 : 0), tr.y + 2, 20, TH - 4};
                        R.rect(k.offset(0, 0.6f), k.h / 2, Color::black(0.16f));
                        R.rect(k, k.h / 2, Color::white(en ? 1 : 0.7f));
                    });
                    view.add(t);
                } else if (row.kind == mdev::Row::Choice) {
                    std::string hid = "pop:" + sid;
                    std::string cur = row.chosen >= 0 && row.chosen < (int)row.options.size() ? row.options[row.chosen] : "—";
                    float bw = std::min(ts().measure(Regular, kSize, cur) + 36, right - (x + valueX));
                    bool hot = hover() == hid;
                    ui::Node& b = L.box().absolute(x + valueX - 4, cy - 11).size(std::max(60.f, bw), 22);
                    if (en) b.hit(hid);
                    b.onPaint([this, &R, hid, cur, hot, en](const Rect& f) {
                        rects_[hid] = f;
                        R.rect(f, 6, fg(hot ? 0.16f : 0.10f));
                        ts().draw(R, Regular, kSize, f.x + 9, f.cy() - 8, ts().ellipsize(Regular, kSize, cur, f.w - 34),
                                  en ? kInk : kInk2);
                        symbol({f.right() - 17, f.cy() - 6, 8, 12}, "chevron.up.chevron.down", fg(en ? 0.75f : 0.4f), 0);
                    });
                    view.add(b);
                }
                // the buttons, right to left
                float bx = x + w - 14;
                for (size_t k = row.acts.size(); k-- > 0;) {
                    const mdev::Act& a = row.acts[k];
                    float bw = actW(a);
                    bx -= bw;
                    std::string hid = "act:" + sid + ":" + std::to_string(k), label2 = a.label;
                    bool hot = hover() == hid, danger = a.destructive;
                    ui::Node& b = L.box().absolute(bx, cy - 12).size(bw, 24);
                    if (en || !row.control.empty()) b.hit(hid);
                    b.onPaint([this, &R, hid, label2, hot, danger](const Rect& f) {
                        rects_[hid] = f;
                        glassControl(R, f, 12, hot);
                        float tw = ts().measure(Medium, 12, label2);
                        ts().draw(R, Medium, 12, f.cx() - tw / 2, f.y + 4.5f, label2, danger ? Color::rgb(255, 92, 80) : kInk);
                    });
                    view.add(b);
                    bx -= 6;
                }
            }
            ry += rh;
        }
        y += boxH + 22;
    }
    if (!d->note.empty()) {
        auto lines = wrap(d->note, Regular, 12, w - 8);
        if (ui::Node* n = place(y, lines.size() * 16))
            n->onPaint([this, &R, lines](const Rect& f) {
                for (size_t i = 0; i < lines.size(); i++) ts().draw(R, Regular, 12, f.x + 4, f.y + i * 16, lines[i], kInk2);
            });
        y += lines.size() * 16 + 16;
    }
    float max = std::max(0.f, y + 12 - height);
    if (max != mainMax_) {
        mainMax_ = max;
        if (mainScroll_ > mainMax_) mainScroll_ = mainMax_;
    }
}

// ------------------------------------------------------------------------------------- input

// a PCM's "Use": the default output / input, as Sound settings makes it
void MediaDevices::useAlsa(const std::string& a) {
    status_.clear();
    sys::refreshAudio();
    const sphere::sys::Audio& au = sphere::sys::audio();
    bool input = a.rfind("in:", 0) == 0;
    std::string pcm = a.substr(a.find(':') + 1);
    std::string err;
    bool ok = false, found = false;
    for (const auto& o : input ? au.alsaIn : au.alsa)
        if (o.pcm == pcm) {
            found = true;
            ok = input ? sphere::sys::setAlsaInput(o, &err) : sphere::sys::setAlsaOutput(o, &err);
            break;
        }
    if (!found) err = tr("The device is no longer there.");
    if (ok) {
        settings().setStr(input ? "sound.input" : "sound.output", pcm);   // the shell reopens it after a restart
        saveSettings();
    } else {
        status_ = err;
    }
    afterChange("");
}

// the row a control's hit ("sld:<id>", "act:<id>:<k>") is on; skip: the prefix's length
const mdev::Row* MediaDevices::rowOf(const std::string& hit, size_t skip) {
    int id = atoi(hit.c_str() + skip), gi = id >> 16, ri = id & 0xffff;
    if (gi < (int)shown_.size() && ri < (int)shown_[gi].rows.size()) return &shown_[gi].rows[ri];
    return nullptr;
}

// what was done shows at once: the list (a virtual device made or removed) and the device again
void MediaDevices::afterChange(const std::string& select) {
    if (!select.empty()) {
        pendingSel_ = select;
        pendingUntil_ = now() + 3;   // a virtual MIDI port's service needs a moment to start
        if (tab_ == mdev::TMidi) rescanAt_ = now() + 0.5f;
    }
    std::string keep = sel_[tab_];
    rescan(tab_);
    if (sel_[tab_] != keep) {
        rowSel_ = -1;
        mainScroll_ = 0;
    }
    if (mdev::Device* d = current()) d->described = false;
    ensureDescribed();
    listenMidi();
    polledDevices_.clear();   // what the poll compares with: as it is now
    lastPoll_ = 0;
    redraw();
}

void MediaDevices::setControl(const mdev::Row& row, float level, const std::string& choice) {
    std::string err = mdev::change(row.control, level, choice);
    status_ = err;
    afterChange("");
}

void MediaDevices::runCommand(const std::string& a) {
    if (a.rfind("in:", 0) == 0 || a.rfind("out:", 0) == 0) {
        useAlsa(a);
        return;
    }
    std::string select;
    status_ = mdev::run(a, &select);
    afterChange(select);
}

void MediaDevices::perform(const mdev::Act& a, const std::string& hit) {
    if (a.action.rfind("menu:", 0) == 0) {
        auto items = mdev::menu(a.action.substr(5));
        if (items.empty()) {
            status_ = tr("There is nothing it can be connected to.");
            redraw();
            return;
        }
        openPopup(items, "", rects_[hit]);
        return;
    }
    if (a.askTitle.empty()) {
        runCommand(a.action);
        return;
    }
    TextQuestion q;
    q.title = a.askTitle;
    q.initial = a.askInitial;
    bool making = a.action.find("new:") != std::string::npos;
    q.ok = making ? tr("Create") : tr("Rename");
    q.check = [](const std::string& t) { return t.find_first_not_of(" \t") == std::string::npos ? std::string(" ") : ""; };
    std::string action = a.action;
    q.done = [this, action](const std::string& t) { runCommand(action + t); };
    askText(q);
}

void MediaDevices::openPopup(std::vector<mdev::Act> items, const std::string& control, const Rect& anchor) {
    popup_.open = true;
    popup_.items = std::move(items);
    popup_.control = control;
    popup_.anchor = anchor;
    popup_.sel = -1;
    for (size_t i = 0; i < popup_.items.size(); i++)
        if (popup_.items[i].checked) popup_.sel = (int)i;
    popupScroll_ = -1;   // placed on the first build
    redraw();
}

void MediaDevices::click(const std::string& hit, bool) {
    if (popup_.open) {
        popup_.open = false;
        if (hit.rfind("opt:", 0) == 0) {
            size_t i = std::stoul(hit.substr(4));
            if (i < popup_.items.size()) {
                mdev::Act it = popup_.items[i];
                if (!popup_.control.empty()) {
                    mdev::Row r;
                    r.control = popup_.control;
                    setControl(r, 0, it.action);
                } else {
                    perform(it, "");
                }
            }
        }
        redraw();
        return;
    }
    if (hit.rfind("side:", 0) == 0) {
        select(hit.substr(5));
    } else if (hit.rfind("tab:", 0) == 0) {
        setTab(std::stoi(hit.substr(4)));
    } else if (hit.rfind("row:", 0) == 0) {
        rowSel_ = std::stoi(hit.substr(4));
        redraw();
    } else if (hit.rfind("act:", 0) == 0) {
        size_t colon = hit.find(':', 4);
        const mdev::Row* r = rowOf(hit, 4);
        size_t k = colon == std::string::npos ? 0 : std::stoul(hit.substr(colon + 1));
        if (r && k < r->acts.size()) perform(r->acts[k], hit);
    } else if (hit.rfind("tog:", 0) == 0) {
        if (const mdev::Row* r = rowOf(hit, 4)) {
            mdev::Row row = *r;
            setControl(row, row.on ? 0.f : 1.f, "");
        }
    } else if (hit.rfind("pop:", 0) == 0) {
        if (const mdev::Row* r = rowOf(hit, 4)) {
            std::vector<mdev::Act> items;
            for (size_t i = 0; i < r->options.size() && i < r->values.size(); i++) {
                mdev::Act a{r->options[i], r->values[i]};
                a.checked = (int)i == r->chosen;
                items.push_back(a);
            }
            openPopup(items, r->control, rects_[hit]);
        }
    } else if (hit.rfind("sld:", 0) == 0) {
        drag_ = hit;
        drag(mouseX(), mouseY());
    } else if (hit == "btn:preview") {
        action(ActPreview);
    } else if (hit == "btn:clearmidi") {
        action(ActClearMidi);
    } else if (hit == "tb:add") {
        openPopup(mdev::addMenu((mdev::Tab)tab_), "", rects_[hit]);
    } else if (hit == "tb:copy") {
        action(ActCopy);
    } else if (hit == "tb:refresh") {
        action(ActRefresh);
    } else if (hit == "main") {
        rowSel_ = -1;
        redraw();
    }
}

// a slider moved: the change now, the row's knob where it is; the device again once it is let go
void MediaDevices::drag(float x, float) {
    if (drag_.empty()) return;
    auto it = rects_.find(drag_);
    const mdev::Row* r = rowOf(drag_, 4);
    if (it == rects_.end() || it->second.w <= 20 || !r) return;
    float v = std::clamp((x - it->second.x - 10) / (it->second.w - 20), 0.f, 1.f);
    std::string control = r->control;
    std::string err = mdev::change(control, v, "");
    if (!err.empty()) status_ = err;
    if (mdev::Device* d = current())
        for (auto& g : d->groups)
            for (auto& row : g.rows)
                if (row.control == control) {
                    row.level = v;
                    if (row.value.size() && row.value.back() == '%') row.value = std::to_string((int)std::lround(v * 100)) + "%";
                }
    for (auto& g : shown_)
        for (auto& row : g.rows)
            if (row.control == control) row.level = v;
    redraw();
}

void MediaDevices::release() {
    if (drag_.empty()) return;
    drag_.clear();
    afterChange("");
}

void MediaDevices::scroll(const std::string& hit, float dy) {
    if (popup_.open) {
        popupScroll_ = std::clamp(popupScroll_ + dy, 0.f, popupMax_);
        redraw();
        return;
    }
    if (hit == "sidebar" || hit.rfind("side:", 0) == 0) sideScroll_ = std::clamp(sideScroll_ + dy, 0.f, sideMax_);
    else mainScroll_ = std::clamp(mainScroll_ + dy, 0.f, mainMax_);
    redraw();
}

bool MediaDevices::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    if (popup_.open && e.keysym == XKB_KEY_Escape) {
        popup_.open = false;
        redraw();
        return true;
    }
    bool cmd = e.super || e.ctrl;
    if (cmd && (e.keysym == XKB_KEY_c || e.keysym == XKB_KEY_C)) {
        action(e.shift ? ActCopyDevice : ActCopy);
        return true;
    }
    if (cmd && (e.keysym == XKB_KEY_r || e.keysym == XKB_KEY_R)) {
        action(ActRefresh);
        return true;
    }
    if (cmd && e.keysym >= XKB_KEY_1 && e.keysym <= XKB_KEY_3) {
        setTab((int)(e.keysym - XKB_KEY_1));
        return true;
    }
    switch (e.keysym) {
    case XKB_KEY_Up: step(-1); return true;
    case XKB_KEY_Down: step(1); return true;
    case XKB_KEY_Home: mainScroll_ = 0; redraw(); return true;
    case XKB_KEY_End: mainScroll_ = mainMax_; redraw(); return true;
    case XKB_KEY_Page_Up: scroll("main", -(window().h - 120)); return true;
    case XKB_KEY_Page_Down: scroll("main", window().h - 120); return true;
    case XKB_KEY_Escape:
        if (rowSel_ < 0) return false;
        rowSel_ = -1;
        redraw();
        return true;
    }
    return false;
}

// the device as text: its name, then each group's lines
std::string MediaDevices::deviceText() {
    mdev::Device* d = current();
    if (!d) return "";
    std::string s = d->name + (d->vendor.empty() ? "" : " (" + d->vendor + ")") + "\n";
    for (const auto& g : shown_) {
        s += "\n" + g.title + (g.detail.empty() ? "" : " — " + g.detail) + "\n";
        for (const auto& r : g.rows) {
            std::string v = r.value;
            for (size_t p; (p = v.find('\n')) != std::string::npos;) v.replace(p, 1, "; ");
            s += "  " + (r.label.empty() ? "" : r.label + ": ") + v + (r.badge.empty() ? "" : " [" + r.badge + "]") + "\n";
        }
    }
    if (!d->note.empty()) s += "\n" + d->note + "\n";
    return s;
}

std::vector<Menu> MediaDevices::menus() {
    auto item = [](std::string l, std::string k, int a, bool disabled = false, bool checked = false) {
        MenuEntry e{std::move(l), std::move(k), a};
        e.disabled = disabled;
        e.checked = checked;
        return e;
    };
    std::vector<MenuEntry> view;
    for (int t = 0; t < mdev::TabCount; t++)
        view.push_back(item(tr(kTabNames[t]), "⌘" + std::to_string(t + 1), ActTab + t, false, tab_ == t));
    view.push_back(separator());
    view.push_back({tr("Refresh"), "⌘R", ActRefresh});
    std::vector<MenuEntry> dev;
    auto add = mdev::addMenu((mdev::Tab)tab_);
    for (size_t i = 0; i < add.size(); i++) dev.push_back({add[i].label, "", ActAdd + (int)i});
    if (!add.empty()) dev.push_back(separator());
    dev.push_back({tr("Copy Device Information"), "⇧⌘C", ActCopyDevice});
    mdev::Device* d = current();
    if (tab_ == mdev::TVideo)
        dev.push_back(item(previewKey_.empty() || !d || previewKey_ != d->key ? tr("Preview") : tr("Stop Preview"), "",
                           ActPreview, !d || d->capturePath.empty()));
    if (tab_ == mdev::TMidi) dev.push_back(item(tr("Clear Activity"), "", ActClearMidi, !midiOk_));
    return {{tr("File"), dev}, {tr("Edit"), {{tr("Copy"), "⌘C", ActCopy}}}, {trc("menu", "View"), view}};
}

void MediaDevices::action(int id) {
    if (id >= ActTab && id < ActTab + (int)mdev::TabCount) {
        setTab(id - ActTab);
        return;
    }
    if (id >= ActAdd) {
        auto add = mdev::addMenu((mdev::Tab)tab_);
        if (id - ActAdd < (int)add.size()) perform(add[(size_t)(id - ActAdd)], "");
        return;
    }
    switch (id) {
    case ActCopy: {
        int gi = rowSel_ >> 16, ri = rowSel_ & 0xffff;
        if (rowSel_ >= 0 && gi < (int)shown_.size() && ri < (int)shown_[gi].rows.size()) {
            const auto& r = shown_[gi].rows[ri];
            std::string v = r.value;
            for (size_t p; (p = v.find('\n')) != std::string::npos;) v.replace(p, 1, "; ");
            copyText(r.label.empty() ? v : r.label + ": " + v);
        } else {
            copyText(deviceText());
        }
        break;
    }
    case ActCopyDevice: copyText(deviceText()); break;
    case ActRefresh: refreshAll(); break;
    case ActPreview: {
        mdev::Device* d = current();
        if (d && previewKey_ == d->key) stopPreview();
        else startPreview();
        break;
    }
    case ActClearMidi:
        midi_.clear();
        redraw();
        break;
    }
}

} // namespace

int main(int argc, char** argv) {
    // velocity-mediadevices --virtual-midi: the virtual MIDI ports (run by a user service)
    if (argc >= 2 && !strcmp(argv[1], "--virtual-midi")) return mdev::virtualMidiDaemon();
    // for testing: velocity-mediadevices --do ACTION, --set CONTROL LEVEL [CHOICE] (what a button or a control does)
    if (argc >= 3 && !strcmp(argv[1], "--do")) {
        std::string select, err = mdev::run(argv[2], &select);
        if (!strncmp(argv[2], "note:", 5) || !strncmp(argv[2], "test:", 5)) sleep(2);   // its thread plays it
        printf("%s%s\n", err.empty() ? "ok" : err.c_str(), select.empty() ? "" : (" -> " + select).c_str());
        return err.empty() ? 0 : 1;
    }
    if (argc >= 4 && !strcmp(argv[1], "--set")) {
        std::string err = mdev::change(argv[2], (float)atof(argv[3]), argc >= 5 ? argv[4] : "");
        printf("%s\n", err.empty() ? "ok" : err.c_str());
        return err.empty() ? 0 : 1;
    }
    // velocity-mediadevices --dump [audio|midi|video]: what the tabs show, as text (no window)
    if (argc >= 2 && !strcmp(argv[1], "--dump")) {
        for (int t = 0; t < mdev::TabCount; t++) {
            if (argc >= 3 && strcmp(argv[2], kTabArgs[t])) continue;
            printf("==== %s\n", kTabNames[t]);
            for (auto& d : mdev::scan((mdev::Tab)t)) {
                mdev::describe((mdev::Tab)t, d);
                printf("\n## %s  [%s]  {%s}\n   %s | %s | %s\n", d.name.c_str(), mdev::sectionName(d.section).c_str(),
                       d.key.c_str(), d.vendor.c_str(), d.line.c_str(), d.sym.c_str());
                for (const auto& g : d.groups) {
                    printf("  -- %s%s%s\n", g.title.c_str(), g.detail.empty() ? "" : " / ", g.detail.c_str());
                    for (const auto& r : g.rows) {
                        std::string v = r.value;
                        for (size_t p = 0; (p = v.find('\n', p)) != std::string::npos; p += 9) v.insert(p + 1, "        ");
                        if (r.kind == mdev::Row::Slider) v = "[slider " + std::to_string((int)std::lround(r.level * 100)) + "%] " + v;
                        if (r.kind == mdev::Row::Toggle) v = std::string(r.on ? "[on] " : "[off] ") + v;
                        if (r.kind == mdev::Row::Choice) {
                            std::string o;
                            for (size_t i = 0; i < r.options.size(); i++)
                                o += std::string(i ? " | " : "") + ((int)i == r.chosen ? "*" : "") + r.options[i];
                            v = "[" + o + "] " + v;
                        }
                        std::string acts;
                        for (const auto& a : r.acts) acts += "  <" + a.label + " " + a.action + ">";
                        if (!r.control.empty()) acts += "  {" + r.control + "}";
                        printf("     %s: %s%s%s%s\n", r.label.c_str(), v.c_str(),
                               r.badge.empty() ? "" : ("  [" + r.badge + "]").c_str(), acts.c_str(),
                               r.enabled ? "" : "  (disabled)");
                    }
                }
                if (!d.note.empty()) printf("  note: %s\n", d.note.c_str());
            }
        }
        return 0;
    }
    MediaDevices app;
    return app.run(argc, argv);
}
