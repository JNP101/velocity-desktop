// Disk Utility: building the window (sidebar, the disk's details, pop-up menus, sheets)
#include "diskutil.h"

namespace diskutil {

// ======================================================================= building

void DiskUtility::build(ui::Node& root, bool focused) {
    if (items_.empty()) rebuildItems();
    auto& L = layout();
    auto& R = r();
    const float toolbarH = 52;
    const Rect W = window();
    root.row().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });
    root.add(L.box().absolute(0, 0).size(W.w, toolbarH).hit("title"));
    buildSidebar(root, focused, toolbarH);

    Target t = target();
    ui::Node& content = L.box().column().grow().shrink(1);
    ui::Node& stack = L.box().grow().shrink(1);
    // the details scroll under the floating toolbar
    ui::Node& view = L.box().absolute(0, 0).wPct(100).hPct(100).clip().hit("main");
    mainScroll_ = std::clamp(mainScroll_, 0.f, mainMax_);
    ui::Node& col = L.box().column().shift(0, -std::round(mainScroll_)).padEdge(YGEdgeTop, toolbarH + 10).pad(22, 0)
                        .padEdge(YGEdgeBottom, 24).gap(16);
    col.key("main:" + sel_, 0);
    buildMain(col, t);
    view.add(col);
    view.onPaintAfter([this, &col](const Rect& f) {
        mainMax_ = std::max(0.f, col.frame.h - f.h);
        if (mainScroll_ > mainMax_) {
            mainScroll_ = mainMax_;
            redraw();
        }
    });
    stack.add(view);
    ui::Node& overlay = L.box().absolute(0, 0).wPct(100).h(toolbarH).column();
    overlay.onPaint([&R](const Rect& f) {
        scrollEdge(R, {f.x, f.y, f.w, f.h + 8}, kContent, 0);
        R.captureBackdrop();
    });
    ui::Node& tb = L.box().row().h(toolbarH).padEdge(YGEdgeLeft, 10).padEdge(YGEdgeRight, 12).gap(10)
        .align(YGAlignCenter).hit("title");
    buildToolbar(tb, t);
    overlay.add(tb);
    stack.add(overlay);
    content.add(stack);
    root.add(content);

    sheetP_ = presence("sheet", sheet_.open);
    if (sheetP_.visible) buildSheet(root);
    infoP_ = presence("info", infoOpen_);
    if (infoP_.visible) buildInfoSheet(root);
    pedP_ = presence("ped", ped_.open);
    if (pedP_.visible) buildPartEd(root);
    if (popup_.open) buildPopup(root);   // over its sheet
}

void DiskUtility::buildSidebar(ui::Node& root, bool focused, float toolbarH) {
    auto& L = layout();
    auto& R = r();
    const float sideW = 248;
    ui::Node& sideOuter = L.box().w(sideW).pad(kSideInset);
    ui::Node& panel = L.box().column().grow().shrink(1).padEdge(YGEdgeTop, toolbarH - kSideInset);
    bool see = seeThrough();
    panel.onPaint([&R, focused, see](const Rect& f) { sidebarPanel(R, f, focused, see); });
    ui::Node& sv = L.box().column().grow().shrink(1).clip().hit("sidebar");
    sideScroll_ = std::min(sideScroll_, sideMax_);
    ui::Node& side = L.box().column().shift(0, -std::round(sideScroll_)).padEdge(YGEdgeBottom, 8).padEdge(YGEdgeLeft, 6)
                         .padEdge(YGEdgeRight, 6);
    side.key("sidebar", 0);
    std::set<std::string> hidden;
    bool firstHeader = true;
    for (size_t i = 0; i < items_.size(); i++) {
        const Item& it = items_[i];
        if (it.kind == K::Header) {
            ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter)
                .margin(YGEdgeTop, firstHeader ? 2 : 13);
            hd.key(it.key);
            hd.add(L.label(it.label, Semibold, 11, fg(0.38f)));
            side.add(hd);
            firstHeader = false;
            continue;
        }
        if (!it.parent.empty() && (folded_.count(it.parent) || hidden.count(it.parent))) {
            hidden.insert(it.key);
            continue;
        }
        std::string hid = "side:" + std::to_string(i);
        bool sel = it.key == sel_, hot = hover() == hid;
        ui::Node& row = L.box().row().h(28).padEdge(YGEdgeLeft, 4 + it.depth * 16).padEdge(YGEdgeRight, 6).gap(6)
                            .align(YGAlignCenter).hit(hid);
        row.key("i:" + it.key);
        row.onPaint([&R, sel, hot, focused](const Rect& f) {
            Rect r = f.inset(0, 1);
            if (sel) R.rect(r, 9, focused ? Color{kAccent.r, kAccent.g, kAccent.b, 0.9f} : fg(0.12f));
            else if (hot) R.rect(r, 9, kHover);
        });
        // the disclosure triangle
        ui::Node& tri = L.box().size(12, 12).hit(it.kids ? "fold:" + std::to_string(i) : "");
        if (it.kids) {
            bool open = !folded_.count(it.key);
            bool white = sel && focused;
            tri.onPaint([this, open, white](const Rect& f) {
                symbol(f.inset(2), open ? "chevron.down" : "chevron.right", white ? Color::white(0.85f) : fg(0.45f),
                       open ? 102 : 107);
            });
        }
        row.add(tri);
        ui::Node& ic = L.box().size(18, 18);
        std::string sym = it.sym;
        bool white = sel && focused;
        ic.onPaint([this, sym, white](const Rect& f) {
            symbol(f.inset(1), sym, white ? Color::white() : kAccent, 116);
        });
        if (it.dim) ic.fade(0.5f);
        row.add(ic);
        Color tc = white ? Color::white() : it.dim ? fg(0.5f) : kInk;
        row.add(L.label(it.label, it.depth ? Regular : Medium, 13, tc).shrink(1).grow());
        if (busy_ == it.key) {
            ui::Node& sp = L.box().size(14, 14);
            sp.onPaint([this, white](const Rect& f) { spinner(f, white ? Color::white(0.8f) : fg(0.55f)); });
            row.add(sp);
        } else if (it.kind == K::Disk) {
            const dk::Disk* d = nullptr;
            for (auto& x : dk::state().disks)
                if ("d:" + x.id == it.key) d = &x;
            if (d && (d->ejectable || d->removable || d->canPowerOff)) {
                std::string eid = "eject:" + std::to_string(i);
                bool ehot = hover() == eid;
                ui::Node& ej = L.box().size(20, 20).center().hit(eid);
                ej.onPaint([this, &R, ehot, white](const Rect& f) {
                    if (ehot) R.rect(f, 10, white ? Color::white(0.2f) : fg(0.10f));
                    symbol(f.inset(5, 5.5f), "eject.fill", white ? Color::white(0.9f) : fg(ehot ? 0.75f : 0.45f), 0);
                });
                row.add(ej);
            }
        }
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
    sideOuter.add(panel);
    root.add(sideOuter);
}

