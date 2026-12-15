// VELOCITY_FAKE_DISKS=1: a made-up machine for tests and screenshots. Every action changes this model in
// memory after a short delay; nothing real is read or touched.
#include "disks.h"

#include <glib.h>

#include <algorithm>

namespace dk {

namespace {
const u64 MiB = 1ull << 20, GiB = 1ull << 30;

Volume part(const std::string& disk, const std::string& dev, int n, u64 off, u64 size, const std::string& fs,
            const std::string& label, const std::string& type = "") {
    Volume v;
    v.id = disk + "/p" + std::to_string(n);
    v.device = dev;
    v.number = n;
    v.offset = off;
    v.size = size;
    v.fs = fs;
    v.label = label;
    v.partType = type;
    v.uuid = "4c1e-" + std::to_string(1000 + n * 37);
    return v;
}
void mounted(Volume& v, const std::string& at, u64 used) {
    v.mounts = {at};
    v.hasUsage = true;
    v.used = used;
    v.avail = v.size > used ? v.size - used : 0;
}

State build() {
    State s;
    s.udisks = s.lvmModule = s.lvmSeen = s.zfsTools = true;
    s.formats = {"ext4", "btrfs", "xfs", "exfat", "vfat", "ntfs", "f2fs", "swap"};

    Disk a;   // the system disk: EFI, Linux, Windows, then a locked LUKS partition and free space
    a.id = "/fake/nvme0n1";
    a.device = "/dev/nvme0n1";
    a.model = "NVMe SSD 1TB";
    a.serial = "S5GXNF0R123456";
    a.bus = "nvme";
    a.size = 1000204886016ull;
    a.table = "gpt";
    Volume efi = part(a.id, "/dev/nvme0n1p1", 1, 1 * MiB, 512 * MiB, "vfat", "EFI",
                      "c12a7328-f81f-11d2-ba4b-00a0c93ec93b");
    efi.bootable = true;
    efi.partName = "EFI system partition";
    mounted(efi, "/boot/efi", 38 * MiB);
    Volume root = part(a.id, "/dev/nvme0n1p2", 2, 513 * MiB, 320 * GiB, "ext4", "Velocity OS",
                       "0fc63daf-8483-4772-8e79-3d69d8477de4");
    root.system = true;
    mounted(root, "/", 118 * GiB);
    Volume win = part(a.id, "/dev/nvme0n1p3", 3, 513 * MiB + 320 * GiB, 420 * GiB, "ntfs", "Windows",
                      "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7");
    win.partName = "Basic data partition";
    Volume priv = part(a.id, "/dev/nvme0n1p4", 4, 513 * MiB + 740 * GiB, 64 * GiB, "crypto_LUKS", "",
                       "0fc63daf-8483-4772-8e79-3d69d8477de4");
    a.vols = {efi, root, win, priv};
    s.disks.push_back(a);

    Disk b;   // a SATA disk: an LVM physical volume and a swap partition
    b.id = "/fake/sda";
    b.device = "/dev/sda";
    b.model = "WDC WD20EZRZ-00Z5HB0";
    b.vendor = "WDC";
    b.serial = "WD-WCC4M1234567";
    b.bus = "sata";
    b.rotational = true;
    b.size = 2000398934016ull;
    b.table = "gpt";
    Volume pv = part(b.id, "/dev/sda1", 1, 1 * MiB, 1800 * GiB, "LVM2_member", "",
                     "e6d6d379-f507-44c2-a23c-238f2a3df928");
    pv.vg = "vgdata";
    Volume sw = part(b.id, "/dev/sda2", 2, 1 * MiB + 1800 * GiB, 16 * GiB, "swap", "",
                     "0657fd6d-a4ab-43c4-84e5-0933c84b4f4f");
    sw.swapOn = true;
    b.vols = {pv, sw};
    s.disks.push_back(b);

    for (int i = 0; i < 2; i++) {   // two disks mirrored in the ZFS pool "tank"
        Disk z;
        z.id = i ? "/fake/sdc" : "/fake/sdb";
        z.device = i ? "/dev/sdc" : "/dev/sdb";
        z.model = "ST4000VN008-2DR166";
        z.vendor = "Seagate";
        z.serial = i ? "ZDH1ABCD" : "ZDH1WXYZ";
        z.bus = "sata";
        z.rotational = true;
        z.size = 4000787030016ull;
        z.table = "gpt";
        Volume m = part(z.id, z.device + "1", 1, 1 * MiB, z.size - 9 * MiB, "zfs_member", "tank",
                        "6a898cc3-1dd2-11b2-99a6-080020736631");
        m.pool = "tank";
        z.vols = {m};
        s.disks.push_back(z);
    }

    Disk u;   // a USB stick, mounted
    u.id = "/fake/sdd";
    u.device = "/dev/sdd";
    u.model = "Ultra Fit";
    u.vendor = "SanDisk";
    u.serial = "4C530001231119";
    u.bus = "usb";
    u.removable = u.ejectable = u.canPowerOff = true;
    u.size = 61530439680ull;
    u.table = "dos";
    Volume st = part(u.id, "/dev/sdd1", 1, 1 * MiB, u.size - 1 * MiB, "exfat", "USB STICK", "0x07");
    mounted(st, "/media/user/USB STICK", 21 * GiB);
    u.vols = {st};
    s.disks.push_back(u);

    VG g;
    g.id = "/fake/lvm/vgdata";
    g.name = "vgdata";
    g.uuid = "Xk2p3Q-aaaa-bbbb-cccc-dddd-eeee-ffff01";
    g.extent = 4 * MiB;
    g.size = 1800 * GiB;
    g.pvs = {"/dev/sda1"};
    auto lv = [&](const std::string& n, u64 size, const std::string& fs, const std::string& at, u64 used) {
        LV l;
        l.id = g.id + "/" + n;
        l.blockId = l.id + "/block";
        l.name = n;
        l.vg = g.name;
        l.device = "/dev/vgdata/" + n;
        l.size = size;
        l.fs = fs;
        l.active = true;
        l.type = "block";
        if (!at.empty()) {
            l.mounts = {at};
            l.hasUsage = true;
            l.used = used;
            l.avail = size - used;
        }
        g.lvs.push_back(l);
        g.free = g.free;   // computed below
    };
    lv("home", 900 * GiB, "ext4", "/home", 612 * GiB);
    lv("media", 600 * GiB, "xfs", "/srv/media", 455 * GiB);
    lv("vms", 120 * GiB, "", "", 0);
    u64 taken = 0;
    for (auto& l : g.lvs) taken += l.size;
    g.free = g.size - taken;
    s.vgs.push_back(g);

    Pool p;
    p.name = "tank";
    p.health = "ONLINE";
    p.size = 3720 * GiB;
    p.alloc = 1490 * GiB;
    p.free = p.size - p.alloc;
    p.frag = 7;
    p.vdevs = {"mirror-0: /dev/sdb1 /dev/sdc1"};
    auto ds = [&](const std::string& n, u64 used, const std::string& at, int snaps, const std::string& comp = "lz4") {
        Dataset d;
        d.name = n;
        d.type = "filesystem";
        d.used = used;
        d.refer = used;
        d.avail = p.free;
        d.mountpoint = at;
        d.mounted = !at.empty();
        d.snapshots = snaps;
        d.compression = comp;
        p.datasets.push_back(d);
    };
    ds("tank", 1490 * GiB, "/tank", 0);
    ds("tank/backups", 820 * GiB, "/tank/backups", 14, "zstd");
    ds("tank/photos", 512 * GiB, "/tank/photos", 3);
    ds("tank/projects", 158 * GiB, "/tank/projects", 31);
    s.pools.push_back(p);
    return s;
}

State gModel;
bool gLoaded = false;

struct Pending {
    std::function<std::string(State&)> change;
    Done done;
};
} // namespace

void fakeRelayout(Disk& d) {
    std::vector<Volume> parts;
    for (auto& v : d.vols)
        if (v.kind != VKind::Free) parts.push_back(v);
    std::sort(parts.begin(), parts.end(), [](const Volume& a, const Volume& b) { return a.offset < b.offset; });
    d.vols.clear();
    if (d.table.empty()) {
        d.vols = parts;
        return;
    }
    u64 at = MiB, end = d.size - MiB;
    for (auto& v : parts) {
        if (v.kind == VKind::Whole) continue;
        if (v.offset > at && v.offset - at >= 8 * MiB) {
            Volume f;
            f.kind = VKind::Free;
            f.offset = at;
            f.size = v.offset - at;
            d.vols.push_back(f);
        }
        d.vols.push_back(v);
        at = std::max(at, v.offset + v.size);
    }
    if (end > at && end - at >= 8 * MiB) {
        Volume f;
        f.kind = VKind::Free;
        f.offset = at;
        f.size = end - at;
        d.vols.push_back(f);
    }
}

namespace fakedisk {

State& model() {
    if (!gLoaded) {
        gLoaded = true;
        gModel = build();
        for (auto& d : gModel.disks) fakeRelayout(d);
    }
    return gModel;
}

State load() { return model(); }

void run(const std::string&, std::function<std::string(State&)> change, Done done) {
    g_timeout_add(900, [](gpointer p) -> gboolean {
        auto* w = static_cast<Pending*>(p);
        std::string err = w->change(model());
        for (auto& d : model().disks) fakeRelayout(d);
        if (w->done) w->done(err.empty(), err);
        delete w;
        return G_SOURCE_REMOVE;
    }, new Pending{std::move(change), std::move(done)});
}

} // namespace fakedisk
} // namespace dk
