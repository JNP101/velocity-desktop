// velocity-calculator: Calculator.
// Calculator: a small window of round keys under a big display (Basic, ⌘1), six more
// columns of functions on the left (Scientific, ⌘2), the calculation so far in small type above the
// number. × and ÷ go before + and −; the arithmetic itself is engine.cpp.
#include "engine.h"
#include "sphere/app.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <random>

using namespace sphere;
using namespace text;
using calc::Fn;
using calc::Op;

namespace {

enum Cmd { CmdCopy = 1, CmdPaste, CmdBasic, CmdScientific, CmdSeparators };

// window sizes: Basic is the narrow one; Scientific adds six columns at the same height
constexpr int kBasicW = 240, kBasicH = 410, kSciW = 620, kSciH = 380;
constexpr float kTitleH = 38;   // the traffic lights sit over the display

enum class Kind { Digit, Top, Op, Sci };

// A key: its id (hit "k:<id>", what press() does) and its cap. Caps are text with {superscript} and
// [subscript] runs (x{2}, log[10]); "" for the keys drawn otherwise. cap2: with 2nd on.
struct KeyDef {
    const char* id;
    const char* cap;
    const char* cap2;
    Kind kind;
};

const KeyDef kBasic[5][4] = {
    {{"clear", "", "", Kind::Top}, {"neg", "", "", Kind::Top}, {"pct", "%", "", Kind::Top}, {"div", "÷", "", Kind::Op}},
    {{"7", "7", "", Kind::Digit}, {"8", "8", "", Kind::Digit}, {"9", "9", "", Kind::Digit}, {"mul", "×", "", Kind::Op}},
    {{"4", "4", "", Kind::Digit}, {"5", "5", "", Kind::Digit}, {"6", "6", "", Kind::Digit}, {"sub", "−", "", Kind::Op}},
    {{"1", "1", "", Kind::Digit}, {"2", "2", "", Kind::Digit}, {"3", "3", "", Kind::Digit}, {"add", "+", "", Kind::Op}},
    {{"mode", "", "", Kind::Digit}, {"0", "0", "", Kind::Digit}, {".", ".", "", Kind::Digit},
     {"eq", "=", "", Kind::Op}},
};

// mathematical notation, the same in every language (Thai too)
const KeyDef kSci[5][6] = {
    {{"lp", "(", "", Kind::Sci}, {"rp", ")", "", Kind::Sci}, {"mc", "mc", "", Kind::Sci}, {"m+", "m+", "", Kind::Sci},
     {"m-", "m−", "", Kind::Sci}, {"mr", "mr", "", Kind::Sci}},
    {{"2nd", "2{nd}", "", Kind::Sci}, {"sq", "x{2}", "", Kind::Sci}, {"cube", "x{3}", "", Kind::Sci},
     {"pow", "x{y}", "", Kind::Sci}, {"exp", "e{x}", "y{x}", Kind::Sci}, {"exp10", "10{x}", "2{x}", Kind::Sci}},
    {{"recip", "1/x", "", Kind::Sci}, {"sqrt", "{2}√x", "", Kind::Sci}, {"cbrt", "{3}√x", "", Kind::Sci},
     {"root", "{y}√x", "", Kind::Sci}, {"ln", "ln", "log[y]", Kind::Sci}, {"log10", "log[10]", "log[2]", Kind::Sci}},
    {{"fact", "x!", "", Kind::Sci}, {"sin", "sin", "sin{−1}", Kind::Sci}, {"cos", "cos", "cos{−1}", Kind::Sci},
     {"tan", "tan", "tan{−1}", Kind::Sci}, {"e", "e", "", Kind::Sci}, {"ee", "EE", "", Kind::Sci}},
    {{"rad", "", "", Kind::Sci}, {"sinh", "sinh", "sinh{−1}", Kind::Sci}, {"cosh", "cosh", "cosh{−1}", Kind::Sci},
     {"tanh", "tanh", "tanh{−1}", Kind::Sci}, {"pi", "π", "", Kind::Sci}, {"rand", "Rand", "", Kind::Sci}},
};

constexpr calc::Num kE = 2.71828182845904523536028747135266250L;
constexpr calc::Num kPi = 3.14159265358979323846264338327950288L;

struct Palette {
    Color win, digit, top, sci, op, opOn, ink, opInk, opOnInk, dim, press, hover;
};
Palette palette(bool dark) {
    const Color orange = dark ? Color::rgb(255, 159, 10) : Color::rgb(255, 149, 0);
    if (dark)
        return {Color::rgb(30, 30, 32), Color::white(0.17f), Color::white(0.32f), Color::white(0.09f), orange,
                Color::white(0.94f), Color::white(), Color::white(), orange, Color::white(0.5f),
                Color::white(0.30f), Color::white(0.06f)};
    return {Color::rgb(236, 236, 238), Color::white(0.96f), Color::black(0.13f), Color::black(0.055f), orange,
            Color::white(), Color{0.11f, 0.11f, 0.12f, 1}, Color::white(), orange, Color::black(0.45f),
            Color::black(0.16f), Color::black(0.04f)};
}

// the binary operator a key enters, Op::None for the others
Op keyOp(const std::string& id) {
    if (id == "add") return Op::Add;
    if (id == "sub") return Op::Sub;
    if (id == "mul") return Op::Mul;
    if (id == "div") return Op::Div;
    if (id == "pow") return Op::Pow;
    if (id == "root") return Op::Root;
    return Op::None;
}

class CalculatorApp : public App {
public:
    CalculatorApp() : CalculatorApp(savedScientific()) {}

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return kTitleH; }
    void started(const std::vector<std::string>&) override;
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void release() override;
    bool key(const platform::InputEvent& e) override;
    std::vector<Menu> menus() override;
    void action(int id) override;

private:
    explicit CalculatorApp(bool sci)
        : App(*findApp("calculator"), sci ? kSciW : kBasicW, sci ? kSciH : kBasicH), scientific_(sci) {
        if (sci) setMinSize(520, 330);
        else setMinSize(220, 360);
    }
    // read before the window exists: it opens at the size of the mode it was left in
    static bool savedScientific() {
        Settings s;
        s.load();
        return s.flag("calculator.scientific");
    }