void DiskUtility::buildToolbar(ui::Node& tb, const Target& t) {
    auto& L = layout();
    auto& R = r();
    ui::Node& title = L.box().column().grow().shrink(1).justify(YGJustifyCenter).margin(YGEdgeRight, 6);
    title.add(L.label(tr("Disk Utility"), kTitleFont, 15, kInk).shrink(1));
    title.add(L.label(t.kind == K::Header ? "" : titleOf(t), Regular, 11, kInk2).shrink(1));
    tb.add(title);
    struct Btn { const char* hit; const char* sym; int glyph; bool en; const char* tip; };
    auto group = [&](std::vector<Btn> bs) {
        ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
        c.onPaint([&R](const Rect& f) { capsule(R, f); });
        for (auto& b : bs) {
            std::string hid = b.hit, sym = b.sym;
            int glyph = b.glyph;
            bool en = b.en, hot = hover() == hid && en;
            ui::Node& n = L.box().size(40, 30).center().hit(en ? hid : "");
            n.onPaint([this, &R, sym, glyph, en, hot](const Rect& f) {
                if (hot) R.rect(f, 15, fg(0.09f));
                symbol(f.inset(11, 7.5f), sym, fg(en ? 0.92f : 0.28f), glyph);
            });
            c.add(n);
        }
        tb.add(c);
    };
    bool mounted = isMounted(t);
    bool luks = t.kind == K::Volume && t.vol->fs == "crypto_LUKS";
    const char* mountSym = luks ? (t.vol->clearId.empty() ? "lock.open" : "lock") : mounted ? "eject.fill"
        : "arrow.down.circle";
    group({{"tb:add", "plus", 0, canAdd(t), ""}, {"tb:del", "minus", 0, canDelete(t), ""}});
    group({{"tb:aid", "stethoscope", 0, canFirstAid(t), ""},
           {"tb:part", "chart.pie", 0, canPartition(t), ""},
           {"tb:erase", "eraser", 0, canErase(t), ""}});
    group({{"tb:mount", mountSym, 0, canMount(t), ""}, {"tb:info", "info.circle", 106, t.kind != K::Header, ""}});
}

