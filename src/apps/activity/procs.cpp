#include "procs.h"
#include "sphere/appindex.h"
#include "sphere/i18n.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <set>
#include <unistd.h>
#include <unordered_map>

namespace am {

namespace {

double nowSec() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

// a small /proc file, whole ("" if unreadable)
std::string slurp(const std::string& path, size_t max = 65536) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    std::string s;
    char buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) break;
        s.append(buf, (size_t)n);
        if (s.size() >= max) break;
    }
    close(fd);
    return s;
}

// "VmRSS:     1234 kB" -> bytes; -1 if missing
long long statusKb(const std::string& status, const char* key) {
    size_t p = status.find(key);
    if (p == std::string::npos) return -1;
    return atoll(status.c_str() + p + strlen(key)) * 1024;
}

std::string baseName(const std::string& p) {
    size_t s = p.find_last_of('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

// launchers whose name says nothing about the app they start
bool genericExec(const std::string& e) {
    static const std::set<std::string> g = {"flatpak", "env", "sh", "bash", "python", "python3", "perl", "java",
                                            "snap", "gjs", "electron", "xdg-open", "gtk-launch", "gapplication",
                                            "dbus-send", "systemctl", "pkexec", "sudo"};
    return e.empty() || g.count(e);
}

} // namespace

int Memory::level() const {
    if (pressure >= 0) return pressure < 5 ? 0 : pressure < 25 ? 1 : 2;
    if (total <= 0) return 0;
    double avail = (double)(total - used) / (double)total;
    return avail > 0.2 ? 0 : avail > 0.08 ? 1 : 2;
}

Monitor::Monitor() {
    cores_ = std::max(1L, sysconf(_SC_NPROCESSORS_ONLN));
    tick_ = std::max(1L, sysconf(_SC_CLK_TCK));
}

const Proc* Monitor::find(int pid) const {
    for (auto& p : procs_)
        if (p.pid == pid) return &p;
    return nullptr;
}

const std::string& Monitor::userName(uid_t uid) {
    auto it = users_.find(uid);
    if (it != users_.end()) return it->second;
    struct passwd* pw = getpwuid(uid);
    return users_[uid] = pw && pw->pw_name ? pw->pw_name : std::to_string(uid);
}

void Monitor::sample(bool withIo, bool withSockets, bool withGpu) {
    double t = nowSec();
    dt_ = first_ ? 0 : t - last_;
    last_ = t;
    if (t - gpuScanAt_ > 60) findGpus();
    // each process's GPU clients: for the GPU tab, and for a card whose own load can't be read
    bool withDrm = withGpu;
    for (auto& g : gpus)
        withDrm |= g.driver != "i915" && g.driver != "xe" && g.driver != "amdgpu" && g.driver != "nvidia";
    std::map<std::pair<int, unsigned long long>, std::map<std::string, unsigned long long>> enginePrev;
    std::map<std::string, std::map<std::string, double>> procBusy;      // pci -> engine -> % (summed)
    std::map<std::string, std::pair<long long, int>> procMem;           // pci -> bytes, processes
    std::set<std::string> seenClients;

    // which program belongs to which installed app (by its executable's name)
    const auto& all = sphere::apps::all();
    static std::unordered_map<std::string, int> byExec;
    static size_t byExecFor = (size_t)-1;
    if (byExecFor != all.size()) {
        byExec.clear();
        for (size_t i = 0; i < all.size(); i++)
            if (!genericExec(all[i].exec) && !byExec.count(all[i].exec)) byExec[all[i].exec] = (int)i;
        byExecFor = all.size();
    }

    std::vector<Proc> out;
    std::map<std::pair<int, unsigned long long>, Prev> prev;
    std::map<std::pair<int, unsigned long long>, Cached> cache;
    unsigned long long kernelTicks = 0;
    int kernelThreads = 0;
    threads = 0;
    uid_t me = getuid();

    DIR* d = opendir("/proc");
    while (struct dirent* de = d ? readdir(d) : nullptr) {
        if (de->d_name[0] < '1' || de->d_name[0] > '9') continue;
        int pid = atoi(de->d_name);
        std::string dir = std::string("/proc/") + de->d_name;
        std::string stat = slurp(dir + "/stat", 4096);
        size_t lp = stat.find('('), rp = stat.rfind(')');
        if (lp == std::string::npos || rp == std::string::npos || rp + 2 >= stat.size()) continue;   // gone
        Proc p;
        p.pid = pid;
        p.comm = stat.substr(lp + 1, rp - lp - 1);
        // fields after "(comm) ": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt
        // utime stime cutime cstime priority nice num_threads itrealvalue starttime vsize rss
        char st = '?';
        int ppid = 0;
        unsigned long flags = 0;
        unsigned long long ut = 0, stm = 0, start = 0;
        long nthreads = 0;
        if (sscanf(stat.c_str() + rp + 2,
                   "%c %d %*d %*d %*d %*d %lu %*u %*u %*u %*u %llu %llu %*d %*d %*d %*d %ld %*d %llu",
                   &st, &ppid, &flags, &ut, &stm, &nthreads, &start) < 7)
            continue;
        p.state = st;
        p.ppid = ppid;
        p.ticks = ut + stm;
        p.start = start;
        p.threads = (int)nthreads;
        auto key = std::make_pair(pid, start);
        unsigned long long before = 0;
        bool known = false;
        if (auto it = prev_.find(key); it != prev_.end()) {
            before = it->second.ticks;
            known = true;
        }
        prev[key] = {p.ticks};
        double cpu = known && dt_ > 0 ? (double)(p.ticks - std::min(before, p.ticks)) / tick_ / dt_ * 100.0 : 0;
        threads += p.threads;
        if (flags & 0x00200000) {   // PF_KTHREAD: the kernel's own
            kernelTicks += p.ticks;
            kernelThreads++;
            continue;
        }
        p.cpu = cpu;

        std::string status = slurp(dir + "/status", 8192);
        if (size_t u = status.find("\nUid:"); u != std::string::npos) p.uid = (uid_t)atol(status.c_str() + u + 5);
        p.user = userName(p.uid);
        p.rss = statusKb(status, "\nVmRSS:");
        long long anon = statusKb(status, "\nRssAnon:"), shm = statusKb(status, "\nRssShmem:");
        p.anon = anon < 0 ? -1 : anon + std::max(0LL, shm);
        p.swap = statusKb(status, "\nVmSwap:");

        // the slow parts are read once per process
        Cached c;
        if (auto it = cache_.find(key); it != cache_.end()) c = it->second;
        else {
            std::string cl = slurp(dir + "/cmdline", 16384);
            std::string arg0 = cl.substr(0, cl.find('\0'));
            std::replace(cl.begin(), cl.end(), '\0', ' ');
            while (!cl.empty() && cl.back() == ' ') cl.pop_back();
            c.cmdline = cl;
            char buf[4096];
            ssize_t n = readlink((dir + "/exe").c_str(), buf, sizeof buf - 1);
            if (n > 0) {
                buf[n] = 0;
                c.exe = buf;
                if (c.exe.size() > 10 && c.exe.compare(c.exe.size() - 10, 10, " (deleted)") == 0)
                    c.exe.resize(c.exe.size() - 10);
            }
            // the kernel cuts names to 15 characters: the program's full name if it starts the same
            std::string b0 = baseName(arg0);
            if (size_t sp = b0.find(' '); sp != std::string::npos) b0.resize(sp);   // "sshd: user@pts/0"
            if (!b0.empty() && b0.rfind(p.comm, 0) == 0) c.name = b0;
            else if (!c.exe.empty() && baseName(c.exe).rfind(p.comm, 0) == 0) c.name = baseName(c.exe);
            else c.name = p.comm;
            auto app = byExec.find(c.exe.empty() ? c.name : baseName(c.exe));
            if (app == byExec.end()) app = byExec.find(c.name);
            c.app = app == byExec.end() ? -1 : app->second;
        }
        cache[key] = c;
        p.cmdline = c.cmdline;
        p.exe = c.exe;
        p.name = c.name;
        p.app = c.app;

        if (withIo && p.uid == me) {
            std::string io = slurp(dir + "/io", 4096);
            if (size_t r = io.find("read_bytes:"); r != std::string::npos) p.readBytes = atoll(io.c_str() + r + 11);
            if (size_t w = io.find("\nwrite_bytes:"); w != std::string::npos)
                p.writtenBytes = atoll(io.c_str() + w + 13);
        }
        if (withDrm && p.uid == me) {
            DrmUse u = readDrm(dir, key, seenClients);
            enginePrev[key] = u.ns;
            bool client = !u.ns.empty() || !u.mem.empty();   // (else it doesn't use a GPU: "—")
            p.gpu = client ? 0 : -1;
            p.gpuMem = client ? 0 : -1;
            for (auto& [k, v] : u.ns)
                if (k.find('#') == std::string::npos) p.gpuNs += v;   // (not the xe driver's cycle counts)
            for (auto& [k, b] : u.busy) {
                p.gpu = std::max(p.gpu, b);
                std::string pci = k.substr(0, k.find('/'));
                procBusy[pci][k.substr(k.find('/') + 1)] += b;
            }
            for (auto& [pci, m] : u.mem) {
                p.gpuMem += m;
                procMem[pci].first += m;
                procMem[pci].second++;
            }
        }
        if (withSockets && p.uid == me) {
            if (DIR* fd = opendir((dir + "/fd").c_str())) {
                p.sockets = 0;
                char buf[64];
                while (struct dirent* f = readdir(fd)) {
                    if (f->d_name[0] == '.') continue;
                    ssize_t n = readlinkat(dirfd(fd), f->d_name, buf, sizeof buf - 1);
                    if (n > 7 && memcmp(buf, "socket:", 7) == 0) p.sockets++;
                }
                closedir(fd);
            }
        }
        out.push_back(std::move(p));
    }
    if (d) closedir(d);

    // an app's main process shows as the app (its helpers, started by it, keep their names)
    std::unordered_map<int, size_t> byPid;
    for (size_t i = 0; i < out.size(); i++) byPid[out[i].pid] = i;
    for (auto& p : out) {
        if (p.app < 0) continue;
        auto par = byPid.find(p.ppid);
        if (par != byPid.end() && out[par->second].app == p.app) continue;
        p.name = all[p.app].displayName();   // in the user-interface language
    }

    // the kernel's threads, as one row
    Proc k;
    k.pid = 0;
    k.name = k.comm = "kernel_task";
    k.user = userName(0);
    k.kernel = true;
    k.state = 'R';
    k.threads = kernelThreads;
    k.ticks = kernelTicks;
    k.cpu = !first_ && dt_ > 0 ? (double)(kernelTicks - std::min(kernelPrev_, kernelTicks)) / tick_ / dt_ * 100.0 : 0;
    kernelPrev_ = kernelTicks;
    out.push_back(k);

    processes = (int)out.size();
    procs_ = std::move(out);
    prev_ = std::move(prev);
    cache_ = std::move(cache);
    if (withDrm) enginePrev_ = std::move(enginePrev);
    else enginePrev_.clear();   // (the next GPU sample starts afresh)
    readGpus(withDrm ? procBusy : std::map<std::string, std::map<std::string, double>>{}, procMem);

    readCpu();
    readMemory();
    readDisk();
    readNet();
    Point pt;
    pt.user = (float)(user / 100);
    pt.system = (float)(system / 100);
    pt.mem = mem.total > 0 ? (float)mem.used / (float)mem.total : 0;
    pt.memLevel = mem.level();
    pt.diskRead = (float)diskRate.bytesA;
    pt.diskWrite = (float)diskRate.bytesB;
    pt.netIn = (float)netRate.bytesA;
    pt.netOut = (float)netRate.bytesB;
    if (const Gpu* g = gpu()) {
        pt.gpu = g->busy < 0 ? 0 : (float)std::clamp(g->busy / 100, 0.0, 1.0);
        pt.gpuMem = g->memTotal > 0 && g->memUsed >= 0 ? (float)g->memUsed / (float)g->memTotal : 0;
    }
    if (!first_) history.push_back(pt);   // the first has no rates yet
    while (history.size() > kHistory) history.pop_front();
    first_ = false;
}

void Monitor::readCpu() {
    // cpu  user nice system idle iowait irq softirq steal
    std::string s = slurp("/proc/stat", 4096);
    unsigned long long v[8] = {};
    if (sscanf(s.c_str(), "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
               &v[6],
               &v[7]) < 4)
        return;
    unsigned long long d[8], total = 0;
    for (int i = 0; i < 8; i++) {
        d[i] = v[i] - std::min(cpuPrev_[i], v[i]);
        total += d[i];
        cpuPrev_[i] = v[i];
    }
    if (first_ || !total) return;
    user = 100.0 * (double)(d[0] + d[1]) / (double)total;
    system = 100.0 * (double)(d[2] + d[5] + d[6] + d[7]) / (double)total;
    idle = std::max(0.0, 100.0 - user - system);
}

void Monitor::readMemory() {
    std::string s = "\n" + slurp("/proc/meminfo", 16384);   // every key after a newline, the first one too
    auto kb = [&](const char* key) {
        std::string k = std::string("\n") + key + ":";
        size_t p = s.find(k);
        if (p == std::string::npos) return 0LL;
        return atoll(s.c_str() + p + k.size()) * 1024;
    };
    Memory m;
    m.total = kb("MemTotal");
    long long avail = kb("MemAvailable");
    m.used = std::max(0LL, m.total - avail);
    m.cached = kb("Cached") + kb("Buffers") + kb("SReclaimable");
    m.wired = kb("SUnreclaim") + kb("KernelStack") + kb("PageTables");
    m.compressed = kb("Zswap");
    m.app = std::max(0LL, m.used - m.wired - m.compressed);
    m.swapTotal = kb("SwapTotal");
    m.swapUsed = std::max(0LL, m.swapTotal - kb("SwapFree"));
    std::string psi = slurp("/proc/pressure/memory", 1024);
    if (size_t p = psi.find("avg10="); p != std::string::npos) m.pressure = atof(psi.c_str() + p + 6);
    mem = m;
}

void Monitor::readDisk() {
    // major minor name reads merged sectors ms writes merged sectors ...
    std::string s = slurp("/proc/diskstats", 1 << 20);
    Totals t;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t end = s.find('\n', pos);
        if (end == std::string::npos) end = s.size();
        std::string line = s.substr(pos, end - pos);
        pos = end + 1;
        char name[64] = {0};
        unsigned long long rd = 0, rsec = 0, wr = 0, wsec = 0;
        if (sscanf(line.c_str(), " %*u %*u %63s %llu %*u %llu %*u %llu %*u %llu", name, &rd, &rsec, &wr, &wsec) < 5)
            continue;
        std::string n = name;
        // whole disks only (partitions, loop devices and device-mapper / RAID volumes would count twice)
        if (n.rfind("loop", 0) == 0 || n.rfind("ram", 0) == 0 || n.rfind("zram", 0) == 0 || n.rfind("dm-", 0) == 0 ||
            n.rfind("md", 0) == 0 || n.rfind("sr", 0) == 0 || n.rfind("fd", 0) == 0)
            continue;
        if (access(("/sys/block/" + n).c_str(), F_OK) != 0) continue;
        t.a += rd;
        t.b += wr;
        t.bytesA += rsec * 512;
        t.bytesB += wsec * 512;
    }
    if (!first_ && dt_ > 0) {
        auto per = [&](unsigned long long now, unsigned long long was) {
            return (unsigned long long)std::llround((double)(now - std::min(was, now)) / dt_);
        };
        diskRate = {per(t.a, diskPrev_.a), per(t.b, diskPrev_.b), per(t.bytesA, diskPrev_.bytesA),
                    per(t.bytesB, diskPrev_.bytesB)};
    }
    disk = diskPrev_ = t;
}