    calc::Engine eng_;
    bool scientific_ = false, second_ = false;
    std::mt19937_64 rng_{std::random_device{}()};

    // pressed keys: the one under the held button, and when each was last let go or typed
    std::string held_;
    std::map<std::string, float> flash_;
    float copiedAt_ = -10;   // the display blinks when ⌘C copies it
    Palette pal_;

    void press(const std::string& id);
    void flash(const std::string& id);
    float pressed(const std::string& id) const;
    void setScientific(bool on);
    void copy();
    void paste();

    void drawKey(const KeyDef& k, const Rect& f);
    void drawCap(const Rect& f, const std::string& cap, Font font, float size, Color c);
    void drawDisplay(const Rect& f);
};

void CalculatorApp::started(const std::vector<std::string>&) {
    eng_.separators = !settings().flag("calculator.hide-separators");
    eng_.degrees = !settings().flag("calculator.radians");
}

// ======================================================================= keys

void CalculatorApp::press(const std::string& id) {
    calc::Engine& E = eng_;
    bool s = second_;
    if (id.size() == 1 && id[0] >= '0' && id[0] <= '9') E.digit(id[0] - '0');
    else if (id == ".") E.point();
    else if (id == "clear") E.clear();
    else if (id == "neg") E.negate();
    else if (id == "pct") E.percent();
    else if (id == "div") E.binary(Op::Div);
    else if (id == "mul") E.binary(Op::Mul);
    else if (id == "sub") E.binary(Op::Sub);
    else if (id == "add") E.binary(Op::Add);
    else if (id == "eq") E.equals();
    else if (id == "mode") setScientific(!scientific_);
    else if (id == "lp") E.openParen();
    else if (id == "rp") E.closeParen();
    else if (id == "mc") E.memoryClear();
    else if (id == "m+") E.memoryAdd();
    else if (id == "m-") E.memorySubtract();
    else if (id == "mr") E.memoryRecall();
    else if (id == "2nd") second_ = !second_;
    else if (id == "sq") E.function(Fn::Square);
    else if (id == "cube") E.function(Fn::Cube);
    else if (id == "pow") E.binary(Op::Pow);
    else if (id == "exp") s ? E.binary(Op::PowRev) : E.function(Fn::Exp);
    else if (id == "exp10") E.function(s ? Fn::Exp2 : Fn::Exp10);
    else if (id == "recip") E.function(Fn::Recip);
    else if (id == "sqrt") E.function(Fn::Sqrt);
    else if (id == "cbrt") E.function(Fn::Cbrt);
    else if (id == "root") E.binary(Op::Root);
    else if (id == "ln") s ? E.binary(Op::LogBase) : E.function(Fn::Ln);
    else if (id == "log10") E.function(s ? Fn::Log2 : Fn::Log10);
    else if (id == "fact") E.function(Fn::Fact);
    else if (id == "sin") E.function(s ? Fn::Asin : Fn::Sin);
    else if (id == "cos") E.function(s ? Fn::Acos : Fn::Cos);
    else if (id == "tan") E.function(s ? Fn::Atan : Fn::Tan);
    else if (id == "sinh") E.function(s ? Fn::Asinh : Fn::Sinh);
    else if (id == "cosh") E.function(s ? Fn::Acosh : Fn::Cosh);
    else if (id == "tanh") E.function(s ? Fn::Atanh : Fn::Tanh);
    else if (id == "e") E.constant(kE, "e");
    else if (id == "pi") E.constant(kPi, "π");
    else if (id == "rand") E.constant((calc::Num)std::uniform_real_distribution<double>(0, 1)(rng_));
    else if (id == "ee") E.exponent();
    else if (id == "rad") {
        E.degrees = !E.degrees;
        settings().setFlag("calculator.radians", !E.degrees);
        saveSettings();
    }
    redraw();
}