void DiskUtility::buildMain(ui::Node& col, const Target& t) {
    auto& L = layout();
    auto& R = r();
    if (t.kind == K::Header) {
        ui::Node& e = L.box().h(300).center().column().gap(6);
        e.add(L.label(tr("No Disks"), Medium, 15, fg(0.4f)));
        if (!dk::state().udisks && !dk::fake()) e.add(L.label(tr("UDisks2 isn't running."), Regular, 12, fg(0.35f)));
        col.add(e);
        return;
    }
    // ---- the header: what it is, and how big
    ui::Node& head = L.box().row().align(YGAlignCenter).gap(14);
    ui::Node& ic = L.box().size(56, 56);
    std::string sym = symOf(t), icon = iconOf(t);
    ic.onPaint([this, &R, sym, icon](const Rect& f) {
        if (!icon.empty())
            if (gfx::Texture t = themeIcon(icon)) {
                R.image(f.inset(-f.w * 0.10f), t.id, 0);
                return;
            }
        R.rect(f, 14, fg(0.06f));
        symbol(f.inset(12), sym, kAccent, 116);
    });
    head.add(ic);
    ui::Node& names = L.box().column().grow().shrink(1).gap(3);
    names.add(L.label(titleOf(t), kTitleFont, 19, kInk).shrink(1));
    names.add(L.label(subtitleOf(t), Regular, 12, kInk2).shrink(1));
    head.add(names);
    u64 size = t.kind == K::Disk ? t.disk->size : t.kind == K::Volume ? t.vol->size : t.kind == K::VG ? t.vg->size
             : t.kind == K::LV ? t.lv->size : t.kind == K::Pool ? t.pool->size : t.ds->used + t.ds->avail;
    ui::Node& big = L.box().column().align(YGAlignFlexEnd).gap(2);
    big.add(L.label(sizeStr(size), Semibold, 19, kInk));
    std::string cap;
    if (t.kind == K::Disk) {
        int n = 0;
        for (auto& v : t.disk->vols) n += v.kind != dk::VKind::Free;
        cap = n == 1 ? tr("One volume") : n ? trf("Shared by %1 volumes", std::to_string(n)) : tr("No Volumes");
    } else if (t.kind == K::VG) {
        cap = trf("Shared by %1 volumes", std::to_string(t.vg->lvs.size()));
    } else if (t.kind == K::Pool) {
        cap = trf("Shared by %1 datasets", std::to_string(t.pool->datasets.size()));
    }
    if (!cap.empty()) big.add(L.label(cap, Medium, 10.5f, kInk2));
    head.add(big);
    col.add(head);

    buildBar(col, t);
    if (t.kind == K::Disk) buildPartList(col, *t.disk);
    buildInfo(col, t);
    buildActions(col, t);

    // what this machine can't do yet
    auto note = [&](const std::string& s) {
        ui::Node& n = L.box().row().gap(8).pad(12, 10).align(YGAlignCenter);
        n.onPaint([&R](const Rect& f) { R.rect(f, 10, Color{1.f, 0.62f, 0.04f, 0.12f}); });
        ui::Node& w = L.box().size(16, 16);
        w.onPaint([this](const Rect& f) { symbol(f, "exclamationmark.triangle.fill", Color::rgb(255, 159, 10), 0); });
        n.add(w);
        n.add(L.label(s, Regular, 12, kInk).shrink(1));
        col.add(n);
    };
    const auto& st = dk::state();
    if (t.kind == K::Volume && t.vol->fs == "LVM2_member" && !st.lvmModule)
        note(tr("LVM isn't available: install udisks2-lvm2 (and lvm2) to see and manage its volume group."));
    if (t.kind == K::Volume && t.vol->fs == "zfs_member" && !st.zfsTools)
        note(tr("ZFS isn't available: install zfs-utils to see and manage its pool."));
    if (t.kind == K::Volume && t.vol->system)
        note(tr("This volume is in use by the system: it can't be erased, partitioned or unmounted while Velocity OS runs from it."));
}

