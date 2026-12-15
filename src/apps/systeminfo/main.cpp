// velocity-systeminfo: System Information. Everything about the computer, section by section: the
// hardware (processor, memory and its modules, graphics and screens, disks, PCI, USB, sound, Bluetooth,
// power, cameras, input devices, printers), the network and the software. A sidebar of sections,
// each a table of what was read (report.cpp). Copy takes a line, a section or the whole report as text.
// Opened from the Velocity menu with Option held, and from System Settings > General > About.
#include "report.h"

#include "sphere/app.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

using namespace sphere;
using namespace text;

namespace {

enum { ActCopy = 1, ActCopySection, ActCopyReport, ActRefresh };

constexpr float kToolbarH = 52, kSideW = 224, kPadX = 24;
constexpr float kSize = 12, kLineH = 16, kRowPadY = 6, kHeadH = 30;

class SystemInfo : public App {
public:
    SystemInfo() : App(*findApp("systeminfo"), 920, 620) { setMinSize(680, 420); }

protected:
    void started(const std::vector<std::string>& args) override {
        setTitle(tr("System Information"));
        sysreport::setRenderer(r().glRendererName());
        select(!args.empty() && sysreport::entry(args[0]) ? args[0] : "overview");
    }
    void languageChanged() override {
        setTitle(tr("System Information"));
        cache_.clear();
        select(sel_);
    }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void scroll(const std::string& hit, float dy) override;
    bool key(const platform::InputEvent& e) override;
    std::vector<Menu> menus() override;
    void action(int id) override;

private:
    std::string sel_ = "overview";
    std::map<std::string, sysreport::Section> cache_;
    int rowSel_ = -1;   // the selected line: group << 16 | row (-1 = none)
    float sideScroll_ = 0, sideMax_ = 0, mainScroll_ = 0, mainMax_ = 0;

    const sysreport::Section& section() {
        auto it = cache_.find(sel_);
        if (it == cache_.end()) it = cache_.emplace(sel_, sysreport::read(sel_)).first;
        return it->second;
    }
    void select(const std::string& id) {
        if (!sysreport::entry(id)) return;
        if (id != sel_) mainScroll_ = 0;
        sel_ = id;
        rowSel_ = -1;
        section();
        redraw();
    }
    void step(int d) {
        const auto& es = sysreport::entries();
        for (size_t i = 0; i < es.size(); i++)
            if (sel_ == es[i].id) {
                int j = std::clamp((int)i + d, 0, (int)es.size() - 1);
                select(es[j].id);
                return;
            }
    }
    std::string sectionTitle() const {
        const auto* e = sysreport::entry(sel_);
        return e ? tr(e->title) : "";
    }
    void copySelection();
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);
    void buildSidebar(ui::Node& root, bool focused);
    void buildToolbar(ui::Node& tb);
    void buildMain(ui::Node& view, float width, float height, bool focused);
};

// ------------------------------------------------------------------------------------- building

void SystemInfo::build(ui::Node& root, bool focused) {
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
}