void CalculatorApp::flash(const std::string& id) {
    flash_[id] = now();
    animate();
}

// how pressed a key looks: 1 while held or just typed, then fading out
float CalculatorApp::pressed(const std::string& id) const {
    if (held_ == id) return 1;
    auto it = flash_.find(id);
    if (it == flash_.end()) return 0;
    float t = now() - it->second;
    return t < 0.08f ? 1 : std::max(0.f, 1 - (t - 0.08f) / 0.28f);
}

void CalculatorApp::click(const std::string& hit, bool) {
    if (hit.rfind("k:", 0) != 0) return;
    held_ = hit.substr(2);
    press(held_);
}

void CalculatorApp::release() {
    if (held_.empty()) return;
    flash(held_);
    held_.clear();
}

void CalculatorApp::setScientific(bool on) {
    if (on == scientific_) return;
    scientific_ = on;
    second_ = false;
    settings().setFlag("calculator.scientific", on);
    saveSettings();
    // the window widens / narrows to the mode's own size (unless it is zoomed or full screen: then the
    // keys fit what there is)
    if (on) setMinSize(520, 330);
    else setMinSize(220, 360);
    resizeWindow(on ? kSciW : kBasicW, on ? kSciH : kBasicH);
    redraw();
}

void CalculatorApp::copy() {
    std::string s = eng_.copyText();
    if (s.empty()) return;
    copyText(s);
    copiedAt_ = now();
    animate();
}

void CalculatorApp::paste() {
    pasteText([this](std::string s) {
        if (eng_.paste(s)) redraw();
    });
}

