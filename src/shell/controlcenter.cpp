// Control Center: the modules, their sliders and switches
#include "shell/shell.h"
#include "shell/appmenus.h"   // compositorCtl
#include "sphere/fonts.h"
#include <gdk-pixbuf/gdk-pixbuf.h>
#include "sphere/sysinfo.h"
#include "sphere/system.h"
#include "sphere/wallpaper.h"
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <linux/input-event-codes.h>
#include <optional>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fstream>
#include <set>
#include <gio/gdesktopappinfo.h>

namespace shell {

using gfx::GlassStyle;

using namespace text;
using namespace sphere;

namespace {
// menu / Control Center text: follows the appearance (sphere::setDark)
Color menuInk() { return isDark() ? Color::white(0.92f) : Color::black(0.85f); }

} // namespace

// ======================================================== control center
// Control Center: no panel, a grid of glass modules.
//   connectivity 2x2 | now playing 2x2
//   focus 2x1 | dark mode | screen mirroring
//   display slider 4x1
//   sound slider 4x1
//   screenshot | low power | input source | settings
// Every module is clickable as a whole and changes at once (the system catches up).
void Shell::drawControlCenter() {
    ccAppear_ = tweenTo(ccTw_, ccOpen_, motion::kQuick, motion::kFast);
    if (ccAppear_ <= 0) return;
    float e = ccAppear_;
    BlurFx fx{this, 1 - e};   // blurs in as it appears, out as it goes
    const float u = 70, gap = 12, CW = 4 * u + 3 * gap;
    auto span = [&](int n) { return n * u + (n - 1) * gap; };
    // coming: drops from the menu bar on a spring, its modules rippling in from the top right (where its
    // icon is); going: lifts and fades. A detail view (Sound) slides in over where the grid was.
    if (ccDetail_ != ccDetailShown_) {
        ccDetailShown_ = ccDetail_;
        ccDetailAt_ = motion::now();
    }
    const float tOpen = ccOpen_ ? (float)(motion::now() - ccTw_.t0) / motion::slow() : 9.f;
    const float tView = ccOpen_ ? std::min(tOpen, (float)(motion::now() - ccDetailAt_) / motion::slow()) : 9.f;
    if (tView < 1.0f || tOpen < 1.0f) animating_ = true;
    float drop = ccOpen_ ? -(1 - motion::spring(std::max(0.f, tOpen), 0.42f, 0.72f)) * 14 : -(1 - e) * 10;
    float x0 = W_ - CW - 10, y0 = kMenuBarH + 6 + drop;
    gfx::Renderer& r = R();
    r.setOpacity(e);
    auto& hits = cur_->hits;
    const bool dark = isDark();
    if (ccMedia_.checkAt >= 0 && now() >= ccMedia_.checkAt) refreshMedia();

    GlassStyle g = liquidGlass();
    g.frost = 0.6f;
    g.refract = 0.55f;
    if (dark) {
        g.tint = Color{0.06f, 0.07f, 0.10f, 1};
        g.tintAmount = 0.28f;
        g.seeAmount = 0.30f;
    } else {
        g.tint = Color::white();
        g.tintAmount = 0.38f;
        g.seeAmount = 0.38f;
    }
    auto cell = [&](int col, int row, int w, int h) {   // a module's box; sets its opacity (called once per module)
        Rect f{x0 + col * (u + gap), y0 + row * (u + gap), span(w), span(h)};
        float delay = 0.028f * ((4 - col - w) + row);
        float t = tView - delay;
        float k = motion::outCubic(t / 0.26f), s = motion::spring(std::max(0.f, t), 0.38f, 0.74f);
        r.setOpacity(e * k);
        return f.offset((1 - s) * 10, -(1 - s) * 12);
    };
    auto module = [&](const Rect& orig, float rad, const std::string& id) {
        Rect f = (!id.empty() && hover_ == id && pointerDown_) ? orig.inset(1.5f) : orig;
        r.shadow(f.offset(0, 8), rad, 22, Color::black(dark ? 0.28f : 0.12f));
        r.glass(f, rad, g);
        if (gfx::glassTuning().edges) {
            static const float rimD[4] = {0.42f, 0.14f, 0.08f, 0.10f};
            static const float rimL[4] = {0.90f, 0.55f, 0.35f, 0.40f};
            r.rimGradient(f.inset(0.5f), rad - 0.5f, 1.f, Color::white(), dark ? rimD : rimL, 0.16f, 0.55f, false);
        }
        if (!id.empty() && hover_ == id) r.rect(f, rad, fg(0.05f));
        if (!id.empty()) hits.push_back({id, orig});
    };
    const Color ink = menuInk(), ink2 = fg(0.55f);
    // macOS 26 Tahoe round toggle: bright white circle + accent icon when ON
    auto circle = [&](const Rect& c, const std::string& sym, int fallback, bool on) {
        if (on) {
            r.shadow(c.offset(0, 1.5f), c.w / 2, 6, Color::black(0.18f));
            r.rect(c, c.w / 2, Color::white(0.95f));
        } else {
            r.rect(c, c.w / 2, fg(dark ? 0.14f : 0.10f));
        }
        float s = c.w * 0.46f;
        symbol({c.cx() - s / 2, c.cy() - s / 2, s, s}, sym, on ? kAccent : ink, fallback);
    };

    // ---- Sound detail: volume, the output devices and the inputs (ALSA's, plus the server's others: Bluetooth...)
    if (ccDetail_ == "sound") {
        x0 += (1 - motion::spring(std::max(0.f, tView), 0.40f, 0.80f)) * 36;
        r.setOpacity(e * motion::outCubic(tView / 0.24f));
        const sys::Audio& au = sys::audio();
        struct Out { std::string name, detail, sym; bool on; };
        std::vector<Out> outs;
        ccOutFns_.clear();
        for (auto& o : au.alsa) {
            if (!o.plugged) continue;   // an HDMI port with nothing on it
            const char* sym = o.kind == sys::AlsaOutput::Headphones ? "headphones"
                            : o.kind == sys::AlsaOutput::Hdmi ? "tv" : o.kind == sys::AlsaOutput::Usb
                                ? "hifispeaker.fill"
                            : "speaker.wave.2.fill";
            outs.push_back({tr(o.name), o.detail, sym, o.active});
            sys::AlsaOutput copy = o;
            ccOutFns_.push_back([this, copy] { pickAlsaOutput(copy); });
        }
        for (auto& d : au.outputs) {   // not an ALSA PCM: Bluetooth, network, virtual sinks
            if (d.name == "auto_null" || d.alsaCard >= 0 || !d.alsaPath.empty()) continue;
            bool alsaKnown = false;
            for (auto& o : au.alsa) alsaKnown = alsaKnown || o.sink == d.name;
            if (alsaKnown) continue;
            std::string n = d.name;
            outs.push_back({d.description, "",
                            d.name.find("bluez") != std::string::npos ? "earbuds" : "hifispeaker.fill", d.isDefault});
            ccOutFns_.push_back([this, n] {
                sys::setDefaultOutput(n);
                settings_.setStr("sound.output", "");
                settings_.save();
                redrawAll();
            });
        }
        std::vector<Out> ins;
        ccInFns_.clear();
        for (auto& i : au.alsaIn) {
            if (!i.plugged) continue;   // the mic jack with nothing in it
            ins.push_back({tr(i.name), "", i.kind == sys::AlsaOutput::MicJack ? "headset" : "microphone.fill",
                           i.active});
            sys::AlsaInput copy = i;
            ccInFns_.push_back([this, copy] { pickAlsaInput(copy); });
        }
        for (auto& d : au.inputs) {   // not an ALSA PCM: Bluetooth headsets, network, virtual sources
            if (d.alsaCard >= 0 || !d.alsaPath.empty()) continue;
            bool alsaKnown = false;
            for (auto& i : au.alsaIn) alsaKnown = alsaKnown || i.sink == d.name;
            if (alsaKnown) continue;
            std::string n = d.name;
            ins.push_back({d.description, "", d.name.find("bluez") != std::string::npos ? "earbuds" : "microphone.fill",
                           d.isDefault});
            ccInFns_.push_back([this, n] {
                sys::setDefaultInput(n);
                settings_.setStr("sound.input", "");
                settings_.save();
                redrawAll();
            });
        }
        const float pad = 16, rowH = 44;
        float h = pad + 22 + 8 + 26 + 18 + 18 + std::max<size_t>(outs.size(), 1) * rowH + 10 + 18 +
                  std::max<size_t>(ins.size(), 1) * rowH + 10 + 1 + 6 + 30 + 8;
        Rect P{x0, y0, CW, h};
        hits.push_back({"cc", P});
        fx.r = P.inset(-6);
        fx.rad = 30;
        module(P, 26, "");
        // header: back to the grid
        Rect head{P.x + 8, P.y + pad - 4, P.w - 16, 30};
        if (hover_ == "cc:back") r.rect(head, 8, fg(0.06f));
        symbol({head.x + 8, head.cy() - 7, 9, 14}, "chevron.left", ink2, 0);
        ts_.drawIn(r, Semibold, 14, {head.x + 24, head.y, head.w - 30, head.h}, tr("Sound"), ink, 0);
        hits.push_back({"cc:back", head});
        float y = P.y + pad + 22 + 8;
        // the volume (drags like the grid's slider)
        float vol = au.ok ? (au.muted ? 0.f : std::min(1.f, au.volume / maxVolume())) : settings_.num("sound.volume");
        Rect t{P.x + pad, y, P.w - 2 * pad, 26};
        ccSlider_[1] = t;
        r.rect(t, t.h / 2, fg(dark ? 0.14f : 0.10f));
        ccVolumeFill(r, t, vol, dark);
        symbol({t.x + 8, t.cy() - 7, 15, 14}, vol <= 0.01f ? "speaker.slash.fill" : "speaker.wave.2.fill",
               Color::black(0.55f), 125);
        if (std::string over = overVolumeText(); !over.empty())   // past 100%: how far, at the header's end
            ts_.drawIn(r, Semibold, 13, {head.right() - 72, head.y, 64, head.h}, over, Color::rgb(255, 69, 58), 2);
        hits.push_back({"cc:slider:1", t.inset(-2, -6)});
        y += 26 + 18;
        // a section of device rows: "Output" (cc:out:N), "Input" (cc:in:N)
        auto section =
            [&](const std::string& title, const std::vector<Out>& list, const char* idp, const std::string& none) {
            ts_.drawIn(r, Semibold, 11.5f, {P.x + pad, y, P.w - 2 * pad, 16}, title, ink2, 0);
            y += 18;
            if (list.empty()) {
                ts_.drawIn(r, Regular, 12.5f, {P.x + pad, y, P.w - 2 * pad, rowH}, none, ink2, 0);
                y += rowH;
            }
            for (size_t k = 0; k < list.size(); k++) {
                const Out& o = list[k];
                std::string id = std::string(idp) + std::to_string(k);
                Rect row{P.x + 8, y, P.w - 16, rowH - 4};
                if (hover_ == id) r.rect(row, 10, fg(0.06f));
                Rect c{row.x + 8, row.cy() - 15, 30, 30};
                r.rect(c, 15, o.on ? kMenuAccent : fg(dark ? 0.12f : 0.08f));
                symbol(c.inset(7), o.sym, o.on ? Color::white() : ink, 125);
                float tx = c.right() + 10, tw = row.right() - 10 - tx;
                if (o.detail.empty()) {
                    ts_.drawIn(r, Medium, 13, {tx, row.y, tw, row.h}, ts_.ellipsize(Medium, 13, o.name, tw), ink, 0);
                } else {
                    ts_.drawIn(r, Medium, 13, {tx, row.cy() - 16, tw, 17}, ts_.ellipsize(Medium, 13, o.name, tw), ink,
                               0);
                    ts_.drawIn(r, Regular, 11, {tx, row.cy() + 1, tw, 15}, ts_.ellipsize(Regular, 11, o.detail, tw),
                               ink2, 0);
                }
                hits.push_back({id, row});
                y += rowH;
            }
        };
        section(tr("Output"), outs, "cc:out:", tr("No output devices"));
        y += 10;
        section(tr("Input"), ins, "cc:in:", tr("No microphones"));
        y += 10;
        r.rect({P.x + pad, y, P.w - 2 * pad, 1}, 0, fg(0.12f));
        y += 7;
        Rect set{P.x + 8, y, P.w - 16, 30};
        if (hover_ == "cc:soundsettings") r.rect(set, 8, fg(0.06f));
        ts_.drawIn(r, Regular, 13, set.inset(10, 0), tr("Audio Settings…"), ink, 0);
        hits.push_back({"cc:soundsettings", set});
        r.setOpacity(1);
        return;
    }

    // Dynamic macOS 26 Tahoe Control Center with 3 layouts & module toggles
    const auto& vpnList = sys::vpns();
    const sys::Wifi& wf = sys::wifi();
    const sys::Bluetooth& bth = sys::bluetooth();
    const sys::Power& pw = sys::power();
    bool wifi = wf.present ? wf.enabled : settings_.flag("wifi");
    bool bt = bth.present ? bth.powered : settings_.flag("bluetooth");
    bool nearby = settings_.flag("nearby");
    bool focusOn = doNotDisturb();
    bool lineupOn = lineupIsOn();
    bool canLow = std::find(pw.profiles.begin(), pw.profiles.end(), "power-saver") != pw.profiles.end();
    bool joining = wifi && (wifiBusy() || wf.connecting), btWorking = bt && !btBusy_.empty();
    const char* wifiSym = !wifi ? "wifi.slash" : joining ? wifiSearchingSymbol(motion::now()) : "wifi";

    int lay = std::clamp((int)settings_.num("cc.layout"), 0, 2);
    bool showMedia = settings_.flag("cc.show.media");
    bool showFocus = settings_.flag("cc.show.focus");
    bool showQuick = settings_.flag("cc.show.quick");
    bool showVpn = settings_.flag("cc.show.vpn") && !vpnList.empty();

    int totalRows = 0;
    if (lay == 0) totalRows = 2 + (showFocus && showMedia ? 1 : 0) + 2 + (showQuick ? 1 : 0) + (showVpn ? 1 : 0);
    else if (lay == 1) totalRows = 1 + 2 + (showQuick ? 1 : 0) + (showVpn ? 1 : 0);
    else totalRows = (showMedia ? 2 : 0) + 1 + 2 + (showQuick ? 1 : 0) + (showVpn ? 1 : 0);

    float editH = 26, editGap = 12;
    float totalH = totalRows * u + std::max(0, totalRows - 1) * gap + editGap + editH;
    Rect all{x0, y0, CW, totalH};
    hits.push_back({"cc", all});
    fx.r = all.inset(-6);
    fx.rad = 30;

    auto drawFullCircle = [&](int col, int rIdx, const char* id, const char* sym, int fb, bool on, bool spin = false) {
        Rect orig = cell(col, rIdx, 1, 1);
        Rect f = (hover_ == id && pointerDown_) ? orig.inset(1.5f) : orig;
        if (on) {
            r.shadow(f.offset(0, 6), u / 2, 18, Color::black(dark ? 0.30f : 0.16f));
            r.rect(f, u / 2, Color::white(0.95f));
        } else {
            module(orig, u / 2, "");
        }
        if (hover_ == id) r.rect(f, u / 2, fg(on ? 0.06f : 0.05f));
        float sz = f.w * 0.38f;
        symbol({f.cx() - sz / 2, f.cy() - sz / 2, sz, sz}, sym, on ? kAccent : ink, fb);
        if (spin) { Color rc = kAccent; rc.a = 1; ringSpinner(r, f.inset(-4), rc, motion::now(), 2.5f); animating_ = true; }
        hits.push_back({id, orig});
    };

    auto drawPill = [&](int col, int rIdx, const char* id, const char* sym, int fb, bool on,
                        const std::string& title, const std::string& sub, bool spin = false) {
        Rect f = cell(col, rIdx, 2, 1);
        module(f, u / 2, id);
        const float d = 44, p = (f.h - d) / 2;
        Rect c{f.x + p, f.y + p, d, d};
        circle(c, sym, fb, on);
        if (spin) { Color rc = kAccent; rc.a = 1; ringSpinner(r, c.inset(-5), rc, motion::now(), 2.5f); animating_ = true; }
        float tx = c.right() + 10, tw = f.right() - p - 2 - tx;
        if (!sub.empty()) {
            ts_.drawIn(r, Semibold, 12.5f, {tx, f.cy() - 15, tw, 16}, ts_.ellipsize(Semibold, 12.5f, title, tw), ink, 0);
            ts_.drawIn(r, Regular, 11.f, {tx, f.cy() + 1, tw, 14}, ts_.ellipsize(Regular, 11.f, sub, tw), ink2, 0);
        } else {
            ts_.drawIn(r, Semibold, 12.5f, {tx, f.cy() - 8, tw, 16}, ts_.ellipsize(Semibold, 12.5f, title, tw), ink, 0);
        }
    };

    auto drawNowPlaying = [&](int col, int rIdx, int wCells) {
        Rect np = cell(col, rIdx, wCells, 2);
        module(np, 28, "");
        const Media& m = ccMedia_;
        float artSz = wCells >= 4 ? 68.f : 46.f;
        Rect art{np.x + 14, np.y + 14, artSz, artSz};
        auto usable = [&](const std::string& ic) {
            return !ic.empty() && (ic[0] == '/' ? access(ic.c_str(), R_OK) == 0 : (bool)themeIcon(ic));
        };
        const std::string icon = !m.have ? "" : usable(m.icon) ? m.icon : usable(m.app) ? m.app : "";
        bool pic = false;
        if (m.have && !m.art.empty()) {
            int px = (int)std::lround(art.w * r.scale());
            if (gfx::Texture t = r.loadImage(m.art, px, px, false); t.id && t.w > 0 && t.h > 0) {
                pic = true;
                float aspect = t.w / t.h;
                if (std::fabs(aspect - 1) < 0.15f) r.image(art, t.id, 10);
                else {
                    r.pushClip(art);
                    float k = std::max(art.w / t.w, art.h / t.h);
                    r.image({art.cx() - t.w * k / 2, art.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 10);
                    r.popClip();
                }
            }
        }
        if (!pic) appIcon(art, 8, !icon.empty() ? icon : "Music");
        std::string title = m.have ? m.title : tr("Not Playing");
        std::string sub = !m.have ? tr("Music") : !m.artist.empty() ? m.artist : m.app;
        if (wCells >= 4) {
            float tx = art.right() + 14, tw = np.right() - tx - 16;
            ts_.drawIn(r, Semibold, 14.f, {tx, np.y + 20, tw, 18}, ts_.ellipsize(Semibold, 14.f, title, tw), ink, 0);
            ts_.drawIn(r, Regular, 12.f, {tx, np.y + 42, tw, 16}, ts_.ellipsize(Regular, 12.f, sub, tw), ink2, 0);
        } else {
            float tx = np.x + 14, tw = np.w - 28;
            ts_.drawIn(r, Semibold, 12.5f, {tx, art.bottom() + 10, tw, 16}, ts_.ellipsize(Semibold, 12.5f, title, tw), ink, 0);
            ts_.drawIn(r, Regular, 11.5f, {tx, art.bottom() + 27, tw, 15}, ts_.ellipsize(Regular, 11.5f, sub, tw), ink2, 0);
        }
        const char* syms[3] = {"backward.fill", m.playing ? "pause.fill" : "play.fill", "forward.fill"};
        const char* ids[3] = {"cc:prev", "cc:play", "cc:next"};
        bool on[3] = {m.have && m.canPrev, m.have && m.canPlay, m.have && m.canNext};
        float by = np.bottom() - 36, step = wCells >= 4 ? 54.f : 38.f;
        for (int i = 0; i < 3; i++) {
            Rect b{np.cx() + (i - 1) * step - 14, by, 28, 28};
            if (hover_ == ids[i] && on[i]) r.rect(b, 14, fg(0.10f));
            symbol(b.inset(6), syms[i], on[i] ? ink : fg(0.32f), 0);
            if (on[i]) hits.push_back({ids[i], b});
        }
    };

    auto drawSliders = [&](int rIdx) {
        auto slider = [&](int idx, int sr, const std::string& title, float value, const std::string& sym, int fb) {
            Rect f = cell(0, sr, 4, 1);
            module(f, 26, "");
            hits.push_back({"cc:slider:" + std::to_string(idx), f});
            ts_.drawIn(r, Semibold, 12.5f, {f.x + 16, f.y + 9, f.w - 32, 16}, title, ink, 0);
            float trackL = f.x + 36, trackR = f.right() - (idx == 1 ? 62 : 36);
            Rect t{trackL, f.y + 40, std::max(40.f, trackR - trackL), 6};
            ccSlider_[idx] = t.inset(-10, -14);
            r.rect(t, 3, fg(dark ? 0.22f : 0.16f));
            float fw = std::max(6.f, t.w * std::clamp(value, 0.f, 1.f));
            r.rect({t.x, t.y, fw, 6}, 3, Color::white(0.95f));
            Rect knob{t.x + fw - 8, t.cy() - 8, 16, 16};
            r.shadow(knob.offset(0, 1.5f), 8, 5, Color::black(0.28f));
            r.rect(knob, 8, Color::white(0.98f));
            symbol({f.x + 14, t.cy() - 7, 14, 14}, idx == 0 ? "sun.min" : "speaker.wave.1.fill", ink2, fb);
            symbol({trackR + 8, t.cy() - 7, 15, 14}, sym, ink, fb);
            if (idx == 1) {
                Rect b{f.right() - 14 - 22, f.y + 6, 22, 22};
                if (std::string over = overVolumeText(); !over.empty())
                    ts_.drawIn(r, Semibold, 12.5f, {b.x - 66, f.y + 9, 60, 16}, over, Color::rgb(255, 69, 58), 2);
                if (hover_ == "cc:audio") r.rect(b, 11, fg(0.10f));
                symbol(b.inset(4), "audio.output", ink, 125);
                hits.push_back({"cc:audio", b.inset(-4)});
            }
        };
        float bri = sys::hasBacklight() ? sys::brightness() : settings_.num("display.brightness");
        float vol = sys::audio().ok ? (sys::audio().muted ? 0.f : std::min(1.f, sys::audio().volume / maxVolume()))
                                    : settings_.num("sound.volume");
        slider(0, rIdx, tr("Display"), bri, "sun.max.fill", 124);
        slider(1, rIdx + 1, tr("Sound"), vol,
               vol <= 0.01f ? "speaker.slash.fill" : vol < 0.34f ? "speaker.wave.1.fill"
                   : vol < 0.67f ? "speaker.wave.2.fill" : "speaker.wave.3.fill", 125);
    };

    auto drawQuickRow = [&](int rIdx, bool compactLineup) {
        drawFullCircle(0, rIdx, "cc:dark", dark ? "moon.fill" : "sun.max.fill", 124, dark);
        if (compactLineup) drawFullCircle(1, rIdx, "cc:lineup", "rectangle.lineup", 112, lineupOn);
        else drawFullCircle(1, rIdx, "cc:calc", "plus.forwardslash.minus", 8, false);
        if (compactLineup) drawFullCircle(2, rIdx, "cc:calc", "plus.forwardslash.minus", 8, false);
        else drawFullCircle(2, rIdx, "cc:lowpower", "battery.25percent", 102, canLow && pw.profile == "power-saver");
        drawFullCircle(3, rIdx, "cc:shot", "camera.viewfinder", 112, false);
    };

    std::string wifiSub = !wifi ? tr("Off") : !wf.current.empty() ? wf.current : tr("Not Connected");
    int row = 0;
    if (lay == 0) {
        // Tahoe (exact Image 1)
        drawPill(0, 0, "cc:wifi", wifiSym, 101, wifi, "Wi-Fi", wifiSub, joining);
        drawFullCircle(0, 1, "cc:bluetooth", "bluetooth", 121, bt, btWorking);
        drawFullCircle(1, 1, "cc:nearby", "dot.radiowaves.left.and.right", 122, nearby);
        if (showMedia) {
            drawNowPlaying(2, 0, 2);
            row = 2;
            if (showFocus) {
                drawPill(0, row, "cc:focus", "moon.fill", 123, focusOn, tr("Focus"), focusOn ? tr("On") : "");
                drawFullCircle(2, row, "cc:lineup", "rectangle.lineup", 112, lineupOn);
                drawFullCircle(3, row, "cc:mirror", "rectangle.on.rectangle", 112, false);
                row++;
            }
        } else {
            drawPill(2, 0, "cc:focus", "moon.fill", 123, focusOn, tr("Focus"), focusOn ? tr("On") : "");
            drawFullCircle(2, 1, "cc:lineup", "rectangle.lineup", 112, lineupOn);
            drawFullCircle(3, 1, "cc:mirror", "rectangle.on.rectangle", 112, false);
            row = 2;
        }
        drawSliders(row); row += 2;
        if (showQuick) { drawQuickRow(row, false); row++; }
    } else if (lay == 1) {
        // Compact
        drawFullCircle(0, row, "cc:wifi", wifiSym, 101, wifi, joining);
        drawFullCircle(1, row, "cc:bluetooth", "bluetooth", 121, bt, btWorking);
        drawFullCircle(2, row, "cc:nearby", "dot.radiowaves.left.and.right", 122, nearby);
        drawFullCircle(3, row, "cc:focus", "moon.fill", 123, focusOn);
        row++;
        drawSliders(row); row += 2;
        if (showQuick) { drawQuickRow(row, true); row++; }
    } else {
        // Media Focus
        if (showMedia) { drawNowPlaying(0, row, 4); row += 2; }
        drawFullCircle(0, row, "cc:wifi", wifiSym, 101, wifi, joining);
        drawFullCircle(1, row, "cc:bluetooth", "bluetooth", 121, bt, btWorking);
        drawFullCircle(2, row, "cc:focus", "moon.fill", 123, focusOn);
        drawFullCircle(3, row, "cc:lineup", "rectangle.lineup", 112, lineupOn);
        row++;
        drawSliders(row); row += 2;
        if (showQuick) { drawQuickRow(row, false); row++; }
    }

    if (showVpn) {
        const sys::Vpn* v = nullptr;
        for (auto& x : vpnList) if (x.active || x.connecting) v = v ? v : &x;
        if (!v) for (auto& x : vpnList) if (x.path == settings_.str("vpn.last")) v = &x;
        if (!v) v = &vpnList.front();
        Rect f = cell(0, row++, 4, 1);
        module(f, u / 2, "cc:vpn");
        const float d = 44, p = (f.h - d) / 2;
        Rect c{f.x + p, f.y + p, d, d};
        circle(c, v->active ? "lock.fill" : "lock", 101, v->active);
        if (v->connecting) { Color rc = kAccent; rc.a = 1; ringSpinner(r, c.inset(-5), rc, motion::now(), 2.5f); animating_ = true; }
        float tx = c.right() + 10, tw = f.right() - p - 4 - tx;
        std::string state = v->connecting ? tr("Connecting…") : v->active ? tr("Connected") : tr("Not Connected");
        ts_.drawIn(r, Semibold, 13, {tx, f.cy() - 16, tw, 16}, ts_.ellipsize(Semibold, 13, trf("VPN · %1", v->name), tw), ink, 0);
        ts_.drawIn(r, Regular, 11.5f, {tx, f.cy() + 1, tw, 15}, state, ink2, 0);
    }

    // Bottom centered "Edit Controls" capsule pill (macOS 26 Tahoe)
    float editY = y0 + row * (u + gap) + editGap - gap;
    Rect editR{x0 + (CW - 116) / 2, editY, 116, editH};
    module(editR, editH / 2, "cc:edit");
    ts_.drawIn(r, Semibold, 11.5f, editR, tr("Edit Controls"), ink, 1);
    r.setOpacity(1);
}

// an output from ALSA: the sound server opens it if it hasn't, and plays there from now on
void Shell::pickAlsaOutput(const sys::AlsaOutput& o) {
    std::string err;
    if (sys::setAlsaOutput(o, &err)) {
        settings_.setStr("sound.output", o.pcm);   // reopened after the sound server restarts
        settings_.save();
    } else {
        notify(tr("Sound"), err, 125, "");
    }
    redrawAll();
}

// an input from ALSA (Built-in Microphone, the mic jack, USB): opened if need be, the default input from now on
void Shell::pickAlsaInput(const sys::AlsaInput& i) {
    std::string err;
    if (sys::setAlsaInput(i, &err)) {
        settings_.setStr("sound.input", i.pcm);   // reopened at login
        settings_.save();
    } else {
        notify(tr("Sound"), err, 125, "");
    }
    redrawAll();
}

void Shell::ccVolumeFill(gfx::Renderer& r, const Rect& t, float v, bool dark) {
    float fw = std::max(t.h, t.w * std::clamp(v, 0.f, 1.f));
    Rect fill{t.x, t.y, fw, t.h};
    auto white = [&] {
        r.rect(fill, t.h / 2, Color::white(0.95f));
        if (!dark) r.rectBorder(fill, t.h / 2, Color::black(0), 0.75f, Color::black(0.10f));
    };
    if (maxVolume() <= 1.f) {
        white();
        return;
    }
    const Color red = Color::rgb(255, 69, 58);
    float mid = t.x + t.w * 0.5f;   // 100%
    Rect past{mid, t.y - 1, t.right() - mid + 1, t.h + 2}, upTo{t.x - 1, t.y - 1, mid - t.x + 1, t.h + 2};
    r.pushClip(past);   // the range past 100%, faintly red: where it starts shows at any volume
    r.rect(t, t.h / 2, red.alpha(dark ? 0.18f : 0.14f));
    r.popClip();
    r.pushClip(upTo);
    white();
    r.popClip();
    if (fw > mid - t.x) {
        r.pushClip(past);
        r.rect(fill, t.h / 2, red);
        r.popClip();
    } else {
        r.rect({mid - 1, t.y + 7, 2, t.h - 14}, 1, red.alpha(0.85f));   // the notch at 100%
    }
}

std::string Shell::overVolumeText() const {
    const auto& a = sys::audio();
    if (maxVolume() <= 1.f || !a.ok || a.muted || a.volume < 1.005f) return "";
    return std::to_string((int)std::lround(std::min(a.volume, maxVolume()) * 100)) + "%";
}

void Shell::setSlider(int idx, float x) {
    if (idx < 0 || idx > 1) return;
    Rect t = ccSlider_[idx];
    if (t.w <= 0) return;
    float v = std::clamp((x - t.x) / t.w, 0.f, 1.f);
    // the real backlight and sound server; settings.conf only without them
    if (idx == 0 && sys::hasBacklight()) sys::setBrightness(v);
    else if (idx == 1 && sys::audio().ok) sys::setVolume(v * maxVolume());
    else settings_.set(idx == 0 ? "display.brightness" : "sound.volume", v);
    redrawAll();
}

// Control Center switches act on the machine (NetworkManager, BlueZ,
// GSettings); settings.conf keeps a copy for machines without them.
void Shell::ccToggle(const std::string& what) {
    if (what == "wifi" && sys::wifi().present) {
        sys::setWifiEnabled(!sys::wifi().enabled);
    } else if (what == "bluetooth" && sys::bluetooth().present) {
        sys::setBluetoothPowered(!sys::bluetooth().powered);
    } else if (what == "focus") {
        bool on = !doNotDisturb();
        sys::gsSetBool("org.gnome.desktop.notifications", "show-banners", !on);
        settings_.setFlag("focus", on);
        settings_.save();
    } else if (what == "dark") {
        // Dark Mode: on or off for good (Auto ends here; Settings > Appearance brings it back)
        setAppearance(settings_, isDark() ? AppearLight : AppearDark);
        settings_.save();
        settingsChanged(nullptr);   // the apps see the new choice (and follow color-scheme)
        followAppearance();         // now, not at the next poll
    } else if (what == "airplane") {   // on: Wi-Fi and Bluetooth off; off: Wi-Fi back on
        bool wifi = sys::wifi().present ? sys::wifi().enabled : settings_.flag("wifi");
        bool bt = sys::bluetooth().present ? sys::bluetooth().powered : settings_.flag("bluetooth");
        if (wifi || bt) {
            if (sys::wifi().present) sys::setWifiEnabled(false); else settings_.setFlag("wifi", false);
            if (sys::bluetooth().present) sys::setBluetoothPowered(false); else settings_.setFlag("bluetooth", false);
        } else if (sys::wifi().present) sys::setWifiEnabled(true);
        else settings_.setFlag("wifi", true);
        settings_.save();
    } else if (what == "prev" || what == "play" || what == "next") {
        mediaControl(what == "play" ? "PlayPause" : what == "prev" ? "Previous" : "Next");
        ccMedia_.checkAt = now() + 0.35f;
        animating_ = true;
        return;
    } else if (what == "audio") {   // the Sound detail
        sys::refreshAudio();
        ccDetail_ = "sound";
        redrawAll();
        return;
    } else if (what == "back") {
        ccDetail_.clear();
        redrawAll();
        return;
    } else if (what.rfind("out:", 0) == 0) {
        size_t i = (size_t)atoi(what.c_str() + 4);
        if (i < ccOutFns_.size()) {
            auto fn = ccOutFns_[i];
            fn();
        }
        redrawAll();
        return;
    } else if (what.rfind("in:", 0) == 0) {
        size_t i = (size_t)atoi(what.c_str() + 3);
        if (i < ccInFns_.size()) {
            auto fn = ccInFns_[i];
            fn();
        }
        redrawAll();
        return;
    } else if (what == "soundsettings") {
        ccOpen_ = false;
        ccDetail_.clear();
        startApp("settings", "sound");
        return;
    } else if (what == "calc") {
        ccOpen_ = false;
        startApp("calculator");
        redrawAll();
        return;
    } else if (what == "edit") {
        ccOpen_ = false;
        startApp("settings", "controlcenter");
        redrawAll();
        return;
    } else if (what == "mirror" || what == "settings") {
        ccOpen_ = false;
        // screen mirroring: velocity-compositor's screen-mode chooser (Super+P), else Settings > Displays
        if (what == "mirror" && compositorCtl("screen-mode")) {
            redrawAll();
            return;
        }
        startApp("settings", what == "mirror" ? "displays" : "");
        return;
    } else if (what == "shot") {   // once Control Center has gone
        ccOpen_ = false;
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        std::string dir = n > 0 ? std::string(exe, n) : std::string();
        dir = dir.substr(0, dir.rfind('/'));
        spawnDetached({"sh", "-c", "sleep 0.35; ctl=\"${XDG_RUNTIME_DIR}/velocity-compositor-${WAYLAND_DISPLAY}.ctl\"; if [ -p \"$ctl\" ]; then printf 'screenshot screen\\n' > \"$ctl\"; else exec \"$0\"; fi", dir + "/velocity-screenshot"});
        redrawAll();
        return;
    } else if (what == "lineup") {
        compositorCtl(lineupIsOn() ? "lineup off" : "lineup on");
        lineupWant_ = !lineupIsOn();   // the compositor writes its file in a moment: shown as asked till then
        lineupWantAt_ = motion::now();
        redrawAll();
        return;
    } else if (what == "lowpower") {
        const sys::Power& p = sys::power();
        if (std::find(p.profiles.begin(), p.profiles.end(), "power-saver") != p.profiles.end())
            sys::setPowerProfile(p.profile == "power-saver" ? "balanced" : "power-saver");
        sys::refreshPower();
    } else if (what == "input") {
        if (inputLayouts_.size() >= 2) setInputLayout((inputLayout_ + 1) % (int)inputLayouts_.size());
        return;
    } else if (what == "vpn") {   // off if one is up; else the last one used (or the first)
        const auto& vs = sys::vpns();
        bool any = false;
        for (auto& v : vs)
            if (v.active || v.connecting) {
                any = true;
                vpnSwitch(v.path, false);
            }
        if (!any && !vs.empty()) {
            std::string pick = vs.front().path;
            for (auto& v : vs)
                if (v.path == settings_.str("vpn.last")) pick = v.path;
            vpnSwitch(pick, true);
        }
        redrawAll();
        return;
    } else {
        settings_.toggle(what);
        settings_.save();
    }
    sys::refreshStatus();
    settingsChanged(nullptr);
    redrawAll();
}

} // namespace shell