void DiskUtility::buildBar(ui::Node& col, const Target& t) {
    auto& L = layout();
    auto& R = r();
    struct Part { std::string label; u64 size; Color c; std::string key; };
    std::vector<Part> parts;
    u64 total = 0;
    auto usage = [&](bool has, u64 used, u64 avail, u64 size) {
        total = size;
        if (has) {
            parts.push_back({tr("Used"), used, kAccent, ""});
            u64 other = size > used + avail ? size - used - avail : 0;
            if (other > size / 200) parts.push_back({tr("Reserved"), other, fg(0.35f), ""});
            parts.push_back({tr("Free"), avail, freeColor(), ""});
        } else {
            parts.push_back({tr("Not mounted: usage unknown"), size, fg(0.18f), ""});
        }
    };
    switch (t.kind) {
    case K::Disk: {
        total = t.disk->size;
        int i = 0;
        for (auto& v : t.disk->vols) {
            if (v.kind == dk::VKind::Extended) continue;
            if (v.kind == dk::VKind::Free) parts.push_back({tr("Free Space"), v.size, freeColor(), ""});
            else parts.push_back({v.name(), v.size, segColor(i++), "v:" + v.id});
        }
        if (parts.empty()) parts.push_back({tr("Unallocated"), total, freeColor(), ""});
        break;
    }
    case K::Volume: {
        const auto& v = *t.vol;
        bool clear = !v.clearId.empty();
        usage(clear ? v.clearUsage : v.hasUsage, clear ? v.clearUsed : v.used, clear ? v.clearAvail : v.avail, v.size);
        break;
    }
    case K::VG: {
        total = t.vg->size;
        int i = 0;
        for (auto& l : t.vg->lvs) parts.push_back({l.name, l.size, segColor(i++), "l:" + l.id});
        if (t.vg->free) parts.push_back({tr("Free"), t.vg->free, freeColor(), ""});
        break;
    }
    case K::LV: usage(t.lv->hasUsage, t.lv->used, t.lv->avail, t.lv->size); break;
    case K::Pool: {
        total = t.pool->size;
        int i = 0;
        u64 shown = 0;
        for (auto& d : t.pool->datasets) {
            if (d.name == t.pool->name || std::count(d.name.begin(), d.name.end(), '/') != 1) continue;
            parts.push_back({d.name.substr(d.name.find('/') + 1), d.used, segColor(i++), "s:" + d.name});
            shown += d.used;
        }
        if (t.pool->alloc > shown) parts.push_back({tr("Other"), t.pool->alloc - shown, fg(0.35f), ""});
        parts.push_back({tr("Free"), t.pool->free, freeColor(), ""});
        break;
    }
    case K::Dataset: usage(true, t.ds->used, t.ds->avail, t.ds->used + t.ds->avail); break;
    default: return;
    }
    if (!total) return;
    // the bar: each part at least a sliver
    ui::Node& bar = L.box().h(26).wPct(100);
    std::vector<std::pair<Part, int>> segs;
    for (size_t i = 0; i < parts.size(); i++) segs.push_back({parts[i], (int)i});
    std::string selKey = sel_;
    bar.onPaint([&R, segs, total, selKey](const Rect& f) {
        R.rect(f, 7, fg(0.06f));
        float x = f.x, minW = 4;
        float fixed = 0;
        for (auto& s : segs) fixed += std::max(minW, f.w * (float)((double)s.first.size / total));
        float k = fixed > f.w ? f.w / fixed : 1;
        R.pushClip(f);
        for (size_t i = 0; i < segs.size(); i++) {
            float w = std::max(minW, f.w * (float)((double)segs[i].first.size / total)) * k;
            Rect s{x, f.y, i + 1 == segs.size() ? f.right() - x : w, f.h};
            Rect in = s.inset(i ? 1 : 0, 0);
            R.rect(in, 0, segs[i].first.c);
            x += w;
        }
        R.popClip();
        R.rectBorder(f, 7, Color::black(0), 1, fg(0.12f));
    });
    col.add(bar);
    // the legend
    ui::Node& leg = L.box().row().wrap().gap(18).margin(YGEdgeTop, -6);
    for (size_t i = 0; i < parts.size() && i < 12; i++) {
        const Part& p = parts[i];
        std::string hid = p.key.empty() ? "" : "pick:" + p.key;
        ui::Node& it = L.box().row().gap(7).align(YGAlignFlexStart).hit(hid).margin(YGEdgeBottom, 4);
        ui::Node& dot = L.box().size(10, 10).margin(YGEdgeTop, 3);
        Color c = p.c;
        dot.onPaint([&R, c](const Rect& f) {
            R.rect(f, 3, c);
            R.rectBorder(f, 3, Color::black(0), 1, fg(0.15f));
        });
        it.add(dot);
        ui::Node& tx = L.box().column();
        bool hot = !hid.empty() && hover() == hid;
        tx.add(L.label(ts().ellipsize(Medium, 12, p.label, 180), Medium, 12, hot ? kAccent : kInk));
        tx.add(L.label(sizeStr(p.size), Regular, 11, kInk2));
        it.add(tx);
        leg.add(it);
    }
    col.add(leg);
}

void DiskUtility::buildPartList(ui::Node& col, const dk::Disk& d) {
    auto& L = layout();
    auto& R = r();
    if (d.vols.empty()) return;
    ui::Node& box = L.box().column().pad(6, 4);
    box.onPaint([&R](const Rect& f) { R.rect(f, 12, fg(0.045f)); });
    auto row = [&](std::vector<std::pair<std::string, float>> cells, bool header, const std::string& hid, bool sel, Color dot) {
        bool hot = !hid.empty() && hover() == hid;
        ui::Node& r = L.box().row().h(header ? 24 : 28).pad(8, 0).gap(10).align(YGAlignCenter).hit(hid);
        r.onPaint([&R, hot, sel](const Rect& f) {
            if (sel) R.rect(f, 7, Color{kAccent.r, kAccent.g, kAccent.b, 0.22f});
            else if (hot) R.rect(f, 7, kHover);
        });
        ui::Node& dt = L.box().size(10, 10);
        if (dot.a > 0) dt.onPaint([&R, dot](const Rect& f) { R.rect(f, 3, dot); });
        r.add(dt);
        for (size_t i = 0; i < cells.size(); i++) {
            ui::Node& c = L.box().shrink(1);
            if (cells[i].second > 0) c.w(cells[i].second);
            else c.grow();
            if (i + 1 == cells.size()) c.align(YGAlignFlexEnd);
            c.add(L.label(cells[i].first, header ? Semibold : Regular, header ? 11 : 12.5f, header ? kInk2 : kInk,
                          i + 1 == cells.size() ? 2 : 0).shrink(1));
            r.add(c);
        }
        box.add(r);
    };
    row({{tr("Name"), 0}, {tr("Device"), 90}, {tr("Format"), 150}, {tr("Mount Point"), 130}, {tr("Size"), 80}}, true,
        "", false,
        Color::black(0));
    int i = 0;
    for (auto& v : d.vols) {
        if (v.kind == dk::VKind::Extended) continue;
        if (v.kind == dk::VKind::Free) {
            row({{tr("Free Space"), 0}, {"", 90}, {"", 150}, {"", 130}, {sizeStr(v.size), 80}}, false, "", false,
                freeColor());
            continue;
        }
        std::string fs = v.fs == "crypto_LUKS" && !v.clearFs.empty() ? fsName(v.clearFs) + " 🔒"
            : fsName(v.fs, v.fsVersion);
        std::string mp = !v.clearMounts.empty() ? v.clearMounts[0] : !v.mounts.empty() ? v.mounts[0] : v.swapOn
            ? "[SWAP]" : "";
        row({{v.name().empty() ? tr("Untitled") : v.name(), 0}, {v.device.substr(v.device.rfind('/') + 1), 90},
             {fs, 150},
             {mp, 130}, {sizeStr(v.size), 80}},
            false, "pick:v:" + v.id, false, segColor(i++));
    }
    col.add(box);
}