bool CalculatorApp::key(const platform::InputEvent& e) {
    bool cmd = e.ctrl || e.super;
    uint32_t k = e.latin ? e.latin : e.keysym;
    if (cmd) {
        switch (k) {
        case 'c': case 'C': copy(); return true;
        case 'v': case 'V': paste(); return true;
        case '1': setScientific(false); return true;
        case '2': setScientific(true); return true;
        }
        return false;
    }
    std::string id;
    switch (e.keysym) {
    case XKB_KEY_Return: case XKB_KEY_KP_Enter: id = "eq"; break;
    case XKB_KEY_BackSpace:
        eng_.backspace();
        redraw();
        return true;
    case XKB_KEY_Escape:   // AC, whatever the key reads
        eng_.allClear();
        flash("clear");
        redraw();
        return true;
    case XKB_KEY_Delete: id = "clear"; break;
    }
    if (id.empty()) {
        uint32_t c = e.utf32;
        if (c >= 0x0E50 && c <= 0x0E59) c = '0' + (c - 0x0E50);   // Thai digits ๐-๙
        // a Thai layout's number row types letters: its digits are the keys' first-layout symbols
        if (!(c >= '0' && c <= '9') && !e.shift && e.latin >= '0' && e.latin <= '9') c = e.latin;
        if (c >= '0' && c <= '9') id = std::string(1, (char)c);
        else if (c == '.' || c == ',') id = ".";
        else if (c == '+') id = "add";
        else if (c == '-' || c == 0x2212) id = "sub";
        else if (c == '*' || c == 'x' || c == 'X' || c == 0xD7) id = "mul";
        else if (c == '/' || c == 0xF7) id = "div";
        else if (c == '=') id = "eq";
        else if (c == '%') id = "pct";
        else if (c == 'c' || c == 'C') id = "clear";
        else if (c == '^') id = "pow";
        else if (c == '(') id = "lp";
        else if (c == ')') id = "rp";
        else if (c == '!') id = "fact";
        else return false;
    }
    press(id);
    flash(id);
    return true;
}

std::vector<Menu> CalculatorApp::menus() {
    auto item = [](const std::string& l, const std::string& k, int a, bool disabled = false, bool checked = false) {
        MenuEntry m{l, k, a, false, disabled};
        m.checked = checked;
        return m;
    };
    return {{tr("Edit"), {item(tr("Copy"), "⌘C", CmdCopy, eng_.error()), item(tr("Paste"), "⌘V", CmdPaste)}},
            {trc("menu", "View"),
             {item(tr("Basic"), "⌘1", CmdBasic, false, !scientific_),
              item(tr("Scientific"), "⌘2", CmdScientific, false, scientific_),
              separator(), item(tr("Show Thousands Separators"), "", CmdSeparators, false, eng_.separators)}}};
}

void CalculatorApp::action(int id) {
    switch (id) {
    case CmdCopy: copy(); break;
    case CmdPaste: paste(); break;
    case CmdBasic: setScientific(false); break;
    case CmdScientific: setScientific(true); break;
    case CmdSeparators:
        eng_.separators = !eng_.separators;
        settings().setFlag("calculator.hide-separators", !eng_.separators);
        saveSettings();
        break;
    }
    redraw();
}

// ======================================================================= drawing

// A cap with {superscript} and [subscript] runs, centred in f on the baseline of its plain text.
void CalculatorApp::drawCap(const Rect& f, const std::string& cap, Font font, float size, Color c) {
    struct Run { std::string s; int level; };   // 1 up, -1 down
    std::vector<Run> runs{{"", 0}};
    for (char ch : cap) {
        if (ch == '{' || ch == '[') runs.push_back({"", ch == '{' ? 1 : -1});
        else if (ch == '}' || ch == ']') runs.push_back({"", 0});
        else runs.back().s += ch;
    }
    const float small = size * 0.64f;
    float w = 0;
    for (auto& run : runs) w += ts().measure(font, run.level ? small : size, run.s);
    float baseline = f.y + (f.h - ts().lineHeight(font, size)) / 2 + ts().ascent(font, size);
    float x = f.cx() - w / 2;
    for (auto& run : runs) {
        if (run.s.empty()) continue;
        float sz = run.level ? small : size;
        float shift = run.level > 0 ? -size * 0.40f : run.level < 0 ? size * 0.20f : 0;
        x += ts().draw(r(), font, sz, x, baseline + shift - ts().ascent(font, sz), run.s, c);
    }
}

