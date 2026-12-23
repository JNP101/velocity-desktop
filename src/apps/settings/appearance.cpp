// System Settings: Accessibility, Appearance (glass, fonts), Control Center, Desktop & Dock
#include "settings.h"

namespace settings {

// ------------------------------------------------------- Accessibility
Page SystemSettings::accessibility() {
    Page p;
    p.heroTitle = tr("Accessibility");
    p.heroText = tr("Personalize this computer in ways that work best for you with accessibility features.");
    p.heroIcon = "accessibility";
    p.heroTile = cBlue;
    Group v{tr("Vision")};
    v.rows.push_back(withIcon(gsToggle(tr("Screen Reader"), A11Y, "screen-reader-enabled", false,
                                       tr("Describes items on the screen aloud")),
                              "person.wave.2.fill", cBlue));
    v.rows.push_back(withIcon(gsToggle(tr("Zoom"), A11Y, "screen-magnifier-enabled", false, tr("Magnify the screen")),
                              "plus.magnifyingglass", cBlue));
    v.rows.push_back(withIcon(gsToggle(tr("Increase contrast"), "org.gnome.desktop.a11y.interface", "high-contrast"),
                              "circle.lefthalf.filled", cBlue));
    v.rows.push_back(withIcon(gsToggle(tr("Reduce motion"), IFACE, "enable-animations", true), "display", cBlue));
    {
        double f = S::gsDouble(IFACE, "text-scaling-factor", 1);
        std::vector<double> vals = {0.9, 1.0, 1.15, 1.25, 1.5, 1.75, 2.0};
        std::vector<std::string> names =
            {tr("Small"), tr("Default"), tr("Medium"), tr("Large"), tr("Larger"), tr("Extra Large"), tr("Largest")};
        int sel = -1;
        for (size_t i = 0; i < vals.size(); i++)
            if (std::fabs(vals[i] - f) < 0.01) sel = (int)i;
        Row r = withIcon(popup(tr("Text size"), names, sel, [vals](int i) {
            S::gsSetDouble(IFACE, "text-scaling-factor", vals[i]);
        }),
                         "textformat.size", cBlue);
        r.enabled = S::gsHas(IFACE, "text-scaling-factor");
        v.rows.push_back(r);
    }
    v.rows.push_back(withIcon(gsIntChoice(tr("Pointer size"), IFACE, "cursor-size",
                                          {{24, tr("Default")}, {32, tr("Medium")}, {48, tr("Large")},
                                           {64, tr("Larger")}, {96, tr("Largest")}}),
                              "cursorarrow", cBlue));
    p.groups.push_back(v);
    Group h{tr("Hearing")};
    h.rows.push_back(withIcon(gsToggle(tr("Flash the screen"), WM, "visual-bell", false,
                                       tr("Flash the screen when an alert sound occurs")),
                              "ear", cBlue));
    p.groups.push_back(h);
    Group m{tr("Motor")};
    m.rows.push_back(withIcon(gsToggle(tr("On-screen keyboard"), A11Y, "screen-keyboard-enabled"), "keyboard.fill",
                              cBlue));
    m.rows.push_back(withIcon(gsToggle(tr("Sticky keys"), A11YK, "stickykeys-enable", false,
                                       tr("Press modifier keys one at a time")),
                              "keyboard.fill", cBlue));
    m.rows.push_back(withIcon(gsToggle(tr("Slow keys"), A11YK, "slowkeys-enable", false,
                                       tr("Delay between a key press and its acceptance")),
                              "keyboard.fill", cBlue));
    m.rows.push_back(withIcon(gsToggle(tr("Mouse keys"), A11YK, "mousekeys-enable", false,
                                       tr("Move the pointer with the numeric keypad")),
                              "computermouse.fill", cBlue));
    p.groups.push_back(m);
    return p;
}

// ---------------------------------------------------------- Appearance
// Appearance > Glass: how the desktop's glass looks (the menu bar's and the Dock's, menus, sidebars, controls):
// four looks, each shown as a lens over a colourful scene, then opacity, the accent's tint, edge light
Group SystemSettings::glassGroup() {
    Group g{tr("Glass"), tr("Glass in the menu bar, the Dock, menus, sidebars and controls.")};
    Row pick;
    pick.kind = Kind::Custom;
    pick.height = 112;
    int cur = (int)settings().num("glass.style");
    float opacity = settings().num("glass.opacity");
    bool accent = settings().flag("glass.accent"), edges = settings().flag("glass.edges");
    pick.custom = [this, cur, opacity, accent, edges](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().align(YGAlignCenter).justify(YGJustifySpaceAround).pad(10, 0);
        const char* names[4] = {NC_("glass", "Clear"), NC_("glass", "Standard"), NC_("glass", "Realistic"),
                                NC_("glass", "Frosted")};
        for (int k = 0; k < 4; k++) {
            bool sel = k == cur;
            ui::Node& opt = L.box().column().align(YGAlignCenter).gap(7).w(104).hit("glass:" + std::to_string(k));
            ui::Node& th = L.box().size(88, 58);
            th.onPaint([&R, k, sel, opacity, accent, edges](const Rect& f) {
                // a small colourful scene: sky, sun, hills, stripes (what glass shows best)
                R.pushClip(f);
                R.rectGradient(f, 8, Color::rgb(70, 150, 255), Color::rgb(255, 140, 90));
                R.rect({f.x + f.w * 0.62f, f.y + 7, 18, 18}, 9, Color::rgb(255, 214, 80));
                R.rect({f.x - 10, f.y + f.h * 0.58f, f.w * 0.7f, f.h}, f.h * 0.5f, Color::rgb(40, 170, 110));
                R.rect({f.x + f.w * 0.45f, f.y + f.h * 0.66f, f.w * 0.8f, f.h}, f.h * 0.5f, Color::rgb(30, 120, 90));
                for (int i = 0; i < 5; i++)
                    R.rect({f.x + 8 + i * 16.f, f.y + 14, 5, f.h - 22}, 2.5f, Color::white(0.85f));
                R.popClip();
                // the lens over it, as this look draws glass
                gfx::GlassTuning keep = gfx::glassTuning();
                gfx::setGlassTuning(glassTuningFor(k, opacity, accent, edges));
                bool see = R.seeThrough();
                R.setSeeThrough(false);
                R.captureBackdrop();
                Rect lens{f.x + 10, f.y + f.h * 0.5f - 13, f.w - 20, 26};
                R.shadow(lens.offset(0, 2), 13, 6, Color::black(0.25f));
                R.glass(lens, 13, liquidGlass());
                R.setSeeThrough(see);
                gfx::setGlassTuning(keep);
                R.forgetBackdrop();   // (what is drawn later: the next glass captures again)
                if (sel) R.rectBorder(f.inset(-3), 11, Color::black(0), 2.5f, kAccent);
                else R.rectBorder(f, 8, Color::black(0), 0.5f, fg(0.15f));
            });
            opt.add(th);
            opt.add(L.label(trc("glass", names[k]), sel ? Semibold : Regular, 11.5f, sel ? kInk : kInk2));
            n.add(opt);
        }
    };
    g.rows.push_back(pick);
    g.rows.push_back(slider(tr("Opacity"), opacity, [this](float v) {
        settings().set("glass.opacity", v);
        applyGlass(settings());
        saveSettings();
    }));
    g.rows.push_back(toggle(tr("Tint glass with the accent color"), accent, [this](bool v) {
        settings().setFlag("glass.accent", v);
        applyGlass(settings());
        saveSettings();
        redraw();
    }));
    g.rows.push_back(toggle(tr("Edge highlights"), edges, [this](bool v) {
        settings().setFlag("glass.edges", v);
        applyGlass(settings());
        saveSettings();
        redraw();
    }, tr("Light catching the rim of glass")));
    Row reset = button(tr("Back to the standard glass"), tr("Reset"), [this] {
        for (const char* k : {"glass.style", "glass.opacity", "glass.accent", "glass.edges"}) settings().unset(k);
        applyGlass(settings());
        saveSettings();
        redraw();
    });
    g.rows.push_back(reset);
    return g;
}

Page SystemSettings::appearance() {
    Page p;
    Group g;
    g.subtitle = tr("Auto: light by day, dark from 19:00 to 07:00.");
    Row themes;
    themes.kind = Kind::Custom;
    themes.height = 104;
    int cur = sphere::appearance(settings());   // 0 light, 1 dark, 2 auto
    themes.custom = [this, cur](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().align(YGAlignCenter).pad(14, 0).gap(6);
        n.add(L.label(tr("Appearance"), Regular, 13, kInk).grow());
        const char* names[3] = {N_("Light"), N_("Dark"), N_("Auto")};
        for (int k = 0; k < 3; k++) {
            bool sel = k == cur;
            ui::Node& opt = L.box().column().align(YGAlignCenter).gap(7).w(84).hit("scheme:" + std::to_string(k));
            ui::Node& th = L.box().size(68, 46);
            th.onPaint([&R, k, sel](const Rect& f) {
                Color light = Color::rgb(222, 226, 234), dark = Color::rgb(36, 38, 44);
                R.rect(f, 7, k == 0 ? light : dark);
                if (k == 2) { R.pushClip({f.x, f.y, f.w / 2, f.h}); R.rect(f, 7, light); R.popClip(); }
                Rect win{f.x + 10, f.y + 9, f.w - 20, f.h - 18};
                for (int half = 0; half < (k == 2 ? 2 : 1); half++) {
                    bool lt = k == 0 || (k == 2 && half == 0);
                    if (k == 2) R.pushClip(half == 0 ? Rect{f.x, f.y, f.w / 2, f.h} : Rect{f.cx(), f.y, f.w / 2, f.h});
                    R.rect(win, 4, lt ? Color::white() : Color::rgb(64, 66, 72));
                    R.rect({win.x + 4, win.y + 4, win.w * 0.45f, 4}, 2, kAccent);
                    R.rect({win.x + 4, win.y + 11, win.w * 0.7f, 3}, 1.5f,
                           lt ? Color::black(0.12f) : Color::white(0.18f));
                    if (k == 2) R.popClip();
                }
                if (sel) R.rectBorder(f.inset(-3), 10, Color::black(0), 2.5f, kAccent);
                else R.rectBorder(f, 7, Color::black(0), 0.5f, fg(0.15f));
            });
            opt.add(th);
            opt.add(L.label(tr(names[k]), sel ? Semibold : Regular, 11.5f, sel ? kInk : kInk2));
            n.add(opt);
        }
    };
    g.rows.push_back(themes);
    if (S::gsHas(IFACE, "accent-color")) {   // GNOME 47+
        Row acc;
        acc.kind = Kind::Custom;
        acc.height = 44;
        std::string a = S::gsString(IFACE, "accent-color");
        acc.custom = [this, a](ui::Node& n) {
            auto& L = layout();
            auto& R = r();
            n.row().align(YGAlignCenter).pad(14, 0).gap(9);
            n.add(L.label(tr("Accent color"), Regular, 13, kInk).grow());
            // Velocity's own first (the default; GNOME's accent-color says blue then, the nearest for other apps)
            static const std::pair<const char*, Color> cols[] = {
                {"auto", kVelocityAccent}, {"velocity", kVelocityAccent}, {"blue", cBlue}, {"purple", cPurple},
                {"pink", cPink}, {"red", cRed}, {"orange", cOrange}, {"yellow", Color::rgb(255, 204, 0)},
                {"green", cGreen}, {"teal", cTeal}, {"slate", cGray}};
            bool isAuto = autoAccent();
            bool vel = !isAuto && velocityAccent();
            for (auto& [name, c] : cols) {
                bool dotAuto = std::string(name) == "auto";
                bool sel = dotAuto ? isAuto : (std::string(name) == "velocity" ? vel : (!isAuto && !vel && a == name));
                ui::Node& dot = L.box().size(18, 18).hit(std::string("accent:") + name);
                Color cc = dotAuto ? kAccent : c;
                dot.onPaint([&R, cc, sel, dotAuto](const Rect& f) {
                    if (dotAuto) R.rectGradient(f, f.w / 2, Color::rgb(255, 92, 138), Color::rgb(52, 168, 255));
                    else R.rectGradient(f, f.w / 2, lighter(cc), cc);
                    R.rectBorder(f, f.w / 2, Color::black(0), 0.5f, Color::black(0.3f));
                    if (sel) R.rect(Rect{f.cx() - 3, f.cy() - 3, 6, 6}, 3, Color::white());
                });
                n.add(dot);
            }
        };
        g.rows.push_back(acc);
    }
    p.groups.push_back(g);
    p.groups.push_back(glassGroup());
    Group s;
    s.rows.push_back(gsToggle(tr("Always show scroll bars"), IFACE, "overlay-scrolling", true));
    s.rows.push_back(toggle(tr("Show Desktop Widgets"), settings().flag("desktop.widgets"), [this](bool v) {
        settings().set("desktop.widgets", v ? 1.f : 0.f);
        saveSettings();
    }, tr("Liquid Glass clock, calendar, and battery cards on the desktop")));
    s.rows.push_back(toggle(tr("Play user interface sound effects"), settings().flag("sound.effects"), [this](bool v) {
        settings().set("sound.effects", v ? 1.f : 0.f);
        saveSettings();
    }, tr("Subtle chimes for charging and notifications")));
    s.rows.push_back(value(tr("Icon theme"), S::gsString(IFACE, "icon-theme", "—")));
    p.groups.push_back(s);
    Group adv;
    adv.rows.push_back(withIcon(link(tr("Advanced"), [this] {
        push(N_("Advanced"), [this] { return advancedAppearance(); });
    },
                                     tr("Fonts")), "textformat.size", cGray));
    p.groups.push_back(adv);
    return p;
}

// ---- Appearance > Advanced: fonts for each kind of writing, for Velocity OS and the other apps
static const char* fontDefault(int which) {
    static const char* d[4] = {"Inter", "Google Sans", "Noto Sans CJK", "JetBrains Mono"};
    return d[which];
}

void SystemSettings::setFonts(const sphere::fonts::Prefs& p) {
    namespace F = sphere::fonts;
    F::save(settings(), p);
    if (F::useHere(p)) ts().reloadFonts();   // this window at once
    F::apply(p);                             // fontconfig, GTK, Qt
    saveSettings();                          // the shell and the other apps
    redraw();
}

Page SystemSettings::advancedAppearance() {
    namespace F = sphere::fonts;
    Page p;
    F::Prefs fp = F::load(settings());
    Group g{tr("Fonts"), tr("Velocity OS apps change at once. Other apps use the fonts the next time they open.")};
    auto shownName = [](const std::string& chosen, int which) {
        return chosen.empty() ? trf("Default (%1)", fontDefault(which)) : chosen;
    };
    const char* labels[4] = {N_("International"), N_("Thai"), N_("Chinese, Japanese, Korean"), N_("Monospaced")};
    const char* details[4] = {N_("Latin, Greek, Cyrillic and most other writing"), N_("Thai text"),
                              N_("Han characters, kana and Hangul"), N_("Code, Terminal")};
    const std::string* vals[4] = {&fp.ui, &fp.thai, &fp.cjk, &fp.mono};
    const char* icons[4] = {"globe", "textformat.size", "globe.asia.australia.fill", "terminal.fill"};
    for (int k = 0; k < 4; k++) {
        const char* title = labels[k];
        Row r = link(tr(labels[k]), [this, k, title] { push(title, [this, k] { return fontList(k); }); },
                     shownName(*vals[k], k));
        r.detail = tr(details[k]);
        g.rows.push_back(withIcon(r, icons[k], k == 3 ? cGray : cBlue));
    }
    // a line in each, as Velocity OS draws it now
    Row sample;
    sample.kind = Kind::Custom;
    sample.height = 92;
    sample.custom = [this](ui::Node& n) {
        auto& L = layout();
        n.column().justify(YGJustifyCenter).pad(14, 8).gap(4);
        n.add(L.label("The quick brown fox jumps over the lazy dog", Regular, 15, kInk));
        n.add(L.label("สวัสดีครับ ภาษาไทยอ่านง่าย · 你好，世界 · こんにちは · 안녕하세요", Regular, 15, kInk));
        n.add(L.label("int main() { return 0; }  // 0O 1lI", Mono, 13, kInk2));
    };
    g.rows.push_back(sample);
    p.groups.push_back(g);

    Group o{tr("Other Apps"), tr("GTK 3 and 4, Qt, browsers and other apps that ask fontconfig.")};
    o.rows.push_back(toggle(tr("Use these fonts in other apps"), fp.others, [this](bool v) {
        auto q = sphere::fonts::load(settings());
        q.others = v;
        setFonts(q);
    }));
    std::vector<std::string> sizes;
    for (int s = 8; s <= 16; s++) sizes.push_back(std::to_string(s));
    Row size = popup(tr("Text size in other apps"), sizes, std::clamp(fp.size - 8, 0, 8), [this](int i) {
        auto q = sphere::fonts::load(settings());
        q.size = 8 + i;
        setFonts(q);
    });
    size.enabled = fp.others;
    o.rows.push_back(size);
    o.rows.push_back(gsEnum(tr("Font smoothing"), IFACE, "font-antialiasing",
                            {{"grayscale", tr("Standard")}, {"rgba", tr("Subpixel (LCD)")}, {"none", tr("Off")}}));
    o.rows.push_back(gsEnum(tr("Font hinting"), IFACE, "font-hinting",
                            {{"none", tr("None")}, {"slight", tr("Slight")}, {"medium", tr("Medium")},
                             {"full", tr("Full")}}));
    p.groups.push_back(o);

    Group r;
    r.rows.push_back(button(tr("Back to the standard fonts"), tr("Reset"), [this] {
        sphere::fonts::Prefs q;
        setFonts(q);
    }));
    p.groups.push_back(r);
    return p;
}

// one kind of writing's font: the default, then every installed family that can write it
Page SystemSettings::fontList(int which) {
    namespace F = sphere::fonts;
    Page p;
    F::Prefs fp = F::load(settings());
    std::string* cur = which == 0 ? &fp.ui : which == 1 ? &fp.thai : which == 2 ? &fp.cjk : &fp.mono;
    std::vector<std::string> fams;
    if (which == 1) fams = F::families("th");
    else if (which == 2) {   // any of Chinese, Japanese, Korean
        for (const char* l : {"zh-cn", "ja", "ko"})
            for (auto& f : F::families(l))
                if (std::find(fams.begin(), fams.end(), f) == fams.end()) fams.push_back(f);
        std::sort(fams.begin(), fams.end(), [](const std::string& a, const std::string& b) {
            return strcasecmp(a.c_str(), b.c_str()) < 0;
        });
    } else {
        fams = F::families(which == 0 ? "en" : "", which == 3);
    }
    const char* heads[4] = {N_("International"), N_("Thai"), N_("Chinese, Japanese, Korean"), N_("Monospaced")};
    Group g{tr(heads[which]), trf("%1 fonts on this computer", std::to_string(fams.size()))};
    auto choose = [this, which](const std::string& fam) {
        auto q = sphere::fonts::load(settings());
        (which == 0 ? q.ui : which == 1 ? q.thai : which == 2 ? q.cjk : q.mono) = fam;
        setFonts(q);
    };
    g.rows.push_back(check(trf("Default (%1)", fontDefault(which)), cur->empty(), [choose] { choose(""); }));
    for (auto& f : fams) g.rows.push_back(check(f, *cur == f, [choose, f] { choose(f); }));
    p.groups.push_back(g);
    return p;
}

// the menu bar's battery percentage: off, beside the battery (GNOME's key), or in it (menubar.battery)
Row SystemSettings::batteryPercentRow(const std::string& label) {
    bool on = S::gsBool(IFACE, "show-battery-percentage", true);
    int sel = !on ? 0 : settings().str("menubar.battery") == "inside" ? 2 : 1;
    Row r = popup(label, {tr("Off"), tr("Beside the Icon"), tr("Inside the Icon")}, sel, [this](int i) {
        settings().setStr("menubar.battery", i == 2 ? "inside" : "");
        saveSettings();   // (the shell reads it again)
        S::gsSetBool(IFACE, "show-battery-percentage", i != 0);
    });
    r.enabled = S::gsHas(IFACE, "show-battery-percentage");
    return r;
}

// ------------------------------------------------------ Control Center
Page SystemSettings::controlCenter() {
    Page p;
    Group lay{tr("Layout"), tr("Choose how modules are arranged in Control Center.")};
    lay.rows.push_back(popup(tr("Style"), {tr("Tahoe (Default)"), tr("Compact"), tr("Media Focus")},
                             std::clamp((int)settings().num("cc.layout"), 0, 2), [this](int i) {
                                 settings().set("cc.layout", (float)i);
                                 saveSettings();
                             }));
    p.groups.push_back(lay);
    Group cc{tr("Control Center Modules"), tr("Show or hide optional modules in Control Center.")};
    auto ccMod = [&](const char* label, const char* key, const char* sym, Color col) {
        std::string k = key;
        return withIcon(toggle(tr(label), settings().flag(key), [this, k](bool v) {
            settings().set(k, v ? 1.f : 0.f);
            saveSettings();
        }), sym, col);
    };
    cc.rows.push_back(ccMod(N_("Now Playing"), "cc.show.media", "play.fill", cPink));
    cc.rows.push_back(ccMod(N_("Focus & Stage Manager"), "cc.show.focus", "moon.fill", cIndigo));
    cc.rows.push_back(ccMod(N_("Quick Actions"), "cc.show.quick", "square.grid.2x2.fill", cBlue));
    cc.rows.push_back(ccMod(N_("VPN"), "cc.show.vpn", "lock.fill", cGreen));
    p.groups.push_back(cc);
    Group mb{tr("Menu Bar")};
    mb.rows.push_back(withIcon(batteryPercentRow(tr("Battery percentage")), "battery.100percent", cGreen));
    mb.rows.push_back(withIcon(toggle(tr("Spotlight"), settings().flag("menubar.spotlight"), [this](bool v) {
        settings().set("menubar.spotlight", v ? 1 : 0);
        saveSettings();
    }), "magnifyingglass", cGray));
    p.groups.push_back(mb);
    Group clk{tr("Clock")};
    clk.rows.push_back(gsEnum(tr("Time format"), IFACE, "clock-format",
                              {{"24h", tr("24-Hour")}, {"12h", tr("12-Hour")}}));
    clk.rows.push_back(gsToggle(tr("Show the day of the week"), IFACE, "clock-show-weekday"));
    clk.rows.push_back(gsToggle(tr("Show the date"), IFACE, "clock-show-date"));
    clk.rows.push_back(gsToggle(tr("Display the time with seconds"), IFACE, "clock-show-seconds"));
    p.groups.push_back(clk);
    return p;
}

// ------------------------------------------------------ Desktop & Dock
Page SystemSettings::dock() {
    Page p;
    Group g{tr("Dock")};
    float sz = settings().num("dock.size");
    if (sz <= 0) sz = 56;
    g.rows.push_back(slider(tr("Size"), (sz - 32) / 40, [this](float v) {
        settings().set("dock.size", std::round(32 + v * 40));
        saveSettings();
    }, "dock.rectangle", "dock.rectangle"));
    g.rows.push_back(toggle(tr("Magnification"), settings().flag("dock.magnify"), [this](bool v) {
        settings().set("dock.magnify", v ? 1 : 0);
        saveSettings();
    }, tr("Enlarge icons under the pointer")));
    float mg = settings().num("dock.magnify.size");
    if (mg <= 0) mg = 1.6f;
    g.rows.push_back(slider(tr("Magnification size"), (mg - 1.2f) / 1.0f, [this](float v) {
        settings().set("dock.magnify.size", 1.2f + v * 1.0f);
        saveSettings();
    }, "minus", "plus"));
    g.rows.push_back(toggle(tr("Show indicators for open applications"), settings().flag("dock.indicators"),
                            [this](bool v) {
        settings().set("dock.indicators", v ? 1 : 0);
        saveSettings();
    }));
    int hideMode = (int)std::round(settings().num("dock.hide"));
    if (hideMode == 0 && settings().flag("dock.autohide")) hideMode = 2;
    int hideSel = hideMode == 1 ? 0 : hideMode == 2 ? 1 : 2;
    g.rows.push_back(withDetail(popup(tr("Hide the Dock"),
                                      {tr("When a window touches it"), tr("Automatically"), tr("Never")},
                                      hideSel, [this](int idx) {
        int m = idx == 0 ? 1 : idx == 1 ? 2 : 0;
        settings().set("dock.hide", (float)m);
        settings().set("dock.autohide", m == 2 ? 1.f : 0.f);
        saveSettings();
    }), tr("Reveal it by moving the pointer to the bottom edge")));
    g.rows.push_back(toggle(tr("Animate opening applications"), settings().flag("dock.animate"), [this](bool v) {
        settings().set("dock.animate", v ? 1 : 0);
        saveSettings();
    }, tr("Bounce the icon while an app starts")));
    g.rows.push_back(toggle(tr("Minimize windows into application icon"), settings().flag("dock.minimizeToApp"),
                            [this](bool v) {
        settings().set("dock.minimizeToApp", v ? 1 : 0);
        saveSettings();
    }, tr("Off: each minimized window gets its own tile next to the Trash")));
    p.groups.push_back(g);
    Group w{tr("Windows")};
    w.rows.push_back(gsEnum(tr("Double-click a window's title bar to"), WM, "action-double-click-titlebar",
                            {{"toggle-maximize", tr("Zoom")}, {"minimize", tr("Minimize")},
                             {"none", tr("Do Nothing")}}));
    w.rows.push_back(gsToggle(tr("Drag windows to screen edges to tile"), "org.gnome.mutter", "edge-tiling"));
    Row ff = toggle(tr("Focus follows the pointer"), S::gsString(WM, "focus-mode", "click") != "click",
                    [](bool v) { S::gsSetString(WM, "focus-mode", v ? "sloppy" : "click"); });
    ff.enabled = S::gsHas(WM, "focus-mode");
    w.rows.push_back(ff);
    w.rows.push_back(gsToggle(tr("Hot corner shows all windows"), IFACE, "enable-hot-corners"));
    p.groups.push_back(w);
    Group hc{tr("Hot Corners"), tr("Move the pointer to a screen corner to trigger an action.")};
    static const std::vector<std::string> hcIds = {"none", "mission-control", "launchpad", "lineup", "desktop", "lock"};
    static const std::vector<std::string> hcNames = {"Off", "Mission Control", "Launchpad", "Lineup (Stage Manager)", "Show Desktop", "Lock Screen"};
    auto hcRow = [&](const char* label, const char* key) {
        std::string cur = settings().str(key);
        int sel = 0;
        for (size_t i = 0; i < hcIds.size(); i++) if (hcIds[i] == cur) sel = (int)i;
        std::string k = key;
        return popup(tr(label), hcNames, sel, [this, k](int i) {
            settings().setStr(k, hcIds[i]);
            saveSettings();
        });
    };
    hc.rows.push_back(hcRow("Top-Left", "hc.tl"));
    hc.rows.push_back(hcRow("Top-Right", "hc.tr"));
    hc.rows.push_back(hcRow("Bottom-Left", "hc.bl"));
    hc.rows.push_back(hcRow("Bottom-Right", "hc.br"));
    p.groups.push_back(hc);
    return p;
}

} // namespace settings
