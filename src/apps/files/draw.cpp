// Files: drawing the window (sidebar, toolbar, the views, menus)
#include "window.h"

namespace filesapp {

// ======================================================================= drawing

void Files::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const float toolbarH = 52, kSideFull = 214;
    // the sidebar slides out to the left when hidden; the files take its place
    const float sideW = std::round(kSideFull * sideTw_.value());
    if (sideTw_.running()) animate();
    const Rect W = window();
    root.row().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });
    // drag strip across the whole top edge (below the buttons)
    root.add(L.box().absolute(0, 0).size(W.w, toolbarH).hit("title"));

    // ---- sidebar: a pane flush with the window's left edge, the places 8 px inside it
    // (sliding: a column as wide as what is left of it, clipped there, the pane full width inside it)
    ui::Node& sideClip = L.box().w(sideW).shrink(0).clip();
    if (sideW < 1) sideClip.fade(0);
    ui::Node& sideOuter = L.box().w(kSideFull).grow().shrink(0).margin(YGEdgeLeft, sideW - kSideFull).pad(kSideInset);
    // shrinks to the window (the places scroll inside it), never past its bottom edge
    ui::Node& sidePanel = L.box().column().grow().shrink(1).padEdge(YGEdgeTop, toolbarH - kSideInset);
    bool see = seeThrough();
    sidePanel.onPaint([&R, &sideClip, focused, see](const Rect& f) {
        // the pane's rounded corners stay on the window's: it starts at the window's edge, not past it
        Rect g = f;
        float d = sideClip.frame.x - (f.x - kSideInset);
        if (d > 0) {
            g.x += d;
            g.w -= d;
        }
        if (g.w + 2 * kSideInset > 0) sidebarPanel(R, g, focused, see);
    });
    // the places scroll when they don't fit (many drives), under the window's buttons
    ui::Node& sideView = L.box().column().grow().shrink(1).clip().hit("sidebar");
    auto pl = places();
    sideScroll_ = std::min(sideScroll_, sideMax_);
    ui::Node& side = L.box().column().shift(0, -std::round(sideScroll_)).padEdge(YGEdgeBottom, 8);
    side.key("sidebar", 0);   // places that come (a disk, a share) fade in, the rest make room
    side.padEdge(YGEdgeLeft, 6).padEdge(YGEdgeRight, 6);
    for (size_t i = 0; i < pl.size(); i++) {
        const Place& p = pl[i];
        if (p.header) {
            ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter).margin(YGEdgeTop, i ? 13 : 2);
            hd.key("h:" + p.label());
            hd.add(L.label(p.label(), Semibold, 11, fg(0.38f)));
            side.add(hd);
            continue;
        }
        std::string hid = "side:" + std::to_string(i);
        bool sel = p.path == cwd_, hot = hover() == hid, target = dropSide_ == (int)i;
        ui::Node& row = L.box().row().h(28).pad(6, 0).gap(8).align(YGAlignCenter).hit(hid);
        row.key("p:" + p.path + "|" + p.drive + "|" + p.label());
        row.onPaint([&R, sel, hot, target](const Rect& f) {
            Rect r = f.inset(0, 1);
            if (target) R.rectBorder(r, 9, Color{kAccent.r, kAccent.g, kAccent.b, 0.2f}, 2.f, kAccent);
            else if (sel) R.rect(r, 9, fg(0.09f));
            else if (hot) R.rect(r, 9, kHover);
        });
        ui::Node& ic = L.box().size(18, 18);
        int icon = p.icon;
        std::string sym = p.sym;
        bool unmounted = !p.drive.empty(), busy = unmounted && drives::mounting(p.drive);
        ic.onPaint([this, icon, sym](const Rect& f) { symbol(f.inset(1.5f, 2), sym, accentInk(), icon); });
        if (unmounted) ic.fade(0.45f);   // not mounted: click to mount
        row.add(ic);
        row.add(L.label(ts().ellipsize(Regular, 13, p.label(),
                                       kSideFull - 2 * kSideInset - 12 - 12 - 18 - 8 - (p.eject ? 22 : 0)),
                        Regular, 13, sel ? accentInk() : unmounted ? fg(0.45f) : kInk).shrink(1).grow());
        if (busy) {   // mounting
            ui::Node& sp = L.box().size(14, 14).margin(YGEdgeRight, 4);
            sp.onPaint([this](const Rect& f) { spinner(f, fg(0.55f)); });
            row.add(sp);
        }
        if (p.eject) {   // disconnect a share, eject a disk
            std::string eid = "eject:" + std::to_string(i);
            bool ehot = hover() == eid;
            ui::Node& ej = L.box().size(20, 20).center().hit(eid);
            ej.onPaint([this, &R, ehot](const Rect& f) {
                if (ehot) R.rect(f, 10, fg(0.10f));
                symbol(f.inset(5, 5.5f), "eject.fill", fg(ehot ? 0.75f : 0.45f), 0);
            });
            row.add(ej);
        }
        side.add(row);
    }
    sideView.add(side);
    sideView.onPaintAfter([this, &side](const Rect& f) {   // how far the places scroll, as laid out
        sideMax_ = std::max(0.f, side.frame.h - f.h);
        if (sideScroll_ > sideMax_) {
            sideScroll_ = sideMax_;
            redraw();
        }
    });
    sidePanel.add(sideView);
    sideOuter.add(sidePanel);
    sideClip.add(sideOuter);
    root.add(sideClip);

    // ---- content pane: the files fill it to the top and scroll under a
    // floating glass toolbar; the bars under the toolbar
    // (Save As, Trash, list columns) float with it
    ui::Node& content = L.box().column().grow().shrink(1);
    const float headH = 28;
    bool saveBar = gChooser.on && gChooser.save;
    bool scopeBar = deepSearch();
    topPad_ = toolbarH + (saveBar ? 44 : 0) + (isTrash() ? 34 : 0) + (scopeBar ? 34 : 0) +
        (view_ == ViewList ? headH : 0);
    ui::Node& stack = L.box().grow().shrink(1);
    ui::Node& overlay = L.box().absolute(0, 0).wPct(100).h(topPad_).column();
    // the fade runs a little past the toolbar (over the margin above the first row)
    const float fadeTail = 8;
    {
        float band = topPad_;
        bool bars = band > toolbarH;
        bool roundLeft = sideW < kSideInset;   // no sidebar: the window's top-left corner is the band's too
        overlay.onPaint([&R, bars, fadeTail, roundLeft](const Rect& f) {
            // content under the toolbar fades into the window; under the bars
            // it stays faint so their labels read
            scrollEdge(R, {f.x, f.y, f.w, f.h + (bars ? 0 : fadeTail)}, kContent, bars ? 0.9f : 0, roundLeft);
            if (bars) R.rect({f.x + 8, f.bottom() - 1, f.w - 16, 1}, 0, kLine);
            R.captureBackdrop();   // the capsules refract the files under them
        });
    }
    std::string title = placeName(cwd_);
    // (clear of the lights and the sidebar button while the sidebar is away)
    ui::Node& tb = L.box().row().h(toolbarH).padEdge(YGEdgeLeft, std::max(6.f, 84 + 36 + 10 - sideW))
        .padEdge(YGEdgeRight, 12)
                       .gap(10).align(YGAlignCenter).hit("title");
    struct Btn { std::string part; int glyph; std::string sym; };
    auto capsuleOf = [&](std::vector<Btn> btns, std::vector<bool> enabled, int on = -1) {
        ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
        c.onPaint([&R](const Rect& f) { capsule(R, f); });
        for (size_t i = 0; i < btns.size(); i++) {
            std::string hid = btns[i].part;
            int glyph = btns[i].glyph;
            std::string sym = btns[i].sym;
            bool en = enabled[i], sel = (int)i == on;
            bool hot = hover() == hid && en;
            ui::Node& b = L.box().size(38, 30).center().hit(en ? hid : "");
            b.onPaint([this, &R, glyph, sym, en, hot, sel](const Rect& f) {
                if (sel) R.rect(f, 15, fg(0.16f));
                else if (hot) R.rect(f, 15, fg(0.09f));
                symbol(f.inset(11, 8), sym, fg(en ? 0.92f : 0.30f), glyph);
            });
            c.add(b);
        }
        tb.add(c);
    };
    bool canFile = !isVirtual() && !isTrash();
    capsuleOf({{"back", 107, "chevron.left"}, {"fwd", 108, "chevron.right"}}, {!back_.empty(), !fwd_.empty()});
    tb.add(L.label(title, kTitleFont, 15, kInk).shrink(1).margin(YGEdgeLeft, 2));
    tb.add(L.spacer());
    capsuleOf({{"viewicons", 109, "square.grid.2x2"}, {"viewlist", 110, "list.bullet"},
               {"viewcolumns", -1, "rectangle.split.3x1"},
               {"viewgallery", -1, "rectangle.grid.1x2.gallery"}},
              {true, true, true, true}, view_);
    capsuleOf({{"newfolder", 105, "folder.badge.plus"}, {"trashsel", 127, "trash"}, {"more", 129, "ellipsis.circle"}},
              {canFile, canFile && !sel_.empty(), true});
    if (searching_ || !query_.text.empty()) {
        // the search field: filters this folder as you type
        ui::Node& sf = L.box().row().size(200, 36).pad(10, 0).gap(6).align(YGAlignCenter).hit("search");
        bool active = searching_;
        sf.onPaint([this, &R, active](const Rect& f) {
            capsule(R, f);
            if (active)
                R.rectBorder(f.inset(-1.5f), 19.5f, Color::black(0), 2.f, Color{kAccent.r, kAccent.g, kAccent.b, 0.7f});
            symbol({f.x + 10, f.cy() - 6.5f, 13, 13}, "magnifyingglass", fg(0.6f), 103);
        });
        sf.add(L.box().w(16));
        std::string shown = query_.text.empty() ? tr("Search") : query_.text;
        ui::Node& q = L.label(shown, Regular, 13, query_.text.empty() ? fg(0.35f) : kInk).grow().shrink(1);
        if (active)
            q.onPaintAfter([this, &R](const Rect& f) {
                float x0 = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.a()));
                float x1 = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.b()));
                if (x1 > x0) R.rect({x0, f.cy() - 8, x1 - x0, 16}, 2, Color{kAccent.r, kAccent.g, kAccent.b, 0.45f});
                float xc = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.caret));
                if (x1 <= x0 && std::fmod(now() - caretT0_, 1.f) < 0.55f) R.rect({xc, f.cy() - 8, 1.5f, 16}, 0, kInk);
            });
        sf.add(q);
        tb.add(sf);
    } else {
        bool hot = hover() == "search";
        ui::Node& search = L.box().size(36, 36).center().hit("search");
        search.onPaint([this, &R, hot](const Rect& f) {
            capsule(R, f, hot);
            symbol(f.inset(10.5f), "magnifyingglass", fg(0.92f), 103);
        });
        tb.add(search);
    }
    overlay.add(tb);
    if (saveBar) buildSaveBar(overlay);

    // ---- Trash: the Empty bar
    if (isTrash()) {
        ui::Node& bar = L.box().row().h(34).pad(14, 0).align(YGAlignCenter);
        bar.add(L.label(tr("Trash"), Semibold, 12.5f, kInk2).grow());
        bool any = !entries_.empty(), hot = hover() == "empty";
        ui::Node& b = L.box().row().h(26).pad(14, 0).center().hit(any ? "empty" : "");
        b.onPaint([&R, hot, any](const Rect& f) {
            if (any) glassControl(R, f, f.h / 2, hot);
            else R.rect(f, f.h / 2, fg(0.05f));
        });
        b.add(L.label(tr("Empty"), Medium, 12.5f, any ? kInk : fg(0.3f)));
        bar.add(b);
        overlay.add(bar);
    }

    // ---- searching: where (this folder and the ones in it, or all of Home), and how it goes
    if (scopeBar) {
        ui::Node& bar = L.box().row().h(34).pad(14, 0).gap(6).align(YGAlignCenter);
        bar.add(L.label(tr("Search:"), Semibold, 12.5f, kInk2).margin(YGEdgeRight, 4));
        bool atHome = cwd_ == sysinfo::homeDir();
        auto chip = [&](const std::string& label, const std::string& hid, bool on) {
            bool hot = hover() == hid;
            ui::Node& c = L.box().row().h(24).pad(11, 0).center().hit(hid);
            c.onPaint([&R, on, hot](const Rect& f) {
                if (on) R.rect(f, f.h / 2, fg(0.13f));
                else if (hot) R.rect(f, f.h / 2, fg(0.07f));
            });
            c.add(L.label(ts().ellipsize(on ? Semibold : Regular, 12.5f, label, 220), on ? Semibold : Regular, 12.5f,
                          kInk));
            bar.add(c);
        };
        chip(trf("“%1”", placeName(cwd_)), "scope:here", searchScope_ == 0 || atHome);
        if (!atHome) chip(tr("Home"), "scope:home", searchScope_ == 1);
        bar.add(L.spacer());
        if (!search_.done) {
            ui::Node& sp = L.box().size(13, 13);
            sp.onPaint([this](const Rect& f) { spinner(f, fg(0.55f)); });
            bar.add(sp);
            bar.add(L.label(tr("Searching…"), Regular, 12, kInk2));
        } else if (search_.found.size() >= 2000) {
            bar.add(L.label(tr("Showing the first 2,000"), Regular, 12, kInk2));
        }
        overlay.add(bar);
    }

    // ---- file area (scrolls)
    ui::Node& area = L.box().absolute(0, 0).wPct(100).hPct(100).clip().hit("grid");
    ui::Node* inner;
    const float colDate = 170, colSize = 78, colKind = 130;
    auto nameField = [&](int i, float fontSize, float w, int align) -> ui::Node& {
        // the rename field, in place of the name
        ui::Node& box = L.box().w(w).h(fontSize + 8).hit("rename");
        box.onPaint([this, &R, fontSize, align](const Rect& f) {
            R.rect(f.inset(-2, 0), 4, kField);
            R.rectBorder(f.inset(-2, 0), 4, Color::black(0), 2.f, kAccent);
            float tw = ts().measure(Regular, fontSize, edit_.text);
            float x = align == 1 ? f.cx() - tw / 2 : f.x + 3;
            float x0 = x + ts().measure(Regular, fontSize, edit_.text.substr(0, edit_.a()));
            float x1 = x + ts().measure(Regular, fontSize, edit_.text.substr(0, edit_.b()));
            if (x1 > x0) R.rect({x0, f.y + 3, x1 - x0, f.h - 6}, 2, Color{kAccent.r, kAccent.g, kAccent.b, 0.55f});
            ts().drawIn(R, Regular, fontSize, {x, f.y, tw + 4, f.h}, edit_.text, kInk, 0);
            float xc = x + ts().measure(Regular, fontSize, edit_.text.substr(0, edit_.caret));
            if (std::fmod(now() - caretT0_, 1.f) < 0.55f) R.rect({xc, f.y + 3, 1.5f, f.h - 6}, 0, kInk);
        });
        (void)i;
        return box;
    };
    ui::Node* scrollee = nullptr;   // what scroll_ moves (its height against the area's)
    if (view_ == ViewIcons) {
        inner = &L.box().row().wrap().pad(14, 10).padEdge(YGEdgeTop, topPad_ + 10).gap(4, 6).align(YGAlignFlexStart)
            .alignContent(YGAlignFlexStart);
        for (size_t i = 0; i < entries_.size(); i++) {
            const FileEntry fe = entries_[i];
            bool sel = sel_.count((int)i) > 0;
            ui::Node& cell = L.box().column().size(98, 100).align(YGAlignCenter).hit("item:" + std::to_string(i));
            cell.key(entryKey(fe));   // new files fade in; sorting and deleting glide
            ui::Node& ic = L.box().size(64, 64);
            bool target = dropItem_ == (int)i;
            bool trash = isTrash();
            bool hid = faded(fe);
            const float copying = copyProgress(fe.path);
            // a copy: it may slide out after it went
            ic.onPaint([this, &R, sel, target, fe, trash, hid, copying](const Rect& f) {
                if (target) R.rectBorder(f.inset(-4), 10, Color{kAccent.r, kAccent.g, kAccent.b, 0.22f}, 2.f, kAccent);
                else if (sel) R.rect(f.inset(-3), 9, fg(0.12f));
                if (copying >= 0) {   // still arriving: faded, with a bar of how far it has got across its foot
                    float op = r().opacity();
                    r().setOpacity(op * 0.5f);
                    drawIcon(fe, f, true, false);
                    r().setOpacity(op);
                    Rect bar{f.x + 6, f.bottom() - 9, f.w - 12, 6};
                    R.shadow(bar.offset(0, 1), 3, 3, Color::black(0.25f));
                    R.rect(bar, 3, isDark() ? Color{0.22f, 0.22f, 0.24f, 1} : Color{0.86f, 0.86f, 0.88f, 1});
                    R.rect({bar.x, bar.y, std::max(bar.h, bar.w * copying), bar.h}, 3, kAccent);
                } else if (hid) {   // hidden (a dot file), or cut: faded
                    float op = r().opacity();
                    r().setOpacity(op * 0.45f);
                    drawIcon(fe, f, true, !trash);
                    r().setOpacity(op);
                } else {
                    drawIcon(fe, f, true, !trash);
                }
            });
            cell.add(ic);
            if ((int)i == renaming_) {
                cell.add(nameField((int)i, 12, 96, 1).margin(YGEdgeTop, 4));
            } else {
                std::string name = ts().ellipsize(Regular, 12, fe.name, 92);
                float tw = ts().measure(Regular, 12, name);
                ui::Node& lbl = L.label(name, Regular, 12,
                                        sel ? Color::white() : !enabled(fe) ? fg(0.3f) : hid || notMounted(fe) ||
                                        copying >= 0 ? fg(0.42f) : kInk, 1)
                                    .w(tw + 10).h(18).margin(YGEdgeTop, 5);
                lbl.onPaint([&R, sel](const Rect& f) { if (sel) R.rect(f, 5, kAccent); });
                cell.add(lbl);
            }
            if (fe.avail >= 0 && fe.size > 0) {   // This Computer: how full the disk is
                float used = 1.f - (float)((double)fe.avail / (double)fe.size);
                ui::Node& bar = L.box().size(64, 4).margin(YGEdgeTop, 3);
                bar.onPaint([&R, used](const Rect& f) {
                    R.rect(f, 2, fg(0.12f));
                    Color c = used > 0.9f ? Color::rgb(255, 69, 58) : kAccent;
                    R.rect({f.x, f.y, std::max(f.h, f.w * std::clamp(used, 0.f, 1.f)), f.h}, 2, c);
                });
                cell.add(bar);
            }
            inner->add(cell);
        }
    } else if (view_ == ViewList) {
        inner = &L.box().column().pad(8, 0).padEdge(YGEdgeTop, topPad_ + 4).padEdge(YGEdgeBottom, 4);
        for (size_t i = 0; i < entries_.size(); i++) {
            const FileEntry fe = entries_[i];
            bool sel = sel_.count((int)i) > 0;
            ui::Node& row = L.box().row().h(24).pad(10, 0).gap(8).align(YGAlignCenter).hit("item:" + std::to_string(i));
            row.key(entryKey(fe));
            bool odd = i % 2;
            bool on = focused;
            bool target = dropItem_ == (int)i;
            row.onPaint([&R, sel, odd, on, target](const Rect& f) {
                if (sel) R.rect(f, 6, on ? kAccent : fg(0.16f));
                else if (odd) R.rect(f, 6, fg(0.035f));
                if (target)
                    R.rectBorder(f, 6, Color{kAccent.r, kAccent.g, kAccent.b, sel ? 0.f : 0.18f}, 2.f,
                                 sel ? Color::white(0.9f) : kAccent);
            });
            ui::Node& ic = L.box().size(17, 17);
            bool trash = isTrash(), hid = faded(fe);
            ic.onPaint([this, fe, trash](const Rect& f) { drawIcon(fe, f, false, !trash); });
            const float copying = copyProgress(fe.path);
            if (hid || copying >= 0) ic.fade(0.45f);   // hidden, cut, or still arriving: faded
            row.add(ic);
            Color c2 = sel && on ? Color::white(0.85f) : kInk2;
            if ((int)i == renaming_) row.add(nameField((int)i, 13, 0, 0).grow().shrink(1));
            else row.add(L.label(fe.name, Regular, 13,
                                 sel && on ? Color::white() : !enabled(fe) ? fg(0.3f) : hid || notMounted(fe) ||
                                 copying >= 0 ? fg(0.42f) : kInk).grow().shrink(1));
            if (copying >= 0) {   // still arriving: how far, as a ring after its name
                ui::Node& pr = L.box().size(14, 14);
                Color pc = sel && on ? Color::white() : kAccent;
                pc.a = 1;
                pr.onPaint([&R, copying, pc](const Rect& f) { progressRing(R, f, copying, pc, fg(0.16f), 2.5f); });
                row.add(pr);
            }
            std::string kind = kindOf(fe);
            std::string date = fe.app >= 0 ? "--" : dateOf(fe.mtime);
            std::string size = fe.size && fe.type.rfind("x-sphere/", 0) == 0 && fe.type != "x-sphere/share"
                ? humanBytes(fe.size)
                               : fe.dir || fe.broken || fe.app >= 0 || fe.type.rfind("x-sphere/", 0) == 0 ? "--"
                                   : humanBytes(fe.size);
            row.add(L.label(ts().ellipsize(Regular, 12, date, colDate), Regular, 12, c2).w(colDate));
            row.add(L.label(ts().ellipsize(Regular, 12, size, colSize), Regular, 12, c2, 2).w(colSize));
            row.add(L.label(ts().ellipsize(Regular, 12, kind, colKind), Regular, 12, c2).w(colKind)
                    .margin(YGEdgeLeft, 14));
            inner->add(row);
        }
    } else if (view_ == ViewColumns) {
        inner = &buildColumns(focused, nameField, scrollee);
    } else {
        inner = &buildGallery(focused, scrollee);
    }
    if (!scrollee) {
        scrollee = inner;
        inner->relative(0, -scroll_);
        // what is listed is known per folder, view and search: only files added or removed there slide
        inner->key((view_ == ViewIcons ? "icons:" : "list:") + cwd_ + "?" + query_.text, 0);
    }
    area.add(*inner);
    if (entries_.empty() && isNet() && query_.text.empty()) {
        // the Network: still looking, nothing found, or the server said no; Connect to Server either way
        ui::Node& empty = L.box().absolute(0, 0).wPct(100).hPct(100).padEdge(YGEdgeTop, topPad_).column().center()
            .gap(6);
        bool server = cwd_ != kNetPlace;
        std::string msg = netLoading_ ? (server ? tr("Looking for shared folders…") : tr("Looking for computers…"))
                        : !netError_.empty() ? tr("Couldn't list what this server shares")
                        : server ? tr("No shared folders") : tr("No computers found");
        if (netLoading_) {   // a spinner while it looks
            ui::Node& sp = L.box().size(20, 20).margin(YGEdgeBottom, 6);
            sp.onPaint([this](const Rect& f) { spinner(f, fg(0.55f)); });
            empty.add(sp);
        }
        empty.add(L.label(msg, Medium, 13, fg(0.45f)));
        std::string sub = !netError_.empty() ? netError_
                        : server ? tr("Connect to a share by its address instead.")
                                 : tr("Computers and NAS that share files on this network show here (SMB, Bonjour, WS-Discovery).");
        if (!netLoading_)
            for (auto& l : wrapText(Regular, 12, sub, 360)) empty.add(L.label(l, Regular, 12, fg(0.35f), 1).h(16));
        if (!netLoading_) {
            bool hot = hover() == "connect";
            ui::Node& b = L.box().row().h(28).pad(16, 0).center().hit("connect").margin(YGEdgeTop, 8);
            b.onPaint([&R, hot](const Rect& f) { glassControl(R, f, f.h / 2, hot); });
            b.add(L.label(tr("Connect to Server…"), Medium, 13, kInk));
            empty.add(b);
        }
        area.add(empty);
    } else if (entries_.empty()) {
        ui::Node& empty = L.box().absolute(0, 0).wPct(100).hPct(100).padEdge(YGEdgeTop, topPad_).center();
        std::string msg = !query_.text.empty() ? tr("No Results") : isTrash() ? tr("The Trash is empty")
            : tr("This folder is empty");
        empty.add(L.label(msg, Medium, 13, fg(0.35f)));
        area.add(empty);
    }
    area.onPaintAfter([this, scrollee, &R](const Rect& f) {
        areaW_ = f.w;
        areaRect_ = f;
        // the strip, sideways
        if (view_ == ViewGallery) maxScroll_ = std::max(0.f, 28 + entries_.size() * 80.f - 8 - f.w);
        else if (view_ == ViewColumns) maxScroll_ = std::max(0.f, scrollee->frame.h - (f.h - topPad_));
        else maxScroll_ = std::max(0.f, scrollee->frame.h - f.h);
        scroll_ = std::clamp(scroll_, 0.f, maxScroll_);
        areaH_ = f.h - topPad_;   // what is not under the toolbar
        cols_ = std::max(1, (int)((f.w - 28 + 4) / 102));
        if (revealPending_ && areaH_ > 0) {
            revealPending_ = false;
            if (lead_ >= 0) {
                ensureVisible(lead_);
                scroll_ = std::clamp(scroll_, 0.f, maxScroll_);
                redraw();
            }
        }
        if (dropHere_)   // a drag from elsewhere would land in this folder
            r().rectBorder({f.x + 4, f.y + topPad_ + 2, f.w - 8, f.h - topPad_ - 6}, 10, Color::black(0), 3.f,
                           Color{kAccent.r, kAccent.g, kAccent.b, 0.8f});
    });
    // the scroll bar, over the right edge (only when there is something to scroll)
    if (maxScroll_ > 0 && (view_ == ViewIcons || view_ == ViewList)) {
        ui::Node& bar = L.box().floating().pin(YGEdgeRight, 0).pin(YGEdgeTop, topPad_ + 2).pin(YGEdgeBottom, 2).w(16)
            .hit("vscroll");
        bar.onPaint([this, &R](const Rect& f) {
            barTrack_ = f.inset(0, 3);
            float total = areaH_ + maxScroll_;
            barKnobH_ = std::max(28.f, barTrack_.h * areaH_ / std::max(1.f, total));
            barKnobY_ = barTrack_.y + (barTrack_.h - barKnobH_) * (maxScroll_ > 0 ? scroll_ / maxScroll_ : 0);
            bool hot = hover() == "vscroll" || barDrag_;
            bool near = mouseX() >= f.x - 24 && mouseX() <= f.right() + 2 && mouseY() >= f.y && mouseY() <= f.bottom();
            float since = now() - barShownAt_;
            float a = hot || near ? 1.f : since < 0.9f ? 1.f : std::max(0.f, 1 - (since - 0.9f) / 0.3f);
            if (a > 0 && !hot && !near) animate();   // fading out
            if (a <= 0) return;
            float w = hot ? 9 : 6;
            if (hot) R.rect({f.x + 1, barTrack_.y, f.w - 2, barTrack_.h}, 7, fg(0.06f * a));   // the track
            R.rect({f.right() - w - 3.5f, barKnobY_, w, barKnobH_}, w / 2, fg((hot ? 0.48f : 0.36f) * a));
        });
        area.add(bar);
    }
    if (view_ == ViewList) {
        ui::Node& head = L.box().row().h(headH).padEdge(YGEdgeLeft, 18).padEdge(YGEdgeRight, 18).gap(8)
            .align(YGAlignCenter);
        head.add(L.box().w(17));
        auto col = [&](const std::string& name, int k, float w, int align) {
            bool on = sortKey_ == k;
            ui::Node& c = L.box().row().h(28).align(YGAlignCenter).gap(4).hit("sort:" + std::to_string(k));
            if (w > 0) c.w(w);
            else c.grow().shrink(1);
            if (align == 2) c.justify(YGJustifyFlexEnd);
            c.add(L.label(w > 0 ? ts().ellipsize(on ? Semibold : Medium, 11.5f, name, w - (on ? 13 : 0)) : name,
                          on ? Semibold : Medium, 11.5f, on ? kInk : kInk2));
            if (on) {
                ui::Node& ch = L.box().size(9, 9);
                bool desc = sortDesc_;
                ch.onPaint([this, desc](const Rect& f) {
                    symbol(f, desc ? "chevron.up" : "chevron.down", kInk2, desc ? 104 : 102);
                });
                c.add(ch);
            }
            return &c;
        };
        head.add(*col(tr("Name"), 0, 0, 0));
        head.add(*col(tr("Date Modified"), 1, colDate, 0));
        head.add(*col(tr("Size"), 2, colSize, 2));
        head.add(col(tr("Kind"), 3, colKind, 0)->margin(YGEdgeLeft, 14));
        overlay.add(head);
    }
    stack.add(area);
    stack.add(overlay);
    content.add(stack);

    ui::Node& status = L.box().row().h(26).center();
    status.onPaint([&R](const Rect& f) { R.rect({f.x, f.y, f.w, 1}, 0, kLine); });
    std::string st;
    bool rows = std::any_of(transfers_.begin(), transfers_.end(),
                            [&](const std::shared_ptr<files::Transfer>& t) {
                                return now() - shownT_[t.get()].since > 0.4f;
                            });
    if (!transfers_.empty() && !rows) {
        int n = 0;
        bool move = true;
        for (auto& t : transfers_) {
            n += t->count;
            move = move && t->move;
        }
        st = move ? trn("Moving %1 item…", "Moving %1 items…", n) : trn("Copying %1 item…", "Copying %1 items…", n);
        if (transfers_.size() == 1 && transfers_[0]->kind == "expand") st = tr("Expanding…");
        if (transfers_.size() == 1 && transfers_[0]->kind == "compress") st = tr("Compressing…");
    } else {
        long long n = (long long)entries_.size();
        std::string avail = humanBytes(freeBytes_);
        if (sel_.empty()) st = hasFree_ ? trnf(N_("%1 item, %2 available"), N_("%1 items, %2 available"), n, avail)
                                        : trn("%1 item", "%1 items", n);
        else st = hasFree_ ? trf("%1 of %2 selected, %3 available", sel_.size(), n, avail)
            : trf("%1 of %2 selected", sel_.size(), n);
        if (isComputer() && sel_.size() == 1 && entries_[*sel_.begin()].avail >= 0) {
            const FileEntry& e = entries_[*sel_.begin()];
            st = trf("“%1”: %2 available of %3", e.name, humanBytes(e.avail), humanBytes(e.size));
        }
    }
    if (deepSearch() && transfers_.empty() && sel_.size() == 1) {   // where the result is
        const FileEntry& e = entries_[*sel_.begin()];
        st = tilde(files::parentOf(e.path));
    }
    if (!connecting_.empty()) st = trf("Connecting to “%1”…", net::hostOf(connecting_));
    if (!connecting_.empty() || (!transfers_.empty() && !rows)) {   // busy: a small spinner before the words
        ui::Node& sp = L.box().size(12, 12).margin(YGEdgeRight, 6);
        sp.onPaint([this](const Rect& f) { spinner(f, fg(0.6f)); });
        status.row().align(YGAlignCenter).justify(YGJustifyCenter);
        status.add(sp);
    }
    status.add(L.label(st, Regular, 11.5f, kInk2));
    if (gChooser.on) buildPanelBar(content);
    else {
        buildTransfers(content);
        content.add(status);
    }
    root.add(content);

    if (band_.on) {   // the selection box, over the items (and clipped to where they are)
        ui::Node& box = L.box().absolute(0, 0).size(W.w, W.h);
        box.onPaint([this, &R](const Rect&) {
            const Rect& f = areaRect_;
            float top = f.y + topPad_;
            float y0 = std::max(std::min(band_.y0, band_.y1) - scroll_, top - 2),
                y1 = std::max(band_.y0, band_.y1) - scroll_;
            Rect b{std::min(band_.x0, band_.x1), y0, std::abs(band_.x1 - band_.x0), std::max(0.f, y1 - y0)};
            R.pushClip({f.x, top, f.w, f.bottom() - top});
            // grey, so it shows over selected (blue) items too
            R.rect(b, 3, fg(0.1f));
            R.rectBorder(b, 3, Color::black(0), 1.f, fg(0.38f));
            R.popClip();
        });
        root.add(box);
    }
    // the sidebar button: a round one at the sidebar's top-right corner while it shows, beside the
    // window's lights when it is away (it rides in with the sidebar; on top of the sidebar and the
    // toolbar, under sheets and alerts)
    {
        bool hot = hover() == "sidebartoggle";
        float bx = std::max(84.f, sideW - kSideInset - 36);
        ui::Node& b = L.box().absolute(bx, (toolbarH - 36) / 2).size(36, 36).center().hit("sidebartoggle");
        b.onPaint([this, &R, hot](const Rect& f) {
            capsule(R, f, hot);
            symbol(f.inset(9, 10.5f), "sidebar.left", fg(0.92f), 0);
        });
        root.add(b);
    }

    if ((connectShown_ = presence("connect", connect_.open)).visible) buildConnect(root);
    if ((loginShown_ = presence("login", login_.open)).visible) buildLogin(root);
    if (menu_.open) buildMenu(root);   // menus: no animation
    if ((alertShown_ = presence("alert", alert_.open)).visible) buildAlert(root);
}

