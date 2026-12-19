// velocity-forcequit: Force Quit Applications (⌥⌘⎋, Force Quit… in the Velocity menu).
// a small window: a line of help, the open apps (icon and name) in a list, and Force Quit under it
// (Relaunch for Files). The list is the shell's (it knows every app's process and the
// other apps' windows): asked for every second ("apps"); "force-quit <key>..." does it (src/shell/forcequit.cpp).
// (⌥⌘⎋ spelled out under the list: the fonts have no ⎋.) ⌘-click adds to the selection, shift-click a range; ↑ ↓ move
// it, Return forces, Esc closes the window.
#include "sphere/app.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <set>

using namespace sphere;
using namespace text;

namespace {

constexpr int kW = 420, kH = 440;
constexpr float kRowH = 30, kPad = 20, kTop = 44;
const Color kRed = Color::rgb(255, 59, 48), kRedHot = Color::rgb(255, 90, 80);

class ForceQuit : public App {
public:
    ForceQuit() : App(*findApp("forcequit"), kW, kH) { setMinSize(340, 320); }

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return kTop; }

    void started(const std::vector<std::string>&) override { setTitle(tr("Force Quit Applications")); }
    void languageChanged() override { setTitle(tr("Force Quit Applications")); }

    void tick() override {
        if (now() - polledAt_ >= 1 && sendShell({"apps"})) polledAt_ = now();
    }

    void shellOther(const Msg& m) override {
        if (m.empty() || m[0] != "apps") return;
        std::vector<Entry> list;
        for (size_t i = 1; i + 3 < m.size(); i += 4) list.push_back({m[i], m[i + 1], m[i + 2], atoi(m[i + 3].c_str())});
        // keep what was selected if it is still there
        std::set<std::string> keep;
        for (auto& e : list)
            if (sel_.count(e.key)) keep.insert(e.key);
        sel_ = keep;
        apps_ = std::move(list);
        if (sel_.empty() && !apps_.empty()) {
            sel_.insert(apps_[0].key);
            anchor_ = 0;
        }
        redraw();
    }

    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    void scroll(const std::string& hit, float dy) override {
        scroll_ = std::clamp(scroll_ + dy * 2.5f, 0.f, scrollMax_);
        redraw();
    }

private:
    struct Entry { std::string key, name, icon; int proc = -1; };
    std::vector<Entry> apps_;
    std::set<std::string> sel_;
    int anchor_ = 0;   // shift-click selects from here
    float polledAt_ = -10, scroll_ = 0, scrollMax_ = 0;
    bool confirm_ = false;
    Presence confirmShown_;
    Rect listPainted_;   // the "Do you want to force … to quit?" sheet

    int indexOf(const std::string& key) const {
        for (size_t i = 0; i < apps_.size(); i++)
            if (apps_[i].key == key) return (int)i;
        return -1;
    }
    std::vector<const Entry*> selected() const {
        std::vector<const Entry*> out;
        for (auto& e : apps_)
            if (sel_.count(e.key)) out.push_back(&e);
        return out;
    }
    // Files alone: Relaunch (it is started again)
    bool relaunch() const {
        auto s = selected();
        return s.size() == 1 && s[0]->key.rfind("sphere:", 0) == 0 && s[0]->icon == "Files";
    }
    void ask() {
        if (selected().empty()) return;
        confirm_ = true;
        redraw();
    }
    void forceNow() {
        Msg m{"force-quit"};
        for (auto* e : selected()) m.push_back(e->key);
        confirm_ = false;
        if (m.size() > 1) sendShell(m);
        sel_.clear();
        redraw();
    }
    void select(int i) {
        if (apps_.empty()) return;
        i = std::clamp(i, 0, (int)apps_.size() - 1);
        sel_ = {apps_[i].key};
        anchor_ = i;
        // keep it in view
        const Rect W = window();
        float listH = listRect(W).h;
        float y = i * kRowH;
        if (y < scroll_) scroll_ = y;
        if (y + kRowH > scroll_ + listH) scroll_ = y + kRowH - listH;
        redraw();
    }
    Rect listRect(const Rect& W) const {
        float top = kTop + 46;
        return {kPad, top, W.w - 2 * kPad, std::max(60.f, W.h - top - 70)};
    }
    void drawIcon(const Entry& e, const Rect& f);
    void buildConfirm(ui::Node& root);
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);
};

