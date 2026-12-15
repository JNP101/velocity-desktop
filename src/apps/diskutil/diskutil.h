// velocity-diskutil's window: the sidebar's items, sheets, operations and the DiskUtility class
#pragma once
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

namespace diskutil {

using dk::u64;
const u64 MiB = 1ull << 20;

// sizes in decimal units, three figures
inline std::string sizeStr(u64 b) {
    static const char* u[] = {"bytes", "KB", "MB", "GB", "TB", "PB"};
    double v = (double)b;
    int i = 0;
    while (v >= 999.5 && i < 5) v /= 1000, i++;
    char buf[48];
    if (i == 0) snprintf(buf, sizeof buf, "%llu bytes", b);
    else snprintf(buf, sizeof buf, v < 10 ? "%.2f %s" : v < 100 ? "%.1f %s" : "%.0f %s", v, u[i]);
    return buf;
}
inline std::string bytesStr(u64 b) {   // 1,000,204,886,016 bytes
    std::string s = std::to_string(b), o;
    for (size_t i = 0; i < s.size(); i++) {
        if (i && (s.size() - i) % 3 == 0) o += ',';
        o += s[i];
    }
    return o;
}
// "120", "120 GB", "1.5T", "512m" -> bytes (decimal, as shown); 0 if it isn't a size
inline u64 parseSize(const std::string& s, u64 unitIfNone) {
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
inline std::string gbField(u64 b) {   // the size field's text
    char buf[32];
    double g = b / 1e9;
    snprintf(buf, sizeof buf, g < 10 ? "%.2f GB" : "%.1f GB", g);
    return buf;
}

inline std::string fsName(const std::string& fs, const std::string& ver = "") {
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
inline std::string busName(const dk::Disk& d) {
    if (d.loop) return tr("Disk Image");
    if (d.bus == "nvme") return "NVMe";
    if (d.bus == "usb") return "USB";
    if (d.bus == "sdio") return tr("SD Card");
    if (d.bus == "ata" || d.bus == "sata") return "SATA";
    if (d.bus == "scsi") return "SCSI";
    return d.bus.empty() ? tr("Unknown") : d.bus;
}
inline std::string tableName(const std::string& t) {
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
inline std::vector<Fmt> formats() {
    std::vector<Fmt> out;
    const auto& ok = dk::state().formats;
    for (auto& f : kFormats)
        if (ok.empty() || std::find(ok.begin(), ok.end(), f.fs) != ok.end()) out.push_back(f);
    return out;
}
inline std::vector<std::string> formatNames(const std::vector<Fmt>& fm) {
    std::vector<std::string> n;
    for (auto& f : fm) n.push_back(tr(f.name));
    return n;
}
inline bool labelOk(const std::string& fs) { return fs != "swap" && !fs.empty(); }

// segment colours (partitions, logical volumes, datasets)
const Color kSeg[] = {Color::rgb(10, 132, 255), Color::rgb(48, 209, 88), Color::rgb(255, 159, 10),
                      Color::rgb(191, 90, 242),
                      Color::rgb(100, 210, 255), Color::rgb(255, 55, 95),  Color::rgb(255, 214, 10),
                          Color::rgb(172, 142, 104)};
inline Color segColor(int i) { return kSeg[((i % 8) + 8) % 8]; }
inline Color freeColor() { return fg(0.10f); }

enum Act {
    ActAdd = 1, ActDelete, ActFirstAid, ActPartition, ActErase, ActMount, ActEject, ActInfo, ActRename, ActRefresh,
    ActNewVG, ActUnlock, ActLock,
};

// ---- the sidebar
enum class K { Header, Disk, Volume, VG, LV, Pool, Dataset };
// the drive's picture by what it is: an M.2 stick (NVMe), a hard disk (spinning) or an SSD; none for
// disk images
inline std::string driveIcon(const dk::Disk& d) {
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
    struct Popup { bool open = false; int field = -1; std::vector<std::string> options; int sel =
                  0; Rect anchor; bool ped = false; } popup_;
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


} // namespace diskutil