// ---- Columns: the folders on the way here side by side, this one, then what its selection holds
ui::Node& Files::buildColumns(bool focused, const NameField& nameField, ui::Node*& scrollee) {
    auto& L = layout();
    auto& R = r();
    const float colW = 230, rowH = 22;
    bool trash = isTrash();
    ui::Node& inner = L.box().absolute(0, 0).wPct(100).hPct(100).row().padEdge(YGEdgeTop, topPad_);
    std::vector<std::string> chain = columnChain();
    int one = sel_.size() == 1 ? *sel_.begin() : -1;
    const FileEntry* pick = one >= 0 && one < (int)entries_.size() ? &entries_[one] : nullptr;
    bool nextDir = pick && pick->dir && !pick->path.empty() && pick->path[0] == '/' && !isVirtual();
    bool nextFile = pick && !pick->dir;
    float viewH = std::max(100.f, areaH_ > 0 ? areaH_ : 400.f);
    int fit = std::max(1, (int)((areaW_ > 0 ? areaW_ : 900) / colW));
    int extra = nextDir || nextFile ? 1 : 0;
    int nAnc = std::min((int)chain.size(), std::max(0, fit - 1 - extra));   // the oldest go when they don't fit
    auto column = [&](float w) -> ui::Node& {
        ui::Node& c = L.box().column().w(w).hPct(100).shrink(0).clip();
        c.onPaint([&R](const Rect& f) { R.rect({f.right() - 1, f.y + 4, 1, f.h - 8}, 0, kLine); });
        return c;
    };
    // a row of a folder that is not this one (no selection of its own: the folder open to its right is grey)
    auto plainRow = [&](const FileEntry& fe, bool open, const std::string& hid) -> ui::Node& {
        ui::Node& row = L.box().row().h(rowH).pad(8, 0).gap(6).align(YGAlignCenter).hit(hid);
        row.onPaint([&R, open](const Rect& f) { if (open) R.rect(f, 6, fg(0.12f)); });
        bool hidden = faded(fe);
        ui::Node& ic = L.box().size(16, 16);
        ic.onPaint([this, fe, trash](const Rect& f) { drawIcon(fe, f, false, !trash); });
        if (hidden) ic.fade(0.45f);
        row.add(ic);
        row.add(L.label(fe.name, Regular, 13, hidden ? fg(0.42f) : kInk).grow().shrink(1));
        if (fe.dir) {
            ui::Node& ch = L.box().size(8, 10);
            ch.onPaint([this](const Rect& f) { symbol(f, "chevron.right", fg(0.4f), 108); });
            row.add(ch);
        }
        return row;
    };
    for (size_t k = chain.size() - nAnc; k < chain.size(); k++) {
        const auto& items = listing(chain[k]);
        std::string next = k + 1 < chain.size() ? chain[k + 1] : cwd_;
        ui::Node& col = column(colW);
        ui::Node& list = L.box().column().pad(6, 4);
        int hi = -1;
        for (size_t j = 0; j < items.size(); j++)
            if (items[j].path == next) hi = (int)j;
        list.relative(0, -std::max(0.f, (hi + 1) * rowH + 8 - viewH));   // the open folder stays in sight
        for (size_t j = 0; j < items.size(); j++)
            list.add(plainRow(items[j], (int)j == hi, "col:" + std::to_string(k) + ":" + std::to_string(j)));
        col.add(list);
        inner.add(col);
    }
    // this folder: selection, renaming, dragging as in the list
    ui::Node& cur = column(colW);
    ui::Node& list = L.box().column().pad(6, 4).padEdge(YGEdgeBottom, 8);
    list.relative(0, -scroll_);
    list.key("columns:" + cwd_ + "?" + query_.text, 0);
    for (size_t i = 0; i < entries_.size(); i++) {
        const FileEntry fe = entries_[i];
        bool sel = sel_.count((int)i) > 0, on = focused, target = dropItem_ == (int)i;
        ui::Node& row = L.box().row().h(rowH).pad(8, 0).gap(6).align(YGAlignCenter).hit("item:" + std::to_string(i));
        row.key(entryKey(fe));
        row.onPaint([&R, sel, on, target](const Rect& f) {
            if (sel) R.rect(f, 6, on ? kAccent : fg(0.16f));
            if (target)
                R.rectBorder(f, 6, Color{kAccent.r, kAccent.g, kAccent.b, sel ? 0.f : 0.18f}, 2.f,
                             sel ? Color::white(0.9f) : kAccent);
        });
        bool hidden = faded(fe);
        ui::Node& ic = L.box().size(16, 16);
        ic.onPaint([this, fe, trash](const Rect& f) { drawIcon(fe, f, false, !trash); });
        if (hidden) ic.fade(0.45f);
        row.add(ic);
        if ((int)i == renaming_) row.add(nameField((int)i, 13, 0, 0).grow().shrink(1));
        else row.add(L.label(fe.name, Regular, 13,
                             sel && on ? Color::white() : !enabled(fe) ? fg(0.3f) : hidden ? fg(0.42f) : kInk)
                         .grow().shrink(1));
        if (fe.dir) {
            ui::Node& ch = L.box().size(8, 10);
            bool white = sel && on;
            ch.onPaint([this, white](const Rect& f) {
                symbol(f, "chevron.right", white ? Color::white(0.9f) : fg(0.4f), 108);
            });
            row.add(ch);
        }
        list.add(row);
    }
    cur.add(list);
    inner.add(cur);
    scrollee = &list;
    // what the selection holds: a folder's files, or a file's preview
    if (nextDir) {
        const auto& items = listing(pick->path);
        ui::Node& col = column(colW);
        ui::Node& nl = L.box().column().pad(6, 4);
        for (size_t j = 0; j < items.size(); j++) nl.add(plainRow(items[j], false, "colnext:" + std::to_string(j)));
        if (items.empty()) nl.add(L.label(tr("Empty folder"), Regular, 12, fg(0.35f), 1).h(30));
        col.add(nl);
        inner.add(col);
    } else if (nextFile) {
        const FileEntry fe = *pick;
        ui::Node& col = L.box().column().grow().shrink(1).hPct(100).align(YGAlignCenter).pad(18, 18).gap(3);
        float side = std::clamp((areaW_ - (nAnc + 1) * colW) - 60, 96.f, 260.f);
        ui::Node& pic = L.box().size(side, side).margin(YGEdgeBottom, 10);
        pic.onPaint([this, fe, trash](const Rect& f) { drawIcon(fe, f, true, !trash); });
        col.add(pic);
        for (auto& l : wrapText(Semibold, 13, fe.name, std::max(120.f, side + 40)))
            col.add(L.label(l, Semibold, 13, kInk, 1).h(17));
        std::string kind = kindOf(fe);
        std::string size = fe.avail >= 0 ? " — " + trf("%1 available of %2", humanBytes(fe.avail), humanBytes(fe.size))
                           : fe.app >= 0 || fe.type.rfind("x-sphere/", 0) == 0 ? "" : " — " + humanBytes(fe.size);
        col.add(L.label(kind + size, Regular, 12, kInk2, 1).h(16).margin(YGEdgeTop, 2));
        if (fe.mtime) col.add(L.label(trf("Modified %1", dateOf(fe.mtime)), Regular, 12, kInk2, 1).h(16));
        inner.add(col);
    }
    return inner;
}

