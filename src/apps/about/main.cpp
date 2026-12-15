// velocity-about: About This Computer (the Velocity menu's first item). A small window of one size: the
// computer drawn with your wallpaper on its screen (a laptop, or a monitor for anything else), its
// name and maker, then what it is made of (processor, graphics, memory) and the release it runs.
// More Info… opens the whole story: System Settings ▸ General ▸ About.
#include "sphere/app.h"
#include "sphere/sysinfo.h"
#include "sphere/system.h"
#include "sphere/version.h"
#include "sphere/wallpaper.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace sphere;
using namespace text;

namespace {

constexpr int kW = 300;
constexpr float kTop = 38, kPad = 22;
constexpr float kLabelW = 92, kGap = 8;      // the labels' column (right-aligned), then the values'
constexpr float kRowSize = 11.5f, kRowLine = 15.5f;

// a processor's or a graphics card's name without the trademark marks and the driver's details:
// "Intel(R) Core(TM) i5" -> "Intel Core i5", "GeForce GTX 1060/PCIe/SSE2" -> "GeForce GTX 1060",
// "AMD Radeon 780M (radeonsi, gfx1103_r1, LLVM 17.0.6, DRM 3.57)" -> "AMD Radeon 780M"
std::string tidy(std::string s) {
    for (const char* mark : {"(R)", "(r)", "(TM)", "(tm)", "®", "™"})
        for (size_t p; (p = s.find(mark)) != std::string::npos;) s.erase(p, strlen(mark));
    if (size_t p = s.find('/'); p != std::string::npos && s.find_first_of("(", 0) > p) s.erase(p);
    if (size_t p = s.find(" ("); p != std::string::npos && (s.find("LLVM", p) != std::string::npos ||
                                                             s.find("DRM", p) != std::string::npos))
        s.erase(p);
    for (size_t p; (p = s.find("  ")) != std::string::npos;) s.erase(p, 1);
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

class About : public App {
public:
    About() : App(*findApp("about"), kW, 470) { setMinSize(kW, 300); }

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return kTop; }
    bool resizable() const override { return false; }

    void started(const std::vector<std::string>&) override {
        setTitle(tr("About This Computer"));
        read();
    }
    void languageChanged() override {
        setTitle(tr("About This Computer"));
        read();   // the processor's line is translated ("(16 threads)")
    }
    void tick() override {
        if (r().takeDecoded()) redraw();   // the wallpaper on the drawn screen
    }
    void click(const std::string& hit, bool) override {
        if (hit == "more") withToken([](std::string token) { launch("settings", {"about"}, token); });
    }
    bool key(const platform::InputEvent& e) override {
        if (!e.pressed) return false;
        if (e.keysym == XKB_KEY_Escape) {
            baseAction(ActClose);
            return true;
        }
        if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
            click("more", false);
            return true;
        }
        return false;
    }
    void build(ui::Node& root, bool focused) override;

private:
    struct Line { std::string label, value; };
    std::string model_, maker_;
    std::vector<Line> lines_;
    bool laptop_ = false;
    int sizedFor_ = 0;   // the height the window was last made (it follows its contents)

    void read();
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);
    void drawComputer(const Rect& f);
    void drawScreen(const Rect& s, float radius);
};

void About::read() {
    sys::refreshMachine();
    const sys::Machine& m = sys::machine();
    // the model (from the firmware) as the title, else the system's name; the maker under it
    model_ = !m.model.empty() ? m.model : sysinfo::isVelocityOS() ? "Velocity OS" : "Velocity Shell Desktop";
    maker_ = m.vendor;
    laptop_ = m.chassis == "laptop" || m.chassis == "convertible" || m.chassis == "tablet" ||
        sysinfo::batteryPercent() >= 0;
    lines_.clear();
    lines_.push_back({tr("Name"), !m.prettyName.empty() ? m.prettyName : m.hostname});
    lines_.push_back({tr("Processor"), tidy(sysinfo::cpuModel())});
    lines_.push_back({tr("Graphics"), tidy(r().glRendererName())});
    lines_.push_back({tr("Memory"), sysinfo::memoryTotal()});
    // the release: its city and number; Velocity Shell Desktop says what it runs on
    std::string rel = *version::name() ? std::string(version::name()) + " " + version::number() : version::number();
    if (sysinfo::isVelocityOS()) {
        lines_.push_back({"Velocity OS", rel});
    } else {
        lines_.push_back({"Velocity Shell", rel});
        if (!m.os.empty()) lines_.push_back({tr("System"), m.os});
    }
    redraw();
}