void SystemInfo::buildSidebar(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    ui::Node& outer = L.box().w(kSideW).pad(kSideInset);
    ui::Node& panel = L.box().column().grow().shrink(1).padEdge(YGEdgeTop, kToolbarH - kSideInset);
    bool see = seeThrough();
    panel.onPaint([&R, focused, see](const Rect& f) { sidebarPanel(R, f, focused, see); });
    ui::Node& sv = L.box().column().grow().shrink(1).clip().hit("sidebar");
    sideScroll_ = std::min(sideScroll_, sideMax_);
    ui::Node& side = L.box().column().shift(0, -std::round(sideScroll_)).pad(6, 0).padEdge(YGEdgeBottom, 8);
    static const char* heads[] = {N_("Hardware"), N_("Network"), N_("Software")};
    int cat = -1;
    for (const auto& e : sysreport::entries()) {
        if ((int)e.category != cat) {
            cat = (int)e.category;
            ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter)
                               .margin(YGEdgeTop, cat ? 13 : 2);
            hd.add(L.label(tr(heads[cat]), Semibold, 11, fg(0.38f)));
            side.add(hd);
        }
        std::string hid = std::string("side:") + e.id;
        bool sel = sel_ == e.id, hot = hover() == hid, white = sel && focused;
        ui::Node& row = L.box().row().h(28).pad(8, 0).gap(8).align(YGAlignCenter).hit(hid);
        row.onPaint([&R, sel, hot, focused](const Rect& f) {
            Rect r = f.inset(0, 1);
            if (sel) R.rect(r, 9, focused ? Color{kAccent.r, kAccent.g, kAccent.b, 0.9f} : fg(0.12f));
            else if (hot) R.rect(r, 9, kHover);
        });
        ui::Node& ic = L.box().size(17, 17);
        std::string sym = e.sym;
        ic.onPaint([this, sym, white](const Rect& f) {
            symbol(f.inset(0.5f), sym, white ? Color::white() : kAccent, 0);
        });
        row.add(ic);
        row.add(L.label(tr(e.title), Medium, 13, white ? Color::white() : kInk).grow().shrink(1));
        side.add(row);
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

void SystemInfo::buildToolbar(ui::Node& tb) {
    auto& L = layout();
    auto& R = r();
    ui::Node& title = L.box().column().grow().shrink(1).justify(YGJustifyCenter);
    title.add(L.label(tr("System Information"), kTitleFont, 15, kInk).shrink(1));
    title.add(L.label(sectionTitle(), Regular, 11, kInk2).shrink(1));
    tb.add(title);
    ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    c.onPaint([&R](const Rect& f) { capsule(R, f); });
    for (auto [hid, sym] : {std::pair<const char*, const char*>{"tb:copy", "doc.on.doc"},
                            {"tb:refresh", "arrow.clockwise"}}) {
        std::string h = hid, s = sym;
        bool hot = hover() == h;
        ui::Node& n = L.box().size(40, 30).center().hit(h);
        n.onPaint([this, &R, s, hot](const Rect& f) {
            if (hot) R.rect(f, 15, fg(0.09f));
            symbol(f.inset(11, 7.5f), s, fg(0.92f), 0);
        });
        c.add(n);
    }
    tb.add(c);
}

// words in lines no wider than maxW (a word wider than that is cut where it must be)
std::vector<std::string> SystemInfo::wrap(const std::string& s, Font f, float size, float maxW) {
    std::vector<std::string> lines;
    std::string cur;
    size_t i = 0;
    while (i <= s.size()) {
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
    if (!cur.empty() || lines.empty()) lines.push_back(cur);
    return lines;
}

// The section: its title, then each group's heading and a table of label and value. Laid out here
// (the values wrap) and only what is in view is made into nodes: Kernel Modules and Fonts are long.
void SystemInfo::buildMain(ui::Node& view, float width, float height, bool focused) {
    auto& L = layout();
    auto& R = r();
    const sysreport::Section& s = section();
    const float x = kPadX, w = std::max(200.f, width - 2 * kPadX);
    const float labelW = std::clamp(w * 0.34f, 130.f, 240.f), valueX = 14 + labelW + 16, valueW = w - valueX - 14;
    mainScroll_ = std::clamp(mainScroll_, 0.f, mainMax_);
    const float top = mainScroll_, bottom = mainScroll_ + height;
    auto place = [&](float y, float h) -> ui::Node* {   // a node at content y, or null when out of view
        if (y + h < top - 40 || y > bottom + 40) return nullptr;
        ui::Node& n = L.box().absolute(x, y - mainScroll_).size(w, h);
        view.add(n);
        return &n;
    };

    float y = kToolbarH + 14;
    // the section's title, with its symbol
    if (const auto* e = sysreport::entry(sel_))
        if (ui::Node* n = place(y, 34)) {
            std::string sym = e->sym, t = tr(e->title);
            n->onPaint([this, &R, sym, t](const Rect& f) {
                Rect ic{f.x, f.y + 1, 32, 32};
                R.rect(ic, 9, kAccent.alpha(0.14f));
                symbol(ic.inset(7), sym, kAccent, 0);
                ts().draw(R, kTitleFont, 20, f.x + 44, f.y + 4, t, kInk);
            });
        }
    y += 34 + 18;

    for (size_t gi = 0; gi < s.groups.size(); gi++) {
        const auto& g = s.groups[gi];
        if (!g.title.empty()) {
            if (ui::Node* n = place(y, kHeadH - 6)) {
                std::string t = g.title, d = g.detail;
                n->onPaint([this, &R, t, d](const Rect& f) {
                    float dw = d.empty() ? 0 : std::min(f.w * 0.4f, ts().measure(Regular, 12, d));
                    ts().draw(R, Semibold, 13, f.x + 4, f.y + 3,
                              ts().ellipsize(Semibold, 13, t, f.w - dw - 20), kInk);
                    if (!d.empty())
                        ts().draw(R, Regular, 12, f.right() - 4 - dw, f.y + 4, ts().ellipsize(Regular, 12, d, dw),
                                  kInk2);
                });
            }
            y += kHeadH;
        }
        // the table: rows of wrapped values
        std::vector<std::vector<std::string>> vals;
        float boxH = 4;
        for (const auto& row : g.rows) {
            vals.push_back(wrap(row.value.empty() ? "—" : row.value, Regular, kSize, valueW));
            if (vals.back().size() > 8) vals.back().resize(8);
            boxH += vals.back().size() * kLineH + 2 * kRowPadY;
        }
        boxH += 4;
        if (ui::Node* n = place(y, boxH)) n->onPaint([&R](const Rect& f) { R.rect(f, 12, fg(0.045f)); });
        float ry = y + 4;
        for (size_t ri = 0; ri < g.rows.size(); ri++) {
            float rh = vals[ri].size() * kLineH + 2 * kRowPadY;
            int id = (int)gi << 16 | (int)ri;
            if (ui::Node* n = place(ry, rh)) {
                n->hit("row:" + std::to_string(id));
                bool sel = rowSel_ == id, last = ri + 1 == g.rows.size();
                std::string label = g.rows[ri].label;
                std::vector<std::string> v = vals[ri];
                n->onPaint([this, &R, label, v, sel, last, focused, labelW, valueX](const Rect& f) {
                    if (sel) R.rect(f.inset(4, 0), 8, focused ? kAccent.alpha(0.9f) : fg(0.12f));
                    else if (!last) R.rect({f.x + 14, f.bottom() - 0.5f, f.w - 28, 1}, 0, kLine);
                    Color lc = sel && focused ? Color::white(0.85f) : kInk2,
                        vc = sel && focused ? Color::white() : kInk;
                    ts().draw(R, Medium, kSize, f.x + 14, f.y + kRowPadY, ts().ellipsize(Medium, kSize, label, labelW),
                              lc);
                    for (size_t i = 0; i < v.size(); i++)
                        ts().draw(R, Regular, kSize, f.x + valueX, f.y + kRowPadY + i * kLineH, v[i], vc);
                });
            }
            ry += rh;
        }
        y += boxH + 22;
    }
    if (!s.note.empty()) {
        auto lines = wrap(s.note, Regular, 12, w - 8);
        float h = lines.size() * 16 + (s.groups.empty() ? 40 : 0);
        if (ui::Node* n = place(y, h)) {
            bool alone = s.groups.empty();
            n->onPaint([this, &R, lines, alone](const Rect& f) {
                for (size_t i = 0; i < lines.size(); i++) {
                    float tw = ts().measure(Regular, alone ? 13 : 12, lines[i]);
                    float lx = alone ? f.cx() - tw / 2 : f.x + 4;
                    ts().draw(R, Regular, alone ? 13 : 12, lx, f.y + (alone ? 30 : 0) + i * 16, lines[i], kInk2);
                }
            });
        }
        y += h + 16;
    }
    float max = std::max(0.f, y + 12 - height);
    if (max != mainMax_) {
        mainMax_ = max;
        if (mainScroll_ > mainMax_) mainScroll_ = mainMax_;
    }
}

// ------------------------------------------------------------------------------------- input

void SystemInfo::click(const std::string& hit, bool) {
    if (hit.rfind("side:", 0) == 0) {
        select(hit.substr(5));
    } else if (hit.rfind("row:", 0) == 0) {
        rowSel_ = std::stoi(hit.substr(4));
        redraw();
    } else if (hit == "tb:copy") {
        copySelection();
    } else if (hit == "tb:refresh") {
        action(ActRefresh);
    } else if (hit == "main") {
        rowSel_ = -1;
        redraw();
    }
}

void SystemInfo::scroll(const std::string& hit, float dy) {
    if (hit == "sidebar" || hit.rfind("side:", 0) == 0) sideScroll_ = std::clamp(sideScroll_ + dy, 0.f, sideMax_);
    else mainScroll_ = std::clamp(mainScroll_ + dy, 0.f, mainMax_);
    redraw();
}

bool SystemInfo::key(const platform::InputEvent& e) {
    if (!e.pressed) return false;
    bool cmd = e.super || e.ctrl;
    if (cmd && (e.keysym == XKB_KEY_c || e.keysym == XKB_KEY_C)) {
        action(e.shift ? ActCopyReport : ActCopy);
        return true;
    }
    if (cmd && (e.keysym == XKB_KEY_r || e.keysym == XKB_KEY_R)) {
        action(ActRefresh);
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

// the selected line ("Label: value"), else the whole section
void SystemInfo::copySelection() {
    const auto& s = section();
    int gi = rowSel_ >> 16, ri = rowSel_ & 0xffff;
    if (rowSel_ >= 0 && gi < (int)s.groups.size() && ri < (int)s.groups[gi].rows.size()) {
        const auto& row = s.groups[gi].rows[ri];
        copyText(row.label + ": " + row.value);
    } else {
        copyText(sysreport::asText(sectionTitle(), s));
    }
}

std::vector<Menu> SystemInfo::menus() {
    return {{tr("File"),
             {{tr("Copy Section"), "", ActCopySection}, {tr("Copy Full Report"), "⇧⌘C", ActCopyReport}}},
            {tr("Edit"), {{tr("Copy"), "⌘C", ActCopy}}},
            {trc("menu", "View"), {{tr("Refresh"), "⌘R", ActRefresh}}}};
}

void SystemInfo::action(int id) {
    switch (id) {
    case ActCopy: copySelection(); break;
    case ActCopySection: copyText(sysreport::asText(sectionTitle(), section())); break;
    case ActCopyReport: copyText(sysreport::report()); break;
    case ActRefresh:
        cache_.erase(sel_);
        section();
        redraw();
        break;
    }
}

} // namespace

int main(int argc, char** argv) {
    // velocity-systeminfo --report: the whole report as text, on standard output (no window)
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--report")) {
            fputs(sysreport::report().c_str(), stdout);
            return 0;
        }
    SystemInfo app;
    return app.run(argc, argv);
}
