// velocity-setup: Setup Assistant, a new account's first login: full screen over the
// wallpaper, a "hello" in many languages, then one glass card per question: Language, Country or Region,
// Accessibility, Data & Privacy, Keyboard, Time Zone, Choose Your Look, and Welcome to Velocity OS.
// Each choice applies at once (the same settings System Settings changes); nothing here needs the network.
// velocityos-shell-loop opens it at login while ~/.config/velocityos/setup-pending is there (the installer and
// /etc/skel put it in new homes); finishing removes it, quitting early leaves it for the next login.
//   velocity-setup [window] [page=N]   (in a window; starting at page N, for tests)
// Tests: VELOCITY_FAKE_SETUP=1 doesn't change the machine's time zone (everything else is the account's:
// use GSETTINGS_BACKEND=memory and a scratch XDG_CONFIG_HOME).
#include "apps/installer/common.h"
#include "sphere/app.h"
#include "sphere/keyboard.h"
#include "sphere/system.h"
#include "sphere/sysinfo.h"
#include "sphere/wallpaper.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>

using namespace sphere;
using namespace text;
namespace fs = std::filesystem;

namespace {

constexpr const char* IFACE = "org.gnome.desktop.interface";
const Color kGreen = Color::rgb(52, 199, 89);

enum Page { PHello, PLanguage, PRegion, PAccess, PPrivacy, PKeyboard, PTime, PLook, PWelcome, PCount };

bool fakeSetup() { return getenv("VELOCITY_FAKE_SETUP") != nullptr; }

std::string pendingPath() {
    std::string base = fs::path(Settings::path()).parent_path().string();
    return base + "/setup-pending";
}

struct Hello { const char* word; float size; };
const Hello kHello[] = {{"hello", 1}, {"สวัสดี", 0.8f}, {"bonjour", 0.9f}, {"hola", 1}, {"こんにちは", 0.62f},
                        {"hallo", 1}, {"ciao", 1}, {"안녕하세요", 0.62f}, {"olá", 1}, {"你好", 0.8f}, {"xin chào", 0.85f},
                        {"привет", 0.85f}};
constexpr int kHellos = sizeof kHello / sizeof kHello[0];

class Setup : public App {
public:
    Setup() : App(*findApp("setup"), 1100, 760) { setMinSize(900, 680); }

protected:
    bool toolbarWindow() const override { return false; }

    void started(const std::vector<std::string>& args) override {
        bool window = false;
        for (auto& a : args) {
            if (a == "window") window = true;
            else if (a.rfind("page=", 0) == 0) page_ = std::clamp(atoi(a.c_str() + 5), 0, PCount - 1);
        }
        wantFull_ = !window;
        setTitle(tr("Setup Assistant"));
        lang_ = i18n::lang();
        region_ = kbd::region();
        if (region_.empty()) region_ = i18n::locale(lang_);
        zone_ = inst::currentZone();
        if (zone_.empty()) zone_ = "Asia/Bangkok";
        zone0_ = zone_;
        for (auto& s : kbd::sources())
            if (s.first == "xkb") layouts_.push_back(s.second);
        if (layouts_.empty()) layouts_ = {"us"};
        look_ = appearance(settings());   // 0 light, 1 dark, 2 auto
        t0_ = now();
    }
    void languageChanged() override { setTitle(tr("Setup Assistant")); }
    void tick() override {
        // full screen once the window is up (asked before it is mapped, the compositor ignores it)
        if (wantFull_ && now() - t0_ > 0.15f) {
            wantFull_ = false;
            setFullscreen(true);
        }
        if (page_ == PHello || page_ == PTime || page_ == PWelcome) redraw();
        sys::pump();
        if (now() - statusAt_ > 5) {   // the status bar: network, battery, the clock
            statusAt_ = now();
            sys::refreshNetwork();
            redraw();
        }
    }

    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    void scroll(const std::string& hit, float dy) override {
        if (hit.rfind("rg", 0) == 0) scroll_ = std::clamp(scroll_ + dy * 2.5f, 0.f, maxScroll_);
        redraw();
    }

private:
    int page_ = PHello;
    bool wantFull_ = false;
    float statusAt_ = -10;
    i18n::Lang lang_ = i18n::Lang::En;
    std::string region_, zone_, zone0_;
    std::vector<std::string> layouts_;
    int look_ = 2;
    TextEdit search_, tzSearch_;
    TextEdit* focus_ = nullptr;
    float caretT0_ = 0, t0_ = 0, scroll_ = 0, maxScroll_ = 0, pageAt_ = 0;
    std::shared_ptr<Rect> mapRect_ = std::make_shared<Rect>();

