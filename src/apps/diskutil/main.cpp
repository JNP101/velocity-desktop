// velocity-diskutil: Disk Utility.
// Every disk with its partitions, LVM volume groups with their logical volumes, and ZFS pools with
// their datasets, in a sidebar; for what is selected, its map or usage bar and its
// details. Mount / unmount, eject, rename, unlock; First Aid (check, then repair); Erase (a volume, or a
// whole disk with a new partition map, encrypted if wanted); Partition: a full partition manager (add,
// delete, resize by dragging or typing, reformat, rename), whose changes are queued and applied in
// order after a confirmation; new logical volumes, resizing them, volume groups; ZFS datasets,
// snapshots, scrubs. Changes go through UDisks2 (and pkexec for ZFS): polkit asks for an administrator.
// VELOCITY_FAKE_DISKS=1 shows a made-up machine instead (disks.h).
#include "diskutil.h"

namespace diskutil {

// ======================================================================= the model

void DiskUtility::rebuildItems() {
    const auto& st = dk::state();
    std::vector<Item> it;
    auto header = [&](const std::string& t) { it.push_back({K::Header, "h:" + t, t, ""}); };
    auto disks = [&](bool external, bool loop) {
        bool any = false;
        for (auto& d : st.disks) {
            if (d.external() != external || d.loop != loop) continue;
            if (!any) header(loop ? tr("Disk Images") : external ? tr("External") : tr("Internal"));
            any = true;
            std::string dkey = "d:" + d.id;
            Item di{K::Disk, dkey, d.name(), d.loop ? "document" : external ? "externaldrive" : "internaldrive"};
            for (auto& v : d.vols)
                if (v.kind == dk::VKind::Partition || v.kind == dk::VKind::Whole) di.kids = true;
            it.push_back(di);
            for (auto& v : d.vols) {
                if (v.kind != dk::VKind::Partition && v.kind != dk::VKind::Whole) continue;
                Item vi{K::Volume, "v:" + v.id, v.name(), v.fs == "crypto_LUKS" ? "lock" : "internaldrive"};
                if (v.fs == "crypto_LUKS" && !v.clearId.empty()) vi.sym = "lock.open";
                if (v.fs == "LVM2_member") vi.sym = "square.stack.3d.up";
                if (v.fs == "zfs_member") vi.sym = "cylinder.split";
                vi.depth = 1;
                vi.dim = !v.mounted() && !v.swapOn && v.fs != "LVM2_member" && v.fs != "zfs_member" &&
                    v.clearId.empty();
                vi.parent = dkey;
                it.push_back(vi);
            }
        }
    };
    disks(false, false);
    disks(true, false);
    disks(false, true);
    disks(true, true);
    if (!st.vgs.empty()) {
        header(tr("LVM Volume Groups"));
        for (auto& g : st.vgs) {
            std::string gkey = "g:" + g.id;
            Item gi{K::VG, gkey, g.name, "square.stack.3d.up"};
            gi.kids = !g.lvs.empty();
            it.push_back(gi);
            for (auto& l : g.lvs) {
                Item li{K::LV, "l:" + l.id, l.name, "internaldrive"};
                li.depth = 1;
                li.dim = l.mounts.empty();
                li.parent = gkey;
                it.push_back(li);
            }
        }
    }
    if (!st.pools.empty()) {
        header(tr("ZFS Pools"));
        for (auto& p : st.pools) {
            std::string pkey = "p:" + p.name;
            Item pi{K::Pool, pkey, p.name, "cylinder.split"};
            it.push_back(pi);
            for (auto& d : p.datasets) {
                if (d.name == p.name) continue;   // the pool's own: the pool row
                pi.kids = true;
                int depth = (int)std::count(d.name.begin(), d.name.end(), '/');
                Item si{K::Dataset, "s:" + d.name, d.name.substr(d.name.rfind('/') + 1), "folder"};
                si.depth = std::min(depth, 3);
                si.dim = !d.mounted;
                si.parent = pkey;
                it.push_back(si);
            }
            for (auto& x : it)
                if (x.key == pkey) x.kids = pi.kids;
        }
    }
    items_ = std::move(it);
    // the selection went away (ejected, deleted): its disk, else the first disk
    bool found = false;
    for (auto& x : items_)
        if (x.key == sel_) found = true;
    if (!found) {
        std::string keep;
        for (auto& x : items_)
            if (x.kind != K::Header && keep.empty()) keep = x.key;
        sel_ = keep;
    }
}

DiskUtility::Target DiskUtility::target() const {
    Target t;
    const auto& st = dk::state();
    if (sel_.size() < 2) return t;
    std::string id = sel_.substr(2);
    switch (sel_[0]) {
    case 'd':
        for (auto& d : st.disks)
            if (d.id == id) t.kind = K::Disk, t.disk = &d;
        break;
    case 'v':
        for (auto& d : st.disks)
            for (auto& v : d.vols)
                if (v.id == id) t.kind = K::Volume, t.disk = &d, t.vol = &v;
        break;
    case 'g':
        for (auto& g : st.vgs)
            if (g.id == id) t.kind = K::VG, t.vg = &g;
        break;
    case 'l':
        for (auto& g : st.vgs)
            for (auto& l : g.lvs)
                if (l.id == id) t.kind = K::LV, t.vg = &g, t.lv = &l;
        break;
    case 'p':
        for (auto& p : st.pools)
            if (p.name == id) {
                t.kind = K::Pool, t.pool = &p;
                for (auto& d : p.datasets)
                    if (d.name == p.name) t.ds = &d;
            }
        break;
    case 's':
        for (auto& p : st.pools)
            for (auto& d : p.datasets)
                if (d.name == id) t.kind = K::Dataset, t.pool = &p, t.ds = &d;
        break;
    }
    return t;
}

void DiskUtility::select(const std::string& key) {
    if (key == sel_) return;
    sel_ = key;
    mainScroll_ = 0;
    redraw();
}

void DiskUtility::started(const std::vector<std::string>& args) {
    rebuildItems();
    for (auto& a : args)   // velocity-diskutil /dev/sdb1
        for (auto& d : dk::state().disks) {
            if (d.device == a) sel_ = "d:" + d.id;
            for (auto& v : d.vols)
                if (v.device == a && !v.id.empty()) sel_ = "v:" + v.id;
        }
}

void DiskUtility::tick() {
    while (g_main_context_iteration(nullptr, FALSE)) {}   // UDisks2's answers, pkexec, the fake's timers
    if (dk::changed()) {
        dk::refresh();
        rebuildItems();
        redraw();
    }
    if (!busy_.empty() || sheet_.busy || ped_.applying || (sheet_.open && sheet_.focus >= 0) ||
        (ped_.open && ped_.focus >= 0))
        animate();   // spinners, the caret
}

// ======================================================================= what things are called

std::string DiskUtility::titleOf(const Target& t) const {
    switch (t.kind) {
    case K::Disk: return t.disk->name();
    case K::Volume: return t.vol->name().empty() ? tr("Untitled") : t.vol->name();
    case K::VG: return t.vg->name;
    case K::LV: return t.lv->name;
    case K::Pool: return t.pool->name;
    case K::Dataset: return t.ds->name.substr(t.ds->name.rfind('/') + 1);
    default: return tr("Disk Utility");
    }
}

std::string DiskUtility::subtitleOf(const Target& t) const {
    switch (t.kind) {
    case K::Disk: {
        const auto& d = *t.disk;
        std::string kind = d.loop ? tr("Disk Image") : d.external() ? tr("External Physical Disk")
            : tr("Internal Physical Disk");
        return busName(d) + " " + kind + " • " + tableName(d.table);
    }
    case K::Volume: {
        const auto& v = *t.vol;
        std::string fs = v.fs == "crypto_LUKS" && !v.clearFs.empty() ? fsName(v.clearFs) + " (" + tr("Encrypted") + ")"
            : fsName(v.fs, v.fsVersion);
        std::string st = v.fs == "crypto_LUKS" && v.clearId.empty() ? tr("Locked")
                         : v.swapOn ? tr("In Use")
                         : v.fs == "LVM2_member" ? (v.vg.empty() ? tr("No Volume Group") : trf("In “%1”", v.vg))
                         : v.fs == "zfs_member" ? trf("In “%1”", v.pool)
                         : v.mounted() ? tr("Mounted") : tr("Not Mounted");
        return trf("%1 Volume", fs) + " • " + st;
    }
    case K::VG: return tr("LVM Volume Group") + " • " + trf("%1 logical volumes", std::to_string(t.vg->lvs.size()));
    case K::LV:
        return tr("LVM Logical Volume") + " • " + (t.lv->fs.empty() ? tr("Unformatted") : fsName(t.lv->fs)) + " • " +
               (!t.lv->active ? tr("Inactive") : t.lv->mounts.empty() ? tr("Not Mounted") : tr("Mounted"));
    case K::Pool: return tr("ZFS Pool") + " • " + t.pool->health;
    case K::Dataset: return tr("ZFS Dataset") + " • " + t.ds->name + " • " +
        (t.ds->mounted ? tr("Mounted") : tr("Not Mounted"));
    default: return "";
    }
}

std::string DiskUtility::symOf(const Target& t) const {
    switch (t.kind) {
    case K::Disk: return t.disk->loop ? "document" : t.disk->external() ? "externaldrive" : "internaldrive";
    case K::Volume:
        if (t.vol->fs == "crypto_LUKS") return t.vol->clearId.empty() ? "lock" : "lock.open";
        if (t.vol->fs == "LVM2_member") return "square.stack.3d.up";
        if (t.vol->fs == "zfs_member") return "cylinder.split";
        return t.disk && t.disk->external() ? "externaldrive" : "internaldrive";
    case K::VG: return "square.stack.3d.up";
    case K::LV: return "internaldrive";
    case K::Pool: return "cylinder.split";
    case K::Dataset: return "folder";
    default: return "internaldrive";
    }
}

std::vector<std::pair<std::string, std::string>> DiskUtility::infoOf(const Target& t, bool all) const {
    std::vector<std::pair<std::string, std::string>> r;
    auto join = [](const std::vector<std::string>& v) {
        std::string s;
        for (auto& x : v) s += (s.empty() ? "" : ", ") + x;
        return s;
    };
    switch (t.kind) {
    case K::Disk: {
        const auto& d = *t.disk;
        int n = 0;
        for (auto& v : d.vols) n += v.kind != dk::VKind::Free;
        r = {{tr("Location"), d.loop ? tr("Disk Image") : d.external() ? tr("External") : tr("Internal")},
             {tr("Capacity"), sizeStr(d.size)},
             {tr("Connection"), busName(d)},
             {tr("Child count"), std::to_string(n)},
             {tr("Partition Map"), tableName(d.table)},
             {tr("Type"), d.loop ? tr("Disk Image") : d.rotational ? tr("Hard Disk") : tr("Solid State")},
             {tr("Device"), d.device.substr(d.device.rfind('/') + 1)},
             {tr("Serial Number"), d.serial.empty() ? "—" : d.serial}};
        if (all) {
            r.push_back({tr("Model"), d.model.empty() ? "—" : d.model});
            r.push_back({tr("Vendor"), d.vendor.empty() ? "—" : d.vendor});
            r.push_back({tr("Size (bytes)"), bytesStr(d.size)});
            r.push_back({tr("Removable"), d.removable ? tr("Yes") : tr("No")});
            r.push_back({tr("Read-Only"), d.readOnly ? tr("Yes") : tr("No")});
            if (d.loop) r.push_back({tr("Image File"), d.backingFile});
        }
        break;
    }
    case K::Volume: {
        const auto& v = *t.vol;
        bool clear = !v.clearId.empty();
        std::vector<std::string> mnt = clear ? v.clearMounts : v.mounts;
        bool has = clear ? v.clearUsage : v.hasUsage;
        u64 used = clear ? v.clearUsed : v.used, avail = clear ? v.clearAvail : v.avail;
        r = {{tr("Mount Point"), mnt.empty() ? (v.swapOn ? tr("Swap (in use)") : tr("Not Mounted")) : join(mnt)},
             {tr("Type"), clear && !v.clearFs.empty() ? fsName(v.clearFs) : fsName(v.fs, v.fsVersion)},
             {tr("Capacity"), sizeStr(v.size)},
             {tr("Available"), has ? sizeStr(avail) : "—"},
             {tr("Used"), has ? sizeStr(used) : "—"},
             {tr("Partition Map Entry"),
              v.number ? (v.partName.empty() ? "#" + std::to_string(v.number) : v.partName) : "—"},
             {tr("Device"), v.device.substr(v.device.rfind('/') + 1)},
             {tr("UUID"), v.uuid.empty() ? "—" : v.uuid}};
        if (all) {
            r.push_back({tr("Offset"), bytesStr(v.offset)});
            r.push_back({tr("Size (bytes)"), bytesStr(v.size)});
            r.push_back({tr("Partition Type"), v.partType.empty() ? "—" : v.partType});
            if (v.fs == "crypto_LUKS") r.push_back({tr("Unlocked As"), clear ? v.clearDevice : tr("Locked")});
            if (!v.vg.empty()) r.push_back({tr("Volume Group"), v.vg});
            if (!v.pool.empty()) r.push_back({tr("ZFS Pool"), v.pool});
            r.push_back({tr("Boot"), v.bootable ? tr("Yes") : tr("No")});
            r.push_back({tr("System"), v.system ? tr("Yes") : tr("No")});
            r.push_back({tr("Read-Only"), v.readOnly ? tr("Yes") : tr("No")});
        }
        break;
    }
    case K::VG: {
        const auto& g = *t.vg;
        r = {{tr("Capacity"), sizeStr(g.size)},
             {tr("Free"), sizeStr(g.free)},
             {tr("Logical Volumes"), std::to_string(g.lvs.size())},
             {tr("Physical Volumes"), g.pvs.empty() ? "—" : join(g.pvs)},
             {tr("Extent Size"), sizeStr(g.extent)},
             {tr("UUID"), g.uuid.empty() ? "—" : g.uuid}};
        break;
    }
    case K::LV: {
        const auto& l = *t.lv;
        r = {{tr("Mount Point"), l.mounts.empty() ? tr("Not Mounted") : join(l.mounts)},
             {tr("Type"), l.fs.empty() ? tr("Unformatted") : fsName(l.fs)},
             {tr("Capacity"), sizeStr(l.size)},
             {tr("Available"), l.hasUsage ? sizeStr(l.avail) : "—"},
             {tr("Used"), l.hasUsage ? sizeStr(l.used) : "—"},
             {tr("Volume Group"), l.vg},
             {tr("Device"), l.device.empty() ? "—" : l.device},
             {tr("State"), l.active ? tr("Active") : tr("Inactive")}};
        break;
    }
    case K::Pool: {
        const auto& p = *t.pool;
        r = {{tr("Health"), p.health},
             {tr("Capacity"), sizeStr(p.size)},
             {tr("Allocated"), sizeStr(p.alloc)},
             {tr("Free"), sizeStr(p.free)},
             {tr("Fragmentation"), std::to_string(p.frag) + "%"},
             {tr("Datasets"), std::to_string(p.datasets.size())}};
        for (auto& v : p.vdevs) r.push_back({tr("Devices"), v});
        break;
    }
    case K::Dataset: {
        const auto& d = *t.ds;
        r = {{tr("Mount Point"), d.mountpoint.empty() ? "—" : d.mountpoint},
             {tr("Type"), d.type == "volume" ? tr("Volume (zvol)") : tr("Filesystem")},
             {tr("Used"), sizeStr(d.used)},
             {tr("Available"), sizeStr(d.avail)},
             {tr("Referenced"), sizeStr(d.refer)},
             {tr("Compression"), d.compression.empty() ? "—" : d.compression},
             {tr("Snapshots"), std::to_string(d.snapshots)},
             {tr("Mounted"), d.mounted ? tr("Yes") : tr("No")}};
        break;
    }
    default: break;
    }
    return r;
}

// ======================================================================= what can be done to it

bool DiskUtility::canAdd(const Target& t) const {
    switch (t.kind) {
    case K::Disk: return !t.disk->table.empty() && !t.disk->readOnly;
    case K::Volume: return !t.disk->table.empty();
    case K::VG: return t.vg->free > 0;
    case K::LV: return t.vg->free > 0;
    case K::Pool: case K::Dataset: return t.ds != nullptr;
    default: return false;
    }
}
bool DiskUtility::canDelete(const Target& t) const {
    switch (t.kind) {
    case K::Volume: return t.vol->kind == dk::VKind::Partition && !t.vol->system && !t.disk->readOnly;
    case K::LV: return true;
    case K::Dataset: return true;
    case K::VG: return true;
    default: return false;
    }
}
bool DiskUtility::canFirstAid(const Target& t) const {
    if (t.kind == K::Pool || t.kind == K::Dataset) return true;   // a scrub
    if (t.kind == K::LV) return !t.lv->fs.empty() && dk::canCheck(t.lv->fs);
    if (t.kind == K::Disk) {
        for (auto& v : t.disk->vols)
            if (dk::canCheck(v.clearId.empty() ? v.fs : v.clearFs)) return true;
        return false;
    }
    if (t.kind != K::Volume) return false;
    std::string fs = t.vol->clearId.empty() ? t.vol->fs : t.vol->clearFs;
    return dk::canCheck(fs) && !t.vol->system;
}
bool DiskUtility::canPartition(const Target& t) const {
    return (t.kind == K::Disk || t.kind == K::Volume) && !t.disk->table.empty() && !t.disk->readOnly;
}
bool DiskUtility::canErase(const Target& t) const {
    if (t.kind == K::Disk) {
        for (auto& v : t.disk->vols)
            if (v.system) return false;
        return !t.disk->readOnly;
    }
    if (t.kind == K::Volume) return !t.vol->system && !t.disk->readOnly && t.vol->fs != "LVM2_member";
    if (t.kind == K::LV) return true;
    return false;
}
bool DiskUtility::isMounted(const Target& t) const {
    if (t.kind == K::Volume) return t.vol->mounted();
    if (t.kind == K::LV) return !t.lv->mounts.empty();
    if (t.kind == K::Dataset || t.kind == K::Pool) return t.ds && t.ds->mounted;
    if (t.kind == K::Disk)
        for (auto& v : t.disk->vols)
            if (v.mounted()) return true;
    return false;
}
bool DiskUtility::canMount(const Target& t) const {
    if (t.kind == K::Volume) {
        const auto& v = *t.vol;
        if (v.system || v.swapOn) return false;
        if (v.fs == "crypto_LUKS") return true;   // unlock, or lock
        std::string fs = v.fs;
        return !fs.empty() && fs != "swap" && fs != "LVM2_member" && fs != "zfs_member";
    }
    if (t.kind == K::LV) return t.lv->active && !t.lv->fs.empty() && t.lv->fs != "swap";
    if (t.kind == K::Dataset || t.kind == K::Pool)
        return t.ds && !t.ds->mountpoint.empty() && t.ds->mountpoint != "none";
    if (t.kind == K::Disk)
        for (auto& v : t.disk->vols)
            if (v.mounted() && !v.system) return true;
    return false;
}
bool DiskUtility::canEject(const Target& t) const {
    return (t.kind == K::Disk || t.kind == K::Volume) && t.disk &&
        (t.disk->ejectable || t.disk->canPowerOff || t.disk->removable);
}

// ======================================================================= input

void DiskUtility::click(const std::string& part, bool dbl) {
    // a choice's menu
    if (popup_.open) {
        if (part.rfind("opt:", 0) == 0) {
            int i = atoi(part.c_str() + 4);
            if (popup_.ped) {
                const Seg* s = pedSel();
                if (s && !s->free) {
                    PItem& p = ped_.parts[s->part];
                    // "Keep" is first for a kept partition
                    if (p.kept()) p.fmt = i == 0 ? -1 : i - 1;
                    else p.fmt = i;
                    auto fm = formats();
                    if (p.fmt >= 0 && p.fmt < (int)fm.size() && !p.kept()) p.fs = fm[p.fmt].fs;
                }
            } else if (popup_.field >= 0 && popup_.field < (int)sheet_.fields.size()) {
                sheet_.fields[popup_.field].sel = i;
                if (sheet_.changed) sheet_.changed(sheet_);
            }
        }
        popup_.open = false;
        redraw();
        return;
    }
    if (infoOpen_) {
        if (part != "info:card") infoOpen_ = false;
        redraw();
        return;
    }
    if (sheet_.open) {
        if (part == "sheet:ok") sheetOk();
        else if (part == "sheet:cancel" && !sheet_.busy) sheet_.open = false;
        else if (part == "sheet:again" && sheet_.againDone) sheet_.againDone(sheet_);
        else if (part.rfind("field:", 0) == 0 && !sheet_.busy && !sheet_.finished) {
            int i = atoi(part.c_str() + 6);
            Field& f = sheet_.fields[i];
            if (f.kind == Field::Check) f.on = !f.on;
            else if (f.kind == Field::Choice) {
                popup_ = Popup{true, i, f.options, f.sel, i < 12 ? fieldRects_[i] : Rect{}, false};
            } else {
                sheet_.focus = i;
                caretT0_ = now();
            }
        }
        redraw();
        return;
    }
    if (ped_.open) {
        if (ped_.confirm) {
            if (part == "ped:back" && !ped_.applying) ped_.confirm = false;
            else if (part == "ped:run" && !ped_.applying) {
                ped_.applying = true;
                busy_ = "d:" + ped_.diskId;
                pedRun(0);
            } else if (part == "ped:close") {
                ped_.open = false;
            }
            redraw();
            return;
        }
        if (part == "ped:cancel") ped_.open = false;
        else if (part == "ped:apply") pedApply();
        else if (part == "ped:revert") {
            std::string keepDisk = ped_.diskId;
            ped_.open = false;
            doPartition();
        } else if (part == "ped:add") pedAdd();
        else if (part == "ped:del") pedRemove();
        else if (part.rfind("ped:seg:", 0) == 0) {
            auto segs = pedSegs();
            size_t i = atoi(part.c_str() + 8);
            if (i < segs.size()) pedSelect(segs[i].offset);
        } else if (part == "ped:bar" || part == "ped:grip") {
            // a click on the grip starts a drag; elsewhere on the map it selects what is under it
            float x = mouseX(), y = mouseY();
            if (gripRect_.w > 0 && gripRect_.contains(x, y)) {
                const Seg* s = pedSel();
                if (s && !s->free) ped_.dragging = s->part;
            } else if (ped_.bar.w > 0) {
                double frac = (x - ped_.bar.x) / ped_.bar.w;
                u64 at = (u64)(std::clamp(frac, 0.0, 1.0) * ped_.diskSize);
                for (auto& s : pedSegs())
                    if (at >= s.offset && at < s.offset + s.size) pedSelect(s.offset);
            }
        } else if (part == "ped:name") {
            pedCommitFields();
            ped_.focus = 0;
            caretT0_ = now();
        } else if (part == "ped:size") {
            ped_.focus = 1;
            ped_.size.selectAll();
            caretT0_ = now();
        } else if (part == "ped:format") {
            const Seg* s = pedSel();
            if (s && !s->free) {
                PItem& p = ped_.parts[s->part];
                auto names = formatNames(formats());
                std::vector<std::string> opts;
                int sel = p.fmt;
                if (p.kept()) {
                    opts.push_back(trf("Keep (%1)", fsName(p.fs, p.fsVer)));
                    sel = p.fmt + 1;
                }
                // a new partition made encrypted needs a passphrase: offer those through Erase afterwards
                for (size_t i = 0; i < names.size(); i++) opts.push_back(names[i]);
                if (!p.kept()) {
                    auto fm = formats();
                    for (size_t i = 0; i < fm.size(); i++)
                        if (fm[i].encrypt) opts[i] += " — " + tr("use Erase");
                }
                popup_ = Popup{true, -1, opts, std::max(0, sel), fmtRect_, true};
            }
        } else if (part != "modal") {
            ped_.focus = -1;
        }
        if (part != "ped:name" && part != "ped:size" && part.rfind("ped:", 0) == 0 && part != "ped:bar")
            pedCommitFields();
        redraw();
        return;
    }
    if (part.rfind("side:", 0) == 0) {
        size_t i = atoi(part.c_str() + 5);
        if (i < items_.size()) {
            select(items_[i].key);
            if (dbl && items_[i].kids) {
                if (folded_.count(items_[i].key)) folded_.erase(items_[i].key);
                else folded_.insert(items_[i].key);
            }
        }
    } else if (part.rfind("fold:", 0) == 0) {
        size_t i = atoi(part.c_str() + 5);
        if (i < items_.size()) {
            const std::string& k = items_[i].key;
            if (folded_.count(k)) folded_.erase(k);
            else folded_.insert(k);
        }
    } else if (part.rfind("eject:", 0) == 0) {
        size_t i = atoi(part.c_str() + 6);
        if (i < items_.size()) {
            sel_ = items_[i].key;
            doEject();
        }
    } else if (part.rfind("pick:", 0) == 0) {
        select(part.substr(5));
    } else if (part == "tb:add") doAdd();
    else if (part == "tb:del") doDelete();
    else if (part == "tb:aid") doFirstAid();
    else if (part == "tb:part") doPartition();
    else if (part == "tb:erase") doErase();
    else if (part == "tb:mount") doMount();
    else if (part == "tb:info") doInfo();
    else if (part == "act:eject") doEject();
    else if (part == "act:unlock") doUnlock();
    else if (part == "act:lock") doMount();
    else if (part == "act:rename") doRename();
    else if (part == "act:resizelv") doResizeLV();
    else if (part == "act:activate") doActivate();
    else if (part == "act:snapshot") doSnapshot();
    else if (part == "act:scrub") doScrub();
    else if (part == "act:newvg") doNewVG();
    else if (part == "act:showvg" || part == "act:showpool") {
        Target t = target();
        if (t.kind == K::Volume) {
            if (part == "act:showvg")
                for (auto& g : dk::state().vgs)
                    if (g.name == t.vol->vg) select("g:" + g.id);
            if (part == "act:showpool") select("p:" + t.vol->pool);
        }
    }
    redraw();
}

void DiskUtility::drag(float x, float) {
    if (!ped_.open || ped_.dragging < 0 || ped_.bar.w <= 0) return;
    int i = ped_.dragging;
    if (i >= (int)ped_.parts.size()) return;
    PItem& p = ped_.parts[i];
    double frac = std::clamp((double)(x - ped_.bar.x) / ped_.bar.w, 0.0, 1.0);
    u64 end = (u64)(frac * ped_.diskSize);
    u64 size = end > p.offset ? end - p.offset : 0;
    // snap to whole GB on big disks, MiB otherwise
    u64 snap = ped_.diskSize > 64ull * 1000000000ull ? 1000000000ull : MiB;
    size = (size + snap / 2) / snap * snap;
    size = std::clamp(size, pedMin(p), pedMax(i));
    bool shrink = size < p.size;
    if (size != p.size && pedResizable(p, shrink)) {
        p.size = size / MiB * MiB;
        std::string g = gbField(p.size);
        ped_.size.set(g, 0, 0);
        ped_.error.clear();
    }
    redraw();
}

void DiskUtility::release() {
    if (ped_.dragging >= 0) {
        // the selection keeps the part (its offset is unchanged)
        ped_.dragging = -1;
        redraw();
    }
}

void DiskUtility::scroll(const std::string& hit, float dy) {
    if (sheet_.open || ped_.open || popup_.open || infoOpen_) return;
    if (hit == "sidebar" || hit.rfind("side:", 0) == 0 || hit.rfind("fold:", 0) == 0 || hit.rfind("eject:", 0) == 0)
        sideScroll_ = std::clamp(sideScroll_ + dy, 0.f, sideMax_);
    else
        mainScroll_ = std::clamp(mainScroll_ + dy, 0.f, mainMax_);
    redraw();
}

bool DiskUtility::key(const platform::InputEvent& e) {
    bool cmd = e.super || e.ctrl;
    if (popup_.open) {
        if (e.keysym == XKB_KEY_Escape) popup_.open = false;
        redraw();
        return true;
    }
    if (infoOpen_) {
        if (e.keysym == XKB_KEY_Escape || e.keysym == XKB_KEY_Return ||
            (cmd && (e.keysym == XKB_KEY_i || e.keysym == XKB_KEY_I)))
            infoOpen_ = false;
        redraw();
        return true;
    }
    if (sheet_.open) {
        if (e.keysym == XKB_KEY_Escape) {
            if (!sheet_.busy) sheet_.open = false;
        } else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
            if (!sheet_.risky || sheet_.finished || sheet_.alert || sheet_.focus >= 0) sheetOk();
        } else if (e.keysym == XKB_KEY_Tab || e.keysym == XKB_KEY_ISO_Left_Tab) {
            int n = (int)sheet_.fields.size();
            for (int k = 1; k <= n; k++) {
                int i = ((sheet_.focus < 0 ? 0 : sheet_.focus) + (e.shift ? -k : k) + n * 2) % n;
                const Field& f = sheet_.fields[i];
                if (!f.hidden && (f.kind == Field::Text || f.kind == Field::Secret)) {
                    sheet_.focus = i;
                    sheet_.fields[i].text.selectAll();
                    break;
                }
            }
        } else if (sheet_.focus >= 0 && sheet_.focus < (int)sheet_.fields.size() && !sheet_.busy && !sheet_.finished) {
            Field& f = sheet_.fields[sheet_.focus];
            textKey(f.text, e, {}, f.kind == Field::Secret);
            caretT0_ = now();
        }
        redraw();
        return true;
    }
    if (ped_.open) {
        if (ped_.confirm) {
            if (e.keysym == XKB_KEY_Escape && !ped_.applying) {
                if (ped_.finished) ped_.open = false;
                else ped_.confirm = false;
            } else if ((e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) && ped_.finished) {
                ped_.open = false;
            }
            redraw();
            return true;
        }
        if (e.keysym == XKB_KEY_Escape) {
            if (ped_.focus >= 0) {
                pedSync();
            } else {
                ped_.open = false;
            }
        } else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
            if (ped_.focus >= 0) {
                pedCommitFields();
                pedSync();
            } else {
                pedApply();
            }
        } else if (e.keysym == XKB_KEY_Tab) {
            pedCommitFields();
            ped_.focus = ped_.focus == 0 ? 1 : 0;
            (ped_.focus ? ped_.size : ped_.name).selectAll();
            caretT0_ = now();
        } else if (ped_.focus == 0) {
            textKey(ped_.name, e);
            caretT0_ = now();
        } else if (ped_.focus == 1) {
            textKey(ped_.size, e);
            caretT0_ = now();
        } else if (e.keysym == XKB_KEY_Left || e.keysym == XKB_KEY_Right || e.keysym == XKB_KEY_Up ||
                   e.keysym == XKB_KEY_Down) {
            auto segs = pedSegs();
            int at = 0;
            for (size_t i = 0; i < segs.size(); i++)
                if (segs[i].offset == ped_.selOffset) at = (int)i;
            bool back = e.keysym == XKB_KEY_Left || e.keysym == XKB_KEY_Up;
            at = std::clamp(at + (back ? -1 : 1), 0, (int)segs.size() - 1);
            if (!segs.empty()) pedSelect(segs[at].offset);
        } else if (e.keysym == XKB_KEY_BackSpace || e.keysym == XKB_KEY_Delete) {
            pedRemove();
        } else if (e.utf32 == '+' || e.keysym == XKB_KEY_plus || e.keysym == XKB_KEY_KP_Add) {
            pedAdd();
        } else if (e.utf32 == '-' || e.keysym == XKB_KEY_minus || e.keysym == XKB_KEY_KP_Subtract) {
            pedRemove();
        }
        redraw();
        return true;
    }
    if (cmd) {
        switch (e.keysym) {
        case XKB_KEY_i: case XKB_KEY_I: doInfo(); return true;
        case XKB_KEY_e: case XKB_KEY_E:
            if (e.shift) doErase();
            else doEject();
            return true;
        case XKB_KEY_r: case XKB_KEY_R:
            if (e.alt) doFirstAid();
            else action(ActRefresh);
            return true;
        case XKB_KEY_p: case XKB_KEY_P:
            if (e.alt || e.shift) doPartition();
            return true;
        case XKB_KEY_u: case XKB_KEY_U:
            if (e.shift) doMount();
            return true;
        case XKB_KEY_a: case XKB_KEY_A:
            if (e.shift) doAdd();
            return true;
        default: break;
        }
        return false;
    }
    // ↑ ↓ through the sidebar, ← → fold and unfold
    if (e.keysym == XKB_KEY_Up || e.keysym == XKB_KEY_Down) {
        std::vector<size_t> shown;
        std::set<std::string> hidden;
        for (size_t i = 0; i < items_.size(); i++) {
            const Item& it = items_[i];
            if (it.kind == K::Header) continue;
            if (!it.parent.empty() && (folded_.count(it.parent) || hidden.count(it.parent))) {
                hidden.insert(it.key);
                continue;
            }
            shown.push_back(i);
        }
        int at = -1;
        for (size_t k = 0; k < shown.size(); k++)
            if (items_[shown[k]].key == sel_) at = (int)k;
        at = std::clamp(at + (e.keysym == XKB_KEY_Up ? -1 : 1), 0, (int)shown.size() - 1);
        if (!shown.empty()) select(items_[shown[at]].key);
        return true;
    }
    if (e.keysym == XKB_KEY_Left || e.keysym == XKB_KEY_Right) {
        for (auto& it : items_)
            if (it.key == sel_) {
                if (it.kids) {
                    if (e.keysym == XKB_KEY_Left) folded_.insert(it.key);
                    else folded_.erase(it.key);
                } else if (e.keysym == XKB_KEY_Left && !it.parent.empty()) {
                    select(it.parent);
                }
            }
        redraw();
        return true;
    }
    if (e.keysym == XKB_KEY_space) {
        doInfo();
        return true;
    }
    return false;
}

