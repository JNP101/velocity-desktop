// Dialogs over an app's window (sphere/app.h): a progress dialog for a task that takes a while and a
// text input dialog for one answer. A card in the middle of the dimmed window, like the apps' own alerts:
// one at a time, and while it is up it takes the keys and clicks.
#include "sphere/app.h"

#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <cmath>
#include <linux/input-event-codes.h>

namespace sphere {

using text::Bold;
using text::Medium;
using text::Regular;

namespace {

constexpr float kCardW = 320;
const Color kProblem = Color::rgb(255, 69, 58);

uint32_t decode(const std::string& s, size_t i, size_t* next) {
    unsigned char c = (unsigned char)s[i];
    int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    if (i + n > s.size()) n = 1;
    uint32_t cp = n == 1 ? c : n == 2 ? (c & 0x1F) : n == 3 ? (c & 0x0F) : (c & 0x07);
    for (int k = 1; k < n; k++) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3F);
    *next = i + n;
    return cp;
}

bool isThai(uint32_t c) { return c >= 0x0E00 && c <= 0x0E7F; }

// may a line end between a and b? (Thai has no spaces between words: between letters, but not before a
// vowel or tone mark, nor after a leading vowel)
bool canBreak(uint32_t a, uint32_t b) {
    if (!isThai(a) && !isThai(b)) return false;
    if (b == 0x0E30 || b == 0x0E31 || (b >= 0x0E32 && b <= 0x0E3A) || (b >= 0x0E45 && b <= 0x0E4E)) return false;
    if (a >= 0x0E40 && a <= 0x0E44) return false;
    if (a == 0x201C || a == '(' || a == '"') return false;
    if (b == 0x201D || b == ')' || b == '"' || b == '.' || b == ',' || b == ':' || b == ';' || b == '?' || b == '!' ||
        b == 0x2026)
        return false;
    return true;
}

// the text in lines no wider than maxW: at spaces, else between Thai letters, else anywhere
std::vector<std::string> wrap(text::TextSystem& ts, text::Font f, float size, const std::string& s, float maxW) {
    std::vector<std::string> lines;
    for (size_t p = 0; p <= s.size();) {
        size_t nl = s.find('\n', p);
        std::string rest = s.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
        while (!rest.empty()) {
            if (ts.measure(f, size, rest) <= maxW) {
                lines.push_back(rest);
                break;
            }
            size_t fit = 0, atSpace = 0, atLetter = 0;
            uint32_t prev = 0;
            for (size_t i = 0; i < rest.size();) {
                size_t j;
                uint32_t c = decode(rest, i, &j);
                if (i > 0 && c == ' ') atSpace = i;
                else if (i > 0 && canBreak(prev, c)) atLetter = i;
                if (ts.measure(f, size, std::string_view(rest).substr(0, j)) > maxW) break;
                fit = j;
                prev = c;
                i = j;
            }
            size_t cut = fit;
            if (atSpace && (atSpace * 2 > fit || !atLetter)) cut = atSpace;
            else if (atLetter) cut = atLetter;
            if (cut == 0) decode(rest, 0, &cut);
            std::string line = rest.substr(0, cut);
            while (!line.empty() && line.back() == ' ') line.pop_back();
            lines.push_back(line);
            rest = rest.substr(cut);
            while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        }
        if (nl == std::string::npos) break;
        p = nl + 1;
    }
    return lines;
}

} // namespace

// ------------------------------------------------------------------------------------------- the API

void App::showProgress(const std::string& title, const std::string& detail, float fraction,
                       std::function<void()> onCancel) {
    if (dlg_.open && dlg_.kind == dlg_.Text && dlg_.q.cancelled) {   // (the question it replaces goes unanswered)
        auto c = std::move(dlg_.q.cancelled);
        dlg_.q = {};
        c();
    }
    dlg_.kind = dlg_.Progress;
    dlg_.open = true;
    dlg_.title = title;
    dlg_.detail = detail;
    dlg_.fraction = fraction;
    dlg_.onCancel = std::move(onCancel);
    dlg_.stopping = false;
    tm_.open = false;
    redraw();
}