// ---- Gallery: the selected file big, the folder's files in a strip under it
ui::Node& Files::buildGallery(bool focused, ui::Node*& scrollee) {
    auto& L = layout();
    auto& R = r();
    bool trash = isTrash();
    ui::Node& inner = L.box().absolute(0, 0).wPct(100).hPct(100).column().padEdge(YGEdgeTop, topPad_);
    int cur = lead_ >= 0 && lead_ < (int)entries_.size() ? lead_ : !sel_.empty() ? *sel_.begin() : entries_.empty()
        ? -1 : 0;
    ui::Node& stage = L.box().column().grow().shrink(1).align(YGAlignCenter).pad(24, 14).gap(3);
    if (cur >= 0) {
        const FileEntry fe = entries_[cur];
        ui::Node& pic = L.box().grow().shrink(1).alignSelf(YGAlignStretch).margin(YGEdgeBottom, 8);
        bool hidden = faded(fe);
        pic.onPaint([this, fe, trash](const Rect& f) {
            float s = std::min({f.w, f.h, 520.f});
            drawIcon(fe, {std::round(f.cx() - s / 2), std::round(f.cy() - s / 2), s, s}, true, !trash);
        });
        if (hidden) pic.fade(0.45f);
        stage.add(pic);
        stage.add(L.label(fe.name, Semibold, 15, kInk, 1).h(20).alignSelf(YGAlignStretch));
        std::string kind = kindOf(fe);
        std::string size = fe.avail >= 0 ? " — " + trf("%1 available of %2", humanBytes(fe.avail), humanBytes(fe.size))
                           : fe.dir || fe.app >= 0 || fe.type.rfind("x-sphere/", 0) == 0 ? ""
                               : " — " + humanBytes(fe.size);
        std::string date = fe.mtime ? " — " + dateOf(fe.mtime) : "";
        stage.add(L.label(kind + size + date, Regular, 12, kInk2, 1).h(16).alignSelf(YGAlignStretch));
    }
    inner.add(stage);
    ui::Node& band = L.box().h(96).clip().shrink(0);
    band.onPaint([&R](const Rect& f) { R.rect({f.x + 8, f.y, f.w - 16, 1}, 0, kLine); });
    ui::Node& strip = L.box().row().h(96).pad(14, 12).gap(8).align(YGAlignCenter);
    strip.relative(-scroll_, 0);
    strip.key("gallery:" + cwd_ + "?" + query_.text, 0);
    for (size_t i = 0; i < entries_.size(); i++) {
        const FileEntry fe = entries_[i];
        bool sel = sel_.count((int)i) > 0, on = focused, target = dropItem_ == (int)i;
        ui::Node& cell = L.box().size(72, 72).shrink(0).hit("item:" + std::to_string(i));
        cell.key(entryKey(fe));
        bool hidden = faded(fe);
        cell.onPaint([this, &R, fe, sel, on, target, trash, hidden](const Rect& f) {
            if (sel) R.rectBorder(f, 10, Color{kAccent.r, kAccent.g, kAccent.b, on ? 0.18f : 0.f}, 2.5f,
                                  on ? kAccent : fg(0.3f));
            else if (target) R.rectBorder(f, 10, Color{kAccent.r, kAccent.g, kAccent.b, 0.18f}, 2.f, kAccent);
            float op = R.opacity();
            if (hidden) R.setOpacity(op * 0.45f);
            drawIcon(fe, f.inset(7), true, !trash);
            if (hidden) R.setOpacity(op);
        });
        strip.add(cell);
    }
    band.add(strip);
    inner.add(band);
    scrollee = &strip;
    return inner;
}