    void text(Font f, float size, float x, float y, const std::string& s, Color c) {
        ts().draw(r(), f, size, x, y, s, c);
    }
    void centred(Font f, float size, float cx, float y, const std::string& s, Color c) {
        text(f, size, cx - ts().measure(f, size, s) / 2, y, s, c);
    }
    ui::Node& node(ui::Node& root, const Rect& f, const std::string& hit = "") {
        ui::Node& n = layout().box().absolute(f.x, f.y).size(f.w, f.h);
        if (!hit.empty()) n.hit(hit);
        root.add(n);
        return n;
    }
    void setFocus(TextEdit* t) {
        focus_ = t;
        caretT0_ = now();
    }
    void go(int p) {
        apply(page_);
        page_ = std::clamp(p, 0, PCount - 1);
        pageAt_ = now();
        focus_ = nullptr;
        scroll_ = 0;
        if (page_ == PRegion) {   // the chosen one in view
            auto rs = regionList();
            for (size_t i = 0; i < rs.size(); i++)
                if (rs[i]->locale == region_) scroll_ = std::max(0.f, i * 32.f - 96);
        }
        redraw();
    }
    // what a page decided, when leaving it (the rest applies as it is chosen)
    void apply(int p) {
        if (p == PRegion && !region_.empty()) kbd::setRegion(region_);
        if (p == PKeyboard) {
            std::vector<kbd::Source> src;
            for (auto& l : layouts_) src.push_back({"xkb", l});
            kbd::setSources(src);
            kbd::apply();
        }
        if (p == PTime && zone_ != zone0_ && !fakeSetup()) {
            sys::setTimezone(zone_);
            zone0_ = zone_;
        }
    }
    void finish() {
        apply(page_);
        std::error_code ec;
        fs::remove(pendingPath(), ec);
        quit();
    }
    std::vector<const kbd::Region*> regionList() const {
        std::vector<const kbd::Region*> out;
        std::string q = search_.text;
        std::transform(q.begin(), q.end(), q.begin(), ::tolower);
        for (auto& r0 : kbd::regions()) {
            if (!q.empty()) {
                std::string h = r0.name + " " + r0.locale;
                std::transform(h.begin(), h.end(), h.begin(), ::tolower);
                if (h.find(q) == std::string::npos) continue;
            }
            out.push_back(&r0);
        }
        return out;
    }
    void setLanguage(i18n::Lang l) {
        lang_ = l;
        bool th = l == i18n::Lang::Th;
        i18n::setLang(l);
        settings().setStr("language", i18n::code(l));
        saveSettings();
        // the region follows the language until it is chosen
        region_ = i18n::locale(l);
        if (th && std::find(layouts_.begin(), layouts_.end(), "th") == layouts_.end()) layouts_.push_back("th");
        languageChanged();
    }