void Monitor::readNet() {
    // Inter-|   Receive: bytes packets errs drop fifo frame compressed multicast | Transmit: bytes packets ...
    std::string s = slurp("/proc/net/dev", 1 << 18);
    Totals t;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t end = s.find('\n', pos);
        if (end == std::string::npos) end = s.size();
        std::string line = s.substr(pos, end - pos);
        pos = end + 1;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string ifname = line.substr(0, colon);
        ifname.erase(0, ifname.find_first_not_of(' '));
        if (ifname == "lo") continue;
        unsigned long long rb = 0, rp = 0, tb = 0, tp = 0;
        if (sscanf(line.c_str() + colon + 1, " %llu %llu %*u %*u %*u %*u %*u %*u %llu %llu", &rb, &rp, &tb, &tp) < 4)
            continue;
        t.a += rp;
        t.b += tp;
        t.bytesA += rb;
        t.bytesB += tb;
    }
    if (!first_ && dt_ > 0) {
        auto per = [&](unsigned long long now, unsigned long long was) {
            return (unsigned long long)std::llround((double)(now - std::min(was, now)) / dt_);
        };
        netRate = {per(t.a, netPrev_.a), per(t.b, netPrev_.b), per(t.bytesA, netPrev_.bytesA),
                   per(t.bytesB, netPrev_.bytesB)};
    }
    net = netPrev_ = t;
}