void App::setProgress(float fraction) {
    if (dlg_.kind != dlg_.Progress) return;
    dlg_.fraction = fraction < 0 ? -1 : std::min(fraction, 1.f);
    redraw();
}

void App::setProgressDetail(const std::string& detail) {
    if (dlg_.kind != dlg_.Progress || dlg_.detail == detail) return;
    dlg_.detail = detail;
    redraw();
}

void App::closeProgress() {
    if (dlg_.kind != dlg_.Progress || !dlg_.open) return;
    dlg_.open = false;
    dlg_.onCancel = nullptr;
    redraw();
}

bool App::progressShown() const { return dlg_.open && dlg_.kind == dlg_.Progress; }

void App::askText(TextQuestion q) {
    if (dlg_.open && dlg_.kind == dlg_.Text && dlg_.q.cancelled) {
        auto c = std::move(dlg_.q.cancelled);
        dlg_.q = {};
        c();
    }
    dlg_.kind = dlg_.Text;
    dlg_.open = true;
    dlg_.title = q.title;
    if (q.ok.empty()) q.ok = tr("OK");
    dlg_.field.set(q.initial, 0, q.initial.size());   // the current value starts selected
    dlg_.q = std::move(q);
    dlg_.caretT0 = now();
    dlg_.onCancel = nullptr;
    tm_.open = false;
    redraw();
}

std::string App::dialogProblem() const {
    if (dlg_.kind != dlg_.Text) return "";
    return dlg_.q.check ? dlg_.q.check(dlg_.field.text) : "";
}

void App::dialogOk() {
    if (!dlg_.open || dlg_.kind != dlg_.Text || !dialogProblem().empty()) return;
    std::string text = dlg_.field.text;
    auto done = std::move(dlg_.q.done);
    dlg_.open = false;
    dlg_.q.cancelled = nullptr;
    if (dlg_.q.secure) dlg_.field.clear();   // no password kept in the fading card
    redraw();
    if (done) done(text);
}

void App::dialogCancel() {
    if (!dlg_.open) return;
    if (dlg_.kind == dlg_.Progress) {
        if (!dlg_.onCancel || dlg_.stopping) return;
        dlg_.stopping = true;
        auto c = dlg_.onCancel;
        redraw();
        c();
        return;
    }
    auto cancelled = std::move(dlg_.q.cancelled);
    dlg_.open = false;
    dlg_.q.done = nullptr;
    if (dlg_.q.secure) dlg_.field.clear();
    redraw();
    if (cancelled) cancelled();
}

// the caret blinks: a frame when it turns on or off (App::run's loop)
void App::dialogBlink() {
    if (!dlg_.open || dlg_.kind != dlg_.Text || tm_.open) return;
    bool on = std::fmod(now() - dlg_.caretT0, 1.f) < 0.55f;
    if (on != dlg_.blink) {
        dlg_.blink = on;
        redraw();
    }
}

// --------------------------------------------------------------------------------------------- input

