// System Settings: drawing (the rows, the window, pop-up menus, sheets)
#include "settings.h"

namespace settings {

// ============================================================== drawing
void SystemSettings::tile(const Rect& f, float rad, Color c, const std::string& sym, float margin) {
    auto& R = r();
    R.rectGradient(f, rad, lighter(c), c);
    R.rectBorder(f, rad, Color::black(0), 0.5f, fg(0.12f));
    symbol(f.inset(f.w * margin), sym, Color::white(), 0);
}

void SystemSettings::smallSwitch(const Rect& f, bool on, bool enabled) {
    // small switch: 36 x 16 track, 20 x 12 white pill knob with elastic spring animation
    struct Sw { bool last; double t0; float from; };
    static std::map<long long, Sw> anims;
    if (anims.size() > 64) anims.clear();
    long long key = ((long long)std::lround(f.x) << 20) ^ (long long)std::lround(f.y);
    double nowT = motion::now();
    auto it = anims.find(key);
    if (it == anims.end()) it = anims.emplace(key, Sw{on, -10.0, on ? 1.f : 0.f}).first;
    else if (it->second.last != on) { it->second.from = it->second.last ? 1.f : 0.f; it->second.last = on; it->second.t0 = nowT; }
    float target = on ? 1.f : 0.f, dt = (float)(nowT - it->second.t0), kv = target, stretch = 0.f;
    if (!motion::reduceMotion() && dt >= 0.f && dt < 0.36f * motion::slow()) {
        float sp = motion::spring(dt / motion::slow(), 0.32f, 0.74f);
        kv = it->second.from + (target - it->second.from) * sp;
        stretch = std::sin(std::clamp(dt / (0.20f * motion::slow()), 0.f, 1.f) * 3.14159f) * 3.5f;
        animate();
    }
    auto& R = r();
    const float TW = 36, TH = 16;
    Rect t{f.right() - TW, f.cy() - TH / 2, TW, TH};
    float bl = std::clamp(kv, 0.f, 1.f);
    Color offC = fg(0.18f);
    Color c{offC.r + (kAccent.r - offC.r) * bl, offC.g + (kAccent.g - offC.g) * bl,
            offC.b + (kAccent.b - offC.b) * bl, offC.a + (kAccent.a - offC.a) * bl};
    if (!enabled) c.a *= 0.5f;
    R.rect(t, TH / 2, c);
    float kw = 20 + stretch;
    float kx = std::clamp(t.x + 2 + (TW - 4 - kw) * kv, t.x + 1, t.right() - kw - 1);
    Rect k{kx, t.y + 2, kw, TH - 4};
    R.rect(k.offset(0, 0.6f), k.h / 2, Color::black(0.16f));
    R.rect(k, k.h / 2, Color::white(enabled ? 1 : 0.7f));
}

void SystemSettings::drawRow(ui::Node& box, const Row& rw, const std::string& id, bool last, float width) {
    auto& L = layout();
    auto& R = r();
    bool hasIcon = !rw.icon.empty() || !rw.image.empty();
    float h = rw.kind == Kind::Custom ? rw.height : hasIcon ? 44 : 40;
    if (!rw.detail.empty()) h = std::max(h, 50.f);
    ui::Node& row = L.box().row().h(h).align(YGAlignCenter).pad(12, 0).gap(10).shrink(0);
    std::string hid = (rw.kind == Kind::Link || rw.kind == Kind::Check) && rw.enabled ? "act:" + id : "";
    bool hot = !hid.empty() && hover() == hid;
    float sepX = hasIcon ? 12 + 26 + 10 : 12;
    row.onPaint([&R, last, hot, sepX](const Rect& f) {
        if (hot) R.rect(f.inset(5, 3), 7, kHover);
        if (!last) R.rect({f.x + sepX, f.bottom() - 0.5f, f.w - sepX - 12, 0.5f}, 0, fg(0.08f));
    });
    if (!hid.empty()) row.hit(hid);
    if (rw.kind == Kind::Custom) {
        row.pad(0, 0);
        if (rw.custom) rw.custom(row);
        box.add(row);
        return;
    }
    float alpha = rw.enabled ? 1 : 0.4f;
    if (hasIcon) {
        ui::Node& ic = L.box().size(26, 26);
        std::string sym = rw.icon, img = rw.image;
        Color c = rw.tile;
        ic.onPaint([this, &R, sym, img, c](const Rect& f) {
            if (sym == "@app") {   // an app's own icon, as it is ("app" in a tile if it has none)
                gfx::Texture t = img.empty() ? gfx::Texture{} : R.loadImage(img, 52, 52);
                if (t.id) R.image(f, t.id, 0);
                else tile(f, 6.5f, c, "app", 0.19f);
                return;
            }
            if (img.empty()) { tile(f, 6.5f, c, sym, 0.19f); return; }
            gfx::Texture t = img == "@person" ? gfx::Texture{} : R.loadImage(img, 52, 52);
            if (t.id) { R.image(f, t.id, f.w / 2); return; }
            R.rectGradient(f, f.w / 2, Color::rgb(160, 160, 168), Color::rgb(98, 98, 106));
            symbol(f.inset(6), "person.fill", Color::white(0.92f), 132);
        });
        row.add(ic);
    }
    ui::Node& col = L.box().column().grow().shrink(1).gap(2);
    Color ink = kInk.alpha(alpha), ink2 = fg(0.5f * alpha);
    col.add(L.label(rw.label, Regular, 13, ink));
    if (!rw.detail.empty()) col.add(L.label(rw.detail, Regular, 11, ink2));
    if (rw.kind == Kind::Slider) col.w(150).grow(0);
    row.add(col);

    if (rw.busy) {
        ui::Node& sp = L.box().size(16, 16).shrink(0);
        sp.onPaint([this](const Rect& f) { spinner(f, fg(0.6f)); });
        row.add(sp);
    }
    for (auto& t : rw.trail) {
        ui::Node& s = L.box().size(15, 13);
        s.onPaint([this, t](const Rect& f) { symbol(f, t, fg(0.6f), 0); });
        row.add(s);
    }
    switch (rw.kind) {
    case Kind::Value:
        if (!rw.value.empty()) row.add(L.label(rw.value, Regular, 13, ink2, 2).shrink(1).maxW(width * 0.62f));
        break;
    case Kind::Toggle: {
        if (rw.act) {   // ⓘ: the row's details
            ui::Node& ib = L.box().size(18, 18).hit("act:" + id).margin(YGEdgeRight, 10);
            bool hoti = hover() == "act:" + id;
            ib.onPaint([this, hoti](const Rect& f) { symbol(f, "info.circle", fg(hoti ? 0.8f : 0.5f), 0); });
            row.add(ib);
        }
        ui::Node& sw = L.box().size(40, 22).hit("tog:" + id);
        bool on = rw.on, en = rw.enabled;
        sw.onPaint([this, on, en](const Rect& f) { smallSwitch(f, on, en); });
        row.add(sw);
        break;
    }
    case Kind::Popup: {
        std::string cur = rw.sel >= 0 && rw.sel < (int)rw.options.size() ? rw.options[rw.sel] : "—";
        float tw = ts().measure(Regular, 13, cur);
        ui::Node& b = L.box().row().h(24).w(tw + 36).align(YGAlignCenter).padEdge(YGEdgeLeft, 10).hit("pop:" + id);
        bool hotb = hover() == "pop:" + id;
        float a = alpha;
        b.onPaint([this, &R, id, hotb, a](const Rect& f) {
            controlRects_[id] = f;
            R.rect(f, 6, fg(hotb ? 0.16f : 0.10f));
            symbol({f.right() - 17, f.cy() - 6, 8, 12}, "chevron.up.chevron.down", fg(0.75f * a), 0);
        });
        b.add(L.label(cur, Regular, 13, ink));
        row.add(b);
        break;
    }
    case Kind::Slider: {
        if (!rw.symL.empty()) {
            ui::Node& il = L.box().size(14, 14);
            std::string s = rw.symL;
            il.onPaint([this, s, alpha](const Rect& f) { symbol(f.inset(1), s, fg(0.55f * alpha), 0); });
            row.add(il);
        }
        ui::Node& track = L.box().h(22).grow().hit(rw.enabled ? "sld:" + id : "");
        float v = rw.f, limit = rw.limit;
        track.onPaint([this, &R, id, v, limit, alpha](const Rect& f) {
            sliderRects_[id] = f;
            Rect t{f.x, f.cy() - 2.5f, f.w, 5};
            R.rect(t, 2.5f, fg(0.15f));
            Rect knob{f.x + (f.w - 22) * v, f.cy() - 8, 22, 16};
            Rect fill{t.x, t.y, knob.cx() - t.x, t.h};
            if (limit < 0) {
                R.rect(fill, 2.5f, kAccent.alpha(alpha));
            } else {
                // up to the limit as usual; past it red, and the limit marked in red across the track
                const Color red = Color::rgb(255, 69, 58);
                float lx = f.x + 11 + (f.w - 22) * limit;
                R.pushClip({t.x, t.y - 1, lx - t.x, t.h + 2});
                R.rect(fill, 2.5f, kAccent.alpha(alpha));
                R.popClip();
                R.pushClip({lx, t.y - 1, t.right() - lx, t.h + 2});
                R.rect({t.x, t.y, t.w, t.h}, 2.5f, red.alpha(0.22f * alpha));   // the range above 100%
                R.rect(fill, 2.5f, red.alpha(alpha));
                R.popClip();
                R.rect({lx - 1, f.cy() - 7, 2, 14}, 1, red.alpha(alpha));
            }
            R.shadow(knob.offset(0, 1), 8, 4, Color::black(0.35f));
            R.rect(knob, 8, Color::white(alpha));
        });
        row.add(track);
        if (!rw.symR.empty()) {
            ui::Node& ir = L.box().size(16, 16);
            std::string s = rw.symR;
            ir.onPaint([this, s, alpha](const Rect& f) { symbol(f, s, fg(0.55f * alpha), 0); });
            row.add(ir);
        }
        break;
    }
    case Kind::Link: {
        if (!rw.value.empty()) row.add(L.label(rw.value, Regular, 13, ink2, 2).shrink(1).maxW(width * 0.5f));
        ui::Node& ch = L.box().size(7, 12);
        ch.onPaint([this](const Rect& f) { symbol(f, "chevron.right", fg(0.35f), 0); });
        row.add(ch);
        break;
    }
    case Kind::Button: {
        float tw = ts().measure(Regular, 13, rw.button);
        ui::Node& b = L.box().h(24).w(tw + 24).center().shrink(0);
        if (rw.enabled) b.hit("act:" + id);
        bool hotb = hover() == "act:" + id;
        bool prim = rw.primary && rw.enabled;
        b.onPaint([&R, hotb, prim](const Rect& f) {
            if (prim) {
                R.rect(f, 6, hotb ? lighter(kAccent) : kAccent);
                return;
            }
            R.rect(f, 6, fg(hotb ? 0.18f : 0.11f));
            R.rectBorder(f, 6, Color::black(0), 0.5f, fg(0.08f));
        });
        b.add(L.label(rw.button, prim ? Medium : Regular, 13, prim ? Color::white() : rw.danger ? cRed : ink));
        row.add(b);
        break;
    }
    case Kind::Check:
        if (rw.on) {
            ui::Node& c = L.box().size(14, 12);
            c.onPaint([this](const Rect& f) { symbol(f, "checkmark", kAccent, 0); });
            row.add(c);
        }
        break;
    default:
        break;
    }
    box.add(row);
}

void SystemSettings::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const float toolbarH = 52, sideW = 239;
    root.row().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kGrouped); });
    root.add(L.box().absolute(0, 0).size(W.w, toolbarH).hit("title"));
    const auto& P = panes();

    // ---------------------------------------------------------- sidebar
    ui::Node& sideOuter = L.box().w(sideW).pad(kSideInset);
    ui::Node& side = L.box().column().grow().shrink(1).padEdge(YGEdgeTop, toolbarH - kSideInset).hit("side");
    bool see = seeThrough();
    side.onPaint([&R, focused, see](const Rect& f) { sidebarPanel(R, f, focused, see); });
    // the list scrolls below the traffic lights, clipped to the panel's lower corners
    ui::Node& area = L.box().column().grow().shrink(1).clip();
    ui::Node& list = L.box().column().shrink(0).margin(YGEdgeTop, -sideScroll_).padEdge(YGEdgeLeft, 9)
        .padEdge(YGEdgeRight, 9);
    ui::Node& search = L.box().row().h(28).pad(9, 0).gap(6).align(YGAlignCenter).margin(YGEdgeBottom, 10).shrink(0)
        .hit("side:search");
    bool active = searching_ && focused;
    search.onPaint([&R, active](const Rect& f) {
        R.rect(f, f.h / 2, fg(0.08f));
        R.rectBorder(f, f.h / 2, Color::black(0), 0.5f, fg(0.08f));
        if (active)
            R.rectBorder(f.inset(-2), f.h / 2 + 2, Color::black(0), 2.5f, Color{kAccent.r, kAccent.g, kAccent.b, 0.6f});
    });
    ui::Node& mag = L.box().size(12, 12);
    mag.onPaint([this](const Rect& f) { symbol(f, "magnifyingglass", fg(0.45f), 103); });
    search.add(mag);
    if (query_.text.empty() && !active) {
        search.add(L.label(tr("Search"), Regular, 13, fg(0.35f)));
    } else {
        ui::Node& q = L.box().h(20).grow().shrink(1);
        float t0 = caretT0_;
        q.onPaint([this, t0, active](const Rect& f) {
            if (query_.text.empty()) ts().drawIn(r(), Regular, 13, f, tr("Search"), fg(0.35f), 0);
            // the field's text, selection and caret (no box of its own: the capsule is the box)
            float xa = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.a()));
            float xb = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.b()));
            if (active && xb > xa)
                r().rect({xa, f.y + 2, xb - xa, f.h - 4}, 2, Color{kAccent.r, kAccent.g, kAccent.b, 0.4f});
            ts().drawIn(r(), Regular, 13, f, query_.text, kInk, 0);
            float xc = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.caret));
            if (active && xb <= xa && std::fmod(now() - t0, 1.f) < 0.55f)
                r().rect({xc, f.y + 2, 1.5f, f.h - 4}, 0, kInk);
        });
        search.add(q);
        if (!query_.text.empty()) {   // ⓧ: clears it
            bool hot = hover() == "side:clear";
            ui::Node& x = L.box().size(16, 16).hit("side:clear");
            x.onPaint([this, &R, hot](const Rect& f) {
                R.rect(f, f.w / 2, fg(hot ? 0.45f : 0.3f));
                symbol(f.inset(4.5f), "xmark", kGrouped, 0);
            });
            search.add(x);
        }
    }
    list.add(search);

    const S::User* me = nullptr;
    for (auto& u : S::users())
        if (u.current) me = &u;
    std::string fullName = me && !me->name.empty() ? me->name : sysinfo::username();
    std::string avatar = me ? me->icon : "";
    std::string acctHit = "set:" + std::to_string(paneIndex("users"));
    bool filtering = !query_.text.empty();
    ui::Node& acct = L.box().row().h(50).pad(6, 0).gap(10).align(YGAlignCenter).margin(YGEdgeBottom, 8).hit(acctHit)
        .shrink(0);
    bool acctHot = hover() == acctHit;
    acct.onPaint([&R, acctHot](const Rect& f) { if (acctHot) R.rect(f, 8, kHover); });
    ui::Node& av = L.box().size(38, 38);
    av.onPaint([this, &R, avatar](const Rect& f) {
        gfx::Texture t = avatar.empty() ? gfx::Texture{} : R.loadImage(avatar, 76, 76);
        if (t.id) { R.image(f, t.id, f.w / 2); return; }
        R.rectGradient(f, f.w / 2, Color::rgb(160, 160, 168), Color::rgb(98, 98, 106));
        symbol(f.inset(9), "person.fill", Color::white(0.92f), 132);
    });
    acct.add(av);
    ui::Node& who = L.box().column().shrink(1);
    who.add(L.label(fullName, Semibold, 13, kInk));
    who.add(L.label(tr("Velocity Account"), Regular, 11, kInk2));
    acct.add(who);
    if (!filtering) list.add(acct);

    // searching: the panes found, each with the pages in it that were found
    std::vector<bool> paneFound(P.size(), false);
    std::map<int, std::vector<int>> subsFound;
    for (int t : found_) {
        int pi = paneIndex(topics()[t].pane);
        paneFound[pi] = true;
        if (*topics()[t].sub) subsFound[pi].push_back(t);
    }
    if (filtering && found_.empty()) list.add(L.label(tr("No Results"), Medium, 13, fg(0.4f), 1).h(40).shrink(0));
    int lastGroup = -1;
    for (size_t i = 0; i < P.size(); i++) {
        const Pane& p = P[i];
        if (filtering && !paneFound[i]) continue;
        if (lastGroup >= 0 && p.group != lastGroup) list.add(L.box().h(10).shrink(0));
        lastGroup = p.group;
        std::string hid = "set:" + std::to_string(i);
        bool sel = pane_ == (int)i, hot = hover() == hid;
        ui::Node& row = L.box().row().h(28).pad(6, 0).gap(9).align(YGAlignCenter).hit(hid).shrink(0);
        row.onPaint([&R, sel, hot](const Rect& f) {
            Rect r = f.inset(0, 1);
            if (sel) R.rect(r, 9, kAccent);
            else if (hot) R.rect(r, 9, kHover);
        });
        ui::Node& ic = L.box().size(20, 20);
        Pane pp = p;
        ic.onPaint([this, pp](const Rect& f) { tile(f, 5, pp.tile, pp.sym, 0.19f); });   // 19 % margin
        row.add(ic);
        row.add(L.label(ts().ellipsize(Regular, 13, tr(p.name), sideW - 2 * kSideInset - 18 - 12 - 22 - 9), Regular, 13,
                        sel ? Color::white() : kInk).shrink(1));
        list.add(row);
        for (int t : subsFound[(int)i]) {   // a page in it, indented under it
            std::string th = "topic:" + std::to_string(t);
            bool shot = hover() == th;
            ui::Node& sr = L.box().row().h(26).padEdge(YGEdgeLeft, 37).padEdge(YGEdgeRight, 6).align(YGAlignCenter)
                .hit(th).shrink(0);
            sr.onPaint([&R, shot](const Rect& f) { if (shot) R.rect(f.inset(0, 1), 7, kHover); });
            sr.add(L.label(tr(topics()[t].title), Regular, 12.5f, kInk2).shrink(1));
            list.add(sr);
        }
    }
    list.add(L.box().h(12).shrink(0));
    area.add(list);
    area.onPaintAfter([this, &list](const Rect& f) {
        sideMax_ = std::max(0.f, list.frame.h - f.h);
        sideScroll_ = std::min(sideScroll_, sideMax_);
    });
    side.add(area);
    sideOuter.add(side);
    root.add(sideOuter);

    // ---------------------------------------------------------- content
    Page page = current();
    float contentW = W.w - sideW;
    // the page fills the pane to the top and scrolls under a floating
    // glass toolbar
    ui::Node& content = L.box().grow().shrink(1);
    ui::Node& tb = L.box().absolute(0, 0).wPct(100).row().h(toolbarH).padEdge(YGEdgeLeft, 6).gap(10)
        .align(YGAlignCenter).hit("title");
    tb.onPaint([&R](const Rect& f) {
        scrollEdge(R, {f.x, f.y, f.w, f.h + 8}, kGrouped);
        R.captureBackdrop();   // the capsule refracts the page under it
    });
    ui::Node& nav = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    nav.onPaint([&R](const Rect& f) { capsule(R, f); });
    bool canBack = stack_.size() > 1, canFwd = !forward_.empty();
    for (int k = 0; k < 2; k++) {
        bool en = k == 0 ? canBack : canFwd;
        std::string hid = en ? (k == 0 ? "nav:back" : "nav:fwd") : "";
        bool hot = en && hover() == hid;
        ui::Node& b = L.box().size(38, 30).hit(hid);
        b.onPaint([this, &R, k, en, hot](const Rect& f) {
            if (hot) R.rect(f, 15, fg(0.09f));
            symbol(f.inset(11, 8), k == 0 ? "chevron.left" : "chevron.right", fg(en ? 0.92f : 0.30f), 107 + k);
        });
        nav.add(b);
    }
    tb.add(nav);
    tb.add(L.label(stack_.empty() ? "" : shown(stack_.back()), kTitleFont, 15, kInk).shrink(1));

    ui::Node& view = L.box().absolute(0, 0).wPct(100).hPct(100).column().clip().hit("content");
    ui::Node& col = L.box().column().shrink(0).pad(20, 0).padEdge(YGEdgeTop, toolbarH).padEdge(YGEdgeBottom, 24)
        .gap(18).margin(YGEdgeTop, -scroll_);
    float groupW = contentW - 40;

    if (!page.heroTitle.empty() || !page.heroIcon.empty()) {
        ui::Node& hero = L.box().column().align(YGAlignCenter).gap(5).pad(30, 4).shrink(0);
        bool velocity = page.heroIcon == "velocity", osLogo = page.heroIcon.rfind("logo.", 0) == 0;
        float ls = velocity || osLogo ? 88.f : 60.f;
        ui::Node& logo = L.box().size(ls, ls).margin(YGEdgeBottom, 6);
        std::string hs = page.heroIcon;
        Color ht = page.heroTile;
        logo.onPaint([this, &R, hs, ht, velocity, osLogo](const Rect& f) {
            if (osLogo) {   // a round badge in the distribution's colour, its logo in white
                bool arch = hs == "logo.arch";
                Color top = arch ? Color::rgb(64, 178, 234) : Color::rgb(244, 112, 62);
                Color bottom = arch ? Color::rgb(16, 124, 182) : Color::rgb(206, 64, 18);
                R.shadow(f.offset(0, 6), f.w / 2, 18,
                         arch ? Color::rgb(16, 110, 170, 0.45f) : Color::rgb(200, 70, 20, 0.45f));
                R.rectGradient(f, f.w / 2, top, bottom);
                R.rectBorder(f, f.w / 2, Color::black(0), 1, Color::white(0.25f));
                symbol(f.inset(f.w * (arch ? 0.2f : 0.19f)), hs, Color::white(0.96f), -1);
                return;
            }
            if (velocity) {   // the app tile (art/brand/velocity-os): one colour, the appearance's ink
                bool dk = isDark();
                float rr = f.w * 0.225f;
                R.shadow(f.offset(0, 6), rr, 18, Color::black(dk ? 0.5f : 0.28f));
                R.rect(f, rr, dk ? Color::white(0.96f) : Color::rgb(12, 12, 14));
                symbol(f.inset(f.w * 0.2f), "logo.velocity", dk ? Color::rgb(12, 12, 14) : Color::white(), 0);
                return;
            }
            R.shadow(f.offset(0, 3), 14, 10, Color::black(0.3f));
            tile(f, 14, ht, hs, 0.2f);
        });
        hero.add(logo);
        if (!page.heroTitle.empty()) hero.add(L.label(page.heroTitle, Bold, 17, kInk));
        if (!page.heroText.empty()) {   // at most two lines, split near the middle
            std::string t = page.heroText;
            if (ts().measure(Regular, 12, t) > groupW - 60) {
                size_t mid = t.size() / 2, a = t.rfind(' ', mid), b = t.find(' ', mid);
                size_t sp = a == std::string::npos ? b : b == std::string::npos ? a : (mid - a < b - mid ? a : b);
                hero.add(L.label(t.substr(0, sp), Regular, 12, kInk2));
                if (sp != std::string::npos) hero.add(L.label(t.substr(sp + 1), Regular, 12, kInk2));
            } else {
                hero.add(L.label(t, Regular, 12, kInk2));
            }
        }
        col.add(hero);
    }

    for (size_t g = 0; g < page.groups.size(); g++) {
        const Group& grp = page.groups[g];
        ui::Node& gn = L.box().column().gap(7).shrink(0);
        if (!grp.title.empty() || !grp.subtitle.empty()) {
            ui::Node& hd = L.box().column().pad(4, 0).gap(2);
            if (!grp.title.empty() && grp.busy) {   // the title, and a spinner after it
                ui::Node& tl = L.box().row().align(YGAlignCenter).gap(7);
                tl.add(L.label(grp.title, Semibold, 13, kInk));
                ui::Node& sp = L.box().size(14, 14).shrink(0);
                sp.onPaint([this](const Rect& f) { spinner(f, fg(0.55f)); });
                tl.add(sp);
                hd.add(tl);
            } else if (!grp.title.empty()) hd.add(L.label(grp.title, Semibold, 13, kInk));
            if (!grp.subtitle.empty()) hd.add(L.label(grp.subtitle, Regular, 11, kInk2));
            gn.add(hd);
        }
        ui::Node& boxn = L.box().column().shrink(0);
        boxn.onPaint([&R](const Rect& f) {
            R.rect(f, 11, kCard);
            R.rectBorder(f, 11, Color::black(0), 0.5f, fg(0.07f));
        });
        for (size_t i = 0; i < grp.rows.size(); i++)
            drawRow(boxn, grp.rows[i], std::to_string(g) + ":" + std::to_string(i), i + 1 == grp.rows.size(), groupW);
        gn.add(boxn);
        col.add(gn);
    }
    view.add(col);
    view.onPaintAfter([this, &col, &R](const Rect& f) {
        float mx = std::max(0.f, col.frame.h - f.h);
        if (mx != contentMax_) contentMax_ = mx;
        if (scroll_ > contentMax_) { scroll_ = contentMax_; redraw(); }
        if (contentMax_ > 0) {   // thin overlay scroll indicator
            float top = 52, track = f.h - top;   // below the toolbar
            float h = std::max(30.f, track * f.h / col.frame.h);
            float y = f.y + top + (track - h) * (scroll_ / contentMax_);
            R.rect({f.right() - 7, y + 2, 4, h - 4}, 2, fg(0.22f));
        }
    });
    content.add(view);
    content.add(tb);
    root.add(content);

    if (popup_.open) buildPopup(root);   // menus: no animation
    sheetShown_ = presence("sheet", sheet_.open);
    if (sheetShown_.visible) buildSheet(root);
}