    void buildBackground(ui::Node& root, const Rect& W);
    void buildStatusBar(ui::Node& root, const Rect& W);
    void buildHello(ui::Node& root, const Rect& W);
    Rect buildCard(ui::Node& root, const Rect& W, const std::string& sym, Color tile, const std::string& title,
                   const std::string& sub, bool canContinue = true, const std::string& next = "");
    void buildLanguage(ui::Node& root, const Rect& C);
    void buildRegion(ui::Node& root, const Rect& C);
    void buildAccess(ui::Node& root, const Rect& C);
    void buildPrivacy(ui::Node& root, const Rect& C);
    void buildKeyboard(ui::Node& root, const Rect& C);
    void buildTime(ui::Node& root, const Rect& C);
    void buildLook(ui::Node& root, const Rect& C);
    void buildWelcome(ui::Node& root, const Rect& C);
    void pill(ui::Node& root, const Rect& f, const std::string& label, const std::string& hit, bool primary,
              bool enabled = true);
    void field(ui::Node& root, const Rect& f, TextEdit& t, const std::string& hit, const std::string& placeholder);
    void choiceRow(ui::Node& root, const Rect& f, const std::string& hit, const std::string& label,
                   const std::string& sub,
                   bool on, bool check);
};

// ---------------------------------------------------------------- pieces
void Setup::pill(ui::Node& root, const Rect& f, const std::string& label, const std::string& hit, bool primary,
                 bool enabled) {
    bool hot = enabled && hover() == hit;
    ui::Node& b = node(root, f, enabled ? hit : "");
    b.onPaint([this, label, primary, enabled, hot](const Rect& r0) {
        auto& R = r();
        if (primary && enabled) {
            R.shadow(r0.offset(0, 2), r0.h / 2, 8, kAccent.alpha(0.3f));
            R.rect(r0, r0.h / 2, hot ? Color{kAccent.r * 1.1f, kAccent.g * 1.1f, kAccent.b * 1.06f, 1} : kAccent);
        } else {
            glassControl(R, r0, r0.h / 2, hot);
        }
        Color ink = primary && enabled ? Color::white() : fg(enabled ? 0.88f : 0.35f);
        centred(Medium, 14, r0.cx(), r0.cy() - 9, label, ink);
    });
}

void Setup::field(ui::Node& root, const Rect& f, TextEdit& t, const std::string& hit, const std::string& placeholder) {
    ui::Node& n = node(root, f, hit);
    bool active = focus_ == &t;
    float t0 = caretT0_;
    TextEdit* te = &t;
    n.onPaint([this, te, active, t0, placeholder](const Rect& r0) {
        drawTextField(*te, r0, 13, 0, t0, active);
        if (te->text.empty())
            text(Regular, 13, r0.x + 7, r0.cy() - 8.5f, ts().ellipsize(Regular, 13, placeholder, r0.w - 14), fg(0.32f));
    });
    if (active) animate();
}

void Setup::choiceRow(ui::Node& root, const Rect& f, const std::string& hit, const std::string& label,
                      const std::string& sub,
                      bool on, bool check) {
    bool hot = hover() == hit;
    ui::Node& n = node(root, f, hit);
    n.onPaint([this, label, sub, on, hot, check](const Rect& r0) {
        auto& R = r();
        R.rect(r0, 12, on && !check ? kAccent.alpha(isDark() ? 0.30f : 0.14f) : fg(hot ? 0.08f : 0.045f));
        float ty = sub.empty() ? r0.cy() - 9.5f : r0.y + 9;
        text(on && !check ? Semibold : Regular, 15, r0.x + 18, ty, label, fg(0.92f));
        if (!sub.empty()) text(Regular, 12, r0.x + 18, r0.y + 30, sub, fg(0.55f));
        if (check) inst::checkbox(R, {r0.right() - 34, r0.cy() - 9, 18, 18}, on);
        else if (on) symbol({r0.right() - 34, r0.cy() - 8, 16, 16}, "checkmark", kAccent, 0);
    });
}

// ---------------------------------------------------------------- the window
void Setup::buildBackground(ui::Node& root, const Rect& W) {
    auto& R = r();
    std::string path = resolveWallpaper(settings()).path;
    root.onPaint([this, &R, path](const Rect& f) {
        R.rect(f, 0, Color::rgb(20, 24, 40));
        // the wallpaper, blurred well out of focus: decoded at a tenth of the screen and stretched (a
        // heavy blur at no cost, lite graphics too), then the Gaussian over it smooths what is left
        if (!path.empty())
            if (gfx::Texture t = R.loadImage(path, std::max(64, (int)(f.w / 10)), std::max(40, (int)(f.h / 10)))) {
                float k = std::max(f.w / t.w, f.h / t.h) * 1.06f;   // cover, the soft edges outside
                R.image({f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 0);
            }
        R.blurShape(f, 0, 1);
        R.rect(f, 0, isDark() ? Color::black(0.32f) : Color::white(0.08f));
        R.captureBackdrop();
    });
}

void Setup::buildHello(ui::Node& root, const Rect& W) {
    // a word every 2.4 s: it comes up and in, stays, and fades
    float t = now() - t0_;
    int i = (int)(t / 2.4f) % kHellos;
    float k = std::fmod(t, 2.4f) / 2.4f;
    float a = k < 0.2f ? k / 0.2f : k > 0.82f ? (1 - k) / 0.18f : 1;
    float rise = (1 - std::min(1.f, k / 0.25f)) * 18;
    const Hello h = kHello[i];
    float size = std::min(150.f, W.w / 7) * h.size;
    ui::Node& n = node(root, {0, 0, W.w, W.h});
    n.onPaint([this, h, size, a, rise](const Rect& f) {
        auto& R = r();
        std::string w = h.word;
        float tw = ts().measure(Display, size, w);
        float y = f.cy() - size * 0.75f + rise;
        // legible on a light wallpaper
        R.shadow({f.cx() - tw / 2, y + size * 0.3f, tw, size * 0.6f}, 40, 48, Color::black(0.26f * a));
        ts().draw(R, Display, size, f.cx() - tw / 2, y, w, Color::white(a));
    });
    animate();
    Rect b{W.cx() - 28, W.h * 0.72f, 56, 56};
    bool hot = hover() == "start";
    ui::Node& bn = node(root, b, "start");
    bn.onPaint([this, hot](const Rect& f) {
        auto& R = r();
        R.glass(f, f.h / 2, liquidGlass());
        if (hot) R.rect(f, f.h / 2, Color::white(0.12f));
        symbol(f.inset(18), "chevron.right", Color::white(), 0);
    });
    std::string g = tr("Get Started");
    ui::Node& gl = node(root, {0, b.bottom() + 14, W.w, 20});
    gl.onPaint([this, g](const Rect& f) { centred(Medium, 14, f.cx(), f.y, g, Color::white(0.9f)); });
}

// The menu bar as Setup Assistant has it: no menus, only the status on the right (the input layout,
// Wi-Fi, the battery and the clock), white over the blurred wallpaper. The shell's own menu bar stays
// under this full-screen window (the compositor doesn't slide it in for it).
void Setup::buildStatusBar(ui::Node& root, const Rect& W) {
    struct Item { std::string sym, text; float w, h; bool badge = false; };
    std::vector<Item> items;
    // the input layout (EN / TH), when there are several
    if (layouts_.size() >= 2) {
        std::string c = layouts_[0].substr(0, layouts_[0].find('+'));
        std::string up = c == "us" || c == "gb" ? "EN" : "";
        if (up.empty())
            for (char ch : c.substr(0, 2)) up += (char)toupper((unsigned char)ch);
        items.push_back({"", up, std::max(22.f, ts().measure(Bold, 10, up) + 10), 15, true});
    }
    const sys::Wifi& wf = sys::wifi();
    if (wf.present) {
        int signal = 100;
        for (auto& n : wf.nets)
            if (n.active) signal = n.strength;
        items.push_back({!wf.enabled ? "wifi.slash" : wf.current.empty() ? "wifi.exclamationmark"
                         : sys::wifiSymbol(signal), "", 18, 15});
    }
    int bat = sysinfo::batteryPercent();
    if (bat >= 0) {
        const char* lv = bat >= 88 ? "100" : bat >= 63 ? "75" : bat >= 38 ? "50" : bat >= 13 ? "25" : "0";
        items.push_back({sysinfo::batteryCharging() ? "battery.100percent.bolt"
                         : std::string("battery.") + lv + "percent",
                         std::to_string(bat) + "%", 27, 13});
    }
    time_t t = time(nullptr);
    std::tm lt{};
    localtime_r(&t, &lt);
    items.push_back({"", i18n::strftime(tr("%a %b %-d") + "  %H:%M", lt), 0, 0});

    ui::Node& bar = node(root, {W.x, W.y, W.w, kMenuBarH});
    bar.onPaint([this, items](const Rect& f) {
        auto& R = r();
        const Color ink = Color::white(0.95f), shadow = Color::black(0.25f);
        float x = f.right() - 14;
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            const Item& i = *it;
            if (i.sym.empty() && !i.badge) {   // the clock
                float tw = ts().measure(Medium, 13, i.text);
                x -= tw;
                text(Medium, 13, x, f.cy() - 8.5f + 0.5f, i.text, shadow);
                text(Medium, 13, x, f.cy() - 8.5f, i.text, ink);
                x -= 16;
                continue;
            }
            if (i.badge) {
                Rect b{x - i.w, f.cy() - i.h / 2, i.w, i.h};
                R.rect(b.offset(0, 0.5f), 4, shadow);
                R.rect(b, 4, ink);
                ts().drawIn(R, Bold, 10, b, i.text, Color::black(0.78f), 1);
                x -= i.w + 16;
                continue;
            }
            Rect ic{x - i.w, f.cy() - i.h / 2, i.w, i.h};
            symbol(ic.offset(0, 0.5f), i.sym, shadow, 0);
            symbol(ic, i.sym, ink, 0);
            x -= i.w;
            if (!i.text.empty()) {   // the battery's percent, left of it
                float tw = ts().measure(Regular, 12, i.text);
                x -= tw + 5;
                text(Regular, 12, x, f.cy() - 8, i.text, ink);
            }
            x -= 16;
        }
    });
}

Rect Setup::buildCard(ui::Node& root, const Rect& W, const std::string& sym, Color tile, const std::string& title,
                      const std::string& sub, bool canContinue, const std::string& next) {
    const Rect A{W.x, W.y + kMenuBarH, W.w, W.h - kMenuBarH};   // under the status bar
    const float cw = std::min(760.f, A.w - 80), ch = std::min(640.f, A.h - 60);
    const Rect card{A.cx() - cw / 2, A.cy() - ch / 2, cw, ch};
    auto sh = presence("page" + std::to_string(page_), true, 0.985f);
    ui::Node& c = node(root, card);
    c.onPaint([this](const Rect& f) {
        auto& R = r();
        R.shadow(f.offset(0, 18), 40, 50, Color::black(0.28f));
        popoverGlass(R, f, 40);
        // a little more body than a menu: the card is read for a while
        R.rect(f, 40, isDark() ? Color::rgb(28, 28, 32).alpha(0.55f) : Color::white(0.55f));
        R.captureBackdrop();
    });
    ui::Node& head = node(root, {card.x, card.y, card.w, 190});
    head.fade(sh.alpha).zoom(sh.zoom);
    auto lines = inst::wrap(ts(), Regular, 14, sub, std::min(520.f, cw - 120));
    head.onPaint([this, sym, tile, title, lines](const Rect& f) {
        auto& R = r();
        Rect ic{f.cx() - 34, f.y + 42, 68, 68};
        R.shadow(ic.offset(0, 4), 17, 12, tile.alpha(0.35f));
        R.rect(ic, 17, tile);
        bool light = tile.r + tile.g + tile.b > 2.2f;   // a white tile (the logo's, in dark mode): black on it
        if (!light) R.rect({ic.x, ic.y, ic.w, ic.h / 2}, 17, Color::white(0.10f));
        symbol(ic.inset(sym.rfind("logo.", 0) == 0 ? 13 : 17), sym, light ? Color::rgb(12, 12, 14) : Color::white(), 0);
        centred(Bold, 26, f.cx(), ic.bottom() + 20, title, fg(0.94f));
        for (size_t i = 0; i < lines.size(); i++)
            centred(Regular, 14, f.cx(), ic.bottom() + 60 + i * 20, lines[i], fg(0.62f));
    });
    float subH = lines.size() * 20.f;
    // the buttons
    const float by = card.bottom() - 74, bh = 38;
    std::string n = next.empty() ? tr("Continue") : next;
    float w1 = std::max(150.f, ts().measure(Medium, 14, n) + 48);
    pill(root, {card.right() - 40 - w1, by, w1, bh}, n, "next", true, canContinue);
    if (page_ > PLanguage) {
        std::string b = tr("Back");
        float w2 = std::max(110.f, ts().measure(Medium, 14, b) + 48);
        pill(root, {card.x + 40, by, w2, bh}, b, "back", false);
    }
    // the dots: where this page is
    ui::Node& dots = node(root, {card.cx() - 70, by + bh / 2 - 3, 140, 6});
    int pg = page_;
    dots.onPaint([this, pg](const Rect& f) {
        int n = PCount - 1;
        float x = f.cx() - (n * 12 - 6) / 2.f;
        for (int i = 1; i <= n; i++) r().rect({x + (i - 1) * 12.f, f.y, 6, 6}, 3, fg(i == pg ? 0.7f : 0.18f));
    });
    Rect C{card.x + 60, card.y + 190 + subH + 18, card.w - 120, by - 22 - (card.y + 190 + subH + 18)};
    return C;
}

void Setup::build(ui::Node& root, bool focused) {
    const Rect W = window();
    buildBackground(root, W);
    buildStatusBar(root, W);
    if (page_ == PHello) {
        buildHello(root, W);
        return;
    }
    Rect C;
    switch (page_) {
    case PLanguage:
        C = buildCard(root, W, "globe", kAccent, tr("Select Your Language"), tr("Menus, apps and messages use it."));
        buildLanguage(root, C);
        break;
    case PRegion: {
        bool ok = false;
        for (auto& r0 : kbd::regions()) ok |= r0.locale == region_;
        C = buildCard(root, W, "location.fill", Color::rgb(48, 176, 199), tr("Select Your Country or Region"),
                      tr("Dates, times, numbers and money are written its way."), ok);
        buildRegion(root, C);
        break;
    }
    case PAccess:
        C = buildCard(root, W, "accessibility", kAccent, tr("Accessibility"),
                      tr("Make Velocity OS work for you. You can change these, and more, in System Settings."), true,
                      tr("Continue"));
        buildAccess(root, C);
        break;
    case PPrivacy:
        C = buildCard(root, W, "hand.raised.fill", Color::rgb(88, 86, 214), tr("Data & Privacy"),
                      tr("Velocity OS is designed to protect your information."));
        buildPrivacy(root, C);
        break;
    case PKeyboard:
        C = buildCard(root, W, "keyboard.fill", Color::rgb(142, 142, 147), tr("Written and Spoken Languages"),
                      tr("The keyboard layouts you type with. Switch between them with Super+Space."),
                          !layouts_.empty());
        buildKeyboard(root, C);
        break;
    case PTime:
        C = buildCard(root, W, "clock.fill", Color::rgb(255, 149, 0), tr("Select Your Time Zone"),
                      tr("Click your area on the map, or search for a city."), inst::findZone(zone_) != nullptr);
        buildTime(root, C);
        break;
    case PLook:
        C = buildCard(root, W, "circle.lefthalf.filled", Color::rgb(28, 28, 30), tr("Choose Your Look"),
                      tr("Select an appearance. You can change it later in System Settings."));
        buildLook(root, C);
        break;
    case PWelcome:
        C = buildCard(root, W, "logo.velocity", isDark() ? Color::white() : Color::rgb(12, 12, 14),
                      tr("Welcome to Velocity OS"),
                      tr("Your computer is ready. Everything you chose is in System Settings, if you change your mind."),
                      true, tr("Get Started"));
        buildWelcome(root, C);
        break;
    }
}

// ---------------------------------------------------------------- the pages
void Setup::buildLanguage(ui::Node& root, const Rect& C) {
    float w = std::min(440.f, C.w), x = C.cx() - w / 2;
    // each language by its own name, with its English name under it
    static const char* const english[i18n::kLangCount] = {"English", "Thai", "Vietnamese", "Chinese (Simplified)",
                                                          "Japanese"};
    for (int l = 0; l < i18n::kLangCount; l++)
        choiceRow(root, {x, C.y + 6 + l * 58.f, w, 50}, std::string("lang:") + i18n::code((i18n::Lang)l),
                  i18n::nativeName((i18n::Lang)l), english[l], lang_ == (i18n::Lang)l, false);
}

void Setup::buildRegion(ui::Node& root, const Rect& C) {
    auto& R = r();
    float w = std::min(480.f, C.w), x = C.cx() - w / 2;
    field(root, {x, C.y, w, 30}, search_, "f:search", tr("Search"));
    Rect L{x, C.y + 40, w, C.h - 40};
    auto rs = regionList();
    const float rowH = 32;
    maxScroll_ = std::max(0.f, rs.size() * rowH + 8 - L.h);
    scroll_ = std::clamp(scroll_, 0.f, maxScroll_);
    auto clip = std::make_shared<Rect>(L);
    ui::Node& bg = node(root, L, "rg");
    bg.onPaint([&R, clip](const Rect& f) {
        *clip = f;
        R.rect(f, 12, fg(0.04f));
    });
    int first = std::max(0, (int)(scroll_ / rowH) - 1),
        last = std::min((int)rs.size(), (int)((scroll_ + L.h) / rowH) + 1);
    for (int i = first; i < last; i++) {
        const kbd::Region* rg = rs[i];
        std::string hid = "rg:" + rg->locale;
        bool on = rg->locale == region_, hot = hover() == hid;
        ui::Node& n = node(root, {L.x + 4, L.y + 4 + i * rowH - scroll_, L.w - 8, rowH}, hid);
        n.onPaint([this, &R, clip, rg, on, hot](const Rect& f) {
            R.pushClip(clip->inset(1));
            if (on) R.rect(f, 8, kAccent);
            else if (hot) R.rect(f, 8, fg(0.06f));
            text(Regular, 14, f.x + 12, f.cy() - 9, ts().ellipsize(Regular, 14, rg->name, f.w - 24),
                 on ? Color::white() : fg(0.9f));
            R.popClip();
        });
    }
}

void Setup::buildAccess(ui::Node& root, const Rect& C) {
    struct T { const char* hit; const char* sym; std::string title, sub; bool on; };
    bool anim = sys::gsBool(IFACE, "enable-animations", true);
    bool contrast = sys::gsBool("org.gnome.desktop.a11y.interface", "high-contrast", false);
    bool big = sys::gsDouble(IFACE, "text-scaling-factor", 1) > 1.05;
    T rows[] = {{"a11y:motion", "hare.fill", tr("Reduce motion"), tr("Fewer moving effects on the screen."), !anim},
                {"a11y:contrast", "circle.lefthalf.filled", tr("Increase contrast"), tr("Stronger edges and colors."),
                 contrast},
                {"a11y:text", "textformat.size", tr("Larger text"), tr("Text a quarter bigger everywhere."), big}};
    float w = std::min(500.f, C.w), x = C.cx() - w / 2, y = C.y;
    for (auto& t : rows) {
        bool hot = hover() == t.hit;
        T tt = t;
        ui::Node& n = node(root, {x, y, w, 58}, t.hit);
        n.onPaint([this, tt, hot](const Rect& f) {
            auto& R = r();
            R.rect(f, 12, fg(hot ? 0.08f : 0.045f));
            Rect ic{f.x + 14, f.cy() - 15, 30, 30};
            R.rect(ic, 8, kAccent);
            symbol(ic.inset(7), tt.sym, Color::white(), 0);
            text(Medium, 14, f.x + 56, f.y + 11, tt.title, fg(0.92f));
            text(Regular, 12, f.x + 56, f.y + 31, tt.sub, fg(0.55f));
            toggleSwitch(R, {f.right() - 58, f.cy() - 11, 40, 22}, tt.on);
        });
        y += 66;
    }
}

void Setup::buildPrivacy(ui::Node& root, const Rect& C) {
    struct L { const char* sym; std::string title, sub; };
    L rows[] = {{"lock.fill", tr("Your files stay on this computer"),
                 tr("Velocity OS doesn't send your documents, photos or messages anywhere.")},
                {"chart.pie", tr("No analytics"), tr("Nothing about how you use the computer is collected or shared.")},
                {"location.fill", tr("You choose what apps can use"),
                 tr("Apps ask before they use the camera, microphone or your files. Privacy & Security has the list.")}};
    float w = std::min(520.f, C.w), x = C.cx() - w / 2, y = C.y + 4;
    for (auto& rw : rows) {
        L l = rw;
        float h = 22 + inst::wrap(ts(), Regular, 12.5f, l.sub, w - 52).size() * 17.f;
        ui::Node& n = node(root, {x, y, w, h});
        n.onPaint([this, l, w](const Rect& f) {
            symbol({f.x + 2, f.y + 2, 24, 24}, l.sym, kAccent, 0);
            text(Semibold, 14, f.x + 44, f.y, l.title, fg(0.92f));
            inst::paragraph(r(), ts(), Regular, 12.5f, f.x + 44, f.y + 22, w - 52, l.sub, fg(0.58f), 17);
        });
        y += h + 18;
    }
}

void Setup::buildKeyboard(ui::Node& root, const Rect& C) {
    // the account's layouts, then the usual ones to add
    std::vector<std::string> show = layouts_;
    for (const char* id : {"us", "th", "th+pat", "gb"})
        if (std::find(show.begin(), show.end(), id) == show.end()) show.push_back(id);
    float w = std::min(460.f, C.w), x = C.cx() - w / 2, y = C.y;
    for (auto& id : show) {
        if (y + 46 > C.bottom()) break;
        bool on = std::find(layouts_.begin(), layouts_.end(), id) != layouts_.end();
        bool first = !layouts_.empty() && layouts_[0] == id;
        choiceRow(root, {x, y, w, 44}, "kb:" + id, kbd::layoutName(id), first ? tr("Used when you log in") : "", on,
                  true);
        y += 52;
    }
}

void Setup::buildTime(ui::Node& root, const Rect& C) {
    auto& R = r();
    float mw = C.w, mh = std::round(mw * 138 / 360);
    if (mh > C.h - 70) mh = C.h - 70, mw = mh * 360 / 138;
    Rect M{C.cx() - mw / 2, C.y, mw, mh};
    ui::Node& map = node(root, M, "map");
    std::string sel = zone_;
    auto mr = mapRect_;
    map.onPaint([this, &R, sel, mr](const Rect& f) {
        *mr = f;
        R.rect(f.inset(-8), 12, fg(0.04f));
        inst::zoneMap(R, f, sel, now(), fg(0.32f));
    });
    animate();
    float y = M.bottom() + 20;
    const inst::Zone* z = inst::findZone(zone_);
    std::string city = z ? z->city : zone_, country = z ? kbd::countryName(z->cc) : "", clock = inst::timeIn(zone_);
    ui::Node& info = node(root, {C.x, y, C.w * 0.5f, 44});
    info.onPaint([this, city, country, clock](const Rect& f) {
        text(Semibold, 16, f.x, f.y, city, fg(0.92f));
        text(Regular, 12.5f, f.x, f.y + 23, (country.empty() ? "" : country + " · ") + clock, fg(0.55f));
    });
    Rect sf{C.x + C.w * 0.5f, y + 6, C.w * 0.5f, 30};
    field(root, sf, tzSearch_, "f:tz", tr("Search for a city or region"));
    if (focus_ == &tzSearch_ && !tzSearch_.text.empty()) {
        std::vector<const inst::Zone*> ms;
        std::string q = tzSearch_.text;
        std::transform(q.begin(), q.end(), q.begin(), ::tolower);
        for (auto& zz : inst::zones()) {
            std::string h = zz.city + " " + zz.id + " " + kbd::countryName(zz.cc);
            std::transform(h.begin(), h.end(), h.begin(), ::tolower);
            if (h.find(q) != std::string::npos) ms.push_back(&zz);
            if (ms.size() >= 6) break;
        }
        if (!ms.empty()) {
            float lh = ms.size() * 28.f + 8;
            Rect L{sf.x, sf.y - lh - 6, sf.w, lh};
            ui::Node& bg = node(root, L);
            bg.onPaint([&R](const Rect& f) { popoverGlass(R, f, 12); });
            for (size_t i = 0; i < ms.size(); i++) {
                std::string hid = "tzm:" + ms[i]->id;
                bool hot = hover() == hid;
                const inst::Zone* zz = ms[i];
                ui::Node& n = node(root, {L.x + 4, L.y + 4 + i * 28.f, L.w - 8, 28}, hid);
                n.onPaint([this, &R, zz, hot](const Rect& f) {
                    if (hot) R.rect(f, 7, kAccent);
                    text(Regular, 13, f.x + 10, f.cy() - 8.5f, zz->city, hot ? Color::white() : fg(0.9f));
                    std::string c = kbd::countryName(zz->cc);
                    float tw = ts().measure(Regular, 11.5f, c);
                    text(Regular, 11.5f, f.right() - 10 - tw, f.cy() - 7.5f, c, hot ? Color::white(0.8f) : fg(0.5f));
                });
            }
        }
    }
}

void Setup::buildLook(ui::Node& root, const Rect& C) {
    const char* names[3] = {N_("Light"), N_("Dark"), N_("Auto")};
    float tw = std::min(190.f, (C.w - 40) / 3), th = tw * 0.66f;
    float x0 = C.cx() - (3 * tw + 40) / 2, y = C.y + std::max(0.f, (C.h - th - 40) / 2);
    std::string wall = resolveWallpaper(settings()).path;
    for (int k = 0; k < 3; k++) {
        bool sel = k == look_;
        std::string hid = "look:" + std::to_string(k);
        bool hot = hover() == hid;
        Rect f{x0 + k * (tw + 20), y, tw, th};
        std::string nm = tr(names[k]);
        ui::Node& n = node(root, {f.x - 6, f.y - 6, f.w + 12, f.h + 42}, hid);
        n.onPaint([this, k, sel, hot, nm, wall, tw, th](const Rect& o) {
            auto& R = r();
            Rect f{o.x + 6, o.y + 6, tw, th};
            if (sel) R.rectBorder(f.inset(-4), 14, Color::black(0), 3, kAccent);
            R.pushClip(f);
            R.rect(f, 10, Color::rgb(60, 80, 120));
            if (!wall.empty())
                if (gfx::Texture t = R.loadImage(wall, (int)(tw * 2), (int)(th * 2))) {
                    float s = std::max(f.w / t.w, f.h / t.h);
                    R.image({f.cx() - t.w * s / 2, f.cy() - t.h * s / 2, t.w * s, t.h * s}, t.id, 10);
                }
            // a window and a menu bar, light / dark / half and half
            for (int half = 0; half < (k == 2 ? 2 : 1); half++) {
                bool lt = k == 0 || (k == 2 && half == 0);
                if (k == 2) R.pushClip(half == 0 ? Rect{f.x, f.y, f.w / 2, f.h} : Rect{f.cx(), f.y, f.w / 2, f.h});
                R.rect({f.x, f.y, f.w, 9}, 0, lt ? Color::white(0.7f) : Color::black(0.55f));
                Rect win{f.x + f.w * 0.16f, f.y + f.h * 0.24f, f.w * 0.68f, f.h * 0.56f};
                R.shadow(win.offset(0, 3), 8, 8, Color::black(0.3f));
                R.rect(win, 8, lt ? Color::rgb(246, 246, 248) : Color::rgb(40, 40, 44));
                R.rect({win.x, win.y, win.w * 0.3f, win.h}, 8, lt ? Color::rgb(226, 228, 234) : Color::rgb(54, 54, 60));
                for (int i = 0; i < 3; i++)
                    R.rect({win.x + 6 + i * 7.f, win.y + 6, 4.5f, 4.5f}, 2.25f,
                           i == 0 ? Color::rgb(255, 95, 87) : i == 1 ? Color::rgb(254, 188, 46)
                               : Color::rgb(40, 200, 64));
                for (int i = 0; i < 3; i++)
                    R.rect({win.x + win.w * 0.36f, win.y + 18 + i * 10.f, win.w * (0.5f - i * 0.08f), 4}, 2,
                           lt ? Color::black(0.12f) : Color::white(0.16f));
                if (k == 2) R.popClip();
            }
            R.popClip();
            if (hot && !sel) R.rect(f, 10, Color::white(0.08f));
            centred(sel ? Semibold : Regular, 14, f.cx(), f.bottom() + 12, nm, fg(sel ? 0.95f : 0.7f));
        });
    }
}

void Setup::buildWelcome(ui::Node& root, const Rect& C) {
    struct A { const char* id; };
    const char* ids[] = {"files", "settings", "terminal", "activity", "preview", "calculator", "camera"};
    int n = sizeof ids / sizeof ids[0];
    float s = std::min(72.f, (C.w - (n - 1) * 14) / n), x0 = C.cx() - (n * s + (n - 1) * 14) / 2;
    float y = C.y + std::max(0.f, (C.h - s) / 2 - 10);
    float t = now() - pageAt_;
    for (int i = 0; i < n; i++) {
        const AppDesc* d = findApp(ids[i]);
        if (!d) continue;
        float k = std::clamp((t - i * 0.06f) / 0.5f, 0.f, 1.f);
        float e = 1 - (1 - k) * (1 - k) * (1 - k);
        ui::Node& ic = node(root, {x0 + i * (s + 14), y + (1 - e) * 24, s, s});
        ic.fade(e);
        ic.onPaint([this, d](const Rect& f) { icons().appIcon(r(), f, d->procIcon, d->iconFile); });
        if (k < 1) animate();
    }
}

// ---------------------------------------------------------------- input
void Setup::click(const std::string& hit, bool dbl) {
    bool keep = hit.rfind("f:", 0) == 0;
    TextEdit* old = focus_;
    if (!keep) focus_ = nullptr;
    if (hit == "start") go(PLanguage);
    else if (hit == "next") {
        if (page_ == PWelcome) finish();
        else go(page_ + 1);
    } else if (hit == "back") go(page_ - 1);
    else if (i18n::Lang l; hit.rfind("lang:", 0) == 0 && i18n::parse(hit.substr(5), &l)) setLanguage(l);
    else if (hit.rfind("rg:", 0) == 0) {
        region_ = hit.substr(3);
        if (dbl) go(page_ + 1);
    } else if (hit == "a11y:motion")
        sys::gsSetBool(IFACE, "enable-animations", !sys::gsBool(IFACE, "enable-animations", true));
    else if (hit == "a11y:contrast") {
        const char* s = "org.gnome.desktop.a11y.interface";
        sys::gsSetBool(s, "high-contrast", !sys::gsBool(s, "high-contrast", false));
    } else if (hit == "a11y:text")
        sys::gsSetDouble(IFACE, "text-scaling-factor",
                         sys::gsDouble(IFACE, "text-scaling-factor", 1) > 1.05 ? 1.0 : 1.25);
    else if (hit.rfind("kb:", 0) == 0) {
        std::string id = hit.substr(3);
        auto it = std::find(layouts_.begin(), layouts_.end(), id);
        if (it != layouts_.end()) {
            if (layouts_.size() > 1) layouts_.erase(it);
        } else {
            layouts_.push_back(id);
        }
    } else if (hit == "map") {
        float lat, lon;
        inst::mapLatLon(*mapRect_, mouseX(), mouseY(), lat, lon);
        if (const inst::Zone* z = inst::nearestZone(lat, lon)) zone_ = z->id;
    } else if (hit.rfind("tzm:", 0) == 0) {
        zone_ = hit.substr(4);
        tzSearch_.clear();
    } else if (hit.rfind("look:", 0) == 0) {
        look_ = atoi(hit.c_str() + 5);
        setAppearance(settings(), look_);
        saveSettings();
        followAppearance();   // the assistant itself, fading
    } else if (hit == "f:search") {
        if (old != &search_) setFocus(&search_);
    } else if (hit == "f:tz") {
        if (old != &tzSearch_) setFocus(&tzSearch_);
    }
    redraw();
}

bool Setup::key(const platform::InputEvent& e) {
    if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
        if (focus_ == &tzSearch_ && !tzSearch_.text.empty()) {
            std::string q = tzSearch_.text;
            std::transform(q.begin(), q.end(), q.begin(), ::tolower);
            for (auto& z : inst::zones()) {
                std::string c = z.city;
                std::transform(c.begin(), c.end(), c.begin(), ::tolower);
                if (c.find(q) != std::string::npos) {
                    zone_ = z.id;
                    break;
                }
            }
            tzSearch_.clear();
            focus_ = nullptr;
        } else {
            click(page_ == PHello ? "start" : "next", false);
        }
        redraw();
        return true;
    }
    if (e.keysym == XKB_KEY_Escape && focus_) {
        focus_->clear();
        focus_ = nullptr;
        redraw();
        return true;
    }
    if (page_ == PRegion && !focus_ && (e.keysym == XKB_KEY_Up || e.keysym == XKB_KEY_Down)) {
        auto rs = regionList();
        int i = 0;
        for (size_t k = 0; k < rs.size(); k++)
            if (rs[k]->locale == region_) i = (int)k;
        i = std::clamp(i + (e.keysym == XKB_KEY_Down ? 1 : -1), 0, (int)rs.size() - 1);
        if (!rs.empty()) region_ = rs[i]->locale;
        redraw();
        return true;
    }
    if (focus_ || (page_ == PRegion && e.utf32 >= 32)) {
        if (!focus_) setFocus(&search_);   // typing on the list searches it
        TextEdit* t = focus_;
        bool took = textKey(*t, e, [this] {
            scroll_ = 0;
            caretT0_ = now();
            redraw();
        });
        if (took) caretT0_ = now(), redraw();
        return took;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    Setup app;
    return app.run(argc, argv);
}