void Files::buildMenu(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.add(L.box().absolute(0, 0).size(W.w, W.h).hit("dismiss"));
    const float itemH = 22, sepH = 11;
    // what shows: ⌥ held swaps in the Option items (OptAlternate) and adds the OptOnly ones
    bool alt = optionHeld();
    std::vector<size_t> shown;
    for (size_t i = 0; i < menu_.items.size(); i++) {
        int o = menu_.items[i].option;
        if (o == MenuEntry::OptOnly) {
            if (alt) shown.push_back(i);
        } else if (o == MenuEntry::OptAlternate) {
            if (alt && !shown.empty()) shown.back() = i;
        } else {
            shown.push_back(i);
        }
    }
    float w = 0, h = 12;
    for (auto& c : menu_.items)   // all of them: the menu keeps its width as ⌥ comes and goes
        if (!c.sep) w = std::max(w, ts().measure(c.header ? Semibold : Regular, c.header ? 11 : 13, c.label));
    for (size_t i : shown) h += menu_.items[i].sep ? sepH : itemH;
    bool icons = std::any_of(menu_.items.begin(), menu_.items.end(), [](const CItem& c) {
        return !c.sym.empty() || c.app >= 0;
    });
    w = std::max(w + 52 + (icons ? 24 : 0), 180.f);
    float x = std::clamp(menu_.x - W.x, 8.f, W.w - w - 8);
    float y = menu_.y - W.y;
    if (y + h > W.h - 8) y = std::max(8.f, y - h);   // opens upwards near the bottom
    ui::Node& menu = L.box().absolute(x, y).size(w, h).column().pad(6);
    menu.onPaint([&R](const Rect& f) {
        popoverGlass(R, f, kMenuR);
    });
    for (size_t i : shown) {
        const CItem& c = menu_.items[i];
        if (c.sep) {
            ui::Node& s = L.box().h(sepH);
            s.onPaint([&R](const Rect& f) { R.rect({f.x + 10, f.cy(), f.w - 20, 1}, 0, fg(0.12f)); });
            menu.add(s);
            continue;
        }
        std::string hid = c.header || c.disabled ? "" : "cm:" + std::to_string(i);
        bool hot = !hid.empty() && hover() == hid;
        bool checked = c.checked;
        ui::Node& it = L.box().row().h(itemH).align(YGAlignCenter).hit(hid.empty() ? "dismiss" : hid);
        it.onPaint([this, &R, hot, checked](const Rect& f) {
            if (hot) R.rect(f, kMenuHiR, kMenuAccent);
            if (checked) symbol({f.x + 7, f.cy() - 5.5f, 12, 11}, "checkmark", hot ? Color::white() : kInk, 0);
        });
        it.add(L.box().w(24));
        Color col = c.header ? fg(0.45f) : c.disabled ? fg(0.3f) : hot ? Color::white() : kInk;
        if (icons && !c.header) {   // the icon column (a header starts in it: what follows is under it)
            ui::Node& ic = L.box().size(16, 16).margin(YGEdgeRight, 8);
            if (c.app >= 0) {
                FileEntry fe;
                fe.app = c.app;
                ic.onPaint([this, fe, &R, dis = c.disabled](const Rect& f) {
                    float op = R.opacity();
                    if (dis) R.setOpacity(op * 0.4f);
                    drawIcon(fe, f.inset(-1), false);
                    R.setOpacity(op);
                });
            } else if (!c.sym.empty()) {
                std::string s = c.sym;
                Color ink = c.disabled ? fg(0.3f) : hot ? Color::white() : fg(0.7f);
                ic.onPaint([this, s, ink](const Rect& f) { symbol(f.inset(1), s, ink, 0); });
            }
            it.add(ic);
        }
        it.add(L.label(c.label, c.header ? Semibold : Regular, c.header ? 11 : 13, col));
        menu.add(it);
    }
    root.add(menu);
}

} // namespace filesapp