void DiskUtility::buildInfo(ui::Node& col, const Target& t) {
    auto& L = layout();
    auto& R = r();
    auto info = infoOf(t, false);
    if (info.empty()) return;
    ui::Node& box = L.box().column().pad(14, 4);
    box.onPaint([&R](const Rect& f) { R.rect(f, 12, fg(0.045f)); });
    for (size_t i = 0; i < info.size(); i += 2) {
        ui::Node& r = L.box().row().h(30).align(YGAlignCenter).gap(16);
        if (i + 2 < info.size())
            r.onPaint([&R](const Rect& f) { R.rect({f.x, f.bottom() - 0.5f, f.w, 1}, 0, kLine); });
        for (size_t k = i; k < i + 2; k++) {
            ui::Node& cell = L.box().row().w(0).grow().shrink(1).align(YGAlignCenter).gap(8);
            if (k < info.size()) {
                cell.add(L.label(info[k].first + ":", Medium, 12, kInk2));
                cell.add(L.label(info[k].second, Regular, 12, kInk, 2).grow().shrink(1));
            }
            r.add(cell);
        }
        box.add(r);
    }
    col.add(box);
}

void DiskUtility::buildActions(ui::Node& col, const Target& t) {
    auto& L = layout();
    auto& R = r();
    std::vector<std::pair<std::string, std::string>> acts;   // hit, label
    switch (t.kind) {
    case K::Disk:
        if (canPartition(t)) acts.push_back({"tb:part", tr("Partition…")});
        if (canErase(t)) acts.push_back({"tb:erase", tr("Erase…")});
        if (canEject(t)) acts.push_back({"act:eject", tr("Eject")});
        break;
    case K::Volume:
        if (t.vol->fs == "crypto_LUKS")
            acts.push_back({t.vol->clearId.empty() ? "act:unlock" : "act:lock",
                            t.vol->clearId.empty() ? tr("Unlock…") : tr("Lock")});
        if (labelOk(t.vol->clearId.empty() ? t.vol->fs : t.vol->clearFs) && t.vol->fs != "LVM2_member" &&
            t.vol->fs != "zfs_member")
            acts.push_back({"act:rename", tr("Rename…")});
        if (t.vol->fs == "LVM2_member" && !t.vol->vg.empty()) acts.push_back({"act:showvg", tr("Show Volume Group")});
        if (t.vol->fs == "zfs_member" && !t.vol->pool.empty()) acts.push_back({"act:showpool", tr("Show Pool")});
        if (t.vol->kind == dk::VKind::Partition && !t.vol->system && t.vol->fs != "LVM2_member" &&
            t.vol->fs != "zfs_member" &&
            t.vol->fs != "crypto_LUKS" && !t.vol->mounted() && !t.vol->swapOn &&
            dk::state().lvmModule)
            acts.push_back({"act:newvg", tr("Use for a Volume Group…")});
        break;
    case K::VG:
        acts.push_back({"tb:add", tr("New Logical Volume…")});
        acts.push_back({"tb:del", tr("Delete Volume Group…")});
        break;
    case K::LV:
        acts.push_back({"act:resizelv", tr("Resize…")});
        acts.push_back({"act:activate", t.lv->active ? tr("Deactivate") : tr("Activate")});
        if (!t.lv->fs.empty() && labelOk(t.lv->fs)) acts.push_back({"act:rename", tr("Rename…")});
        break;
    case K::Pool:
        acts.push_back({"tb:add", tr("New Dataset…")});
        acts.push_back({"act:scrub", tr("Scrub")});
        break;
    case K::Dataset:
        acts.push_back({"tb:add", tr("New Dataset…")});
        acts.push_back({"act:snapshot", tr("Take Snapshot")});
        break;
    default: break;
    }
    if (acts.empty()) return;
    ui::Node& row = L.box().row().gap(10).wrap();
    // the capsules are lenses over this page: capture it now. (The toolbar's capture comes later in
    // the frame, so without this they would refract the last frame, themselves included, and the
    // glass's saturation would build up frame after frame.)
    row.onPaint([&R](const Rect&) { R.captureBackdrop(); });
    for (auto& [hid, label] : acts) {
        bool hot = hover() == hid;
        float w = ts().measure(Medium, 12.5f, label) + 30;
        ui::Node& b = L.box().h(30).w(w).center().hit(hid);
        b.onPaint([&R, hot](const Rect& f) { glassControl(R, f, f.h / 2, hot); });
        b.add(L.label(label, Medium, 12.5f, kInk));
        row.add(b);
    }
    col.add(row);
}