bool App::dialogInput(const platform::InputEvent& e) {
    using platform::EventType;
    if (!dlg_.open) return false;
    switch (e.type) {
    case EventType::Key: {
        if (!e.pressed) return true;
        bool cmd = e.super || e.ctrl;
        // the window's own ⌘ shortcuts (quit, close, minimise, hide) still work
        if (cmd && (e.keysym == XKB_KEY_q || e.keysym == XKB_KEY_w || e.keysym == XKB_KEY_m || e.keysym == XKB_KEY_h))
            return false;
        if (e.keysym == XKB_KEY_Escape) {
            dialogCancel();
        } else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
            dialogOk();
        } else if (dlg_.kind == dlg_.Text) {
            if (textKey(dlg_.field, e, [this] { dlg_.caretT0 = now(); redraw(); }, dlg_.q.secure)) {
                dlg_.caretT0 = now();
                dlg_.q.error.clear();   // a new answer: the last one's error goes
            }
        }
        redraw();
        return true;
    }
    case EventType::Button: {
        std::string h = hitAt(e.x, e.y);
        if (h == "close" || h == "min" || h == "zoom" || h == "title") return false;   // the window's own
        if (!e.pressed) return true;
        if (h == "dlg:ok") dialogOk();
        else if (h == "dlg:cancel") dialogCancel();
        else if (h == "dlg:field" && dlg_.kind == dlg_.Text) {
            if (e.button == BTN_RIGHT) {
                textMenu(dlg_.field, e.x, e.y, [this] { dlg_.q.error.clear(); redraw(); }, dlg_.q.secure);
            } else {   // the caret where it was clicked (the field's text starts 6 px in)
                const std::string& t = dlg_.field.text;
                auto shownW = [&](size_t bytes) {
                    if (!dlg_.q.secure) return ts_.measure(Regular, 13, std::string_view(t).substr(0, bytes));
                    size_t n = 0;
                    for (size_t i = 0; i < bytes; i++)
                        if (((unsigned char)t[i] & 0xC0) != 0x80) n++;
                    std::string dots;
                    for (size_t i = 0; i < n; i++) dots += "•";
                    return ts_.measure(Regular, 13, dots);
                };
                float want = e.x - (dlgField_.x + 6);
                size_t best = 0;
                float bestD = std::fabs(want);
                for (size_t i = 0; i < t.size();) {
                    size_t j;
                    decode(t, i, &j);
                    float d = std::fabs(shownW(j) - want);
                    if (d < bestD) best = j, bestD = d;
                    i = j;
                }
                dlg_.field.caret = dlg_.field.anchor = best;
                dlg_.caretT0 = now();
            }
        }
        redraw();
        return true;
    }
    case EventType::Scroll:
        return true;
    default:
        return false;   // motion, leaving: hover as usual
    }
}

// ------------------------------------------------------------------------------------------- drawing

ui::Node& App::alertCard(const std::string& title, const std::string& msg, std::vector<AlertButton> buttons,
                         const std::function<void(ui::Node&, float)>& extra, float width) {
    auto& L = layout_;
    auto& R = r_;
    const float pad = 20, inner = width - 2 * pad, gapX = 10, gapY = 8;
    const float half = (inner - gapX) / 2;
    bool side = buttons.size() <= 2;
    for (auto& b : buttons) side = side && ts_.measure(text::Semibold, 13, b.label) <= half - 16;
    if (side && buttons.size() == 2 && buttons[0].primary && !buttons[1].primary) std::swap(buttons[0], buttons[1]);
    if (!side) {
        std::stable_partition(buttons.begin(), buttons.end(), [](const AlertButton& b) { return b.primary; });
        std::stable_partition(buttons.begin(), buttons.end(), [](const AlertButton& b) { return !b.cancel; });
    }

    ui::Node& card = L.box().column().w(width).pad(pad, 18).gap(4);
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, kAlertR); });
    for (auto& l : wrap(ts_, kTitleFont, 14, title, inner)) card.add(L.label(l, kTitleFont, 14, kInk).h(19));
    if (!msg.empty()) {
        card.add(L.box().h(1));
        for (auto& l : wrap(ts_, Regular, 12, msg, inner)) card.add(L.label(l, Regular, 12, fg(0.75f)).h(16));
    }
    if (extra) extra(card, inner);

    ui::Node& row = L.box().gap(side ? gapX : gapY).margin(YGEdgeTop, 14);
    if (side) row.row();
    else row.column();
    for (auto& b : buttons) {
        bool hot = b.enabled && hover() == b.hit, primary = b.primary, red = b.destructive, en = b.enabled;
        float w = side ? (buttons.size() == 1 ? inner : half) : inner;
        ui::Node& p = L.box().size(w, kAlertBtnH).center().hit(en ? b.hit : "");
        p.onPaint([&R, primary, red, hot, en](const Rect& f) {
            float r = f.h / 2;
            if (primary) {
                Color c = red ? Color::rgb(235, 64, 52) : kAccent;
                R.rect(f, r, c.alpha(en ? 1 : 0.4f));
                if (hot) R.rect(f, r, Color::white(0.12f));
            } else {
                R.rect(f, r, fg(hot ? 0.22f : 0.13f));
            }
        });
        text::Font font = primary ? text::Semibold : Medium;
        Color ink = primary ? Color::white(en ? 1 : 0.6f) : kInk.alpha(en ? 1 : 0.45f);
        p.add(L.label(ts_.ellipsize(font, 13, b.label, w - 16), font, 13, ink));
        row.add(p);
    }
    card.add(row);
    return card;
}

