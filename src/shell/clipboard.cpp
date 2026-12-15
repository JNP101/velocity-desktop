// The clipboard's history, Super+V: a glass panel with what was copied last (text and pictures, the
// newest first). Click an item, or Return, and it is on the clipboard again (paste it as usual);
// the × or Delete takes it out of the list, Clear All empties it (and the clipboard). The history
// itself: cliphist.h.
#include "shell/shell.h"
#include "sphere/motion.h"

#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <chrono>
#include <cmath>

namespace shell {

using namespace text;
using namespace sphere;
namespace mo = sphere::motion;
using gfx::GlassStyle;

namespace {

constexpr float kW = 440, kHeadH = 48, kFootH = 34, kPad = 10, kGap = 6, kLineH = 18, kThumbH = 96, kR = 22;
constexpr int kLines = 3;   // of a text item

double steadyNow() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// "Just now", "5 min ago", "2 hr ago"
std::string ago(double t) {
    double s = steadyNow() - t;
    if (s < 60) return tr("Just now");
    if (s < 3600) return trf("%1 min ago", std::to_string((int)(s / 60)));
    return trf("%1 hr ago", std::to_string((int)(s / 3600)));
}

// the first lines of a text item, as shown: tabs as spaces, blank lines skipped, the last one
// marked when there is more
std::vector<std::string> shownLines(const std::string& s) {
    std::vector<std::string> out;
    size_t p = 0;
    bool more = false;
    while (p <= s.size()) {
        size_t nl = s.find('\n', p);
        std::string l = s.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
        p = nl == std::string::npos ? s.size() + 1 : nl + 1;
        for (char& c : l)
            if (c == '\t' || c == '\r') c = ' ';
        while (!l.empty() && l.back() == ' ') l.pop_back();
        if (l.find_first_not_of(' ') == std::string::npos) continue;
        if ((int)out.size() == kLines) {
            more = true;
            break;
        }
        if (l.size() > 400) l = l.substr(0, 400);   // (ellipsized anyway)
        out.push_back(l);
    }
    if (more && !out.empty()) out.back() += " …";
    return out;
}

float itemH(const ClipHistory::Item& it) {
    if (it.image) return 12 + kThumbH + 6 + 16 + 10;
    return 12 + std::max<size_t>(1, shownLines(it.text).size()) * kLineH + 4 + 16 + 10;
}

} // namespace

void Shell::openClipboard() {
    if (spOpen_) closeSpotlight();
    if (lpOpen_) closeLaunchpad();
    clips_.poll();
    cbOpen_ = true;
    cbSel_ = 0;
    cbScroll_ = 0;
    menuOpen_ = -1;
    dockMenuFor_.clear();
    ccOpen_ = false;
    ncOpen_ = false;
    updateOverlay();
    if (View& o = views_[POverlay]; o.surf) o.surf->setKeyboardInteractivity(1);
    redrawAll();
}

void Shell::closeClipboard() {
    if (!cbOpen_) return;
    cbOpen_ = false;
    if (View& o = views_[POverlay]; o.surf && !lpOpen_ && !spOpen_) o.surf->setKeyboardInteractivity(0);
    redrawAll();
}

void Shell::clipboardClick(const std::string& h) {
    if (h == "cb:clear") {
        clips_.clear();
        cbSel_ = 0;
        cbScroll_ = 0;
    } else if (h.rfind("cb:del:", 0) == 0) {
        clips_.remove(std::stoull(h.substr(7)));
        cbSel_ = std::clamp(cbSel_, 0, std::max(0, (int)clips_.items().size() - 1));
    } else if (h.rfind("cb:item:", 0) == 0) {
        clips_.copy(std::stoull(h.substr(8)));
        closeClipboard();
    } else if (h == "cb:bg") {
        closeClipboard();
    }
    redrawAll();
}

void Shell::clipboardScroll(float dy) {
    cbScroll_ = std::clamp(cbScroll_ + dy * 2.5f, 0.f, cbMaxScroll_);
    redrawAll();
}

void Shell::clipboardKey(const platform::InputEvent& e) {
    const auto& items = clips_.items();
    int n = (int)items.size();
    auto keepVisible = [this] {
        if (cbSel_ < 0 || cbSel_ >= (int)cbRowTop_.size()) return;
        float top = cbRowTop_[cbSel_], h = cbRowH_[cbSel_];
        if (top < cbScroll_) cbScroll_ = top;
        else if (top + h > cbScroll_ + cbViewH_) cbScroll_ = top + h - cbViewH_;
        cbScroll_ = std::clamp(cbScroll_, 0.f, cbMaxScroll_);
    };
    switch (e.keysym) {
    case XKB_KEY_Escape: closeClipboard(); break;
    case XKB_KEY_Up:
        if (n) cbSel_ = std::max(0, cbSel_ - 1);
        keepVisible();
        break;
    case XKB_KEY_Down:
        if (n) cbSel_ = std::min(n - 1, cbSel_ + 1);
        keepVisible();
        break;
    case XKB_KEY_Home:
        cbSel_ = 0;
        keepVisible();
        break;
    case XKB_KEY_End:
        cbSel_ = std::max(0, n - 1);
        keepVisible();
        break;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        if (cbSel_ >= 0 && cbSel_ < n) clips_.copy(items[cbSel_].id);
        closeClipboard();
        break;
    case XKB_KEY_Delete:
    case XKB_KEY_BackSpace:
        if (cbSel_ >= 0 && cbSel_ < n) clips_.remove(items[cbSel_].id);
        cbSel_ = std::clamp(cbSel_, 0, std::max(0, (int)clips_.items().size() - 1));
        break;
    default: break;
    }
    redrawAll();
}

void Shell::drawClipboard() {
    bool open = cbOpen_;
    cbAppear_.go(open ? 1.f : 0.f, mo::kQuick, mo::kFast);
    if (cbAppear_.running()) animating_ = true;
    if (!open && cbAppear_.value() < 0.01f && !cbAppear_.running()) {
        cbAppear_.snap(0);
        return;
    }
    const auto& items = clips_.items();
    float a = cbAppear_.value(), alpha = std::clamp(a * 1.5f, 0.f, 1.f);

    // ---- geometry: the list's height follows what it holds, up to most of the screen
    cbRowTop_.clear();
    cbRowH_.clear();
    float content = 0;
    for (auto& it : items) {
        cbRowTop_.push_back(content);
        cbRowH_.push_back(itemH(it));
        content += itemH(it) + kGap;
    }
    if (!items.empty()) content -= kGap;
    float bottom = (dockRect_.w > 0 ? dockRect_.y : H_) - 24;
    float top = std::round(H_ * 0.16f);
    float listMax = std::max(160.f, bottom - top - kHeadH - kFootH - 2 * kPad);
    float listH = items.empty() ? 150 : std::min(content, listMax);
    float ph = kHeadH + listH + kFootH + kPad;
    Rect P{std::round(W_ / 2 - kW / 2), top, kW, ph};
    // in: from a little smaller and higher
    float scale = 0.95f + 0.05f * a;
    P = Rect{P.cx() - P.w * scale / 2, P.y - 10 * (1 - a), P.w * scale, P.h * scale};
    cbPanel_ = P;

    // ---- material
    R().setOpacity(alpha);
    R().shadow(P.offset(0, 12), kR, 30, Color::black(isDark() ? 0.32f : 0.18f));
    GlassStyle g = liquidGlass();
    g.frost = 0.9f;
    g.refract = 0.55f;
    if (isDark()) {
        g.tint = Color{0.09f, 0.09f, 0.1f, 1};
        g.tintAmount = 0.55f;
        g.seeAmount = 0.45f;
    } else {
        g.tint = Color::white();
        g.tintAmount = 0.6f;
        g.seeAmount = 0.5f;
    }
    R().glass(P, kR, g);

    if (R().takeDecoded()) animating_ = true;   // thumbnails arriving
    auto& hits = cur_->hits;
    hits.push_back({"cb:bg", {0, 0, W_, H_}});
    hits.push_back({"cb:panel", P});

    // ---- the header: the title, Clear All
    symbol({P.x + 18, P.y + kHeadH / 2 - 9, 18, 18}, "doc.on.clipboard", fg(0.7f), 0);
    ts_.drawIn(R(), Semibold, 15, {P.x + 44, P.y, 240, kHeadH}, tr("Clipboard"), kInk, 0);
    if (!items.empty()) {
        const std::string& cl = tr("Clear All");
        float w = ts_.measure(Medium, 12, cl) + 20;
        Rect b{P.right() - 14 - w, P.y + kHeadH / 2 - 12, w, 24};
        bool hot = hover_ == "cb:clear";
        if (hot) R().rect(b, 12, fg(0.1f));
        ts_.drawIn(R(), Medium, 12, b, cl, kAccent, 1);
        hits.push_back({"cb:clear", b});
    }

    // ---- the list
    Rect L{P.x + kPad, P.y + kHeadH, P.w - 2 * kPad, listH};
    cbViewH_ = L.h;
    cbMaxScroll_ = std::max(0.f, content - L.h);
    cbScroll_ = std::clamp(cbScroll_, 0.f, cbMaxScroll_);
    if (items.empty()) {
        float cy = L.y + L.h / 2 - 22;
        symbol({L.cx() - 17, cy - 30, 34, 34}, "doc.on.clipboard", fg(0.3f), 0);
        const std::string& t1 = clips_.available() ? tr("Nothing copied yet") : tr("No clipboard history here");
        const std::string& t2 = clips_.available() ? tr("What you copy shows up here.")
                                                   : tr("The compositor doesn't let the shell watch the clipboard.");
        ts_.drawIn(R(), Medium, 14, {L.x, cy + 12, L.w, 20}, t1, fg(0.6f), 1);
        ts_.drawIn(R(), Regular, 12, {L.x + 20, cy + 34, L.w - 40, 18}, t2, fg(0.42f), 1);
    } else {
        R().pushClip(L);
        for (size_t i = 0; i < items.size(); i++) {
            const auto& it = items[i];
            Rect c{L.x, L.y + cbRowTop_[i] - cbScroll_, L.w, cbRowH_[i]};
            if (c.bottom() < L.y || c.y > L.bottom()) continue;
            std::string id = std::to_string(it.id);
            bool hot = hover_ == "cb:item:" + id || hover_ == "cb:del:" + id;
            bool sel = (int)i == cbSel_;
            Color bg = sel ? kAccent.alpha(isDark() ? 0.34f : 0.2f) : hot ? fg(0.11f) : fg(isDark() ? 0.07f : 0.05f);
            R().rect(c, 14, bg);
            Rect hit = c;   // (inside the list only)
            hit.y = std::max(hit.y, L.y);
            hit.h = std::min(c.bottom(), L.bottom()) - hit.y;
            hits.push_back({"cb:item:" + id, hit});
            float x = c.x + 14, y = c.y + 12, w = c.w - 28 - (hot || sel ? 22 : 0);
            std::string meta;
            if (it.image) {
                if (gfx::Texture t = R()
                    .loadImageAsync(it.text, (int)(w * R().scale()), (int)(kThumbH * R().scale()), true);
                    t && t.w > 0) {
                    float k = std::min(w / t.w, kThumbH / t.h);
                    Rect d{x, y + (kThumbH - t.h * k) / 2, t.w * k, t.h * k};
                    R().image(d, t.id, 6);
                    R().rectBorder(d, 6, Color::black(0), 0.5f, fg(0.15f));
                } else {
                    R().rect({x, y, kThumbH * 1.5f, kThumbH}, 6, fg(0.08f));
                }
                y += kThumbH + 6;
                meta = (it.w > 0 ? std::to_string(it.w) + " × " + std::to_string(it.h) + " · " : "") + ago(it.time);
            } else {
                auto lines = shownLines(it.text);
                for (auto& l : lines) {
                    ts_.drawIn(R(), Regular, 13, {x, y, w, kLineH}, ts_.ellipsize(Regular, 13, l, w), kInk, 0);
                    y += kLineH;
                }
                y += 4;
                meta = ago(it.time);
            }
            ts_.drawIn(R(), Regular, 11, {x, y, w, 16}, meta, fg(0.45f), 0);
            if (hot || sel) {   // ×: out of the list
                Rect xb{c.right() - 30, c.y + 8, 22, 22};
                bool hx = hover_ == "cb:del:" + id;
                R().rect(xb, 11, hx ? fg(0.16f) : fg(0.08f));
                symbol(xb.inset(6.5f, 6.5f), "xmark", fg(hx ? 0.8f : 0.55f), 0);
                hits.push_back({"cb:del:" + id, xb});
            }
        }
        R().popClip();
        if (cbMaxScroll_ > 0) {   // a thin scroll bar
            float vh = L.h * L.h / (L.h + cbMaxScroll_);
            float vy = L.y + (L.h - vh) * (cbScroll_ / cbMaxScroll_);
            R().rect({P.right() - 5, vy, 3, vh}, 1.5f, fg(0.22f));
        }
    }

    // ---- the footer: how it works
    ts_.drawIn(R(), Regular, 11, {P.x + 12, P.bottom() - kFootH, P.w - 24, kFootH - 4},
               items.empty() ? tr("Super+V opens this list") : tr("Return copies · Delete removes · Esc closes"),
                   fg(0.42f), 1);
    R().setOpacity(1);
}

} // namespace shell