// ---- the popup menu of a choice field
void DiskUtility::buildPopup(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.add(L.box().absolute(0, 0).size(W.w, W.h).hit("dismiss"));
    const float itemH = 24;
    float w = 0;
    for (auto& o : popup_.options) w = std::max(w, ts().measure(Regular, 13, o));
    w = std::max(w + 48, popup_.anchor.w + 14);
    float h = std::min(popup_.options.size() * itemH + 12, W.h - 16);
    float y = std::clamp(popup_.anchor.y - 6 - std::max(0, popup_.sel) * itemH, W.y + 8, W.bottom() - h - 8);
    float x = std::clamp(popup_.anchor.x - 24, W.x + 8, W.right() - w - 8);
    ui::Node& menu = L.box().absolute(x - W.x, y - W.y).size(w, h).column().pad(6).clip();
    menu.onPaint([&R](const Rect& f) { popoverGlass(R, f, kMenuR); });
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
        menu.add(it);
    }
    root.add(menu);
}

// ---- sheets
void DiskUtility::openSheet(Sheet s) {
    s.open = true;
    s.focus = -1;
    for (size_t i = 0; i < s.fields.size(); i++)
        if ((s.fields[i].kind == Field::Text || s.fields[i].kind == Field::Secret) && !s.fields[i].hidden) {
            s.focus = (int)i;
            break;
        }
    if (s.focus >= 0) s.fields[s.focus].text.selectAll();
    sheet_ = std::move(s);
    caretT0_ = now();
    if (sheet_.changed) sheet_.changed(sheet_);
    redraw();
}

void DiskUtility::alert(const std::string& title, const std::string& msg) {
    Sheet s;
    s.title = title;
    s.message = msg;
    s.ok = tr("OK");
    s.alert = true;
    openSheet(std::move(s));
}

void DiskUtility::finish(Sheet& s, bool ok, const std::string& err, const std::string& okStatus) {
    s.busy = false;
    s.finished = true;
    s.failed = !ok;
    s.error = err;
    s.status = ok ? okStatus : tr("The operation failed.");
    for (auto& st : s.steps)
        if (st.first == 1) st.first = ok ? 2 : 3;
    dk::refresh();
    rebuildItems();
    redraw();
}

void DiskUtility::sheetOk() {
    Sheet& s = sheet_;
    if (s.finished || s.alert) {
        s.open = false;
        return;
    }
    if (s.busy) return;
    if (s.validate) {
        std::string e = s.validate(s);
        if (!e.empty()) {
            s.error = e;
            redraw();
            return;
        }
    }
    s.error.clear();
    if (s.done) s.done(s);
    if (!s.busy) s.open = false;
    redraw();
}

void DiskUtility::wrap(ui::Node& into, const std::string& text, Font f, float size, Color c, float maxW) {
    auto& L = layout();
    auto fits = [&](const std::string& t) { return ts().measure(f, size, t) <= maxW; };
    // a break inside a word never goes before a Thai vowel or tone mark (they sit on the letter before)
    auto mark = [](const std::string& w, size_t k) {
        if (k + 2 >= w.size() || (unsigned char)w[k] != 0xE0) return false;
        unsigned char b1 = w[k + 1], b2 = w[k + 2];
        return (b1 == 0xB8 && (b2 == 0xB1 || (b2 >= 0xB4 && b2 <= 0xBA))) || (b1 == 0xB9 && b2 >= 0x87 && b2 <= 0x8E);
    };
    std::string line;
    auto flush = [&] {
        if (!line.empty()) into.add(L.label(line, f, size, c));
        line.clear();
    };
    size_t i = 0;
    while (i <= text.size()) {
        size_t sp = text.find(' ', i);
        if (sp == std::string::npos) sp = text.size();
        std::string word = text.substr(i, sp - i);
        std::string tryLine = line.empty() ? word : line + " " + word;
        if (fits(tryLine)) {
            line = tryLine;
        } else {
            flush();
            while (!fits(word)) {
                size_t k = word.size();
                do {
                    do k--;
                    while (k > 0 && ((unsigned char)word[k] & 0xC0) == 0x80);
                } while (k > 0 && (!fits(word.substr(0, k)) || mark(word, k)));
                if (k == 0) break;
                into.add(L.label(word.substr(0, k), f, size, c));
                word = word.substr(k);
            }
            line = word;
        }
        i = sp + 1;
    }
    flush();
}