std::vector<Menu> DiskUtility::menus() {
    Target t = target();
    auto item = [](std::string l, std::string k, int a, bool disabled = false) {
        return MenuEntry{l, k, a, false, disabled};
    };
    auto sep = separator();
    bool mounted = isMounted(t);
    bool luks = t.kind == K::Volume && t.vol->fs == "crypto_LUKS";
    std::string mountLabel = luks ? (t.vol->clearId.empty() ? tr("Unlock…") : tr("Lock")) : mounted ? tr("Unmount")
        : tr("Mount");
    std::string addLabel = t.kind == K::VG || t.kind == K::LV ? tr("Add Logical Volume…")
                           : t.kind == K::Pool || t.kind == K::Dataset ? tr("Add Dataset…") : tr("Add Partition…");
    std::string delLabel = t.kind == K::LV ? tr("Delete Logical Volume…") : t.kind == K::VG ? tr("Delete Volume Group…")
                           : t.kind == K::Dataset ? tr("Destroy Dataset…") : tr("Delete Partition…");
    return {{tr("File"),
             {item(tr("New Volume Group…"), "", ActNewVG), sep,
              item(tr("Get Info"), "⌘I", ActInfo, t.kind == K::Header), sep,
              item(tr("Refresh"), "⌘R", ActRefresh)}},
            {tr("Edit"),
             {item(addLabel, "⇧⌘A", ActAdd, !canAdd(t)), item(delLabel, "", ActDelete, !canDelete(t)), sep,
              item(tr("First Aid…"), "⌥⌘R", ActFirstAid, !canFirstAid(t)),
                  item(tr("Partition…"), "⇧⌘P", ActPartition, !canPartition(t)),
              item(tr("Erase…"), "⇧⌘E", ActErase, !canErase(t)), sep,
              item(tr("Rename…"), "", ActRename, !(t.kind == K::Volume || t.kind == K::LV)),
              item(mountLabel, "⇧⌘U", ActMount, !canMount(t)), item(tr("Eject"), "⌘E", ActEject, !canEject(t))}}};
}

void DiskUtility::action(int id) {
    switch (id) {
    case ActAdd: doAdd(); break;
    case ActDelete: doDelete(); break;
    case ActFirstAid: doFirstAid(); break;
    case ActPartition: doPartition(); break;
    case ActErase: doErase(); break;
    case ActMount: doMount(); break;
    case ActEject: doEject(); break;
    case ActInfo: doInfo(); break;
    case ActRename: doRename(); break;
    case ActNewVG: doNewVG(); break;
    case ActRefresh:
        dk::refresh();
        rebuildItems();
        break;
    default: break;
    }
    redraw();
}

} // namespace diskutil

int main(int argc, char** argv) {
    diskutil::DiskUtility app;
    return app.run(argc, argv);
}