void App::buildDialog(ui::Node& root, const Presence& p) {
    auto& L = layout_;
    auto& R = r_;
    const Rect W = win_;
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("dlg:bg");
    pop(dim, p);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.3f)); });
    const float cw = std::min(kCardW, W.w - 32);
    ui::Node* card = nullptr;
    if (dlg_.kind == dlg_.Progress) {
        std::vector<AlertButton> btns;
        if (dlg_.onCancel)
            btns.push_back({dlg_.stopping ? tr("Stopping…") : tr("Cancel"), "dlg:cancel", false, true, !dlg_.stopping});
        card = &alertCard(dlg_.title, dlg_.detail, btns, [&](ui::Node& c, float) {
            // the bar: how far, or a stripe going back and forth
            ui::Node& bar = L.box().h(6).margin(YGEdgeTop, 10);
            float fr = dlg_.fraction;
            bar.onPaint([this, &R](const Rect& f) {
                float fr = dlg_.fraction;
                R.rect(f, 3, fg(0.12f));
                if (fr >= 0) {
                    if (fr > 0) R.rect({f.x, f.y, std::max(6.f, f.w * fr), f.h}, 3, kAccent);
                    return;
                }
                float seg = f.w * 0.3f, k = 0.5f - 0.5f * std::cos(now() * 2.2f);
                R.rect({f.x + (f.w - seg) * k, f.y, seg, f.h}, 3, kAccent);
                animate();
            });
            (void)fr;
            c.add(bar);
        }, cw);
    } else {
        std::string problem = dlg_.q.error.empty() ? dialogProblem() : dlg_.q.error;
        bool waits = !dialogProblem().empty();   // why OK waits; an empty field's is left unsaid (it's plain to see)
        card = &alertCard(dlg_.title, dlg_.q.message,
                          {{tr("Cancel"), "dlg:cancel", false, true}, {dlg_.q.ok, "dlg:ok", true, false, !waits}},
                          [&](ui::Node& c, float inner) {
            ui::Node& field = L.box().h(28).margin(YGEdgeTop, 8).hit("dlg:field");
            field.onPaint([this](const Rect& f) {
                dlgField_ = f;
                drawTextField(dlg_.field, f, 13, 0, dlg_.caretT0, !tm_.open || tm_.t == &dlg_.field, dlg_.q.secure);
                if (dlg_.field.text.empty() && !dlg_.q.placeholder.empty())
                    ts_.drawIn(r_, Regular, 13, {f.x + 8, f.y, f.w - 16, f.h}, dlg_.q.placeholder, fg(0.35f), 0);
            });
            c.add(field);
            if (problem.find_first_not_of(' ') != std::string::npos &&
                !(dlg_.field.text.empty() && dlg_.q.error.empty()))
                for (auto& l : wrap(ts_, Regular, 11.5f, problem, inner))
                    c.add(L.label(l, Regular, 11.5f, kProblem).h(15));
        }, cw);
    }
    card->hit("dlg:card");
    dim.add(*card);
    root.add(dim);
}

} // namespace sphere