void CalculatorApp::drawKey(const KeyDef& k, const Rect& f) {
    auto& R = r();
    const Palette& P = pal_;
    std::string id = k.id;
    // the operator waiting for its right side stands out (orange on white); 2nd shows when it is on
    Op wait = eng_.pending(), mine = keyOp(id);
    if (second_ && id == "exp") mine = Op::PowRev;
    if (second_ && id == "ln") mine = Op::LogBase;
    bool on = wait != Op::None && wait == mine;
    bool lit = (id == "2nd" && second_) || (k.kind == Kind::Sci && on);
    Color fill = k.kind == Kind::Op ? (on ? P.opOn : P.op) : k.kind == Kind::Top || lit ? P.top : k.kind == Kind::Sci
        ? P.sci : P.digit;
    Color ink = k.kind == Kind::Op ? (on ? P.opOnInk : P.opInk) : P.ink;
    float rad = std::min(f.w, f.h) / 2;
    R.rect(f, rad, fill);
    float p = pressed(id);
    if (p > 0) R.rect(f, rad, k.kind == Kind::Op && !on ? Color::white(0.35f * p) : P.press.alpha(P.press.a * p));
    else if (hover() == "k:" + id) R.rect(f, rad, P.hover);

    float cell = std::min(f.w, f.h);
    if (id == "clear") {
        drawCap(f, eng_.showsClear() ? "C" : "AC", Medium, cell * 0.38f, ink);
    } else if (id == "neg") {
        float s = cell * 0.40f;
        symbol({f.cx() - s / 2, f.cy() - s / 2, s, s}, "plus.forwardslash.minus", ink, 0);
    } else if (id == "mode") {
        // a little calculator: the other mode
        float w = std::round(cell * 0.30f), h = std::round(cell * 0.40f);
        Rect b{std::round(f.cx() - w / 2), std::round(f.cy() - h / 2), w, h};
        R.rectBorder(b, 3, Color::black(0), 1.5f, ink);
        Rect in = b.inset(3.5f);
        R.rect({in.x, in.y, in.w, in.h * 0.24f}, 1, ink);
        float top = in.y + in.h * 0.24f + 2, d = std::min(in.w / 4, (in.bottom() - top) / 2.4f);
        for (int row = 0; row < 2; row++)
            for (int col = 0; col < 3; col++)
                R.rect({in.x + col * (in.w - d) / 2, top + row * (in.bottom() - top - d), d, d}, d / 2, ink);
    } else if (id == "rad") {
        drawCap(f, eng_.degrees ? "Rad" : "Deg", Medium, cell * 0.30f, ink);
    } else if (k.kind == Kind::Sci) {
        drawCap(f, second_ && *k.cap2 ? k.cap2 : k.cap, Medium, cell * 0.31f, ink);
    } else if (k.kind == Kind::Op) {
        // the font's maths symbols sit a little below the middle of its line
        drawCap(f.offset(0, -cell * 0.03f), k.cap, Medium, cell * 0.56f, ink);
    } else if (id == "pct") {
        drawCap(f, k.cap, Medium, cell * 0.42f, ink);
    } else if (id == ".") {
        drawCap(f.offset(0, -cell * 0.08f), k.cap, Semibold, cell * 0.50f, ink);   // up from the baseline
    } else {
        drawCap(f, k.cap, Medium, cell * 0.50f, ink);
    }
}

