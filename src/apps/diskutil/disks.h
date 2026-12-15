#pragma once
// Disk Utility's view of the machine's storage, and what it can do to it.
//
//  * Disks, partition tables, partitions, filesystems, LUKS: UDisks2 over D-Bus (no root; polkit asks
//    for an administrator when a change needs one). Formatting, resizing and checking go through
//    UDisks2 too (libblockdev: mkfs.*, resize2fs, ntfsresize, fsck...).
//  * LVM: UDisks2's lvm2 module (the udisks2-lvm2 package): volume groups and their logical volumes.
//  * ZFS: zpool / zfs (zfsutils): pools, their datasets and snapshots; changes through pkexec.
//
// VELOCITY_FAKE_DISKS=1: a made-up machine (an NVMe disk with Linux and Windows, a SATA disk in an LVM
// volume group, two disks in a ZFS pool, a USB stick) that every action changes in memory, after a
// moment. Nothing on the real machine is read or touched (tests, screenshots).
#include <functional>
#include <string>
#include <vector>

namespace dk {

using u64 = unsigned long long;

enum class VKind { Partition, Free, Whole, Extended };

// A partition (or the free space between them, or a filesystem on a disk with no partition table)
struct Volume {
    VKind kind = VKind::Partition;
    std::string id;           // the UDisks2 block object ("" for free space)
    std::string device;       // /dev/sda1
    int number = 0;           // partition number
    std::string label;        // the filesystem's name
    // IdType: ext4 ntfs vfat exfat btrfs xfs swap crypto_LUKS LVM2_member zfs_member ... ("" = none)
    std::string fs;
    std::string fsVersion, uuid;
    std::string partType;     // GPT type GUID / MBR type ("0x83")
    std::string partName;     // GPT partition name
    u64 offset = 0, size = 0;
    bool hasUsage = false;    // mounted: used / avail known (statvfs)
    u64 used = 0, avail = 0;
    std::vector<std::string> mounts;
    bool readOnly = false, system = false, swapOn = false;
    bool bootable = false;    // EFI system partition / MBR boot flag
    // LUKS: the unlocked inside ("" while locked), and what is in it
    std::string clearId, clearDevice, clearFs, clearLabel;
    std::vector<std::string> clearMounts;
    bool clearUsage = false;
    u64 clearUsed = 0, clearAvail = 0;
    std::string vg;           // LVM2_member: its volume group
    std::string pool;         // zfs_member: its pool
    std::string name() const; // what to call it: the label, else the partition name, else the device
    bool mounted() const { return !mounts.empty() || !clearMounts.empty(); }
};

struct Disk {
    std::string id;           // the whole disk's block object
    std::string driveId;      // the UDisks2 Drive object
    std::string device;       // /dev/sda
    std::string model, vendor, serial, bus;   // bus: nvme sata usb sdio scsi loop
    u64 size = 0;
    std::string table;        // gpt, dos ("" = no partition table)
    bool removable = false, ejectable = false, canPowerOff = false, rotational = false, readOnly = false;
    bool loop = false;
    std::string backingFile;  // a disk image
    std::vector<Volume> vols; // in order on the disk, the gaps (1 MiB or more) as Free
    bool external() const { return removable || bus == "usb" || bus == "sdio" || bus == "ieee1394"; }
    std::string name() const;
};

struct LV {
    std::string id;           // the UDisks2 LogicalVolume object
    std::string blockId;      // its block device (active), else ""
    std::string name, vg, device, fs, label, type;   // type: block, pool (thin pool), thin
    u64 size = 0;
    bool active = false, hasUsage = false;
    u64 used = 0, avail = 0;
    std::vector<std::string> mounts;
};

struct VG {
    std::string id, name, uuid;
    u64 size = 0, free = 0, extent = 0;
    std::vector<std::string> pvs;     // their devices
    std::vector<LV> lvs;
};

struct Dataset {
    std::string name;         // pool/a/b
    std::string type;         // filesystem, volume
    std::string mountpoint, compression;
    u64 used = 0, avail = 0, refer = 0;
    bool mounted = false;
    int snapshots = 0;
};

struct Pool {
    std::string name, health;
    u64 size = 0, alloc = 0, free = 0;
    int frag = 0;
    std::vector<std::string> vdevs;   // "mirror-0: /dev/sdc1 /dev/sdd1", or a disk
    std::vector<Dataset> datasets;
};

struct State {
    std::vector<Disk> disks;
    std::vector<VG> vgs;
    std::vector<Pool> pools;
    bool udisks = false;      // UDisks2 answered
    bool lvmModule = false;   // its lvm2 module is there
    bool lvmSeen = false;     // a partition is an LVM physical volume
    bool zfsTools = false;    // zpool / zfs are installed
    std::vector<std::string> formats;   // filesystems this machine can make (UDisks2 CanFormat)
};

bool fake();
const State& state();
void refresh();               // read it all again (a change also does this)
bool changed();               // UDisks2 said something changed since the last call (a disk came, a mount)

using Done = std::function<void(bool ok, const std::string& err)>;

// ---- volumes and disks
void mount(const std::string& id, Done done);
void unmount(const std::string& id, Done done);
void unlock(const std::string& id, const std::string& passphrase, Done done);
void lock(const std::string& id, Done done);
void setLabel(const std::string& id, const std::string& label, Done done);
// make a filesystem on a partition (or a whole disk without a table); encrypt: LUKS2 with `passphrase`
void format(const std::string& id, const std::string& fs, const std::string& label, bool encrypt,
            const std::string& passphrase, Done done);
// a new partition table (gpt / dos) over the whole disk, then one partition with `fs` ("" = leave it empty)
void eraseDisk(const std::string& diskId, const std::string& scheme, const std::string& fs, const std::string& label,
               bool encrypt, const std::string& passphrase, Done done);
// a partition at `offset` (bytes, on the disk) of `size`, formatted `fs` ("" = none)
void createPartition(const std::string& diskId, u64 offset, u64 size, const std::string& fs, const std::string& label,
                     Done done);
void deletePartition(const std::string& id, Done done);
// the partition's new size (its start stays) and its filesystem's with it
void resizePartition(const std::string& id, u64 size, Done done);
void setPartitionName(const std::string& id, const std::string& name, Done done);
// First Aid: check (clean = no problems found), repair
void check(const std::string& id, std::function<void(bool ok, bool clean, const std::string& err)> done);
void repair(const std::string& id, Done done);
void eject(const std::string& diskId, Done done);
void powerOff(const std::string& diskId, Done done);

bool canResize(const std::string& fs, bool shrink);
bool canCheck(const std::string& fs);

// ---- LVM
void createVG(const std::string& name, const std::vector<std::string>& blockIds, Done done);
void deleteVG(const std::string& vgId, Done done);
void createLV(const std::string& vgId, const std::string& name, u64 size, const std::string& fs, Done done);
void deleteLV(const std::string& lvId, Done done);
void resizeLV(const std::string& lvId, u64 size, Done done);
void activateLV(const std::string& lvId, bool on, Done done);

// ---- ZFS (pkexec)
void createDataset(const std::string& name, Done done);
void destroyDataset(const std::string& name, Done done);
void snapshotDataset(const std::string& name, const std::string& snap, Done done);
void scrubPool(const std::string& pool, Done done);
void mountDataset(const std::string& name, bool on, Done done);

// ---- the fake (fake.cpp)
namespace fakedisk {
State load();
void run(const std::string& what, std::function<std::string(State&)> change, Done done);   // later: change it
State& model();
}

} // namespace dk