// words in lines no wider than maxW (a word wider than that stays whole)
std::vector<std::string> About::wrap(const std::string& s, Font f, float size, float maxW) {
    std::vector<std::string> lines;
    std::string cur;
    size_t i = 0;
    while (i < s.size()) {
        size_t sp = s.find(' ', i);
        std::string word = s.substr(i, sp == std::string::npos ? std::string::npos : sp - i);
        std::string trial = cur.empty() ? word : cur + " " + word;
        if (!cur.empty() && ts().measure(f, size, trial) > maxW) {
            lines.push_back(cur);
            cur = word;
        } else {
            cur = trial;
        }
        if (sp == std::string::npos) break;
        i = sp + 1;
    }
    if (!cur.empty()) lines.push_back(cur);
    return lines;
}

// the wallpaper, cropped to the screen (the procedural scene: a calm gradient in the accent)
void About::drawScreen(const Rect& s, float radius) {
    auto& R = r();
    std::string path = resolveWallpaper(settings()).path;
    int pw = (int)std::ceil(s.w * R.scale()), ph = (int)std::ceil(s.h * R.scale());
    gfx::Texture t = path.empty() ? gfx::Texture{} : R.loadImageAsync(path, pw, ph);
    if (t) {
        R.pushClip(s);
        float k = std::max(s.w / t.w, s.h / t.h);
        R.image({s.cx() - t.w * k / 2, s.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 0);
        R.popClip();
    } else {
        R.rectGradient(s, radius, kAccent.mul(0.55f), kAccent.mul(0.25f));
    }
}

// a laptop (lid and base) or a monitor on its stand, in aluminium grey, the screen in a black bezel
void About::drawComputer(const Rect& f) {
    auto& R = r();
    const bool dark = isDark();
    const Color metalTop = dark ? Color::rgb(150, 152, 158) : Color::rgb(214, 216, 220);
    const Color metalBottom = dark ? Color::rgb(104, 106, 112) : Color::rgb(170, 172, 178);
    const Color bezel = Color::rgb(18, 18, 20);
    if (laptop_) {
        float lw = 148, lh = 96;
        Rect lid{f.cx() - lw / 2, f.y + 4, lw, lh};
        R.shadow(lid, 9, 14, Color::black(dark ? 0.45f : 0.22f));
        R.rect(lid, 9, metalBottom);                              // the lid's edge
        R.rect(lid.inset(1), 8, bezel);
        Rect screen = lid.inset(6);
        screen.h -= 2;
        drawScreen(screen, 3);
        R.rect({lid.cx() - 9, lid.y + 2, 18, 2.5f}, 1.25f, Color::rgb(40, 40, 44));   // the camera's notch
        // the base: wider than the lid, a lip to open it in the middle
        float bw = 182;
        Rect base{f.cx() - bw / 2, lid.bottom() - 1, bw, 7};
        R.rectGradient(base, 3.5f, metalTop, metalBottom);
        R.rect({f.cx() - 16, base.y, 32, 2.5f}, 1.25f, metalBottom.mul(0.85f));
        R.rect({base.x + 10, base.bottom() - 0.5f, base.w - 20, 1.5f}, 0.75f, Color::black(dark ? 0.5f : 0.18f));
    } else {
        float mw = 156, mh = 92;
        Rect mon{f.cx() - mw / 2, f.y + 2, mw, mh};
        // the stand: a neck and a foot, behind the screen
        R.rectGradient({f.cx() - 14, mon.bottom() - 6, 28, 24}, 2, metalTop, metalBottom);
        R.rectGradient({f.cx() - 34, mon.bottom() + 16, 68, 5}, 2.5f, metalTop, metalBottom);
        R.shadow(mon, 7, 14, Color::black(dark ? 0.45f : 0.22f));
        R.rect(mon, 7, metalBottom);
        R.rect(mon.inset(1), 6, bezel);
        drawScreen(mon.inset(5), 2);
    }
}

void About::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const bool see = seeThrough();
    root.onPaint([&R, see](const Rect& f) {
        Color bg = isDark() ? Color::rgb(36, 36, 38) : Color::rgb(246, 246, 246);
        if (see) {
            R.erase(f, kWinR);
            R.rect(f, kWinR, bg.alpha(0.84f));
        } else {
            R.rect(f, kWinR, bg);
        }
    });
    root.add(L.box().absolute(0, 0).size(W.w, kTop).hit("title"));

    float y = kTop + 6;
    // the computer
    ui::Node& pic = L.box().absolute(0, y).size(W.w, 122);
    pic.onPaint([this](const Rect& f) { drawComputer(f); });
    root.add(pic);
    y += 134;

    // its model, and who made it
    auto title = wrap(model_, Semibold, 20, W.w - 2 * kPad);
    for (const auto& t : title) {
        ui::Node& n = L.box().absolute(kPad, y).size(W.w - 2 * kPad, 26);
        n.onPaint([this, t, focused](const Rect& f) {
            ts().drawIn(r(), Semibold, 20, f, t, fg(focused ? 0.9f : 0.6f), 1);
        });
        root.add(n);
        y += 26;
    }
    if (!maker_.empty()) {
        std::string mk = ts().ellipsize(Regular, 12, maker_, W.w - 2 * kPad);
        ui::Node& n = L.box().absolute(kPad, y + 1).size(W.w - 2 * kPad, 16);
        n.onPaint([this, mk](const Rect& f) { ts().drawIn(r(), Regular, 12, f, mk, fg(0.5f), 1); });
        root.add(n);
        y += 18;
    }
    y += 18;

    // what it is made of: the labels right-aligned, the values beside them
    const float lx = kPad - 4, vx = lx + kLabelW + kGap, vw = W.w - vx - kPad + 4;
    for (const auto& ln : lines_) {
        auto vals = wrap(ln.value, Regular, kRowSize, vw);
        if (vals.empty()) vals.push_back("—");
        if (vals.size() > 3) vals.resize(3);
        float h = vals.size() * kRowLine;
        std::string label = ln.label;
        ui::Node& n = L.box().absolute(lx, y).size(W.w - 2 * lx, h);
        n.onPaint([this, label, vals, vw](const Rect& f) {
            std::string l = ts().ellipsize(Medium, kRowSize, label, kLabelW);
            float tw = ts().measure(Medium, kRowSize, l);
            ts().draw(r(), Medium, kRowSize, f.x + kLabelW - tw, f.y, l, fg(0.85f));
            for (size_t i = 0; i < vals.size(); i++)
                ts().draw(r(), Regular, kRowSize, f.x + kLabelW + kGap, f.y + i * kRowLine,
                          ts().ellipsize(Regular, kRowSize, vals[i], vw), fg(0.55f));
        });
        root.add(n);
        y += h + 5;
    }
    y += 16;

    // More Info…
    std::string more = tr("More Info…");
    float bw = std::max(110.f, ts().measure(Medium, 13, more) + 32);
    bool hot = hover() == "more";
    ui::Node& b = L.box().absolute((W.w - bw) / 2, y).size(bw, 28).hit("more");
    b.onPaint([this, &R, more, hot, focused](const Rect& f) {
        R.rect(f, 14, fg(hot ? 0.16f : 0.10f));
        R.rectBorder(f, 14, Color::black(0), 0.5f, fg(0.08f));
        float tw = ts().measure(Medium, 13, more);
        ts().draw(R, Medium, 13, f.cx() - tw / 2, f.cy() - 8, more, fg(focused ? 0.85f : 0.6f));
    });
    root.add(b);
    y += 28 + 24;

    // the window is as tall as what it shows
    int need = (int)std::ceil(y);
    if (need != sizedFor_ && std::abs(need - (int)W.h) > 1) {
        sizedFor_ = need;
        setMinSize(kW, need);
        resizeWindow(kW, need, false);
    }
}

} // namespace

int main(int argc, char** argv) {
    About app;
    return app.run(argc, argv);
}