void SystemSettings::buildPopup(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.add(L.box().absolute(0, 0).size(W.w, W.h).hit("dismiss"));
    const float itemH = 24;
    float w = 0;
    for (auto& o : popup_.options) w = std::max(w, ts().measure(Regular, 13, o));
    w = std::max(w + 48, popup_.anchor.w + 14);
    float full = popup_.options.size() * itemH + 12;
    float h = std::min(full, W.h - 16);
    popupMax_ = full - h;
    // the menu opens with the chosen item over the button
    float want = popup_.anchor.y - 6 - std::max(0, popup_.sel) * itemH;
    float y = std::clamp(want, W.y + 8, W.bottom() - h - 8);
    if (popupScroll_ < 0) popupScroll_ = std::clamp(y - want, 0.f, popupMax_);   // keep the chosen item over the button
    float x = std::clamp(popup_.anchor.x - 24, W.x + 8, W.right() - w - 8);
    ui::Node& menu = L.box().absolute(x - W.x, y - W.y).size(w, h).column().pad(6).clip();
    ui::Node& items = L.box().column().shrink(0).margin(YGEdgeTop, -popupScroll_);
    menu.onPaint([&R](const Rect& f) {
        popoverGlass(R, f, kMenuR);
    });
    for (size_t i = 0; i < popup_.options.size(); i++) {
        std::string hid = "opt:" + std::to_string(i);
        bool hot = hover() == hid, sel = (int)i == popup_.sel;
        ui::Node& it = L.box().row().h(itemH).align(YGAlignCenter).hit(hid);
        it.onPaint([this, &R, hot, sel](const Rect& f) {
            if (hot) R.rect(f, kMenuHiR, kMenuAccent);
            if (sel) symbol({f.x + 7, f.cy() - 5.5f, 12, 11}, "checkmark", hot ? Color::white() : kInk, 0);
        });
        it.add(L.box().w(24));
        it.add(L.label(popup_.options[i], Regular, 13, hot ? Color::white() : kInk));
        items.add(it);
    }
    menu.add(items);
    root.add(menu);
}

