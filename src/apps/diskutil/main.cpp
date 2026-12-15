// velocity-diskutil: Disk Utility.
// Every disk with its partitions, LVM volume groups with their logical volumes, and ZFS pools with
// their datasets, in a sidebar; for what is selected, its map or usage bar and its
// details. Mount / unmount, eject, rename, unlock; First Aid (check, then repair); Erase (a volume, or a
// whole disk with a new partition map, encrypted if wanted); Partition: a full partition manager (add,
// delete, resize by dragging or typing, reformat, rename), whose changes are queued and applied in
// order after a confirmation; new logical volumes, resizing them, volume groups; ZFS datasets,
// snapshots, scrubs. Changes go through UDisks2 (and pkexec for ZFS): polkit asks for an administrator.
// VELOCITY_FAKE_DISKS=1 shows a made-up machine instead (disks.h).
#include "disks.h"
#include "sphere/app.h"

#include <glib.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <set>

using namespace sphere;
using namespace text;

namespace {

using dk::u64;
const u64 MiB = 1ull << 20;

// sizes in decimal units, three figures
std::string sizeStr(u64 b) {
    static const char* u[] = {"bytes", "KB", "MB", "GB", "TB", "PB"};
    double v = (double)b;
    int i = 0;
    while (v >= 999.5 && i < 5) v /= 1000, i++;
    char buf[48];
    if (i == 0) snprintf(buf, sizeof buf, "%llu bytes", b);
    else snprintf(buf, sizeof buf, v < 10 ? "%.2f %s" : v < 100 ? "%.1f %s" : "%.0f %s", v, u[i]);
    return buf;
}
std::string bytesStr(u64 b) {   // 1,000,204,886,016 bytes
    std::string s = std::to_string(b), o;
    for (size_t i = 0; i < s.size(); i++) {
        if (i && (s.size() - i) % 3 == 0) o += ',';
        o += s[i];
    }
    return o;
}
// "120", "120 GB", "1.5T", "512m" -> bytes (decimal, as shown); 0 if it isn't a size
u64 parseSize(const std::string& s, u64 unitIfNone) {
    char* end = nullptr;
    double v = strtod(s.c_str(), &end);
    if (end == s.c_str() || v <= 0) return 0;
    std::string u;
    for (const char* c = end; *c; c++)
        if (!isspace((unsigned char)*c)) u += (char)tolower((unsigned char)*c);
    double k = (double)unitIfNone;
    if (!u.empty()) {
        switch (u[0]) {
        case 'b': k = 1; break;
        case 'k': k = 1e3; break;
        case 'm': k = 1e6; break;
        case 'g': k = 1e9; break;
        case 't': k = 1e12; break;
        default: return 0;
        }
    }
    return (u64)(v * k);
}
std::string gbField(u64 b) {   // the size field's text
    char buf[32];
    double g = b / 1e9;
    snprintf(buf, sizeof buf, g < 10 ? "%.2f GB" : "%.1f GB", g);
    return buf;
}

std::string fsName(const std::string& fs, const std::string& ver = "") {
    if (fs == "ext4" || fs == "ext3" || fs == "ext2") return "Linux " + fs;
    if (fs == "ntfs") return "NTFS";
    if (fs == "vfat") return ver == "FAT16" ? "MS-DOS (FAT16)" : ver == "FAT12" ? "MS-DOS (FAT12)" : "MS-DOS (FAT32)";
    if (fs == "exfat") return "ExFAT";
    if (fs == "btrfs") return "Btrfs";
    if (fs == "xfs") return "XFS";
    if (fs == "f2fs") return "F2FS";
    if (fs == "swap") return tr("Linux Swap");
    if (fs == "crypto_LUKS") return tr("Encrypted (LUKS)");
    if (fs == "LVM2_member") return tr("LVM Physical Volume");
    if (fs == "zfs_member") return tr("ZFS Pool Member");
    if (fs == "refs") return "ReFS";
    if (fs == "iso9660") return "ISO 9660";
    if (fs == "udf") return "UDF";
    if (fs == "hfsplus") return "HFS+";
    if (fs == "apfs") return "APFS";
    if (fs == "squashfs") return "SquashFS";
    if (fs.empty()) return tr("Unformatted");
    return fs;
}
std::string busName(const dk::Disk& d) {
    if (d.loop) return tr("Disk Image");
    if (d.bus == "nvme") return "NVMe";
    if (d.bus == "usb") return "USB";
    if (d.bus == "sdio") return tr("SD Card");
    if (d.bus == "ata" || d.bus == "sata") return "SATA";
    if (d.bus == "scsi") return "SCSI";
    return d.bus.empty() ? tr("Unknown") : d.bus;
}
std::string tableName(const std::string& t) {
    if (t == "gpt") return tr("GUID Partition Map");
    if (t == "dos") return tr("Master Boot Record");
    return tr("No Partition Map");
}

// what can be made, most common first; encrypt: LUKS2 around it
struct Fmt { const char* fs; const char* name; bool encrypt; };
const Fmt kFormats[] = {{"ext4", "Linux ext4", false},      {"ext4", N_("Linux ext4 (Encrypted)"), true},
                        {"btrfs", "Btrfs", false},          {"xfs", "XFS", false},
                        {"exfat", "ExFAT", false},          {"vfat", "MS-DOS (FAT32)", false},
                        {"ntfs", "NTFS", false},            {"f2fs", "F2FS", false},
                        {"swap", N_("Linux Swap"), false}};
std::vector<Fmt> formats() {
    std::vector<Fmt> out;
    const auto& ok = dk::state().formats;
    for (auto& f : kFormats)
        if (ok.empty() || std::find(ok.begin(), ok.end(), f.fs) != ok.end()) out.push_back(f);
    return out;
}
std::vector<std::string> formatNames(const std::vector<Fmt>& fm) {
    std::vector<std::string> n;
    for (auto& f : fm) n.push_back(tr(f.name));
    return n;
}
bool labelOk(const std::string& fs) { return fs != "swap" && !fs.empty(); }

// segment colours (partitions, logical volumes, datasets)
const Color kSeg[] = {Color::rgb(10, 132, 255), Color::rgb(48, 209, 88), Color::rgb(255, 159, 10), Color::rgb(191, 90, 242),
                      Color::rgb(100, 210, 255), Color::rgb(255, 55, 95),  Color::rgb(255, 214, 10), Color::rgb(172, 142, 104)};
Color segColor(int i) { return kSeg[((i % 8) + 8) % 8]; }
Color freeColor() { return fg(0.10f); }

enum Act {
    ActAdd = 1, ActDelete, ActFirstAid, ActPartition, ActErase, ActMount, ActEject, ActInfo, ActRename, ActRefresh,
    ActNewVG, ActUnlock, ActLock,
};

// ---- the sidebar
enum class K { Header, Disk, Volume, VG, LV, Pool, Dataset };
// the drive's picture by what it is: an M.2 stick (NVMe), a hard disk (spinning) or an SSD; none for
// disk images
std::string driveIcon(const dk::Disk& d) {
    if (d.loop) return "";
    if (d.bus == "nvme") return "drive m2";
    return d.rotational ? "drive hdd" : "drive ssd";
}

struct Item {
    K kind;
    std::string key;     // the selection: d: v: g: l: p: s: + id
    std::string label, sym;
    int depth = 0;
    bool kids = false, dim = false;
    std::string parent; // the item it is folded into
};

// a field of a sheet
struct Field {
    enum Kind { Text, Secret, Choice, Check } kind = Text;
    std::string label;
    TextEdit text;
    std::vector<std::string> options;
    int sel = 0;
    bool on = false, hidden = false;
    std::string hint;
};
struct Sheet {
    bool open = false;
    std::string title, message;
    std::vector<Field> fields;
    std::string ok;
    bool risky = false, alert = false;   // alert: OK only
    std::function<void(Sheet&)> changed;               // a field changed: what shows may change
    std::function<std::string(Sheet&)> validate;       // what is wrong, or ""
    std::function<void(Sheet&)> done;                  // OK: start it (busy), or just close (no busy)
    // running
    bool busy = false, finished = false, failed = false;
    std::string status, error;
    std::vector<std::pair<int, std::string>> steps;    // 0 waiting, 1 running, 2 done, 3 failed
    std::string again;                                 // a second button when finished (First Aid: Repair)
    std::function<void(Sheet&)> againDone;
    int focus = -1;
};

// the partition editor's view of a partition
struct PItem {
    std::string id, device;   // id "" = new
    u64 offset = 0, size = 0, origSize = 0, used = 0;
    bool hasUsage = false;
    std::string fs, origFs, label, origLabel, fsVer;
    int fmt = -1;             // a new format (index into formats()), -1 = keep
    bool locked = false;      // in use by the system: can't be changed
    bool kept() const { return !id.empty(); }
};
struct Op {
    std::string what;
    std::function<void(dk::Done)> run;
};

class DiskUtility : public App {
public:
    DiskUtility() : App(*findApp("diskutil"), 1000, 660) {
        setMinSize(780, 500);
        dk::refresh();
    }
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    void drag(float x, float y) override;
    void release() override;
    bool key(const platform::InputEvent& e) override;
    void scroll(const std::string& hit, float dy) override;
    void tick() override;
    std::vector<Menu> menus() override;
    void action(int id) override;
    void started(const std::vector<std::string>& args) override;

private:
    std::string sel_;                  // the selected item's key
    std::set<std::string> folded_;     // disks / groups / pools whose children are hidden
    std::string busy_;                 // a key with an action running (a spinner in the sidebar)
    float sideScroll_ = 0, sideMax_ = 0, mainScroll_ = 0, mainMax_ = 0;
    std::vector<Item> items_;
    void rebuildItems();

