// System Settings: Displays (arrangement, graphics) and Wallpaper
#include "settings.h"

namespace settings {

// ----------------------------------------------------------- Displays
void SystemSettings::changeDisplay(const S::DisplayChange& c) {
    std::string err;
    if (!S::applyDisplay(c, true, &err)) {   // ask Mutter first; nothing changes yet
        alert(tr("This display setting isn't supported"), err);
        return;
    }
    if (!S::applyDisplay(c, false, &err)) alert(tr("Couldn't change the display"), err);
    else if (S::displaysApplyAtLogin())
        alert(tr("Log out to use the new setting"),
              tr("Velocity OS sets up displays when you log in. The change is saved and "
                                                       "takes effect the next time you log in."));
    redraw();
}

Row SystemSettings::arrangement(bool forWallpaper) {
    Row row;
    row.kind = Kind::Custom;
    row.height = forWallpaper ? 150 : 190;
    float bh = row.height - 20;
    row.custom = [this, forWallpaper, bh](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.pad(12, 10);
        ui::Node& box = L.box().grow().h(bh).hit(forWallpaper ? "arrw" : "arr");
        box.onPaint([this, &R, forWallpaper](const Rect& f) {
            struct Scr { const S::Monitor* m; float x, y, w, h; };
            std::vector<Scr> scr;
            for (auto& m : S::monitors())
                if (m.active)
                    scr.push_back({&m, (float)m.x, (float)m.y, (float)S::layoutWidth(m), (float)S::layoutHeight(m)});
            if (scr.empty() || f.w < 40 || f.h < 30) return;
            // the whole desktop, fitted into the box (kept still while a screen is dragged)
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (auto& s : scr)
                x0 = std::min(x0, s.x), y0 = std::min(y0, s.y), x1 = std::max(x1, s.x + s.w),
                y1 = std::max(y1, s.y + s.h);
            if (drag_ != "arr") {
                arrK_ = std::min({(f.w - 24) / std::max(1.f, x1 - x0), (f.h - 16) / std::max(1.f, y1 - y0), 0.16f});
                arrOX_ = f.x + (f.w - (x1 - x0) * arrK_) / 2 - x0 * arrK_;
                arrOY_ = f.y + (f.h - (y1 - y0) * arrK_) / 2 - y0 * arrK_;
            }
            WallFit fit = wallpaperFit(settings());
            bool span = fit == WallFit::Span;
            Rect all{x0 * arrK_ + arrOX_, y0 * arrK_ + arrOY_, (x1 - x0) * arrK_, (y1 - y0) * arrK_};
            auto picture = [&](const std::string& path, const Rect& area, const Rect& clip) {
                gfx::Texture t = path.empty() ? gfx::Texture{}
                    : R.loadImageAsync(path, (int)(area.w * 2), (int)(area.h * 2));
                R.pushClip(clip);
                if (t.id) {
                    float k = std::max(area.w / t.w, area.h / t.h);
                    R.image({area.cx() - t.w * k / 2, area.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 0);
                } else {
                    R.rectGradient(area, 0, Color::rgb(255, 160, 90), Color::rgb(120, 40, 90));
                }
                R.popClip();
            };
            arrShown_.clear();
            // the dragged screen last, on top
            std::stable_sort(scr.begin(), scr.end(), [this](const Scr& a, const Scr& b) {
                return (a.m->connector == arrDrag_ && drag_ == "arr") < (b.m->connector == arrDrag_ && drag_ == "arr");
            });
            for (auto& s : scr) {
                bool dragged = drag_ == "arr" && s.m->connector == arrDrag_;
                float sx = dragged ? arrX_ : s.x, sy = dragged ? arrY_ : s.y;
                Rect r{std::round(sx * arrK_ + arrOX_), std::round(sy * arrK_ + arrOY_), std::round(s.w * arrK_),
                       std::round(s.h * arrK_)};
                arrShown_.push_back({s.m->connector, r});
                Rect in = r.inset(1.5f);
                std::string path = resolveWallpaper(settings(), span ? "" : s.m->connector).path;
                picture(path, span && !dragged ? Rect{all.x + 1.5f, all.y + 1.5f, all.w - 3, all.h - 3} : in, in);
                if (s.m->primary && scr.size() > 1) {   // the menu bar: the main display
                    R.rect({in.x, in.y, in.w, std::max(3.f, in.h * 0.06f)}, 0, Color::white(0.92f));
                }
                std::string name = s.m->builtin ? tr("Built-in Display") : s.m->product;
                name = ts().ellipsize(Semibold, 11, name, in.w - 10);
                Rect lb{in.x, in.cy() - 9, in.w, 18};
                ts().drawIn(R, Semibold, 11, lb.offset(0, 0.8f), name, Color::black(0.55f), 1);
                ts().drawIn(R, Semibold, 11, lb, name, Color::white(0.97f), 1);
                bool sel = forWallpaper ? wallScreen_.empty() || wallScreen_ == s.m->connector : dragged;
                if (sel) R.rectBorder(r.inset(-1), 4, Color::black(0), 2.5f, kAccent);
                else R.rectBorder(r, 3, Color::black(0), 1, Color::black(0.45f));
            }
        });
        n.add(box);
    };
    return row;
}

// A screen let go in the arrangement: it lands against the nearest edge of another screen (aligned with
// its edges or centre when close), never on top of one, and the layout is applied.
void SystemSettings::dropScreen() {
    std::string con = arrDrag_;
    arrDrag_.clear();
    if (!arrMoved_ || con.empty()) { redraw(); return; }
    struct R4 { std::string con; float x, y, w, h; };
    std::vector<R4> others;
    R4 me{};
    bool found = false;
    for (auto& m : S::monitors()) {
        if (!m.active) continue;
        R4 r{m.connector, (float)m.x, (float)m.y, (float)S::layoutWidth(m), (float)S::layoutHeight(m)};
        if (m.connector == con) { me = r; found = true; }
        else others.push_back(r);
    }
    if (!found || others.empty()) { redraw(); return; }
    float px = arrX_, py = arrY_, w = me.w, h = me.h;
    float snap = 10 / arrK_;   // 10 px on the screen
    auto overlaps = [&](float x, float y) {
        for (auto& o : others)
            if (x < o.x + o.w - 0.5f && x + w > o.x + 0.5f && y < o.y + o.h - 0.5f && y + h > o.y + 0.5f) return true;
        return false;
    };
    // along an edge: keep some of it shared, and snap to the other screen's edges / centre
    auto along = [&](float v, float len, float o, float olen) {
        float minShare = std::min(len, olen) / 8;
        v = std::clamp(v, o - len + minShare, o + olen - minShare);
        for (float t : {o, o + olen - len, o + (olen - len) / 2})
            if (std::fabs(v - t) < snap) return t;
        return v;
    };
    float bx = me.x, by = me.y, best = 1e30f;
    for (auto& o : others) {
        float cand[4][2] = {{o.x + o.w, along(py, h, o.y, o.h)}, {o.x - w, along(py, h, o.y, o.h)},
                            {along(px, w, o.x, o.w), o.y + o.h}, {along(px, w, o.x, o.w), o.y - h}};
        for (auto& c : cand) {
            if (overlaps(c[0], c[1])) continue;
            float d = (c[0] - px) * (c[0] - px) + (c[1] - py) * (c[1] - py);
            if (d < best) best = d, bx = c[0], by = c[1];
        }
    }
    int nx = (int)std::lround(bx), ny = (int)std::lround(by);
    fprintf(stderr, "[settings] display %s dropped at %.0f,%.0f: placed at %d,%d (was %.0f,%.0f)\n", con.c_str(), px,
            py, nx, ny, me.x, me.y);
    if (nx == (int)me.x && ny == (int)me.y) { redraw(); return; }
    std::vector<S::DisplayPos> pos;
    for (auto& o : others) pos.push_back({o.con, (int)o.x, (int)o.y});
    pos.push_back({con, nx, ny});
    std::string err;
    if (!S::arrangeDisplays(pos, &err)) alert(tr("Couldn't arrange the displays"), err);
    else if (S::displaysApplyAtLogin())
        alert(tr("Log out to use the new setting"),
              tr("Velocity OS sets up displays when you log in. The change is saved and "
                                                       "takes effect the next time you log in."));
    redraw();
}

Page SystemSettings::displays() {
    Page p;
    bool brightnessShown = false, canSet = S::canConfigureDisplays();
    int active = 0;
    for (auto& mo : S::monitors()) active += mo.active;
    if (active > 1) {
        Group a{tr("Arrangement"), canSet
                ? tr("Drag the displays to arrange them. The white bar marks the main display.")
                                          : tr("Where the displays are.")};
        a.rows.push_back(arrangement(false));
        p.groups.push_back(a);
    }
    for (auto& mo : S::monitors()) {
        if (!mo.active) continue;
        Group g;
        if (active > 1) g.title = mo.builtin ? tr("Built-in Display") : mo.product;
        std::string con = mo.connector;
        g.rows.push_back(withIcon(withDetail(value(mo.builtin ? tr("Built-in Display") : mo.product, mo.connector),
                                             mo.primary && active > 1 ? trf("%1 · Main display", mo.vendor)
                                                 : mo.vendor), "display", cBlue));
        if (mo.builtin && S::hasBacklight() && !brightnessShown) {
            brightnessShown = true;
            g.rows.push_back(slider(tr("Brightness"), S::brightness(), [](float v) { S::setBrightness(v); }, "sun.min",
                                    "sun.max.fill"));
            // (GNOME's settings daemon; not in the Velocity OS session)
            if (!S::displaysApplyAtLogin() && !S::displaysLive())
                g.rows.push_back(gsToggle(tr("Automatically adjust brightness"), POWER, "ambient-enabled"));
        }
        if (!canSet) {
            char res[64], hz[32], sc[32];
            snprintf(res, sizeof res, "%d × %d", mo.width, mo.height);
            snprintf(hz, sizeof hz, "%.0f Hz", mo.refresh);
            snprintf(sc, sizeof sc, "%.0f%%", mo.scale * 100);
            g.rows.push_back(value(tr("Resolution"), res));
            g.rows.push_back(value(tr("Refresh rate"), hz));
            g.rows.push_back(value(tr("Scale"), sc));
            p.groups.push_back(g);
            continue;
        }
        if (active > 1)
            g.rows.push_back(popup(tr("Use as"), {tr("Main display"), tr("Extended display")}, mo.primary ? 0 : 1,
                                   [this, con](int i) {
                if (i == 0) changeDisplay({con, "", 0, -1, true});
            }));
        // resolutions: unique sizes, largest first
        const S::DisplayMode* cur = nullptr;
        for (auto& m : mo.modes)
            if (m.current) cur = &m;
        std::vector<std::pair<int, int>> sizes;
        std::pair<int, int> prefSize{0, 0};
        for (auto& m : mo.modes) {
            if (m.preferred) prefSize = {m.width, m.height};
            if (std::find(sizes.begin(), sizes.end(), std::pair{m.width, m.height}) == sizes.end())
                sizes.push_back({m.width, m.height});
        }
        std::sort(sizes.begin(), sizes.end(), [](auto a, auto b) { return a.first * a.second > b.first * b.second; });
        std::vector<std::string> resNames;
        int resSel = -1;
        for (size_t i = 0; i < sizes.size(); i++) {
            char b[64];
            snprintf(b, sizeof b, "%d × %d", sizes[i].first, sizes[i].second);
            resNames.push_back(sizes[i] == prefSize ? trf("%1 (Default)", b) : std::string(b));
            if (sizes[i] == std::pair{mo.width, mo.height}) resSel = (int)i;
        }
        auto modes = mo.modes;
        double curRate = mo.refresh;
        bool curVar = cur && cur->variable;
        g.rows.push_back(popup(tr("Resolution"), resNames, resSel, [this, con, sizes, modes, curRate, curVar](int i) {
            // keep the refresh rate (and VRR) as close as the new size allows
            const S::DisplayMode* best = nullptr;
            for (auto& m : modes) {
                if (std::pair{m.width, m.height} != sizes[i]) continue;
                auto cost = [&](const S::DisplayMode& x) {
                    return std::fabs(x.refresh - curRate) + (x.variable != curVar ? 1000 : 0);
                };
                if (!best || cost(m) < cost(*best)) best = &m;
            }
            if (best) changeDisplay({con, best->id});
        }));
        // refresh rates of the current size; "+vrr" modes become "Variable"
        std::vector<std::string> rateNames, rateIds;
        int rateSel = -1;
        for (auto& m : mo.modes) {
            if (m.width != mo.width || m.height != mo.height) continue;
            char hz[32];
            snprintf(hz, sizeof hz, "%.0f Hz", m.refresh);
            std::string b = m.variable ? trf("Variable (up to %1)", hz) : std::string(hz);
            auto it = std::find(rateNames.begin(), rateNames.end(), b);
            if (it == rateNames.end()) {
                rateNames.push_back(b);
                rateIds.push_back(m.id);
                if (m.current) rateSel = (int)rateNames.size() - 1;
            } else if (m.current) {   // several modes round to the same label: keep the current one
                rateSel = (int)(it - rateNames.begin());
                rateIds[rateSel] = m.id;
            }
        }
        if (rateNames.size() > 1)
            g.rows.push_back(popup(tr("Refresh rate"), rateNames, rateSel, [this, con, rateIds](int i) {
                changeDisplay({con, rateIds[i]});
            }));
        else if (!rateNames.empty())
            g.rows.push_back(value(tr("Refresh rate"), rateNames[0]));
        // scales the current mode supports, with the size the desktop then looks like
        if (cur && !cur->scales.empty()) {
            std::vector<std::string> scNames;
            std::vector<double> scales = cur->scales;
            int scSel = -1;
            bool rot = mo.transform % 2 == 1;
            int w = rot ? mo.height : mo.width, h = rot ? mo.width : mo.height;
            for (size_t i = 0; i < scales.size(); i++) {
                char pc[16], sz[48];
                snprintf(pc, sizeof pc, "%.0f%%", scales[i] * 100);
                snprintf(sz, sizeof sz, "%d × %d", (int)std::lround(w / scales[i]), (int)std::lround(h / scales[i]));
                std::string b = trf("%1  ·  looks like %2", pc, sz);
                scNames.push_back(std::fabs(scales[i] - cur->preferredScale) < 0.01 ? trf("%1 (Default)", b) : b);
                if (std::fabs(scales[i] - mo.scale) < 0.01) scSel = (int)i;
            }
            Row sr = popup(tr("Scale"), scNames, scSel, [this, con, scales](int i) {
                changeDisplay({con, "", scales[i]});
            });
            g.rows.push_back(sr);
        }
        g.rows.push_back(popup(tr("Rotation"), {tr("Standard"), "90°", "180°", "270°"}, (int)(mo.transform & 3),
                               [this, con](int i) { changeDisplay({con, "", 0, i}); }));
        p.groups.push_back(g);
    }
    if (!brightnessShown && S::hasBacklight()) {
        Group g;
        g.rows.push_back(slider(tr("Brightness"), S::brightness(), [](float v) { S::setBrightness(v); }, "sun.min",
                                "sun.max.fill"));
        p.groups.insert(p.groups.begin(), g);
    }
    if (canSet)
        for (auto& g : p.groups)
            if (!g.rows.empty() && g.rows[0].icon == "display") {
                g.subtitle = S::displaysApplyAtLogin() ? tr("Changes take effect the next time you log in.")
                             : S::displaysLive()          ? ""
                                                          : tr("You'll be asked to keep a new setting; otherwise it reverts after 20 seconds.");
                break;
            }
    auto applyNight = [] {
        bool on = S::gsBool(COLOR, "night-light-enabled", false);
        bool automatic = S::gsBool(COLOR, "night-light-schedule-automatic", true);
        int temp = std::clamp(S::gsInt(COLOR, "night-light-temperature", 2700), 1700, 4700);
        time_t nowt = time(nullptr);
        struct tm lt{};
        localtime_r(&nowt, &lt);
        bool night = lt.tm_hour >= 19 || lt.tm_hour < 6;
        S::setNightShift((on && (!automatic || night)) ? temp : 6500);
    };
    Group n{tr("Night Shift"), tr("Shifts the colors of the display to the warmer end of the spectrum after dark.")};
    Row nt = toggle(tr("Night Shift"), S::gsBool(COLOR, "night-light-enabled", false),
                    [applyNight](bool v) { S::gsSetBool(COLOR, "night-light-enabled", v); applyNight(); });
    nt.enabled = S::gsHas(COLOR, "night-light-enabled");
    n.rows.push_back(nt);
    Row sch = toggle(tr("Sunset to sunrise"), S::gsBool(COLOR, "night-light-schedule-automatic", true),
                     [applyNight](bool v) { S::gsSetBool(COLOR, "night-light-schedule-automatic", v); applyNight(); },
                     tr("Follows your location's sunset (19:00–06:00)"));
    sch.enabled = S::gsHas(COLOR, "night-light-schedule-automatic");
    n.rows.push_back(sch);
    if (S::gsHas(COLOR, "night-light-temperature")) {
        int t = S::gsInt(COLOR, "night-light-temperature", 2700);   // 1700 K (more warm) .. 4700 K (less warm)
        n.rows.push_back(slider(tr("Color temperature"), 1 - (t - 1700) / 3000.f,
                                [applyNight](float v) {
                                    S::gsSetInt(COLOR, "night-light-temperature", (int)std::lround(4700 - v * 3000));
                                    applyNight();
                                },
                                "sun.min", "sun.max.fill"));
    }
    p.groups.push_back(n);
    graphicsGroup(p);
    return p;
}

// Graphics: what velocity-compositor draws with, and whether the glass is blurred (Full) or flat (Lite).
// Automatic measures what the blur costs on this graphics card and goes Lite when it can't keep up.
void SystemSettings::graphicsGroup(Page& p) {
    S::GraphicsInfo g = S::graphicsInfo();
    if (!g.known) return;   // other compositors, GNOME: their own rendering
    Group gr{tr("Graphics"), tr("Full: blurred glass. Lite: flat panels, for graphics cards that can't keep up.")};
    // "OpenGL ES 3.2 NVIDIA 580.196.07" / "OpenGL ES 3.2 Mesa 25.1.4": the driver
    std::string drv = g.driver;
    if (drv.rfind("OpenGL ES ", 0) == 0) {
        drv = drv.substr(10);
        size_t sp = drv.find(' ');
        if (sp != std::string::npos && isdigit((unsigned char)drv[0])) drv = drv.substr(sp + 1);
    }
    gr.rows.push_back(withIcon(withDetail(value(tr("Graphics card"), ""), g.gpu + (drv.empty() ? "" : "  ·  " + drv)),
                               "cpu", cGray));

    int sel = g.want == "full" ? 1 : g.want == "lite" ? 2 : 0;
    Row eff = popup(tr("Effects"), {tr("Automatic"), tr("Full"), tr("Lite")}, sel, [this](int i) {
        S::setGraphicsMode(i == 1 ? "full" : i == 2 ? "lite" : "auto");
        graphicsAt_ = now() + 0.3f;
    });
    eff.detail = sel == 0 ? tr("Full, unless this graphics card is too slow for it")
                 : sel == 1 ? tr("Blur always, whatever it costs")
                            : tr("No blur: flat panels");
    gr.rows.push_back(eff);

    std::string nowV, nowD;
    if (g.mode == "full") {
        nowV = tr("Full");
        if (g.blurMs > 0) {
            char ms[16], bud[16];
            snprintf(ms, sizeof ms, "%.1f", g.blurMs);
            snprintf(bud, sizeof bud, "%.0f", g.budgetMs);
            nowD = trf("Blur takes %1 ms a frame (up to %2 ms is smooth)", ms, bud);
        }
    } else {
        nowV = tr("Lite");
        if (g.why.find("too slow for blur before") != std::string::npos)
            nowD = tr("This graphics card was measured too slow for blur");
        else if (g.why.find("took") != std::string::npos) nowD = tr("The blur was too slow on this graphics card");
        else if (g.why == "chosen in System Settings" || g.why == "VELOCITY_GRAPHICS=lite") nowD = tr("Chosen above");
        else if (g.why.find("software rendering") != std::string::npos)
            nowD = tr("No graphics acceleration (software rendering)");
        else if (g.why.find("not GLES2") != std::string::npos || g.why.find("this renderer") != std::string::npos)
            nowD = tr("The renderer has no blur: choose OpenGL ES below");
        else nowD = g.why;
    }
    gr.rows.push_back(withDetail(value(tr("Now"), nowV), nowD));
    if (g.mode == "lite" && g.want == "auto" &&
        (g.why.find("too slow") != std::string::npos || g.why.find("took") != std::string::npos))
        gr.rows.push_back(button(tr("Measure the graphics card again"), tr("Measure Again"), [this] {
            S::measureGraphicsAgain();
            graphicsAt_ = now() + 0.3f;
        }));

    // the renderer: at the next login (wlroots picks it once)
    std::string want = S::sessionConf("WLR_RENDERER");
    const std::vector<std::string> keys{"", "gles2", "vulkan", "pixman"};
    int rs = 0;
    for (size_t i = 0; i < keys.size(); i++)
        if (keys[i] == want) rs = (int)i;
    auto name = [](const std::string& k) {
        return k == "gles2" ? std::string("OpenGL ES") : k == "vulkan" ? std::string("Vulkan") : k == "pixman"
            ? tr("Software") : tr("Automatic");
    };
    Row rr = popup(tr("Renderer"), {tr("Automatic"), "OpenGL ES", "Vulkan", tr("Software")}, rs, [this, keys](int i) {
        S::setSessionConf("WLR_RENDERER", keys[i]);
        redraw();
    });
    std::string cur = name(g.renderer);
    rr.detail = want == g.renderer || (want.empty() && !g.renderer.empty())
                    ? trf("Now %1. Blur needs OpenGL ES.", cur)
                    : trf("Now %1; takes effect the next time you log in.", cur);
    gr.rows.push_back(rr);
    p.groups.push_back(gr);
}

// ----------------------------------------------------------- Wallpaper
Page SystemSettings::wallpaper() {
    Page p;
    std::string own = settings().str("wallpaper");
    bool procedural = own == "procedural";
    // what the desktop shows: Velocity OS's own setting, GNOME's when someone set it, else the default picture
    std::string shown = procedural ? "" : !own.empty() ? own : resolveWallpaper(settings()).path;
    // several screens: each can have its own picture (not when one picture spans them all)
    WallFit fit = wallpaperFit(settings());
    std::vector<const S::Monitor*> screens;
    for (auto& m : S::monitors())
        if (m.active) screens.push_back(&m);
    const S::Monitor* forScreen = nullptr;
    for (auto* m : screens)
        if (m->connector == wallScreen_) forScreen = m;
    if (screens.size() < 2 || fit == WallFit::Span) forScreen = nullptr;
    if (!forScreen) wallScreen_.clear();
    std::string mine = forScreen ? settings().str(wallpaperKey(wallScreen_)) : "";
    if (forScreen && !mine.empty()) {
        procedural = mine == "procedural";
        shown = procedural ? "" : mine;
    }
    if (screens.size() > 1 && fit != WallFit::Span) {
        Group d{tr("Displays"),
                tr("Click a display to give it a wallpaper of its own, or the space around them for all displays.")};
        d.rows.push_back(arrangement(true));
        std::vector<std::string> names{tr("All Displays")};
        int sel = 0;
        for (size_t i = 0; i < screens.size(); i++) {
            names.push_back(screens[i]->builtin ? tr("Built-in Display") : screens[i]->product);
            if (screens[i] == forScreen) sel = (int)i + 1;
        }
        std::vector<std::string> cons;
        for (auto* m : screens) cons.push_back(m->connector);
        d.rows.push_back(popup(tr("Wallpaper for"), names, sel, [this, cons](int i) {
            wallScreen_ = i == 0 ? "" : cons[i - 1];
            redraw();
        }));
        p.groups.push_back(d);
    }
    {   // a picture chosen from anywhere is offered first
        auto& ws = wallpapers();
        if (!shown.empty() && S::isPicture(shown) && std::find(ws.begin(), ws.end(), shown) == ws.end())
            ws.insert(ws.begin(), shown);
    }
    Group g;
    Row hero;
    hero.kind = Kind::Custom;
    hero.height = 112;
    hero.custom = [this, shown](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().align(YGAlignCenter).pad(12, 12).gap(14);
        ui::Node& th = L.box().size(136, 86);
        th.onPaint([this, &R, shown](const Rect& f) {
            gfx::Texture t = shown.empty() ? gfx::Texture{} : R.loadImageAsync(shown, 272, 172);
            if (t.id) R.image(f, t.id, 8);
            else {
                R.rectGradient(f, 8, Color::rgb(255, 160, 90), Color::rgb(120, 40, 90));
                symbol(f.inset(30, 24), "logo.velocity", Color::white(0.9f), 0);
            }
            R.rectBorder(f, 8, Color::black(0), 0.5f, fg(0.15f));
        });
        n.add(th);
        ui::Node& col = L.box().column().grow().shrink(1).gap(4);
        std::string name = shown.empty() ? "Golden Hour" : shown.substr(shown.rfind('/') + 1);
        col.add(L.label(name, Semibold, 13, kInk));
        col.add(L.label(shown.empty() ? tr("Velocity OS built-in scene") : shown.substr(0, shown.rfind('/')), Regular,
                        11, kInk2));
        n.add(col);
    };
    g.rows.push_back(hero);
    {   // Velocity OS's own setting; GNOME's picture-options follows, so a GNOME session agrees
        std::vector<std::string> fits =
            {tr("Fill Screen"), tr("Fit to Screen"), tr("Stretch to Fill Screen"), tr("Center"), tr("Tile")};
        if (screens.size() > 1 || fit == WallFit::Span) fits.push_back(tr("Span Displays"));
        g.rows.push_back(popup(tr("Fit"), fits, (int)fit, [this](int i) {
            static const char* gnome[] = {"zoom", "scaled", "stretched", "centered", "wallpaper", "spanned"};
            settings().setStr("wallpaper-fit", wallFitName((WallFit)i));
            saveSettings();
            if (S::gsHas(BG, "picture-options")) S::gsSetString(BG, "picture-options", gnome[i]);
            redraw();
        }));
    }
    g.rows.push_back(toggle(tr("Dynamic atmosphere"), settings().flag("wallpaper.dynamic"), [this](bool v) {
        settings().set("wallpaper.dynamic", v ? 1.f : 0.f);
        saveSettings();
    }, tr("Shifts wallpaper lighting from dawn to night")));
    g.rows.push_back(button(tr("Use a picture of your own"), tr("Choose…"), [this] { chooseWallpaper(); }));
    if (forScreen && !mine.empty())
        g.rows.push_back(button(tr("This display has its own wallpaper"), tr("Use the Same as All Displays"), [this] {
            settings().setStr(wallpaperKey(wallScreen_), "");
            saveSettings();
        }));
    else if (!own.empty() && !forScreen)
        g.rows.push_back(button(tr("Velocity OS shows its own wallpaper"), tr("Use Desktop Wallpaper"), [this] {
            settings().setStr("wallpaper", "");
            saveSettings();
        }));
    p.groups.push_back(g);
    Group pics{tr("Pictures")};
    Row grid;
    grid.kind = Kind::Custom;
    size_t n = wallpapers().size() + (procedural ? 1 : 0);   // (the old built-in scene: only while it is chosen)
    grid.height = (float)((n + 3) / 4) * 76.f + 20;
    std::string sel = procedural ? "" : shown;
    grid.custom = [this, sel, procedural](ui::Node& nd) {
        auto& L = layout();
        auto& R = r();
        nd.row().wrap().pad(12, 10).gap(12, 10).alignContent(YGAlignFlexStart).align(YGAlignFlexStart);
        const auto& ws = wallpapers();
        for (size_t i = 0; i < ws.size() + (procedural ? 1 : 0); i++) {
            bool builtin = i == ws.size();
            std::string path = builtin ? "" : ws[i];
            bool on = builtin ? procedural : path == sel;
            std::string hid = "wall:" + std::to_string(i);
            bool hot = hover() == hid;
            ui::Node& th = L.box().size(108, 66).hit(hid);
            th.onPaint([this, &R, path, on, hot, builtin](const Rect& f) {
                if (builtin) {
                    R.rectGradient(f, 7, Color::rgb(255, 160, 90), Color::rgb(120, 40, 90));
                    symbol(f.inset(36, 22), "logo.velocity", Color::white(0.9f), 0);
                } else {
                    gfx::Texture t = R.loadImageAsync(path, 216, 132);
                    if (t.id) R.image(f, t.id, 7);
                    else R.rect(f, 7, Color::rgb(60, 60, 64));
                }
                if (on) R.rectBorder(f.inset(-3), 9, Color::black(0), 2.5f, kAccent);
                else if (hot) R.rectBorder(f.inset(-2), 8, Color::black(0), 1.5f, fg(0.35f));
            });
            nd.add(th);
        }
    };
    pics.rows.push_back(grid);
    p.groups.push_back(pics);
    return p;
}

void SystemSettings::useWallpaper(const std::string& path) {
    if (!wallScreen_.empty()) {   // one screen's own picture
        settings().setStr(wallpaperKey(wallScreen_), path);
    } else {
        // the desktop setting (GNOME's, which the shell follows); Velocity OS's own override is cleared so it
        // shows, and so are the screens' own pictures: every screen shows this one
        S::setWallpaper(path);
        settings().setStr("wallpaper", "");
        for (auto& m : S::monitors()) settings().setStr(wallpaperKey(m.connector), "");
    }
    saveSettings();
    if (settings().str("accent") == "auto") {
        Color wc = wallpaperAccent(resolveWallpaper(settings()).path);
        S::gsSetString("org.gnome.desktop.interface", "accent-color", nearestGnomeAccent(wc));
        applyGlass(settings());
    }
    auto& ws = wallpapers();
    if (std::find(ws.begin(), ws.end(), path) == ws.end()) ws.insert(ws.begin(), path);
    refreshArea();
    redraw();
}

void SystemSettings::chooseWallpaper() {
    std::string pics = sysinfo::homeDir() + "/Pictures";
    auto take = [this](std::vector<std::string> paths) {
        if (paths.empty()) return;   // cancelled
        if (!S::isPicture(paths[0])) {
            alert(tr("This file isn't a picture"), tr("Choose a JPEG, PNG, WebP, HEIC or similar image."));
            return;
        }
        useWallpaper(paths[0]);
    };
    if (openFile(tr("Choose a Wallpaper"), {"image/*"}, pics,
                 "Pictures | *.jpg *.jpeg *.png *.webp *.bmp *.gif *.tif *.tiff *.avif *.heic *.JPG *.JPEG *.PNG",
                 take))
        return;
    alert(tr("No file chooser"),
          tr("Install xdg-desktop-portal-gtk (or zenity), or put pictures in ~/Pictures/Wallpapers."));
}

bool SystemSettings::openFile(const std::string& title, const std::vector<std::string>& mimes,
                              const std::string& folder,
                              const std::string& filter, std::function<void(std::vector<std::string>)> take) {
    if (S::pickFiles(title, mimes, folder, false, take)) return true;
    // no desktop portal: zenity, without blocking the window
    if (system("command -v zenity >/dev/null 2>&1") != 0) return false;
    auto q = [](std::string s) {   // single-quoted for sh
        std::string o = "'";
        for (char c : s) o += c == '\'' ? std::string("'\\''") : std::string(1, c);
        return o + "'";
    };
    std::string out = "/tmp/velocity-settings-pick-" + std::to_string(getpid());
    std::string cmd = "zenity --file-selection --title=" + q(title) +
        (filter.empty() ? "" : " --file-filter=" + q(filter)) +
                      " --filename=" + q(folder + "/") + " > '" + out + ".part' 2>/dev/null; mv '" + out + ".part' '" +
                          out + "'";
    if (pid_t pid = fork(); pid == 0) {   // double fork: no zombie left behind
        setsid();
        if (fork() == 0) execl("/bin/sh", "sh", "-c", cmd.c_str(), (char*)nullptr);
        _exit(0);
    } else if (pid > 0) waitpid(pid, nullptr, 0);
    pickResult_ = out;
    pickTake_ = take;
    return true;
}

} // namespace settings
