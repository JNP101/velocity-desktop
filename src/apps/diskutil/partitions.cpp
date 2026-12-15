// Disk Utility: the partition editor (the pie, adding, resizing, removing)
#include "diskutil.h"

namespace diskutil {

// ======================================================================= the partition editor

std::vector<DiskUtility::Seg> DiskUtility::pedSegs() const {
    std::vector<Seg> s;
    u64 at = MiB, end = ped_.diskSize > 2 * MiB ? ped_.diskSize - MiB : ped_.diskSize;
    for (size_t i = 0; i < ped_.parts.size(); i++) {
        const PItem& p = ped_.parts[i];
        if (p.offset > at && p.offset - at >= 8 * MiB) s.push_back({true, -1, at, p.offset - at});
        s.push_back({false, (int)i, p.offset, p.size});
        at = std::max(at, p.offset + p.size);
    }
    if (end > at && end - at >= 8 * MiB) s.push_back({true, -1, at, end - at});
    return s;
}

const DiskUtility::Seg* DiskUtility::pedSel() const {
    static std::vector<Seg> segs;
    segs = pedSegs();
    for (auto& s : segs)
        if (s.offset == ped_.selOffset) return &s;
    return nullptr;
}

bool DiskUtility::pedResizable(const PItem& p, bool shrink) const {
    if (p.locked) return false;
    if (!p.kept()) return true;
    if (p.fmt >= 0) return true;   // it is formatted anew: just the partition
    if (p.fs == "crypto_LUKS" || p.fs == "LVM2_member" || p.fs == "zfs_member") return false;
    return dk::canResize(p.fs, shrink);
}

u64 DiskUtility::pedMin(const PItem& p) const {
    u64 m = 32 * MiB;
    if (p.kept() && p.fmt < 0 && p.hasUsage) m = std::max(m, p.used + p.used / 10 + 256 * MiB);
    return std::min(m, p.size);
}

u64 DiskUtility::pedMax(int part) const {
    const PItem& p = ped_.parts[part];
    u64 end = ped_.diskSize > 2 * MiB ? ped_.diskSize - MiB : ped_.diskSize;
    if (part + 1 < (int)ped_.parts.size()) end = ped_.parts[part + 1].offset;
    return end > p.offset ? end - p.offset : p.size;
}

void DiskUtility::pedSync() {
    const Seg* s = pedSel();
    ped_.focus = -1;
    if (!s || s->free) {
        ped_.name.clear();
        ped_.size.set(s ? gbField(s->size) : "", 0, 0);
        return;
    }
    const PItem& p = ped_.parts[s->part];
    ped_.name.set(p.label, 0, p.label.size());
    std::string g = gbField(p.size);
    ped_.size.set(g, 0, g.size());
}

void DiskUtility::pedSelect(u64 offset) {
    pedCommitFields();
    ped_.selOffset = offset;
    pedSync();
    redraw();
}

void DiskUtility::pedAdd() {
    pedCommitFields();
    const Seg* s = pedSel();
    if (!s) return;
    int count = (int)ped_.parts.size();
    if (ped_.table == "dos" && count >= 4) {
        ped_.error = tr("A Master Boot Record holds at most four partitions.");
        return;
    }
    auto fm = formats();
    PItem n;
    n.label = tr("Untitled");
    n.fmt = 0;
    n.fs = fm.empty() ? "ext4" : fm[0].fs;
    if (s->free) {
        n.offset = (s->offset + MiB - 1) / MiB * MiB;
        n.size = (s->offset + s->size - n.offset) / MiB * MiB;
    } else {
        // split the selected partition in two (it shrinks to half, the new one takes the rest)
        PItem& p = ped_.parts[s->part];
        u64 room = pedMax(s->part);
        if (room > p.size + 64 * MiB) {   // free space after it: the new one goes there
            n.offset = p.offset + p.size;
            n.size = (room - p.size) / MiB * MiB;
        } else {
            if (!pedResizable(p, true)) {
                ped_.error = trf("“%1” can't be shrunk to make room.", p.label.empty() ? p.device : p.label);
                return;
            }
            u64 half = std::max(pedMin(p), p.size / 2) / MiB * MiB;
            if (p.size - half < 64 * MiB) {
                ped_.error = trf("“%1” is too full to be split.", p.label.empty() ? p.device : p.label);
                return;
            }
            n.offset = p.offset + half;
            n.size = (p.size - half) / MiB * MiB;
            p.size = half;
        }
    }
    if (n.size < 8 * MiB) return;
    ped_.error.clear();
    ped_.parts.push_back(n);
    std::sort(ped_.parts.begin(), ped_.parts.end(), [](const PItem& a, const PItem& b) { return a.offset < b.offset; });
    ped_.selOffset = n.offset;
    pedSync();
    ped_.focus = 0;
    ped_.name.selectAll();
    caretT0_ = now();
}

void DiskUtility::pedRemove() {
    pedCommitFields();
    const Seg* s = pedSel();
    if (!s || s->free) return;
    PItem p = ped_.parts[s->part];
    if (p.locked) {
        ped_.error = trf("“%1” is in use by the system and can't be removed.", p.label.empty() ? p.device : p.label);
        return;
    }
    ped_.error.clear();
    if (p.kept()) ped_.removed.push_back(p);
    ped_.parts.erase(ped_.parts.begin() + s->part);
    // the space it leaves: selected
    for (auto& g : pedSegs())
        if (g.free && g.offset <= p.offset && p.offset < g.offset + g.size) ped_.selOffset = g.offset;
    pedSync();
}

void DiskUtility::pedSetSize(int part, u64 size) {
    PItem& p = ped_.parts[part];
    bool shrink = size < p.size;
    if (size != p.size && !pedResizable(p, shrink)) {
        ped_.error = shrink ? trf("“%1” can't be shrunk (%2).", p.label.empty() ? p.device : p.label, fsName(p.fs))
                            : trf("“%1” can't be grown (%2).", p.label.empty() ? p.device : p.label, fsName(p.fs));
        return;
    }
    size = std::clamp(size, pedMin(p), pedMax(part));
    p.size = size / MiB * MiB;
    ped_.error.clear();
}

void DiskUtility::pedCommitFields() {
    const Seg* s = pedSel();
    if (!s || s->free) return;
    PItem& p = ped_.parts[s->part];
    if (!p.locked) p.label = ped_.name.text;
    u64 want = parseSize(ped_.size.text, 1000000000ull);
    if (want && std::llabs((long long)want - (long long)p.size) > (long long)(5 * MiB)) pedSetSize(s->part, want);
}

std::vector<Op> DiskUtility::pedOps() const {
    std::vector<Op> ops;
    auto nm = [](const PItem& p) { return p.label.empty() ? p.device.substr(p.device.rfind('/') + 1) : p.label; };
    auto fm = formats();
    for (auto& p : ped_.removed) {
        std::string id = p.id;
        ops.push_back({trf("Delete “%1” (%2)", nm(p), sizeStr(p.origSize)),
                       [id](dk::Done d) { dk::deletePartition(id, d); }});
    }
    for (auto& p : ped_.parts)   // shrink first: room for what comes after
        if (p.kept() && p.size < p.origSize) {
            std::string id = p.id;
            u64 sz = p.size;
            ops.push_back({trf("Shrink “%1” from %2 to %3", nm(p), sizeStr(p.origSize), sizeStr(p.size)),
                           [id, sz](dk::Done d) { dk::resizePartition(id, sz, d); }});
        }
    for (auto& p : ped_.parts)
        if (p.kept() && p.fmt >= 0 && p.fmt < (int)fm.size()) {
            std::string id = p.id, fs = fm[p.fmt].fs, label = p.label;
            bool enc = fm[p.fmt].encrypt;
            ops.push_back({trf("Format “%1” as %2", nm(p), tr(fm[p.fmt].name)),
                           [id, fs, label, enc](dk::Done d) { dk::format(id, fs, label, enc, "", d); }});
        }
    std::string disk = ped_.diskId;
    for (auto& p : ped_.parts)
        if (!p.kept()) {
            std::string fs = p.fmt >= 0 && p.fmt < (int)fm.size() ? fm[p.fmt].fs : "";
            std::string label = p.label;
            u64 off = p.offset, sz = p.size;
            ops.push_back({trf("Create “%1” (%2, %3)", nm(p), fs.empty() ? tr("Unformatted") : fsName(fs),
                               sizeStr(p.size)),
                           [disk, off, sz, fs,
                            label](dk::Done d) { dk::createPartition(disk, off, sz, fs, label, d); }});
        }
    for (auto& p : ped_.parts)
        if (p.kept() && p.size > p.origSize) {
            std::string id = p.id;
            u64 sz = p.size;
            ops.push_back({trf("Grow “%1” from %2 to %3", nm(p), sizeStr(p.origSize), sizeStr(p.size)),
                           [id, sz](dk::Done d) { dk::resizePartition(id, sz, d); }});
        }
    for (auto& p : ped_.parts)
        if (p.kept() && p.fmt < 0 && p.label != p.origLabel && labelOk(p.fs)) {
            std::string id = p.id, label = p.label;
            ops.push_back({trf("Rename “%1” to “%2”", p.origLabel.empty() ? nm(p) : p.origLabel, p.label),
                           [id, label](dk::Done d) { dk::setLabel(id, label, d); }});
        }
    return ops;
}

void DiskUtility::doPartition() {
    Target t = target();
    if (!canPartition(t)) return;
    const dk::Disk& d = *t.disk;
    ped_ = PartEd{};
    ped_.open = true;
    ped_.diskId = d.id;
    ped_.diskName = d.name();
    ped_.table = d.table;
    ped_.diskSize = d.size;
    for (auto& v : d.vols) {
        if (v.kind != dk::VKind::Partition) continue;
        PItem p;
        p.id = v.id;
        p.device = v.device;
        p.offset = v.offset;
        p.size = p.origSize = v.size;
        p.fs = p.origFs = v.fs;
        p.fsVer = v.fsVersion;
        p.label = p.origLabel = v.clearId.empty() ? v.label : v.clearLabel;
        p.hasUsage = v.hasUsage || v.clearUsage;
        p.used = v.hasUsage ? v.used : v.clearUsed;
        // in use by the system (/, /boot, the EFI partition it booted from, active swap): left as it is
        p.locked = v.system || v.swapOn || (v.bootable && v.mounted());
        for (auto& m : v.mounts)
            if (m == "/" || m.rfind("/boot", 0) == 0 || m == "/usr" || m == "/var") p.locked = true;
        ped_.parts.push_back(p);
    }
    std::sort(ped_.parts.begin(), ped_.parts.end(), [](const PItem& a, const PItem& b) { return a.offset < b.offset; });
    // start on the selected volume, else the first free space, else the first partition
    auto segs = pedSegs();
    ped_.selOffset = segs.empty() ? 0 : segs[0].offset;
    for (auto& s : segs)
        if (s.free) {
            ped_.selOffset = s.offset;
            break;
        }
    if (t.kind == K::Volume)
        for (auto& s : segs)
            if (!s.free && ped_.parts[s.part].id == t.vol->id) ped_.selOffset = s.offset;
    pedSync();
    redraw();
}

void DiskUtility::pedApply() {
    pedCommitFields();
    ped_.ops = pedOps();
    if (ped_.ops.empty()) {
        ped_.open = false;
        return;
    }
    ped_.confirm = true;
    ped_.state.assign(ped_.ops.size(), 0);
    redraw();
}

void DiskUtility::pedRun(size_t i) {
    if (i >= ped_.ops.size()) {
        ped_.applying = false;
        ped_.finished = true;
        busy_.clear();
        dk::refresh();
        rebuildItems();
        redraw();
        return;
    }
    ped_.state[i] = 1;
    ped_.ops[i].run([this, i](bool ok, const std::string& err) {
        if (!ok) {
            ped_.state[i] = 3;
            ped_.error = err;
            ped_.applying = false;
            ped_.finished = ped_.failed = true;
            busy_.clear();
            dk::refresh();
            rebuildItems();
            redraw();
            return;
        }
        ped_.state[i] = 2;
        dk::refresh();   // the next step sees what this one made
        redraw();
        pedRun(i + 1);
    });
}

void DiskUtility::buildPartEd(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).hit("modal").fade(pedP_.alpha).inert(!pedP_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.35f)); });
    root.add(dim);
    const float sw = std::min(720.f, W.w - 60);
    ui::Node& sh = L.box().absolute((W.w - sw) / 2, 50).w(sw).column().pad(22).gap(12);
    pop(sh, pedP_);
    sh.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    {
        ui::Node& m = L.box().column();
        wrap(m, trf("Partition device “%1”?", ped_.diskName), Bold, 14, kInk, sw - 44);
        sh.add(m);
    }

    auto button = [&](ui::Node& into, const std::string& label, const std::string& hid, int style, bool en = true) {
        // style 0 plain, 1 primary, 2 danger
        float tw = ts().measure(Regular, 13, label);
        ui::Node& b = L.box().h(28).w(std::max(80.f, tw + 30)).center().hit(en ? hid : "");
        bool hot = en && hover() == hid;
        b.onPaint([&R, style, hot, en](const Rect& f) {
            Color acc = style == 2 ? Color::rgb(255, 69, 58) : kAccent;
            if (style && en) R.rect(f, f.h / 2, acc.alpha(hot ? 0.85f : 1));
            else R.rect(f, f.h / 2, fg(hot ? 0.2f : en ? 0.13f : 0.07f));
        });
        b.add(L.label(label, style ? Semibold : Regular, 13, style && en ? Color::white() : en ? kInk : fg(0.35f)));
        into.add(b);
    };

    if (ped_.confirm) {
        // the queued changes, then their progress
        std::string msg = ped_.applying || ped_.finished
            ? (ped_.finished ? (ped_.failed ? tr("Partitioning stopped.") : tr("Partitioning is complete."))
                                                                          : tr("Partitioning…"))
                                                         : tr("These changes will be made in this order. Deleting or formatting a partition erases what is on it, and this can't be undone.");
        {
            ui::Node& m = L.box().column();
            wrap(m, msg, Regular, 12, kInk2, sw - 44);
            sh.add(m);
        }
        ui::Node& list = L.box().column().gap(6).pad(12, 10);
        list.onPaint([&R](const Rect& f) { R.rect(f, 10, fg(0.05f)); });
        for (size_t i = 0; i < ped_.ops.size(); i++) {
            ui::Node& r = L.box().row().gap(8).align(YGAlignCenter);
            int st = ped_.state[i];
            ui::Node& ic = L.box().size(14, 14);
            ic.onPaint([this, &R, st](const Rect& f) {
                if (st == 1) spinner(f, fg(0.6f));
                else if (st == 2) symbol(f.inset(1), "checkmark", Color::rgb(48, 209, 88), 0);
                else if (st == 3) symbol(f.inset(1), "xmark", Color::rgb(255, 69, 58), 0);
                else R.rect(f.inset(4), 3, fg(0.25f));
            });
            r.add(ic);
            r.add(L.label(std::to_string(i + 1) + ".  " + ped_.ops[i].what, Regular, 12.5f, kInk).shrink(1));
            list.add(r);
        }
        sh.add(list);
        if (!ped_.error.empty()) {
        ui::Node& m = L.box().column();
        wrap(m, ped_.error, Regular, 11.5f, Color::rgb(255, 69, 58), sw - 44);
        sh.add(m);
    }
        ui::Node& btns = L.box().row().justify(YGJustifyFlexEnd).gap(10);
        if (ped_.finished) button(btns, tr("Done"), "ped:close", 1);
        else if (ped_.applying) button(btns, tr("Working…"), "", 0, false);
        else {
            button(btns, tr("Back"), "ped:back", 0);
            button(btns, tr("Partition"), "ped:run", 2);
        }
        sh.add(btns);
        root.add(sh);
        return;
    }

    {
        ui::Node& m = L.box().column();
        wrap(m, tr("Click + to add a partition, − to delete one. Drag a partition's edge, or type a size, to resize it."), Regular, 12,
             kInk2, sw - 44);
        sh.add(m);
    }
    // ---- the map
    auto segs = pedSegs();
    const Seg* sel = pedSel();
    ui::Node& bar = L.box().h(70).wPct(100).hit("ped:bar");
    {
        u64 total = ped_.diskSize;
        int dragging = ped_.dragging;
        u64 selOff = ped_.selOffset;
        std::vector<PItem> parts = ped_.parts;
        std::string hoverHit = hover();
        bar.onPaint([this, &R, segs, total, selOff, parts, dragging, hoverHit](const Rect& f) {
            ped_.bar = f;
            R.rect(f, 10, fg(0.06f));
            R.pushClip(f);
            int ci = 0;
            for (size_t i = 0; i < segs.size(); i++) {
                const Seg& s = segs[i];
                float x0 = f.x + f.w * (float)((double)s.offset / total),
                    x1 = f.x + f.w * (float)((double)(s.offset + s.size) / total);
                if (i == 0) x0 = std::min(x0, f.x);
                if (i + 1 == segs.size()) x1 = std::max(x1, f.right());
                x1 = std::max(x1, x0 + 3);
                Rect r{x0, f.y, x1 - x0, f.h};
                Color c = s.free ? freeColor() : segColor(ci++);
                if (!s.free && parts[s.part].locked) c = c.alpha(0.55f);
                R.rect(r.inset(0.75f, 0), 0, s.free ? c : Color{c.r, c.g, c.b, c.a * 0.85f});
                if (!s.free && r.w > 46) {
                    const PItem& p = parts[s.part];
                    std::string nm = p.label.empty() ? p.device.substr(p.device.rfind('/') + 1) : p.label;
                    if (nm.empty()) nm = tr("Untitled");
                    ts().drawIn(R, Semibold, 12, {r.x + 6, f.y + 8, r.w - 12, 16},
                                ts().ellipsize(Semibold, 12, nm, r.w - 12), Color::white());
                    ts().drawIn(R, Regular, 11, {r.x + 6, f.y + 26, r.w - 12, 15},
                                ts().ellipsize(Regular, 11, sizeStr(p.size), r.w - 12),
                                Color::white(0.85f));
                    if (p.fmt < 0)
                        ts().drawIn(R, Regular, 10.5f, {r.x + 6, f.y + 43, r.w - 12, 15},
                                    ts().ellipsize(Regular, 10.5f, fsName(p.fs), r.w - 12),
                                    Color::white(0.75f));
                } else if (s.free && r.w > 60) {
                    ts().drawIn(R, Regular, 11, {r.x + 6, f.y + 8, r.w - 12, 15}, tr("Free"), fg(0.55f));
                    ts().drawIn(R, Regular, 11, {r.x + 6, f.y + 26, r.w - 12, 15},
                                ts().ellipsize(Regular, 11, sizeStr(s.size), r.w - 12), fg(0.45f));
                }
                if (s.offset == selOff) R.rectBorder(r.inset(1.5f), 6, Color::black(0), 2.5f, Color::white(0.95f));
            }
            R.popClip();
            R.rectBorder(f, 10, Color::black(0), 1, fg(0.15f));
        });
        // the grip on the selected partition's right edge
        gripRect_ = {};
        if (sel && !sel->free) {
            const PItem& p = ped_.parts[sel->part];
            bool grow = pedMax(sel->part) > p.size + MiB, shrink = p.size > pedMin(p) + MiB;
            if ((grow && pedResizable(p, false)) || (shrink && pedResizable(p, true))) {
                float frac = (float)((double)(p.offset + p.size) / total);
                bool hot = dragging >= 0 || (gripRect_.w > 0 && gripRect_.contains(mouseX(), mouseY()));
                // drawn over the map where the partition ends (the map's width is known in paint)
                bar.onPaintAfter([this, &R, frac, hot](const Rect& f) {
                    float x = f.x + f.w * frac;
                    Rect g{x - 5, f.y + f.h / 2 - 14, 10, 28};
                    R.rect(g, 5, hot ? Color::white() : Color::white(0.9f));
                    R.rectBorder(g, 5, Color::black(0), 1, Color::black(0.25f));
                    R.rect({g.cx() - 0.75f, g.y + 8, 1.5f, g.h - 16}, 0, Color::black(0.35f));
                    gripRect_ = g.inset(-6, -4);
                });
            }
        }
    }
    sh.add(bar);

    // ---- the list and the selected one's fields
    ui::Node& mid = L.box().row().gap(16).align(YGAlignFlexStart);
    ui::Node& left = L.box().column().w(0).grow().shrink(1).gap(6);
    ui::Node& list = L.box().column().pad(4).h(196).clip();
    list.onPaint([&R](const Rect& f) { R.rect(f, 10, fg(0.05f)); });
    int ci = 0;
    for (size_t i = 0; i < segs.size(); i++) {
        const Seg& s = segs[i];
        std::string hid = "ped:seg:" + std::to_string(i);
        bool on = s.offset == ped_.selOffset, hot = hover() == hid;
        ui::Node& r = L.box().row().h(26).pad(8, 0).gap(8).align(YGAlignCenter).hit(hid).shrink(0);
        r.onPaint([&R, on, hot](const Rect& f) {
            if (on) R.rect(f, 6, Color{kAccent.r, kAccent.g, kAccent.b, 0.9f});
            else if (hot) R.rect(f, 6, kHover);
        });
        Color c = s.free ? freeColor() : segColor(ci++);
        ui::Node& dot = L.box().size(10, 10);
        dot.onPaint([&R, c](const Rect& f) { R.rect(f, 3, c); R.rectBorder(f, 3, Color::black(0), 1, fg(0.15f)); });
        r.add(dot);
        std::string name, fs;
        bool changed = false;
        if (s.free) {
            name = tr("Free Space");
        } else {
            const PItem& p = ped_.parts[s.part];
            name = p.label.empty() ? (p.device.empty() ? tr("Untitled") : p.device.substr(p.device.rfind('/') + 1))
                : p.label;
            auto fm = formats();
            fs = p.fmt >= 0 && p.fmt < (int)fm.size() ? tr(fm[p.fmt].name) : fsName(p.fs, p.fsVer);
            changed = !p.kept() || p.fmt >= 0 || p.size != p.origSize || p.label != p.origLabel;
            if (p.locked) fs += " · " + tr("In Use");
        }
        Color tc = on ? Color::white() : kInk;
        r.add(L.label(name + (changed ? " •" : ""), Medium, 12.5f, tc).grow().shrink(1));
        r.add(L.label(fs, Regular, 11.5f, on ? Color::white(0.85f) : kInk2).shrink(1));
        r.add(L.label(sizeStr(s.size), Regular, 11.5f, on ? Color::white(0.85f) : kInk2, 2).w(72));
        list.add(r);
    }
    left.add(list);
    ui::Node& pm = L.box().row().h(28).align(YGAlignCenter);
    ui::Node& seg = L.box().row().h(26);
    seg.onPaint([&R](const Rect& f) { glassControl(R, f, 7); });
    bool canAddP = sel && (sel->free || pedMax(sel->part) > ped_.parts[sel->part].size + 64 * MiB ||
                           (pedResizable(ped_.parts[sel->part], true) &&
                            ped_.parts[sel->part].size / 2 >= pedMin(ped_.parts[sel->part])));
    bool canDel = sel && !sel->free && !ped_.parts[sel->part].locked;
    for (int k = 0; k < 2; k++) {
        std::string hid = k ? "ped:del" : "ped:add";
        bool en = k ? canDel : canAddP, hot = en && hover() == hid;
        ui::Node& b = L.box().size(34, 26).center().hit(en ? hid : "");
        std::string sym = k ? "minus" : "plus";
        b.onPaint([this, &R, hot, en, sym](const Rect& f) {
            if (hot) R.rect(f, 7, fg(0.1f));
            symbol(f.inset(10, 7), sym, fg(en ? 0.9f : 0.3f), 0);
        });
        seg.add(b);
    }
    pm.add(seg);
    pm.add(L.spacer());
    int pending = (int)pedOps().size();
    pm.add(L.label(pending ? trf("%1 pending changes", std::to_string(pending)) : tr("No changes"), Regular, 11.5f,
                   kInk2));
    left.add(pm);
    mid.add(left);

    ui::Node& right = L.box().column().w(250).gap(8).pad(14, 12);
    right.onPaint([&R](const Rect& f) { R.rect(f, 10, fg(0.05f)); });
    right.add(L.label(tr("Partition Information"), Semibold, 12.5f, kInk).margin(YGEdgeBottom, 4));
    bool selPart = sel && !sel->free;
    const PItem* sp = selPart ? &ped_.parts[sel->part] : nullptr;
    bool locked = sp && sp->locked;
    auto fieldRow = [&](const std::string& label, ui::Node& ctl) {
        ui::Node& r = L.box().column().gap(4);
        r.add(L.label(label, Medium, 11, kInk2));
        r.add(ctl);
        right.add(r);
    };
    {
        ui::Node& nb = L.box().h(26).wPct(100).hit(selPart && !locked ? "ped:name" : "");
        const TextEdit* te = &ped_.name;
        bool active = ped_.focus == 0;
        float t0 = caretT0_;
        bool en = selPart && !locked;
        nb.onPaint([this, te, active, t0, en](const Rect& r) {
            drawTextField(*te, r, 13, 0, t0, active);
            if (!en) this->r().rect(r, 5, Color::black(0.25f));
        });
        fieldRow(tr("Name"), nb);
    }
    {
        auto fm = formats();
        std::string cur = !sp ? "—" : sp->fmt >= 0 && sp->fmt < (int)fm.size() ? tr(fm[sp->fmt].name)
            : fsName(sp->fs, sp->fsVer);
        bool en = selPart && !locked, hot = en && hover() == "ped:format";
        ui::Node& fb = L.box().h(26).wPct(100).row().align(YGAlignCenter).pad(10, 0).hit(en ? "ped:format" : "");
        fb.onPaint([this, &R, hot, en](const Rect& r) {
            glassControl(R, r, 7, hot);
            fmtRect_ = r;
            symbol({r.right() - 20, r.cy() - 6, 10, 12}, "chevron.up.chevron.down", fg(en ? 0.6f : 0.25f), 0);
        });
        fb.add(L.label(cur, Regular, 13, en ? kInk : fg(0.4f)).shrink(1));
        fieldRow(tr("Format"), fb);
    }
    {
        bool en = selPart && (pedResizable(*sp, true) || pedResizable(*sp, false));
        ui::Node& zb = L.box().h(26).wPct(100).hit(en ? "ped:size" : "");
        const TextEdit* te = &ped_.size;
        bool active = ped_.focus == 1;
        float t0 = caretT0_;
        zb.onPaint([this, te, active, t0, en](const Rect& r) {
            drawTextField(*te, r, 13, 0, t0, active);
            if (!en) this->r().rect(r, 5, Color::black(0.25f));
        });
        fieldRow(tr("Size"), zb);
        if (sp) {
            std::string lim = trf("From %1 to %2", sizeStr(pedMin(*sp)), sizeStr(pedMax(sel->part)));
            if (sp->hasUsage && sp->kept() && sp->fmt < 0) lim = trf("Used: %1", sizeStr(sp->used)) + " · " + lim;
            right.add(L.label(lim, Regular, 10.5f, kInk2).shrink(1));
        }
    }
    if (sp && sp->kept() && sp->fmt >= 0)
        right.add(L.label(tr("Everything on it will be erased."), Regular, 11, Color::rgb(255, 159, 10)).shrink(1));
    if (sel && sel->free)
        right.add(L.label(tr("Free space: click + to make a partition in it."), Regular, 11, kInk2).shrink(1));
    mid.add(right);
    sh.add(mid);
    if (!ped_.error.empty()) {
        ui::Node& m = L.box().column();
        wrap(m, ped_.error, Regular, 11.5f, Color::rgb(255, 69, 58), sw - 44);
        sh.add(m);
    }

    ui::Node& btns = L.box().row().gap(10).align(YGAlignCenter);
    button(btns, tr("Revert"), "ped:revert", 0, pending > 0);
    btns.add(L.spacer());
    button(btns, tr("Cancel"), "ped:cancel", 0);
    button(btns, tr("Apply"), "ped:apply", 1, pending > 0);
    sh.add(btns);
    root.add(sh);
}

} // namespace diskutil