    struct Target {
        K kind = K::Header;
        const dk::Disk* disk = nullptr;
        const dk::Volume* vol = nullptr;
        const dk::VG* vg = nullptr;
        const dk::LV* lv = nullptr;
        const dk::Pool* pool = nullptr;
        const dk::Dataset* ds = nullptr;
    };
    Target target() const;
    void select(const std::string& key);

    // the main pane
    void buildSidebar(ui::Node& root, bool focused, float toolbarH);
    void buildMain(ui::Node& content, const Target& t);
    void buildToolbar(ui::Node& tb, const Target& t);
    void buildBar(ui::Node& col, const Target& t);
    void buildPartList(ui::Node& col, const dk::Disk& d);
    void buildInfo(ui::Node& col, const Target& t);
    void buildActions(ui::Node& col, const Target& t);
    std::vector<std::pair<std::string, std::string>> infoOf(const Target& t, bool all) const;
    std::string titleOf(const Target& t) const;
    std::string subtitleOf(const Target& t) const;
    std::string symOf(const Target& t) const;
    std::string iconOf(const Target& t) const { return t.kind == K::Disk && t.disk ? driveIcon(*t.disk) : ""; }
    // what the toolbar's buttons do to it
    bool canAdd(const Target& t) const;
    bool canDelete(const Target& t) const;
    bool canFirstAid(const Target& t) const;
    bool canPartition(const Target& t) const;
    bool canErase(const Target& t) const;
    bool canMount(const Target& t) const;
    bool isMounted(const Target& t) const;
    bool canEject(const Target& t) const;

    void doAdd();
    void doDelete();
    void doFirstAid();
    void doPartition();
    void doErase();
    void doMount();
    void doEject();
    void doRename();
    void doUnlock();
    void doInfo();
    void doNewVG();
    void doResizeLV();
    void doSnapshot();
    void doScrub();
    void doActivate();
    void runSimple(const std::string& key, std::function<void(dk::Done)> fn, const std::string& failTitle);
    void alert(const std::string& title, const std::string& msg);
    void askUnlock(const std::string& id, const std::string& name, const std::string& error);
    // text over lines of at most maxW: at spaces, and inside a word too long for a line (Thai has no spaces)
    void wrap(ui::Node& into, const std::string& text, Font f, float size, Color c, float maxW);

    // sheets
    Sheet sheet_;
    Presence sheetP_;
    float caretT0_ = 0;
    void buildSheet(ui::Node& root);
    void openSheet(Sheet s);
    void sheetOk();
    void finish(Sheet& s, bool ok, const std::string& err, const std::string& okStatus);
    struct Popup { bool open = false; int field = -1; std::vector<std::string> options; int sel = 0; Rect anchor; bool ped = false; } popup_;
    void buildPopup(ui::Node& root);
    Rect fieldRects_[12];
    Rect gripRect_, fmtRect_;
    bool infoOpen_ = false;
    Presence infoP_;
    void buildInfoSheet(ui::Node& root);

