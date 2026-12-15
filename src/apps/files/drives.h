#pragma once
// Disks and partitions that are not mounted yet (an NTFS partition of Windows, a second
// drive, a USB stick that was ejected): listed from UDisks2 and mounted when clicked.
// Internal disks need an administrator (polkit asks through the shell's agent). A Windows
// partition left hibernated or not shut down fully (Fast Startup) is mounted read-only.
//
// VELOCITY_FAKE_DRIVES=1: made-up drives, "mounted" as folders under $XDG_RUNTIME_DIR (tests).
#include <functional>
#include <string>
#include <vector>

namespace finder::drives {

struct Drive {
    std::string id;          // the UDisks2 block object (or the fake's name)
    std::string device;      // /dev/sda1
    std::string name;        // its label ("" if it has none)
    std::string fs;          // "ntfs", "exfat", "ext4"...
    unsigned long long size = 0;
    bool removable = false;  // USB and the like (else an internal disk)
};

// Unmounted drives that hold a filesystem (refreshed now and then; cheap to call per frame).
const std::vector<Drive>& unmounted();
// Mounts it; done(ok, path, readOnly, err) on the UI thread.
void mount(const Drive& d,
           std::function<void(bool ok, const std::string& path, bool readOnly, const std::string& err)> done);
bool mounting(const std::string& id);   // a mount of it is under way

// VELOCITY_FAKE_DRIVES: the fakes mounted (name, path), and taking one away again
struct Mounted { std::string name, path; };
std::vector<Mounted> fakeMounted();
bool fakeUnmount(const std::string& path);
bool fake();

// What kind of disk holds a folder (or is a device, "/dev/sda1"): "nvme", "ssd", "hdd", "usb", or "" if
// it can't be told (a fake, a filesystem with no disk under it). Through LUKS / LVM to the disk below.
std::string diskKind(const std::string& pathOrDevice);

} // namespace finder::drives