void SystemSettings::buildSheet(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).hit("modal").fade(sheetShown_.alpha).inert(!sheetShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.35f)); });
    root.add(dim);
    const float sw = 400;
    ui::Node& sh = L.box().absolute((W.w - sw) / 2, 64).w(sw).column().pad(20).gap(8);
    pop(sh, sheetShown_);
    sh.onPaint([&R](const Rect& f) {
        popoverGlass(R, f, 22);
    });
    // long titles and messages: wrapped at spaces (Thai: between phrases), a word too long between letters
    auto lines = [&](const std::string& s, Font f, float size, Color c) {
        const float maxW = sw - 40;
        auto fits = [&](const std::string& t) { return ts().measure(f, size, t) <= maxW; };
        std::string line;
        auto flush = [&] {
            if (!line.empty()) sh.add(L.label(line, f, size, c));
            line.clear();
        };
        size_t i = 0;
        while (i <= s.size()) {
            size_t sp = s.find(' ', i);
            if (sp == std::string::npos) sp = s.size();
            std::string word = s.substr(i, sp - i);
            std::string tryLine = line.empty() ? word : line + " " + word;
            if (fits(tryLine)) line = tryLine;
            else {
                flush();
                while (!fits(word)) {   // break inside the word, never before a combining mark
                    size_t k = word.size();
                    do {
                        do k--; while (k > 0 && ((unsigned char)word[k] & 0xC0) == 0x80);
                    } while (k > 0 && (!fits(word.substr(0, k)) ||
                                       (k + 2 < word.size() && (unsigned char)word[k] == 0xE0 &&
                                        (unsigned char)word[k + 1] == 0xB8 &&
                                        ((unsigned char)word[k + 2] == 0xB1 ||
                                         ((unsigned char)word[k + 2] >= 0xB4 && (unsigned char)word[k + 2] <= 0xBA))) ||
                                       (k + 2 < word.size() && (unsigned char)word[k] == 0xE0 &&
                                        (unsigned char)word[k + 1] == 0xB9 &&
                                        (unsigned char)word[k + 2] >= 0x87 && (unsigned char)word[k + 2] <= 0x8E)));
                    if (k == 0) break;
                    sh.add(L.label(word.substr(0, k), f, size, c));
                    word = word.substr(k);
                }
                line = word;
            }
            i = sp + 1;
        }
        flush();
    };
    lines(sheet_.title, Bold, 13, kInk);
    if (!sheet_.message.empty()) lines(sheet_.message, Regular, 11.5f, kInk2);
    ui::Node& btns = L.box().row().justify(YGJustifyFlexEnd).gap(10).margin(YGEdgeTop, 10);
    auto btn = [&](const std::string& label, const std::string& hid, bool primary) {
        float tw = ts().measure(Regular, 13, label);
        ui::Node& b = L.box().h(26).w(std::max(76.f, tw + 28)).center().hit(hid);
        bool hot = hover() == hid;
        b.onPaint([&R, primary, hot](const Rect& f) {
            if (primary) R.rect(f, f.h / 2, kAccent.alpha(hot ? 0.85f : 1));
            else R.rect(f, f.h / 2, fg(hot ? 0.2f : 0.13f));
        });
        b.add(L.label(label, primary ? Semibold : Regular, 13, primary ? Color::white() : kInk));
        btns.add(b);
    };
    if (sheet_.risky) {   // Cancel is the safe default
        btn(sheet_.ok, "sheet:ok", false);
        btn(tr("Cancel"), "sheet:cancel", true);
    } else {
        btn(sheet_.ok, "sheet:ok", true);
    }
    sh.add(btns);
    root.add(sh);
}

} // namespace settings