    // the partition editor
    struct PartEd {
        bool open = false, confirm = false, applying = false, finished = false, failed = false;
        std::string diskId, diskName, table;
        u64 diskSize = 0;
        std::vector<PItem> parts;        // kept and new, by offset
        std::vector<PItem> removed;      // kept partitions that go
        u64 selOffset = 0;               // the selected segment starts here
        TextEdit name, size;
        int focus = -1;                  // 0 name, 1 size
        int dragging = -1;               // the part whose end is dragged
        Rect bar;                        // the map, from the last frame
        std::vector<Op> ops;
        std::vector<int> state;          // per op: 0 waiting 1 running 2 done 3 failed
        std::string error;
        float listScroll = 0;
    } ped_;
    Presence pedP_;
    struct Seg { bool free; int part; u64 offset, size; };
    std::vector<Seg> pedSegs() const;
    const Seg* pedSel() const;
    void pedSync();                      // the fields from the selection
    void pedSelect(u64 offset);
    void pedAdd();
    void pedRemove();
    void pedSetSize(int part, u64 size);
    void pedCommitFields();
    u64 pedMin(const PItem& p) const;
    u64 pedMax(int part) const;
    bool pedResizable(const PItem& p, bool shrink) const;
    std::vector<Op> pedOps() const;
    void pedApply();
    void pedRun(size_t i);
    void buildPartEd(ui::Node& root);
};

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
                vi.dim = !v.mounted() && !v.swapOn && v.fs != "LVM2_member" && v.fs != "zfs_member" && v.clearId.empty();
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
    if (!busy_.empty() || sheet_.busy || ped_.applying || (sheet_.open && sheet_.focus >= 0) || (ped_.open && ped_.focus >= 0))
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
        std::string kind = d.loop ? tr("Disk Image") : d.external() ? tr("External Physical Disk") : tr("Internal Physical Disk");
        return busName(d) + " " + kind + " • " + tableName(d.table);
    }
    case K::Volume: {
        const auto& v = *t.vol;
        std::string fs = v.fs == "crypto_LUKS" && !v.clearFs.empty() ? fsName(v.clearFs) + " (" + tr("Encrypted") + ")" : fsName(v.fs, v.fsVersion);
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
    case K::Dataset: return tr("ZFS Dataset") + " • " + t.ds->name + " • " + (t.ds->mounted ? tr("Mounted") : tr("Not Mounted"));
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
             {tr("Partition Map Entry"), v.number ? (v.partName.empty() ? "#" + std::to_string(v.number) : v.partName) : "—"},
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
    if (t.kind == K::Dataset || t.kind == K::Pool) return t.ds && !t.ds->mountpoint.empty() && t.ds->mountpoint != "none";
    if (t.kind == K::Disk)
        for (auto& v : t.disk->vols)
            if (v.mounted() && !v.system) return true;
    return false;
}
bool DiskUtility::canEject(const Target& t) const {
    return (t.kind == K::Disk || t.kind == K::Volume) && t.disk && (t.disk->ejectable || t.disk->canPowerOff || t.disk->removable);
}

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
    ui::Node& tb = L.box().row().h(toolbarH).padEdge(YGEdgeLeft, 10).padEdge(YGEdgeRight, 12).gap(10).align(YGAlignCenter).hit("title");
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
            ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter).margin(YGEdgeTop, firstHeader ? 2 : 13);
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
                symbol(f.inset(2), open ? "chevron.down" : "chevron.right", white ? Color::white(0.85f) : fg(0.45f), open ? 102 : 107);
            });
        }
        row.add(tri);
        ui::Node& ic = L.box().size(18, 18);
        std::string sym = it.sym;
        bool white = sel && focused;
        ic.onPaint([this, sym, white](const Rect& f) { symbol(f.inset(1), sym, white ? Color::white() : kAccent, 116); });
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
    const char* mountSym = luks ? (t.vol->clearId.empty() ? "lock.open" : "lock") : mounted ? "eject.fill" : "arrow.down.circle";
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
    row({{tr("Name"), 0}, {tr("Device"), 90}, {tr("Format"), 150}, {tr("Mount Point"), 130}, {tr("Size"), 80}}, true, "", false,
        Color::black(0));
    int i = 0;
    for (auto& v : d.vols) {
        if (v.kind == dk::VKind::Extended) continue;
        if (v.kind == dk::VKind::Free) {
            row({{tr("Free Space"), 0}, {"", 90}, {"", 150}, {"", 130}, {sizeStr(v.size), 80}}, false, "", false, freeColor());
            continue;
        }
        std::string fs = v.fs == "crypto_LUKS" && !v.clearFs.empty() ? fsName(v.clearFs) + " 🔒" : fsName(v.fs, v.fsVersion);
        std::string mp = !v.clearMounts.empty() ? v.clearMounts[0] : !v.mounts.empty() ? v.mounts[0] : v.swapOn ? "[SWAP]" : "";
        row({{v.name().empty() ? tr("Untitled") : v.name(), 0}, {v.device.substr(v.device.rfind('/') + 1), 90}, {fs, 150},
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
            acts.push_back({t.vol->clearId.empty() ? "act:unlock" : "act:lock", t.vol->clearId.empty() ? tr("Unlock…") : tr("Lock")});
        if (labelOk(t.vol->clearId.empty() ? t.vol->fs : t.vol->clearFs) && t.vol->fs != "LVM2_member" && t.vol->fs != "zfs_member")
            acts.push_back({"act:rename", tr("Rename…")});
        if (t.vol->fs == "LVM2_member" && !t.vol->vg.empty()) acts.push_back({"act:showvg", tr("Show Volume Group")});
        if (t.vol->fs == "zfs_member" && !t.vol->pool.empty()) acts.push_back({"act:showpool", tr("Show Pool")});
        if (t.vol->kind == dk::VKind::Partition && !t.vol->system && t.vol->fs != "LVM2_member" && t.vol->fs != "zfs_member" &&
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
        symbol(f.inset(4), warn ? "exclamationmark.triangle.fill" : "internaldrive", warn ? Color::rgb(255, 159, 10) : kAccent, 116);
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
                box.add(L.label(f.sel >= 0 && f.sel < (int)f.options.size() ? f.options[f.sel] : "", Regular, 13, kInk).shrink(1));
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
        ops.push_back({trf("Delete “%1” (%2)", nm(p), sizeStr(p.origSize)), [id](dk::Done d) { dk::deletePartition(id, d); }});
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
            ops.push_back({trf("Create “%1” (%2, %3)", nm(p), fs.empty() ? tr("Unformatted") : fsName(fs), sizeStr(p.size)),
                           [disk, off, sz, fs, label](dk::Done d) { dk::createPartition(disk, off, sz, fs, label, d); }});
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
        std::string msg = ped_.applying || ped_.finished ? (ped_.finished ? (ped_.failed ? tr("Partitioning stopped.") : tr("Partitioning is complete."))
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
                float x0 = f.x + f.w * (float)((double)s.offset / total), x1 = f.x + f.w * (float)((double)(s.offset + s.size) / total);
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
                    ts().drawIn(R, Semibold, 12, {r.x + 6, f.y + 8, r.w - 12, 16}, ts().ellipsize(Semibold, 12, nm, r.w - 12), Color::white());
                    ts().drawIn(R, Regular, 11, {r.x + 6, f.y + 26, r.w - 12, 15}, ts().ellipsize(Regular, 11, sizeStr(p.size), r.w - 12),
                                Color::white(0.85f));
                    if (p.fmt < 0)
                        ts().drawIn(R, Regular, 10.5f, {r.x + 6, f.y + 43, r.w - 12, 15}, ts().ellipsize(Regular, 10.5f, fsName(p.fs), r.w - 12),
                                    Color::white(0.75f));
                } else if (s.free && r.w > 60) {
                    ts().drawIn(R, Regular, 11, {r.x + 6, f.y + 8, r.w - 12, 15}, tr("Free"), fg(0.55f));
                    ts().drawIn(R, Regular, 11, {r.x + 6, f.y + 26, r.w - 12, 15}, ts().ellipsize(Regular, 11, sizeStr(s.size), r.w - 12), fg(0.45f));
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
            name = p.label.empty() ? (p.device.empty() ? tr("Untitled") : p.device.substr(p.device.rfind('/') + 1)) : p.label;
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
                           (pedResizable(ped_.parts[sel->part], true) && ped_.parts[sel->part].size / 2 >= pedMin(ped_.parts[sel->part])));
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
    pm.add(L.label(pending ? trf("%1 pending changes", std::to_string(pending)) : tr("No changes"), Regular, 11.5f, kInk2));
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
        std::string cur = !sp ? "—" : sp->fmt >= 0 && sp->fmt < (int)fm.size() ? tr(fm[sp->fmt].name) : fsName(sp->fs, sp->fsVer);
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
    if (sel && sel->free) right.add(L.label(tr("Free space: click + to make a partition in it."), Regular, 11, kInk2).shrink(1));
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

// ======================================================================= doing things

void DiskUtility::runSimple(const std::string& key, std::function<void(dk::Done)> fn, const std::string& failTitle) {
    busy_ = key;
    redraw();
    fn([this, failTitle](bool ok, const std::string& err) {
        busy_.clear();
        dk::refresh();
        rebuildItems();
        if (!ok) alert(failTitle, err);
        redraw();
    });
}

void DiskUtility::doMount() {
    Target t = target();
    if (!canMount(t)) return;
    if (t.kind == K::Volume && t.vol->fs == "crypto_LUKS") {
        if (t.vol->clearId.empty()) doUnlock();
        else runSimple(sel_, [id = t.vol->id](dk::Done d) { dk::lock(id, d); }, tr("The volume couldn't be locked."));
        return;
    }
    bool on = isMounted(t);
    switch (t.kind) {
    case K::Volume: {
        std::string id = t.vol->id;
        if (on) runSimple(sel_, [id](dk::Done d) { dk::unmount(id, d); }, tr("The volume couldn't be unmounted."));
        else runSimple(sel_, [id](dk::Done d) { dk::mount(id, d); }, tr("The volume couldn't be mounted."));
        break;
    }
    case K::LV: {
        std::string id = t.lv->blockId;
        if (on) runSimple(sel_, [id](dk::Done d) { dk::unmount(id, d); }, tr("The volume couldn't be unmounted."));
        else runSimple(sel_, [id](dk::Done d) { dk::mount(id, d); }, tr("The volume couldn't be mounted."));
        break;
    }
    case K::Pool:
    case K::Dataset: {
        std::string n = t.ds->name;
        runSimple(sel_, [n, on](dk::Done d) { dk::mountDataset(n, !on, d); }, tr("The dataset couldn't be mounted or unmounted."));
        break;
    }
    case K::Disk: {   // unmount all its volumes
        std::vector<std::string> ids;
        for (auto& v : t.disk->vols)
            if (v.mounted() && !v.system) ids.push_back(v.id);
        auto step = std::make_shared<std::function<void(size_t, dk::Done)>>();
        *step = [ids, step](size_t i, dk::Done d) {
            if (i >= ids.size()) return d(true, "");
            dk::unmount(ids[i], [i, d, step](bool ok, const std::string& e) {
                if (!ok) return d(false, e);
                (*step)(i + 1, d);
            });
        };
        runSimple(sel_, [step](dk::Done d) { (*step)(0, d); }, tr("The volumes couldn't be unmounted."));
        break;
    }
    default: break;
    }
}

void DiskUtility::doEject() {
    Target t = target();
    if (!canEject(t)) return;
    std::string id = t.disk->id;
    bool power = t.disk->canPowerOff && !t.disk->ejectable;
    runSimple("d:" + id, [id, power](dk::Done d) { power ? dk::powerOff(id, d) : dk::eject(id, d); },
              tr("The disk couldn't be ejected."));
}

void DiskUtility::doUnlock() {
    Target t = target();
    if (t.kind != K::Volume || t.vol->fs != "crypto_LUKS") return;
    askUnlock(t.vol->id, t.vol->name(), "");
}

// the passphrase for an encrypted volume (error: the last one's, asked again)
void DiskUtility::askUnlock(const std::string& id, const std::string& name, const std::string& error) {
    TextQuestion q;
    q.title = trf("Unlock “%1”", name);
    q.message = tr("Enter the passphrase to unlock this encrypted volume.");
    q.placeholder = tr("Passphrase");
    q.ok = tr("Unlock");
    q.secure = true;
    q.error = error;
    q.check = [](const std::string& p) { return p.empty() ? std::string(" ") : std::string(); };
    q.done = [this, id, name](const std::string& pass) {
        showProgress(trf("Unlocking “%1”…", name));
        dk::unlock(id, pass, [this, id, name](bool ok, const std::string& err) {
            closeProgress();
            if (!ok) {
                askUnlock(id, name, err.empty() ? tr("The passphrase is wrong.") : err);
                return;
            }
            dk::refresh();
            // and mount what is inside
            runSimple("v:" + id, [id](dk::Done d) { dk::mount(id, d); }, tr("The volume couldn't be mounted."));
        });
    };
    askText(std::move(q));
}

void DiskUtility::doRename() {
    Target t = target();
    std::string id, cur;
    if (t.kind == K::Volume) id = t.vol->id, cur = t.vol->clearId.empty() ? t.vol->label : t.vol->clearLabel;
    else if (t.kind == K::LV) id = t.lv->blockId, cur = t.lv->label;
    else return;
    TextQuestion q;
    q.title = tr("Rename Volume");
    q.message = tr("The name shows in Files and in this list.");
    q.placeholder = tr("Name");
    q.initial = cur;
    q.ok = tr("Rename");
    q.check = [cur](const std::string& n) { return n == cur ? std::string(" ") : std::string(); };
    q.done = [this, id](const std::string& name) {
        showProgress(tr("Renaming the volume…"));
        dk::setLabel(id, name, [this](bool ok, const std::string& err) {
            closeProgress();
            dk::refresh();
            rebuildItems();
            if (!ok) alert(tr("The volume couldn't be renamed."), err);
            redraw();
        });
    };
    askText(std::move(q));
}

void DiskUtility::doErase() {
    Target t = target();
    if (!canErase(t)) return;
    auto fm = formats();
    if (fm.empty()) return alert(tr("Nothing can be made here."), tr("No filesystem tools are installed (mkfs.*)."));
    bool whole = t.kind == K::Disk;
    std::string name = titleOf(t);
    Sheet s;
    s.title = trf("Erase “%1”?", name);
    s.message = whole ? tr("Erasing this disk deletes all its volumes and all the data on them, and can't be undone. Choose a name, format and scheme.")
                      : tr("Erasing this volume deletes all the data on it, and can't be undone. Choose a name and format.");
    Field nm;
    nm.label = tr("Name");
    std::string def = whole ? tr("Untitled") : (t.kind == K::Volume && !t.vol->label.empty() ? t.vol->label : tr("Untitled"));
    nm.text.set(def, 0, def.size());
    s.fields.push_back(nm);
    Field f;
    f.kind = Field::Choice;
    f.label = tr("Format");
    f.options = formatNames(fm);
    if (whole && t.disk->external())   // a stick: one that every computer reads
        for (size_t i = 0; i < fm.size(); i++)
            if (std::string(fm[i].fs) == "exfat") f.sel = (int)i;
    s.fields.push_back(f);
    Field sc;
    sc.kind = Field::Choice;
    sc.label = tr("Scheme");
    sc.options = {tr("GUID Partition Map"), tr("Master Boot Record")};
    sc.sel = whole && t.disk->table == "dos" ? 1 : 0;
    sc.hidden = !whole;
    s.fields.push_back(sc);
    Field p1;
    p1.kind = Field::Secret;
    p1.label = tr("Passphrase");
    s.fields.push_back(p1);
    Field p2 = p1;
    p2.label = tr("Verify");
    s.fields.push_back(p2);
    s.ok = tr("Erase");
    s.risky = true;
    s.changed = [fm](Sheet& s) {
        bool enc = fm[s.fields[1].sel].encrypt;
        s.fields[3].hidden = s.fields[4].hidden = !enc;
        s.fields[0].hidden = std::string(fm[s.fields[1].sel].fs) == "swap";
    };
    s.validate = [fm](Sheet& s) -> std::string {
        const Fmt& f = fm[s.fields[1].sel];
        if (f.encrypt) {
            if (s.fields[3].text.text.size() < 4) return tr("Choose a passphrase of at least 4 characters.");
            if (s.fields[3].text.text != s.fields[4].text.text) return tr("The passphrases don't match.");
        }
        if (std::string(f.fs) == "vfat" && s.fields[0].text.text.size() > 11) return tr("An MS-DOS (FAT) name has at most 11 characters.");
        return "";
    };
    std::string id = whole ? t.disk->id : t.kind == K::LV ? t.lv->blockId : t.vol->id;
    std::string key = sel_;
    s.done = [this, fm, id, whole, key, name](Sheet& s) {
        const Fmt& f = fm[s.fields[1].sel];
        std::string label = s.fields[0].text.text, pass = s.fields[3].text.text;
        std::string scheme = s.fields[2].sel == 1 ? "dos" : "gpt";
        s.fields[3].text.clear();
        s.fields[4].text.clear();
        s.busy = true;
        s.status = trf("Erasing “%1”…", name);
        if (whole) s.steps = {{1, tr("Unmounting its volumes")}, {0, trf("Writing a new %1", tableName(scheme))},
                              {0, trf("Creating “%1” (%2)", label, tr(f.name))}};
        else s.steps = {{1, tr("Unmounting")}, {0, trf("Formatting as %1", tr(f.name))}};
        // the steps tick along as the time passes (UDisks2 does them in one call)
        auto adv = [this](size_t k) {
            return [this, k] {
                if (!sheet_.busy || k >= sheet_.steps.size()) return;
                for (size_t j = 0; j < k; j++) sheet_.steps[j].first = 2;
                sheet_.steps[k].first = 1;
                redraw();
            };
        };
        struct Later { std::function<void()> f; };
        for (size_t k = 1; k < s.steps.size(); k++)
            g_timeout_add(400 * k, [](gpointer p) -> gboolean {
                auto* l = static_cast<Later*>(p);
                l->f();
                delete l;
                return G_SOURCE_REMOVE;
            }, new Later{adv(k)});
        busy_ = key;
        auto done = [this](bool ok, const std::string& err) {
            busy_.clear();
            for (auto& st : sheet_.steps) st.first = ok ? 2 : st.first == 1 ? 3 : st.first;
            finish(sheet_, ok, err, tr("Erase process is complete."));
        };
        if (whole) dk::eraseDisk(id, scheme, f.fs, label, f.encrypt, pass, done);
        else dk::format(id, f.fs, label, f.encrypt, pass, done);
    };
    openSheet(std::move(s));
}

void DiskUtility::doFirstAid() {
    Target t = target();
    if (!canFirstAid(t)) return;
    if (t.kind == K::Pool || t.kind == K::Dataset) return doScrub();
    std::vector<std::pair<std::string, std::string>> vols;   // id, name
    if (t.kind == K::Disk) {
        for (auto& v : t.disk->vols)
            if (dk::canCheck(v.clearId.empty() ? v.fs : v.clearFs) && !v.system) vols.push_back({v.id, v.name()});
    } else if (t.kind == K::Volume) {
        vols.push_back({t.vol->id, t.vol->name()});
    } else if (t.kind == K::LV) {
        vols.push_back({t.lv->blockId, t.lv->name});
    }
    if (vols.empty()) return;
    Sheet s;
    s.title = trf("Run First Aid on “%1”?", titleOf(t));
    s.message = tr("First Aid checks the volume for errors, and repairs it if needed. Mounted volumes are unmounted while they are checked, then mounted again.");
    s.ok = tr("Run");
    std::string key = sel_;
    s.done = [this, vols, key](Sheet& s) {
        s.busy = true;
        s.status = tr("Running First Aid…");
        s.steps.clear();
        for (auto& v : vols) s.steps.push_back({0, trf("Checking “%1”", v.second)});
        busy_ = key;
        auto bad = std::make_shared<std::vector<std::pair<std::string, std::string>>>();
        auto step = std::make_shared<std::function<void(size_t)>>();
        *step = [this, vols, bad, step](size_t i) {
            if (i >= vols.size()) {
                busy_.clear();
                if (bad->empty()) return finish(sheet_, true, "", tr("First Aid found no problems."));
                finish(sheet_, true, "", trf("First Aid found problems on %1 volumes.", std::to_string(bad->size())));
                sheet_.status = bad->size() == 1 ? trf("“%1” needs repair.", (*bad)[0].second)
                                                 : trf("%1 volumes need repair.", std::to_string(bad->size()));
                sheet_.failed = true;
                sheet_.again = tr("Repair");
                sheet_.againDone = [this, bad](Sheet& s) {
                    s.finished = s.failed = false;
                    s.again.clear();
                    s.busy = true;
                    s.status = tr("Repairing…");
                    s.steps.clear();
                    for (auto& v : *bad) s.steps.push_back({0, trf("Repairing “%1”", v.second)});
                    auto rep = std::make_shared<std::function<void(size_t)>>();
                    *rep = [this, bad, rep](size_t i) {
                        if (i >= bad->size()) return finish(sheet_, true, "", tr("First Aid process is complete."));
                        sheet_.steps[i].first = 1;
                        redraw();
                        dk::repair((*bad)[i].first, [this, i, rep](bool ok, const std::string& err) {
                            if (!ok) {
                                sheet_.steps[i].first = 3;
                                return finish(sheet_, false, err, "");
                            }
                            sheet_.steps[i].first = 2;
                            (*rep)(i + 1);
                        });
                    };
                    (*rep)(0);
                };
                return;
            }
            sheet_.steps[i].first = 1;
            redraw();
            dk::check(vols[i].first, [this, i, vols, bad, step](bool ok, bool clean, const std::string& err) {
                if (!ok) {
                    sheet_.steps[i].first = 3;
                    busy_.clear();
                    return finish(sheet_, false, err, "");
                }
                sheet_.steps[i].first = 2;
                if (!clean) {
                    sheet_.steps[i].second = trf("“%1” has errors", vols[i].second);
                    sheet_.steps[i].first = 3;
                    bad->push_back(vols[i]);
                }
                (*step)(i + 1);
            });
        };
        (*step)(0);
    };
    openSheet(std::move(s));
}

void DiskUtility::doAdd() {
    Target t = target();
    if (!canAdd(t)) return;
    if (t.kind == K::Disk || t.kind == K::Volume) {
        doPartition();
        // add one at once in the free space (or by splitting the selected volume)
        if (ped_.open) pedAdd();
        return;
    }
    if (t.kind == K::VG || t.kind == K::LV) {
        const dk::VG& g = *t.vg;
        auto fm = formats();
        Sheet s;
        s.title = trf("Add a logical volume to “%1”", g.name);
        s.message = trf("%1 free in the volume group.", sizeStr(g.free));
        Field n;
        n.label = tr("Name");
        std::string def = "lv" + std::to_string(g.lvs.size() + 1);
        n.text.set(def, 0, def.size());
        s.fields.push_back(n);
        Field z;
        z.label = tr("Size");
        std::string sz = gbField(g.free);
        z.text.set(sz, 0, sz.size());
        s.fields.push_back(z);
        Field f;
        f.kind = Field::Choice;
        f.label = tr("Format");
        f.options = formatNames(fm);
        f.options.push_back(tr("None"));
        // no encrypted choice here: the LV is formatted after it is made
        s.fields.push_back(f);
        s.ok = tr("Create");
        u64 free = g.free;
        s.validate = [free](Sheet& s) -> std::string {
            const std::string& n = s.fields[0].text.text;
            if (n.empty() || n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") != std::string::npos ||
                n[0] == '-')
                return tr("A logical volume's name uses letters, digits and . _ + - only.");
            u64 z = parseSize(s.fields[1].text.text, 1000000000ull);
            if (!z) return tr("Enter a size, like 20 GB.");
            if (z > free + free / 100) return trf("There is only %1 free.", sizeStr(free));
            return "";
        };
        std::string vg = g.id;
        s.done = [this, vg, fm, free](Sheet& s) {
            std::string name = s.fields[0].text.text;
            u64 z = std::min(parseSize(s.fields[1].text.text, 1000000000ull), free);
            int fi = s.fields[2].sel;
            std::string fs = fi < (int)fm.size() ? fm[fi].fs : "";
            s.busy = true;
            s.status = tr("Creating the logical volume…");
            s.steps = {{1, trf("Creating “%1” (%2)", name, sizeStr(z))}};
            if (!fs.empty()) s.steps.push_back({0, trf("Formatting as %1", fsName(fs))});
            dk::createLV(vg, name, z, fs, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The logical volume is ready.")); });
        };
        openSheet(std::move(s));
        return;
    }
    if (t.kind == K::Pool || t.kind == K::Dataset) {
        std::string parent = t.ds->name;
        Sheet s;
        s.title = trf("Add a dataset to “%1”", parent);
        s.message = tr("A dataset is a filesystem in the pool, with its own settings and snapshots. It is mounted under its parent.");
        Field n;
        n.label = tr("Name");
        std::string def = tr("untitled");
        n.text.set(def, 0, def.size());
        s.fields.push_back(n);
        s.ok = tr("Create");
        s.validate = [](Sheet& s) -> std::string {
            const std::string& n = s.fields[0].text.text;
            if (n.empty() || n.find_first_of("/@ ") != std::string::npos) return tr("The name can't be empty or have / @ or spaces in it.");
            return "";
        };
        s.done = [this, parent](Sheet& s) {
            std::string full = parent + "/" + s.fields[0].text.text;
            s.busy = true;
            s.steps = {{1, trf("Creating “%1”", full)}};
            dk::createDataset(full, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The dataset is ready.")); });
        };
        openSheet(std::move(s));
    }
}

void DiskUtility::doDelete() {
    Target t = target();
    if (!canDelete(t)) return;
    Sheet s;
    s.risky = true;
    s.ok = tr("Delete");
    std::string name = titleOf(t);
    switch (t.kind) {
    case K::Volume: {
        s.title = trf("Delete the partition “%1”?", name);
        s.message = tr("Everything on it will be lost. Its space becomes free space on the disk.");
        std::string id = t.vol->id;
        s.done = [this, id, name](Sheet& s) {
            s.busy = true;
            s.steps = {{1, trf("Deleting “%1”", name)}};
            dk::deletePartition(id, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The partition was deleted.")); });
        };
        break;
    }
    case K::LV: {
        s.title = trf("Delete the logical volume “%1”?", name);
        s.message = tr("Everything on it will be lost. Its space goes back to the volume group.");
        std::string id = t.lv->id;
        s.done = [this, id, name](Sheet& s) {
            s.busy = true;
            s.steps = {{1, trf("Deleting “%1”", name)}};
            dk::deleteLV(id, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The logical volume was deleted.")); });
        };
        break;
    }
    case K::VG: {
        s.title = trf("Delete the volume group “%1”?", name);
        s.message = trf("Its %1 logical volumes and everything on them will be lost, and its partitions freed.", std::to_string(t.vg->lvs.size()));
        std::string id = t.vg->id;
        s.done = [this, id, name](Sheet& s) {
            s.busy = true;
            s.steps = {{1, trf("Deleting “%1”", name)}};
            dk::deleteVG(id, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The volume group was deleted.")); });
        };
        break;
    }
    case K::Dataset: {
        std::string full = t.ds->name;
        s.title = trf("Destroy the dataset “%1”?", full);
        s.message = tr("It, the datasets in it and all their snapshots will be destroyed. This can't be undone.");
        s.ok = tr("Destroy");
        s.done = [this, full](Sheet& s) {
            s.busy = true;
            s.steps = {{1, trf("Destroying “%1”", full)}};
            dk::destroyDataset(full, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The dataset was destroyed.")); });
        };
        break;
    }
    default: return;
    }
    openSheet(std::move(s));
}

void DiskUtility::doResizeLV() {
    Target t = target();
    if (t.kind != K::LV) return;
    const dk::LV& l = *t.lv;
    Sheet s;
    s.title = trf("Resize “%1”", l.name);
    s.message = trf("Now %1; up to %2 (what is free in the volume group). Its filesystem is resized with it.", sizeStr(l.size),
                    sizeStr(l.size + t.vg->free));
    Field z;
    z.label = tr("New Size");
    std::string sz = gbField(l.size);
    z.text.set(sz, 0, sz.size());
    s.fields.push_back(z);
    s.ok = tr("Resize");
    u64 max = l.size + t.vg->free, used = l.hasUsage ? l.used : 0;
    s.validate = [max, used](Sheet& s) -> std::string {
        u64 z = parseSize(s.fields[0].text.text, 1000000000ull);
        if (!z) return tr("Enter a size, like 20 GB.");
        if (z > max + max / 200) return trf("At most %1.", sizeStr(max));
        if (z < used) return trf("At least %1: that much is used.", sizeStr(used));
        return "";
    };
    std::string id = l.id;
    s.done = [this, id, max](Sheet& s) {
        u64 z = std::min(parseSize(s.fields[0].text.text, 1000000000ull), max);
        s.busy = true;
        s.steps = {{1, trf("Resizing to %1", sizeStr(z))}};
        dk::resizeLV(id, z, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("Resized.")); });
    };
    openSheet(std::move(s));
}

void DiskUtility::doActivate() {
    Target t = target();
    if (t.kind != K::LV) return;
    std::string id = t.lv->id;
    bool on = !t.lv->active;
    runSimple(sel_, [id, on](dk::Done d) { dk::activateLV(id, on, d); }, tr("The logical volume couldn't be changed."));
}

void DiskUtility::doSnapshot() {
    Target t = target();
    if (t.kind != K::Dataset && t.kind != K::Pool) return;
    if (!t.ds) return;
    std::string n = t.ds->name;
    Sheet s;
    s.title = trf("Take a snapshot of “%1”", n);
    s.message = tr("A snapshot keeps the dataset as it is now; it takes no space until the files change.");
    Field f;
    f.label = tr("Name");
    time_t now_ = time(nullptr);
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%d-%H%M", localtime(&now_));
    f.text.set(buf, 0, strlen(buf));
    s.fields.push_back(f);
    s.ok = tr("Take Snapshot");
    s.validate = [](Sheet& s) -> std::string {
        const std::string& n = s.fields[0].text.text;
        return n.empty() || n.find_first_of("/@ ") != std::string::npos ? tr("The name can't be empty or have / @ or spaces in it.") : "";
    };
    s.done = [this, n](Sheet& s) {
        std::string snap = s.fields[0].text.text;
        s.busy = true;
        s.steps = {{1, n + "@" + snap}};
        dk::snapshotDataset(n, snap, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The snapshot was taken.")); });
    };
    openSheet(std::move(s));
}

void DiskUtility::doScrub() {
    Target t = target();
    if (!t.pool) return;
    std::string p = t.pool->name;
    Sheet s;
    s.title = trf("Scrub the pool “%1”?", p);
    s.message = tr("A scrub reads every block in the pool and repairs what doesn't match its checksum from the other copies. It runs in the background; the pool stays usable.");
    s.ok = tr("Scrub");
    s.done = [this, p](Sheet& s) {
        s.busy = true;
        s.steps = {{1, trf("Starting a scrub of “%1”", p)}};
        dk::scrubPool(p, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The scrub is running.")); });
    };
    openSheet(std::move(s));
}

void DiskUtility::doNewVG() {
    const auto& st = dk::state();
    if (!st.lvmModule && !dk::fake())
        return alert(tr("LVM isn't available."), tr("Install udisks2-lvm2 (and lvm2) to make volume groups."));
    // what can go in one: partitions not in use by anything
    std::vector<std::pair<std::string, std::string>> cands;
    Target t = target();
    for (auto& d : st.disks)
        for (auto& v : d.vols)
            if (v.kind == dk::VKind::Partition && !v.system && !v.mounted() && !v.swapOn && v.fs != "LVM2_member" &&
                v.fs != "zfs_member" && v.clearId.empty())
                cands.push_back({v.id, v.device.substr(v.device.rfind('/') + 1) + " — " + (v.name().empty() ? tr("Untitled") : v.name()) +
                                           " (" + sizeStr(v.size) + ", " + fsName(v.fs, v.fsVersion) + ")"});
    if (cands.empty())
        return alert(tr("No partition is free for a volume group."), tr("Make a partition first (Partition…), or unmount one."));
    Sheet s;
    s.title = tr("New Volume Group");
    s.message = tr("The partitions you choose become LVM physical volumes: what is on them now is erased.");
    Field n;
    n.label = tr("Name");
    std::string def = "vg" + std::to_string(st.vgs.size());
    n.text.set(def, 0, def.size());
    s.fields.push_back(n);
    for (auto& [id, label] : cands) {
        Field c;
        c.kind = Field::Check;
        c.label = label;
        c.on = t.kind == K::Volume && t.vol->id == id;
        s.fields.push_back(c);
    }
    s.ok = tr("Create");
    s.risky = true;
    s.validate = [](Sheet& s) -> std::string {
        const std::string& n = s.fields[0].text.text;
        if (n.empty() || n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") != std::string::npos)
            return tr("A volume group's name uses letters, digits and . _ + - only.");
        for (size_t i = 1; i < s.fields.size(); i++)
            if (s.fields[i].on) return "";
        return tr("Choose at least one partition.");
    };
    s.done = [this, cands](Sheet& s) {
        std::vector<std::string> ids;
        for (size_t i = 1; i < s.fields.size(); i++)
            if (s.fields[i].on) ids.push_back(cands[i - 1].first);
        std::string name = s.fields[0].text.text;
        s.busy = true;
        s.steps = {{1, trf("Creating “%1” on %2 partitions", name, std::to_string(ids.size()))}};
        dk::createVG(name, ids, [this](bool ok, const std::string& err) { finish(sheet_, ok, err, tr("The volume group is ready.")); });
    };
    openSheet(std::move(s));
}

void DiskUtility::doInfo() {
    if (target().kind == K::Header) return;
    infoOpen_ = true;
    redraw();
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
        if (part != "ped:name" && part != "ped:size" && part.rfind("ped:", 0) == 0 && part != "ped:bar") pedCommitFields();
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
        if (e.keysym == XKB_KEY_Escape || e.keysym == XKB_KEY_Return || (cmd && (e.keysym == XKB_KEY_i || e.keysym == XKB_KEY_I)))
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
        } else if (e.keysym == XKB_KEY_Left || e.keysym == XKB_KEY_Right || e.keysym == XKB_KEY_Up || e.keysym == XKB_KEY_Down) {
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
    auto item = [](std::string l, std::string k, int a, bool disabled = false) { return MenuEntry{l, k, a, false, disabled}; };
    auto sep = separator();
    bool mounted = isMounted(t);
    bool luks = t.kind == K::Volume && t.vol->fs == "crypto_LUKS";
    std::string mountLabel = luks ? (t.vol->clearId.empty() ? tr("Unlock…") : tr("Lock")) : mounted ? tr("Unmount") : tr("Mount");
    std::string addLabel = t.kind == K::VG || t.kind == K::LV ? tr("Add Logical Volume…")
                           : t.kind == K::Pool || t.kind == K::Dataset ? tr("Add Dataset…") : tr("Add Partition…");
    std::string delLabel = t.kind == K::LV ? tr("Delete Logical Volume…") : t.kind == K::VG ? tr("Delete Volume Group…")
                           : t.kind == K::Dataset ? tr("Destroy Dataset…") : tr("Delete Partition…");
    return {{tr("File"),
             {item(tr("New Volume Group…"), "", ActNewVG), sep, item(tr("Get Info"), "⌘I", ActInfo, t.kind == K::Header), sep,
              item(tr("Refresh"), "⌘R", ActRefresh)}},
            {tr("Edit"),
             {item(addLabel, "⇧⌘A", ActAdd, !canAdd(t)), item(delLabel, "", ActDelete, !canDelete(t)), sep,
              item(tr("First Aid…"), "⌥⌘R", ActFirstAid, !canFirstAid(t)), item(tr("Partition…"), "⇧⌘P", ActPartition, !canPartition(t)),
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

} // namespace

int main(int argc, char** argv) {
    DiskUtility app;
    return app.run(argc, argv);
}