// ------------------------------------------------------------------- the GPU

namespace {

std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\r' || s.back() == '\t')) s.pop_back();
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(0, 1);
    return s;
}
long long fileNum(const std::string& path, long long dflt = -1) {
    std::string s = trimmed(slurp(path, 256));
    if (s.empty() || !(isdigit((unsigned char)s[0]) || s[0] == '-')) return dflt;
    return atoll(s.c_str());
}
std::vector<std::string> listDir(const std::string& path, const char* prefix) {
    std::vector<std::string> out;
    if (DIR* d = opendir(path.c_str())) {
        while (dirent* e = readdir(d))
            if (!strncmp(e->d_name, prefix, strlen(prefix))) out.push_back(e->d_name);
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// "Intel Arc Graphics", "AMD Radeon RX 6600/6600 XT/6600M", "NVIDIA GeForce RTX 3060" from pci.ids
std::string pciName(const std::string& vendor, const std::string& device) {
    static const char* files[] = {"/usr/share/hwdata/pci.ids", "/usr/share/misc/pci.ids", "/usr/share/pci.ids"};
    std::string v = vendor.size() > 2 && vendor[1] == 'x' ? vendor.substr(2) : vendor;
    std::string d = device.size() > 2 && device[1] == 'x' ? device.substr(2) : device;
    for (auto& c : v) c = (char)tolower((unsigned char)c);
    for (auto& c : d) c = (char)tolower((unsigned char)c);
    std::string short_ = v == "8086" ? "Intel" : v == "1002" ? "AMD" : v == "10de" ? "NVIDIA" : v == "1af4" ? "Virtio"
                       : v == "15ad" ? "VMware" : v == "80ee" ? "VirtualBox" : v == "1234" ? "QEMU" : "";
    for (const char* f : files) {
        FILE* fp = fopen(f, "r");
        if (!fp) continue;
        char line[512];
        bool inVendor = false;
        std::string vname, dname;
        while (fgets(line, sizeof line, fp)) {
            if (line[0] == '#' || line[0] == '\n') continue;
            if (line[0] != '\t') {
                if (inVendor) break;   // past it
                if (!strncmp(line, v.c_str(), 4) && line[4] == ' ') {
                    inVendor = true;
                    vname = trimmed(line + 4);
                }
            } else if (inVendor && line[1] != '\t' && !strncmp(line + 1, d.c_str(), 4) && line[5] == ' ') {
                dname = trimmed(line + 5);
                break;
            }
        }
        fclose(fp);
        if (vname.empty()) continue;
        if (short_.empty()) short_ = vname.substr(0, vname.find(' '));
        if (dname.empty()) return short_ + " " + tr("GPU");
        // the marketing name in brackets, when there is one ("Navi 23 [Radeon RX 6600/6600 XT/6600M]")
        auto a = dname.find('['), b = dname.rfind(']');
        std::string n = a != std::string::npos && b != std::string::npos && b > a ? dname.substr(a + 1, b - a - 1)
            : dname;
        return n.rfind(short_, 0) == 0 ? n : short_ + " " + n;
    }
    return short_.empty() ? tr("GPU") : short_ + " " + tr("GPU");
}

// "123 KiB" -> bytes
long long withUnit(const char* s) {
    char* end = nullptr;
    long long n = strtoll(s, &end, 10);
    while (end && *end == ' ') end++;
    if (end && !strncmp(end, "KiB", 3)) n *= 1024;
    else if (end && !strncmp(end, "MiB", 3)) n *= 1024 * 1024;
    else if (end && !strncmp(end, "GiB", 3)) n *= 1024LL * 1024 * 1024;
    return n;
}

} // namespace

void Monitor::findGpus() {
    gpuScanAt_ = nowSec();
    std::vector<Gpu> found;
    for (const std::string& card : listDir("/sys/class/drm", "card")) {
        if (card.find('-') != std::string::npos) continue;   // a connector (card1-eDP-1)
        std::string dev = "/sys/class/drm/" + card + "/device";
        char buf[512];
        ssize_t n = readlink((dev + "/driver").c_str(), buf, sizeof buf - 1);
        if (n <= 0) continue;
        buf[n] = 0;
        Gpu g;
        g.card = card;
        g.driver = baseName(buf);
        if (g.driver == "simple-framebuffer" || g.driver == "simpledrm" || g.driver == "vgem" || g.driver == "vkms")
            continue;
        if (char* rp = realpath(dev.c_str(), nullptr)) {
            g.pci = baseName(rp);
            free(rp);
        }
        g.name = pciName(trimmed(slurp(dev + "/vendor", 64)), trimmed(slurp(dev + "/device", 64)));
        g.primary = fileNum(dev + "/boot_vga", 0) == 1;
        g.integrated = (g.driver == "i915" || g.driver == "xe") && g.pci.rfind("0000:00:", 0) == 0;
        if (g.driver == "amdgpu") g.memTotal = fileNum(dev + "/mem_info_vram_total");
        found.push_back(g);
    }
    std::stable_sort(found.begin(), found.end(), [](const Gpu& a, const Gpu& b) { return a.primary > b.primary; });
    // keep what was measured (names stay; the numbers come next)
    gpus = found;
}

Monitor::DrmUse Monitor::readDrm(const std::string& dir, std::pair<int, unsigned long long> key,
                                 std::set<std::string>& seen) {
    DrmUse u;
    DIR* fd = opendir((dir + "/fd").c_str());
    if (!fd) return u;
    std::set<std::string> mine;
    std::map<std::string, int> cap;
    std::map<std::string, long long> resident, memory;
    char buf[64];
    while (struct dirent* f = readdir(fd)) {
        if (f->d_name[0] == '.') continue;
        ssize_t n = readlinkat(dirfd(fd), f->d_name, buf, sizeof buf - 1);
        if (n < 9 || memcmp(buf, "/dev/dri/", 9) != 0) continue;
        std::string info = slurp(dir + "/fdinfo/" + f->d_name, 16384);
        auto field = [&](const char* k) -> std::string {
            std::string kk = std::string("\n") + k + ":";
            size_t p = ("\n" + info).find(kk);
            if (p == std::string::npos) return "";
            size_t a = p + kk.size() - 1, e = info.find('\n', a);
            return trimmed(info.substr(a, e == std::string::npos ? std::string::npos : e - a));
        };
        std::string id = field("drm-client-id"), pdev = field("drm-pdev");
        if (id.empty()) continue;
        if (pdev.empty()) pdev = "?";
        std::string cid = pdev + "#" + id;
        if (!mine.insert(cid).second) continue;   // the same client through another descriptor
        if (!seen.insert(cid).second) continue;   // shared with a process listed before (forked): counted there
        size_t pos = 0;
        while (pos < info.size()) {
            size_t e = info.find('\n', pos);
            if (e == std::string::npos) e = info.size();
            std::string line = info.substr(pos, e - pos);
            pos = e + 1;
            size_t c = line.find(':');
            if (c == std::string::npos || line.rfind("drm-", 0) != 0) continue;
            std::string k = line.substr(4, c - 4);
            const char* v = line.c_str() + c + 1;
            while (*v == ' ' || *v == '\t') v++;
            if (k.rfind("engine-capacity-", 0) == 0) cap[pdev + "/" + k.substr(16)] = std::max(1, atoi(v));
            else if (k.rfind("engine-", 0) == 0) u.ns[pdev + "/" + k.substr(7)] += strtoull(v, nullptr, 10);
            else if (k.rfind("total-cycles-", 0) == 0)
                u.ns[pdev + "/" + k.substr(13) + "#t"] += strtoull(v, nullptr, 10);
            else if (k.rfind("cycles-", 0) == 0) u.ns[pdev + "/" + k.substr(7) + "#c"] += strtoull(v, nullptr, 10);
            else if (k.rfind("resident-", 0) == 0) resident[pdev] += withUnit(v);
            else if (k.rfind("memory-", 0) == 0) memory[pdev] += withUnit(v);
        }
    }
    closedir(fd);
    for (auto& [pdev, m] : memory) u.mem[pdev] = m;
    for (auto& [pdev, m] : resident) u.mem[pdev] = m;   // (newer drivers: what is actually in memory)
    // busy over the last interval, per engine
    auto it = enginePrev_.find(key);
    if (it == enginePrev_.end() || dt_ <= 0) return u;
    const auto& was = it->second;
    auto before = [&](const std::string& k) {
        auto w = was.find(k);
        return w == was.end() ? 0ULL : w->second;
    };
    for (auto& [k, v] : u.ns) {
        if (!was.count(k)) continue;
        double b;
        if (k.size() > 2 && k.compare(k.size() - 2, 2, "#c") == 0) {   // xe: cycles of the GPU's total
            std::string tk = k.substr(0, k.size() - 2) + "#t";
            auto t = u.ns.find(tk);
            if (t == u.ns.end() || !was.count(tk) || t->second <= before(tk)) continue;
            b = 100.0 * (double)(v - std::min(before(k), v)) / (double)(t->second - before(tk));
            u.busy[k.substr(0, k.size() - 2)] = std::min(100.0, b);
        } else if (k.find('#') == std::string::npos) {
            auto cp = cap.find(k);
            b = (double)(v - std::min(before(k), v)) / (dt_ * 1e9) * 100.0 / (cp == cap.end() ? 1 : cp->second);
            u.busy[k] = std::min(100.0, b);
        }
    }
    return u;
}

void Monitor::readGpus(const std::map<std::string, std::map<std::string, double>>& procBusy,
                       const std::map<std::string, std::pair<long long, int>>& procMem) {
    double t = nowSec();
    // NVIDIA's own driver: nvidia-smi (one call for every card)
    std::map<std::string, std::vector<std::string>> smi;   // "01:00.0" -> its fields
    if (std::any_of(gpus.begin(), gpus.end(), [](const Gpu& g) { return g.driver == "nvidia"; })) {
        if (FILE* p = popen("timeout 2 nvidia-smi --query-gpu=pci.bus_id,utilization.gpu,memory.used,memory.total,"
                            "temperature.gpu,clocks.gr,clocks.max.gr --format=csv,noheader,nounits 2>/dev/null", "r")) {
            char line[512];
            while (fgets(line, sizeof line, p)) {
                std::vector<std::string> f;
                std::string cur;
                for (char* c = line; *c && *c != '\n'; c++) {
                    if (*c == ',') f.push_back(trimmed(cur)), cur.clear();
                    else cur += *c;
                }
                f.push_back(trimmed(cur));
                if (f.size() >= 7 && f[0].size() >= 7) {
                    std::string bus = f[0].substr(f[0].size() - 7);
                    for (auto& c : bus) c = (char)tolower((unsigned char)c);
                    smi[bus] = f;
                }
            }
            pclose(p);
        }
    }
    for (Gpu& g : gpus) {
        std::string base = "/sys/class/drm/" + g.card, dev = base + "/device";
        g.busy = -1;
        g.busyFromProcs = false;
        // how long it slept (i915: RC6, xe: gt idle), per GT: busy = what is left of the interval
        std::vector<std::string> idleFiles;
        if (g.driver == "i915") {
            for (auto& gt : listDir(base + "/gt", "gt")) idleFiles.push_back(base + "/gt/" + gt + "/rc6_residency_ms");
            if (idleFiles.empty()) idleFiles.push_back(base + "/power/rc6_residency_ms");
            int f = (int)fileNum(base + "/gt/gt0/rps_act_freq_mhz", fileNum(base + "/gt_act_freq_mhz"));
            int m = (int)fileNum(base + "/gt/gt0/rps_max_freq_mhz", fileNum(base + "/gt_max_freq_mhz"));
            g.freq = f;
            g.maxFreq = m;
        } else if (g.driver == "xe") {
            for (auto& tile : listDir(dev, "tile"))
                for (auto& gt : listDir(dev + "/" + tile, "gt"))
                    idleFiles.push_back(dev + "/" + tile + "/" + gt + "/gtidle/idle_residency_ms");
            g.freq = (int)fileNum(dev + "/tile0/gt0/freq0/act_freq");
            g.maxFreq = (int)fileNum(dev + "/tile0/gt0/freq0/max_freq");
        }
        for (auto& f : idleFiles) {
            long long ms = fileNum(f);
            if (ms < 0) continue;
            GpuPrev& pv = gpuPrev_[f];
            if (pv.idleMs >= 0 && t > pv.at) {
                double slept = (double)ms - pv.idleMs, span = (t - pv.at) * 1000;
                g.busy = std::max(g.busy, std::clamp(100.0 * (1 - slept / span), 0.0, 100.0));
            }
            pv = {(double)ms, t};
        }
        if (g.driver == "amdgpu") {
            long long b = fileNum(dev + "/gpu_busy_percent");
            if (b >= 0) g.busy = (double)b;
            g.memUsed = fileNum(dev + "/mem_info_vram_used");
            g.memTotal = fileNum(dev + "/mem_info_vram_total");
            // the highest clock it can run at: the last line of pp_dpm_sclk ("2: 2600Mhz *")
            std::string sclk = slurp(dev + "/pp_dpm_sclk", 2048);
            int top = -1, cur = -1;
            size_t pos = 0;
            while (pos < sclk.size()) {
                size_t e = sclk.find('\n', pos);
                if (e == std::string::npos) e = sclk.size();
                std::string l = sclk.substr(pos, e - pos);
                pos = e + 1;
                if (size_t c = l.find(':'); c != std::string::npos) {
                    int mhz = atoi(l.c_str() + c + 1);
                    top = std::max(top, mhz);
                    if (l.find('*') != std::string::npos) cur = mhz;
                }
            }
            g.maxFreq = top;
            g.freq = cur;
        }
        if (g.driver == "nvidia") {
            std::string bus = g.pci.size() >= 7 ? g.pci.substr(g.pci.size() - 7) : g.pci;
            if (auto it = smi.find(bus); it != smi.end()) {
                auto& f = it->second;
                auto num = [](const std::string& s) {
                    return !s.empty() && isdigit((unsigned char)s[0]) ? atof(s.c_str()) : -1.0;
                };
                g.busy = num(f[1]);
                g.memUsed = num(f[2]) < 0 ? -1 : (long long)(num(f[2]) * 1024 * 1024);
                g.memTotal = num(f[3]) < 0 ? -1 : (long long)(num(f[3]) * 1024 * 1024);
                g.temp = num(f[4]);
                g.freq = (int)num(f[5]);
                g.maxFreq = (int)num(f[6]);
            }
        }
        // a temperature, where the card has a sensor (hwmon: amdgpu, nouveau, discrete Intel)
        if (g.temp < 0)
            for (auto& h : listDir(dev + "/hwmon", "hwmon")) {
                long long mc = fileNum(dev + "/hwmon/" + h + "/temp1_input");
                if (mc > 0) {
                    g.temp = mc / 1000.0;
                    break;
                }
            }
        // what this user's processes used: the load when the card can't say, the memory when it shares the computer's
        g.clients = 0;
        if (auto it = procMem.find(g.pci); it != procMem.end()) {
            g.clients = it->second.second;
            if (g.integrated || (g.memUsed < 0 && g.driver != "nvidia")) g.memUsed = it->second.first;
        }
        if (g.busy < 0 && !procBusy.empty()) {
            g.busy = 0;
            if (auto it = procBusy.find(g.pci); it != procBusy.end())
                for (auto& [e, b] : it->second) g.busy = std::max(g.busy, std::min(100.0, b));
            g.busyFromProcs = true;
        }
    }
}

// ------------------------------------------------------------------- formatting

std::string mhz(int m) { return m < 0 ? "—" : count((unsigned long long)m) + " MHz"; }

std::string bytes(long long b) {
    if (b < 0) return "—";
    if (b < 1024) return trn("%1 byte", "%1 bytes", b);
    const char* units[] = {"KB", "MB", "GB", "TB", "PB"};
    double v = (double)b / 1024;
    int u = 0;
    while (v >= 1024 && u < 4) {
        v /= 1024;
        u++;
    }
    char buf[32];
    snprintf(buf, sizeof buf, v >= 100 ? "%.0f %s" : "%.1f %s", v, units[u]);
    return buf;
}

std::string rate(double bps) {
    long long b = bps < 1 ? 0 : std::llround(bps);
    return b < 1024 ? trn("%1 byte/s", "%1 bytes/s", b) : bytes(b) + "/s";
}

std::string count(unsigned long long n) {
    std::string s = std::to_string(n), out;
    int k = 0;
    for (auto it = s.rbegin(); it != s.rend(); ++it) {
        if (k && k % 3 == 0) out += ',';
        out += *it;
        k++;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::string cpuTime(unsigned long long ticks, long hz) {
    unsigned long long cs = ticks * 100 / (unsigned long long)std::max(1L, hz);   // hundredths
    unsigned long long h = cs / 360000, m = cs / 6000 % 60, sec = cs / 100 % 60, c = cs % 100;
    char buf[48];
    if (h) snprintf(buf, sizeof buf, "%llu:%02llu:%02llu.%02llu", h, m, sec, c);
    else snprintf(buf, sizeof buf, "%llu:%02llu.%02llu", m, sec, c);
    return buf;
}

std::string percent(double p, int decimals) {
    char buf[32];
    snprintf(buf, sizeof buf, "%.*f%%", decimals, p);
    return buf;
}

} // namespace am
