// System Settings ▸ General ▸ Memory Compression: ZRAM, a swap device in memory that keeps what it is
// given compressed, made by zram-generator from /etc/systemd/zram-generator.conf. Reading needs no
// rights (the config, /sys/block/zram0, /proc/swaps, /proc/sys/vm); changing goes through
// session/velocity-zram under pkexec (an administrator). VELOCITY_FAKE_ZRAM=DIR: a pretend system in DIR
// (DIR/etc, DIR/sys/block/zram0, DIR/proc/swaps; and DIR/generator: zram-generator is installed), the helper
// run without pkexec and changing only files there (headless tests).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace zram {

struct Swap {   // swap on a disk (a partition or a file)
    std::string name, type;
    uint64_t size = 0, used = 0;
    int priority = 0;
};

struct State {
    bool generator = false;      // zram-generator is installed
    std::string installer;       // what `velocity-zram install` would use: apt, pacman, dnf, zypper ("" none)
    // the config (ours in /etc, or the distribution's)
    bool configured = false;     // a [zram0] with a size: compressed memory at start
    bool ours = false;           // /etc's file is the one System Settings writes
    int percent = 50;            // its size, % of the memory (-1: an expression of someone else's)
    std::string sizeExpr;        // as written ("ram / 2", "min(ram / 2, 8192)")
    std::string algorithm = "zstd";
    std::vector<std::string> algorithms;   // the kernel's
    int swappiness = 60;         // now
    bool swappinessOurs = false; // set in our sysctl.d file
    uint64_t memory = 0;         // bytes
    // the device now
    bool active = false;         // /dev/zram0 is swap now
    uint64_t disksize = 0, stored = 0, compressed = 0, used = 0;   // bytes: the size, what it holds, ...
    std::string algorithmNow;
    int priority = 0;
    std::vector<Swap> disks;
};

bool fake();
State read();

// what is being done right now ("" = nothing): shown with a spinner (English, tr it)
const std::string& busy();
using Done = std::function<void(bool ok, const std::string& error)>;
// velocity-zram set on|off PERCENT ALGORITHM SWAPPINESS (swappiness -1: the kernel's default)
void set(bool on, int percent, const std::string& algorithm, int swappiness, Done done);
void install(Done done);

} // namespace zram