void DiskUtility::buildSheet(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    Sheet& s = sheet_;
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).hit("modal").fade(sheetP_.alpha).inert(!sheetP_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.35f)); });
    root.add(dim);
    const float sw = 460;
    ui::Node& sh = L.box().absolute((W.w - sw) / 2, 60).w(sw).column().pad(22).gap(8);
    pop(sh, sheetP_);
    sh.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    // the icon and title
    ui::Node& top = L.box().row().gap(14).align(YGAlignFlexStart);
    ui::Node& ic = L.box().size(44, 44);
    bool warn = s.risky || s.failed;
    ic.onPaint([this, warn](const Rect& f) {
        symbol(f.inset(4), warn ? "exclamationmark.triangle.fill" : "internaldrive",
               warn ? Color::rgb(255, 159, 10) : kAccent, 116);
    });
    top.add(ic);
    ui::Node& words = L.box().column().grow().shrink(1).gap(5);
    wrap(words, s.title, Bold, 14, kInk, sw - 44 - 58);
    if (!s.message.empty()) wrap(words, s.message, Regular, 12, kInk2, sw - 44 - 58);
    top.add(words);
    sh.add(top);
    // the fields
    if (!s.busy && !s.finished) {
        ui::Node& form = L.box().column().gap(8).margin(YGEdgeTop, 8);
        for (size_t i = 0; i < s.fields.size(); i++) {
            Field& f = s.fields[i];
            if (f.hidden) continue;
            std::string hid = "field:" + std::to_string(i);
            ui::Node& row = L.box().row().align(YGAlignCenter).gap(10);
            ui::Node& lab = L.box().w(110).align(YGAlignFlexEnd);
            if (f.kind != Field::Check) lab.add(L.label(f.label + ":", Regular, 12.5f, kInk, 2));
            row.add(lab);
            bool active = s.focus == (int)i;
            if (f.kind == Field::Text || f.kind == Field::Secret) {
                ui::Node& box = L.box().h(26).grow().shrink(1).hit(hid);
                bool secure = f.kind == Field::Secret;
                const TextEdit* te = &f.text;
                float t0 = caretT0_;
                std::string ph = f.hint;
                box.onPaint([this, &R, te, secure, active, t0, ph](const Rect& r) {
                    drawTextField(*te, r, 13, 0, t0, active, secure);
                    if (te->text.empty() && !ph.empty() && !active) {
                        // a placeholder
                    }
                });
                row.add(box);
            } else if (f.kind == Field::Choice) {
                bool hot = hover() == hid;
                ui::Node& box = L.box().h(26).grow().shrink(1).row().align(YGAlignCenter).pad(10, 0).hit(hid);
                int idx = (int)i;
                box.onPaint([this, &R, hot, idx](const Rect& r) {
                    glassControl(R, r, 7, hot);
                    if (idx < 12) fieldRects_[idx] = r;
                    symbol({r.right() - 20, r.cy() - 6, 10, 12}, "chevron.up.chevron.down", fg(0.6f), 0);
                });
                box.add(L.label(f.sel >= 0 && f.sel < (int)f.options.size() ? f.options[f.sel] : "", Regular, 13, kInk)
                        .shrink(1));
                row.add(box);
            } else {
                bool on = f.on;
                ui::Node& box = L.box().row().gap(8).align(YGAlignCenter).hit(hid);
                ui::Node& cb = L.box().size(16, 16);
                cb.onPaint([this, &R, on](const Rect& r) {
                    if (on) {
                        R.rect(r, 4, kAccent);
                        symbol(r.inset(3), "checkmark", Color::white(), 0);
                    } else {
                        R.rectBorder(r, 4, fg(0.06f), 1, fg(0.3f));
                    }
                });
                box.add(cb);
                box.add(L.label(f.label, Regular, 12.5f, kInk));
                row.add(box);
            }
            form.add(row);
            if (!f.hint.empty() && f.kind != Field::Text && f.kind != Field::Secret) {
                ui::Node& h = L.box().padEdge(YGEdgeLeft, 120);
                h.add(L.label(f.hint, Regular, 11, kInk2));
                form.add(h);
            }
        }
        sh.add(form);
    }
    // running: the steps, the status
    if (s.busy || s.finished) {
        ui::Node& prog = L.box().column().gap(6).margin(YGEdgeTop, 8).pad(12, 10);
        prog.onPaint([&R](const Rect& f) { R.rect(f, 10, fg(0.05f)); });
        for (auto& [state, text] : s.steps) {
            ui::Node& r = L.box().row().gap(8).align(YGAlignCenter);
            ui::Node& ic2 = L.box().size(14, 14);
            int st = state;
            ic2.onPaint([this, &R, st](const Rect& f) {
                if (st == 1) spinner(f, fg(0.6f));
                else if (st == 2) symbol(f.inset(1), "checkmark", Color::rgb(48, 209, 88), 0);
                else if (st == 3) symbol(f.inset(1), "xmark", Color::rgb(255, 69, 58), 0);
                else R.rect(f.inset(4), 3, fg(0.2f));
            });
            r.add(ic2);
            r.add(L.label(text, Regular, 12, st == 0 ? kInk2 : kInk).shrink(1));
            prog.add(r);
        }
        if (!s.status.empty()) {
            ui::Node& r = L.box().row().gap(8).align(YGAlignCenter).margin(YGEdgeTop, s.steps.empty() ? 0 : 4);
            if (s.busy) {
                ui::Node& sp = L.box().size(14, 14);
                sp.onPaint([this](const Rect& f) { spinner(f, fg(0.6f)); });
                r.add(sp);
            }
            r.add(L.label(s.status, Medium, 12.5f, s.failed ? Color::rgb(255, 69, 58) : kInk).shrink(1));
            prog.add(r);
        }
        sh.add(prog);
    }
    if (!s.error.empty()) {
        ui::Node& e = L.box().column();
        wrap(e, s.error, Regular, 11.5f, Color::rgb(255, 69, 58), sw - 44);
        sh.add(e);
    }
    // the buttons
    ui::Node& btns = L.box().row().justify(YGJustifyFlexEnd).gap(10).margin(YGEdgeTop, 10);
    auto btn = [&](const std::string& label, const std::string& hid, bool primary, bool danger = false) {
        float tw = ts().measure(Regular, 13, label);
        ui::Node& b = L.box().h(28).w(std::max(80.f, tw + 30)).center().hit(hid);
        bool hot = hover() == hid;
        Color acc = danger ? Color::rgb(255, 69, 58) : kAccent;
        b.onPaint([&R, primary, hot, acc](const Rect& f) {
            if (primary) R.rect(f, f.h / 2, acc.alpha(hot ? 0.85f : 1));
            else R.rect(f, f.h / 2, fg(hot ? 0.2f : 0.13f));
        });
        b.add(L.label(label, primary ? Semibold : Regular, 13, primary ? Color::white() : kInk));
        btns.add(b);
    };
    if (s.finished) {
        if (!s.again.empty()) btn(s.again, "sheet:again", false);
        btn(tr("Done"), "sheet:ok", true);
    } else if (s.busy) {
        ui::Node& b = L.box().h(28).w(90).center();
        b.onPaint([&R](const Rect& f) { R.rect(f, f.h / 2, fg(0.08f)); });
        b.add(L.label(tr("Working…"), Regular, 13, kInk2));
        btns.add(b);
    } else if (s.alert) {
        btn(s.ok, "sheet:ok", true);
    } else {
        btn(tr("Cancel"), "sheet:cancel", false);
        btn(s.ok, "sheet:ok", true, s.risky);
    }
    sh.add(btns);
    root.add(sh);
}