std::vector<std::string> ForceQuit::wrap(const std::string& s, Font f, float size, float maxW) {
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

void ForceQuit::drawIcon(const Entry& e, const Rect& f) {
    auto& R = r();
    if (!e.icon.empty() && e.icon[0] == '/') {   // another app's icon file
        int px = (int)std::ceil(f.w * R.scale());
        if (gfx::Texture t = R.loadImage(e.icon, px, px, true)) {
            float k = std::min(f.w / t.w, f.h / t.h);
            R.image({f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 0);
            return;
        }
    }
    if (!e.icon.empty())
        if (gfx::Texture t = themeIcon(e.icon)) {
            R.image(f.inset(-f.w * 0.06f), t.id, 0);
            return;
        }
    if (e.proc >= 0) icons().appIcon(R, f, e.proc, "");
    else symbol(f.inset(2), "app.dashed", fg(0.55f), 8);
}

void ForceQuit::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const bool see = seeThrough();
    root.onPaint([&R, see](const Rect& f) {
        if (see) {
            R.erase(f, kWinR);
            R.rect(f, kWinR, (isDark() ? Color::rgb(36, 36, 38) : Color::rgb(246, 246, 246)).alpha(0.82f));
        } else {
            R.rect(f, kWinR, isDark() ? Color::rgb(36, 36, 38) : Color::rgb(246, 246, 246));
        }
    });
    // the title bar (moves the window), the title after the traffic lights
    ui::Node& bar = L.box().absolute(0, 0).size(W.w, kTop).hit("title");
    std::string title = tr("Force Quit Applications");
    bar.onPaint([this, title, focused](const Rect& f) {
        float x = titleX();
        ts().draw(r(), Semibold, 13, f.x + x, f.y + 14, ts().ellipsize(Semibold, 13, title, f.w - x - 16), fg(focused ? 0.85f : 0.45f));
    });
    root.add(bar);

    // the help line
    std::string help = tr("If an app doesn't respond for a while, select its name and click Force Quit.");
    auto lines = wrap(help, Regular, 12.5f, W.w - 2 * kPad);
    ui::Node& helpN = L.box().absolute(kPad, kTop + 2).size(W.w - 2 * kPad, 40);
    helpN.onPaint([this, lines](const Rect& f) {
        for (size_t i = 0; i < lines.size() && i < 2; i++)
            ts().draw(r(), Regular, 12.5f, f.x, f.y + i * 17, lines[i], fg(0.80f));
    });
    root.add(helpN);

    // the list
    const Rect lr = listRect(W);
    scrollMax_ = std::max(0.f, apps_.size() * kRowH - lr.h);
    scroll_ = std::clamp(scroll_, 0.f, scrollMax_);
    ui::Node& list = L.box().absolute(lr.x, lr.y).size(lr.w, lr.h).hit("list");
    list.onPaint([this, &R](const Rect& f) {
        listPainted_ = f;   // the rows clip to it (painted rects are the surface's, past the window's margin)
        R.rect(f, 10, isDark() ? Color::rgb(28, 28, 30) : Color::white());
        R.rectBorder(f, 10, Color::black(0), 1, fg(0.12f));
    });
    root.add(list);
    // the rows, clipped to the list: an app that opens fades in, one that quits leaves a gap the rest close
    ui::Node& rows = L.box().absolute(lr.x, lr.y).size(lr.w, lr.h).clip().key("rows", 0);
    root.add(rows);
    for (size_t i = 0; i < apps_.size(); i++) {
        float y = 5 + i * kRowH - scroll_;
        const Entry e = apps_[i];
        bool on = sel_.count(e.key) > 0;
        ui::Node& row = L.box().absolute(5, y).size(lr.w - 10, kRowH).hit("row:" + std::to_string(i)).key(e.key);
        row.onPaint([this, &R, e, on, focused](const Rect& f) {
            R.pushClip(listPainted_.inset(1));
            if (on) R.rect(f, 6, focused ? kAccent : fg(0.18f));
            drawIcon(e, {f.x + 8, f.cy() - 10, 20, 20});
            Color ink = on && focused ? Color::white() : fg(0.88f);
            ts().draw(R, Regular, 13, f.x + 36, f.cy() - 8,
                      ts().ellipsize(Regular, 13, e.name, f.w - 46), ink);
            R.popClip();
        });
        rows.add(row);
    }
    if (apps_.empty()) {
        std::string none = tr("No apps are open");
        ui::Node& n = L.box().absolute(lr.x, lr.y).size(lr.w, lr.h);
        n.onPaint([this, none](const Rect& f) {
            float tw = ts().measure(Regular, 13, none);
            ts().draw(r(), Regular, 13, f.cx() - tw / 2, f.cy() - 8, none, fg(0.45f));
        });
        root.add(n);
    }

    // under the list: how to open this window, and the button
    const float by = lr.bottom() + 18;
    std::string btn = relaunch() ? tr("Relaunch") : tr("Force Quit");
    float bw = ts().measure(Medium, 13, btn) + 32;
    bool can = !selected().empty();
    std::string hint = tr("You can open this window by pressing Option-Command-Esc.");
    auto hl = wrap(hint, Regular, 11, W.w - 2 * kPad - bw - 16);
    ui::Node& hintN = L.box().absolute(kPad, by - 2).size(W.w - 2 * kPad - bw - 16, 32);
    hintN.onPaint([this, hl](const Rect& f) {
        float y0 = f.y + (hl.size() > 1 ? 0 : 7);
        for (size_t i = 0; i < hl.size() && i < 2; i++) ts().draw(r(), Regular, 11, f.x, y0 + i * 15, hl[i], fg(0.50f));
    });
    root.add(hintN);
    ui::Node& b = L.box().absolute(W.w - kPad - bw, by).size(bw, 28);
    if (can) b.hit("force");
    bool hot = hover() == "force";
    b.onPaint([this, &R, can, hot, focused, btn](const Rect& f) {
        Color bg = !can ? fg(0.08f) : focused ? (hot ? accentHot() : kAccent) : fg(0.16f);
        R.rect(f, 8, bg);
        float tw = ts().measure(Medium, 13, btn);
        ts().draw(R, Medium, 13, f.cx() - tw / 2, f.cy() - 8, btn,
                  !can ? fg(0.30f) : focused ? Color::white() : fg(0.85f));
    });
    root.add(b);

    if ((confirmShown_ = presence("confirm", confirm_)).visible) buildConfirm(root);
}

void ForceQuit::buildConfirm(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    auto s = selected();
    if (s.empty()) {
        confirm_ = false;
        return;
    }
    std::string title = s.size() == 1 ? (relaunch() ? trf("Do you want to relaunch “%1”?", s[0]->name)
                                                    : trf("Do you want to force “%1” to quit?", s[0]->name))
                                      : trn("Do you want to force %1 app to quit?",
                                            "Do you want to force %1 apps to quit?",
                                            (long long)s.size());
    std::string msg = tr("You will lose any unsaved changes.");
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("confirm:dismiss").fade(confirmShown_.alpha)
        .inert(!confirmShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    ui::Node& card = L.box().column().w(std::min(320.f, W.w - 40)).pad(20, 18).gap(6).align(YGAlignCenter)
        .hit("confirm:card");
    card.zoom(confirmShown_.zoom);
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    const float tw = std::min(320.f, W.w - 40) - 40;
    {   // the app's icon above, as in alerts
        const Entry e = *s[0];
        ui::Node& ic = L.box().size(48, 48).margin(YGEdgeBottom, 4);
        ic.onPaint([this, e](const Rect& f) { drawIcon(e, f); });
        card.add(ic);
    }
    for (auto& l : wrap(title, Bold, 13.5f, tw)) card.add(L.label(l, Bold, 13.5f, kInk).h(18));
    for (auto& l : wrap(msg, Regular, 12, tw)) card.add(L.label(l, Regular, 12, fg(0.75f)).h(16));
    ui::Node& btns = L.box().row().gap(8).margin(YGEdgeTop, 12).alignSelf(YGAlignStretch);
    std::string ok = relaunch() ? tr("Relaunch") : tr("Force Quit");
    for (int i = 0; i < 2; i++) {
        std::string hid = i == 0 ? "confirm:cancel" : "confirm:ok";
        bool def = i == 1, hot = hover() == hid;
        ui::Node& bn = L.box().h(28).grow(1).center().hit(hid);
        bn.onPaint([&R, def, hot](const Rect& f) {
            R.rect(f, f.h / 2, def ? (hot ? kRedHot : kRed) : fg(hot ? 0.22f : 0.14f));
        });
        bn.add(L.label(i == 0 ? tr("Cancel") : ok, Medium, 13, def ? Color::white() : kInk));
        btns.add(bn);
    }
    card.add(btns);
    dim.add(card);
    root.add(dim);
}

void ForceQuit::click(const std::string& hit, bool dbl) {
    if (confirm_) {
        if (hit == "confirm:ok") forceNow();
        else if (hit == "confirm:cancel" || hit == "confirm:dismiss") confirm_ = false;
        redraw();
        return;
    }
    if (hit.rfind("row:", 0) == 0) {
        int i = atoi(hit.c_str() + 4);
        if (i < 0 || i >= (int)apps_.size()) return;
        const std::string& k = apps_[i].key;
        if (clickCmd()) {   // add or take away
            if (!sel_.erase(k)) sel_.insert(k);
            anchor_ = i;
        } else if (clickShift()) {   // a range from the anchor
            sel_.clear();
            for (int j = std::min(anchor_, i); j <= std::max(anchor_, i); j++)
                if (j >= 0 && j < (int)apps_.size()) sel_.insert(apps_[j].key);
        } else {
            sel_ = {k};
            anchor_ = i;
            if (dbl) ask();
        }
        redraw();
    } else if (hit == "list") {
        sel_.clear();
        redraw();
    } else if (hit == "force") {
        ask();
    }
}

bool ForceQuit::key(const platform::InputEvent& e) {
    if (confirm_) {
        if (e.keysym == XKB_KEY_Escape) confirm_ = false;
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) forceNow();
        else return false;
        redraw();
        return true;
    }
    int cur = -1;
    for (int i = 0; i < (int)apps_.size(); i++)
        if (sel_.count(apps_[i].key)) { cur = i; if (e.keysym == XKB_KEY_Up) break; }
    switch (e.keysym) {
    case XKB_KEY_Up: select(cur < 0 ? (int)apps_.size() - 1 : cur - 1); return true;
    case XKB_KEY_Down: select(cur < 0 ? 0 : cur + 1); return true;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter: ask(); return true;
    case XKB_KEY_Escape: quit(); return true;
    default: return false;
    }
}

} // namespace

int main(int argc, char** argv) {
    ForceQuit app;
    return app.run(argc, argv);
}