void CalculatorApp::drawDisplay(const Rect& f) {
    auto& R = r();
    const Palette& P = pal_;
    const float right = 6;
    Rect box{f.x + 4, f.y, f.w - 4 - right, f.h};
    // the number: shrink the type for long ones, then round to fewer digits until it fits
    float base = std::min(scientific_ ? 46.f : 52.f, f.h * 0.62f), size = base;
    std::string s;
    if (eng_.error()) {
        s = tr("Error");
        size = std::min(base, base * box.w / std::max(1.f, ts().measure(Regular, base, s)));
    } else {
        for (int digits = 15; digits >= 6; digits--) {
            s = eng_.text(digits);
            float w = ts().measure(Regular, base, s);
            size = std::min(base, base * box.w / std::max(1.f, w));
            if (size >= base * 0.5f) break;
        }
    }
    float lh = ts().lineHeight(Regular, size);
    Rect num{box.x, f.bottom() - lh * 0.92f - 2, box.w, lh};
    float blink = now() - copiedAt_;
    Color ink = P.ink;
    if (blink < 0.25f) ink = ink.alpha(0.35f + 0.65f * blink / 0.25f);
    ts().drawIn(R, Regular, size, num, s, ink, 2);

    // the calculation so far, small above it: its end is what matters when it is long
    std::string ex = eng_.expression();
    const float exSize = scientific_ ? 14.f : 15.f;
    if (!ex.empty()) {
        if (ts().measure(Regular, exSize, ex) > box.w) {
            while (!ex.empty() && ts().measure(Regular, exSize, "…" + ex) > box.w) {
                size_t i = 1;
                while (i < ex.size() && ((unsigned char)ex[i] & 0xC0) == 0x80) i++;
                ex.erase(0, i);
            }
            ex = "…" + ex;
        }
        ts().drawIn(R, Regular, exSize, {box.x, num.y - 18, box.w, 18}, ex, P.dim, 2);
    }
    if (scientific_ && !eng_.degrees) ts().drawIn(R, Medium, 12, {f.x + 8, num.bottom() - 26, 60, 16}, "Rad", P.dim, 0);
}

void CalculatorApp::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    pal_ = palette(isDark());
    const bool see = seeThrough();
    root.onPaint([this, &R, see](const Rect& f) {
        if (see) {   // the desktop blurred behind a tint (a vibrant window)
            R.erase(f, kWinR);
            R.rect(f, kWinR, pal_.win.alpha(0.80f));
        } else {
            R.rect(f, kWinR, pal_.win);
        }
    });

    // the keys fill the width; they are round while the window's height allows
    const int cols = scientific_ ? 10 : 4;
    const float pad = scientific_ ? 10 : 12, gap = scientific_ ? 8 : 10;
    float cw = (W.w - 2 * pad - (cols - 1) * gap) / cols;
    float ch = std::min(cw, (W.h - pad - kTitleH - 64 - 4 * gap) / 5);
    ch = std::max(ch, 16.f);
    float padTop = W.h - pad - 5 * ch - 4 * gap;

    // the display, which also moves the window
    ui::Node& disp = L.box().absolute(0, 0).size(W.w, padTop).hit("title");
    disp.onPaint([this, pad](const Rect& f) {
        drawDisplay({f.x + pad, f.y + kTitleH, f.w - 2 * pad, f.h - kTitleH - 6});
    });
    root.add(disp);

    bool fading = false;
    for (int row = 0; row < 5; row++) {
        std::vector<const KeyDef*> keys;
        if (scientific_)
            for (auto& k : kSci[row]) keys.push_back(&k);
        for (auto& k : kBasic[row]) keys.push_back(&k);
        for (int c = 0; c < (int)keys.size(); c++) {
            const KeyDef* k = keys[c];
            float x = pad + c * (cw + gap), y = padTop + row * (ch + gap);
            ui::Node& n = L.box().absolute(x, y).size(cw, ch).hit(std::string("k:") + k->id);
            n.onPaint([this, k](const Rect& f) { drawKey(*k, f); });
            root.add(n);
            float p = pressed(k->id);
            if (p > 0 && held_ != k->id) fading = true;
        }
    }
    if (fading || now() - copiedAt_ < 0.25f) animate();
}

} // namespace

int main(int argc, char** argv) {
    CalculatorApp app;
    return app.run(argc, argv);
}