void DiskUtility::buildInfoSheet(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    Target t = target();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).hit("info:close").fade(infoP_.alpha).inert(!infoP_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.3f)); });
    root.add(dim);
    const float sw = 520;
    ui::Node& sh = L.box().absolute((W.w - sw) / 2, 54).w(sw).column().pad(20).gap(4).hit("info:card");
    pop(sh, infoP_);
    sh.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    sh.add(L.label(titleOf(t), kTitleFont, 15, kInk));
    sh.add(L.label(subtitleOf(t), Regular, 11.5f, kInk2).margin(YGEdgeBottom, 8));
    auto info = infoOf(t, true);
    float maxH = W.h - 190;
    int maxRows = std::max(4, (int)(maxH / 24));
    for (size_t i = 0; i < info.size() && (int)i < maxRows; i++) {
        ui::Node& r = L.box().row().h(24).align(YGAlignCenter).gap(12);
        if (i % 2 == 0) r.onPaint([&R](const Rect& f) { R.rect(f.inset(-6, 0), 6, fg(0.04f)); });
        r.add(L.box().w(150).align(YGAlignFlexEnd).add(L.label(info[i].first + ":", Medium, 12, kInk2, 2)));
        r.add(L.label(info[i].second, Regular, 12, kInk).grow().shrink(1));
        sh.add(r);
    }
    ui::Node& btns = L.box().row().justify(YGJustifyFlexEnd).margin(YGEdgeTop, 12);
    bool hot = hover() == "info:close";
    ui::Node& b = L.box().h(28).w(80).center().hit("info:close");
    b.onPaint([&R, hot](const Rect& f) { R.rect(f, f.h / 2, kAccent.alpha(hot ? 0.85f : 1)); });
    b.add(L.label(tr("OK"), Semibold, 13, Color::white()));
    btns.add(b);
    sh.add(btns);
    root.add(sh);
}

} // namespace diskutil
