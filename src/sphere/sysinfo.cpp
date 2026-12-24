#include "sphere/sysinfo.h"
#include "sphere/i18n.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <dirent.h>
#include <linux/netlink.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace sysinfo {

static std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t i = s.find_first_not_of(" \t");
    return i == std::string::npos ? "" : s.substr(i);
}

bool isVelocityOS() {
    if (const char* e = getenv("VELOCITY_DISTRO"); e && *e) return !strcmp(e, "velocityos");
    std::ifstream f("/etc/os-release");
    if (!f) f.open("/usr/lib/os-release");
    std::string line;
    while (std::getline(f, line))
        if (line == "ID=velocityos" || line == "ID=\"velocityos\"") return true;
    return false;
}

std::string distroFamily() {
    if (const char* e = getenv("VELOCITY_DISTRO"); e && *e) return e;
    std::ifstream f("/etc/os-release");
    if (!f) f.open("/usr/lib/os-release");
    std::string line, id, like;
    while (std::getline(f, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'')) v = v.substr(1, v.size() - 2);
        if (k == "ID") id = v;
        else if (k == "ID_LIKE") like = v;
    }
    for (const char* known : {"ubuntu", "arch"})
        if (id == known) return id;
    // derivatives: ID_LIKE lists what they follow ("ubuntu debian", "arch")
    size_t p = 0;
    while (p < like.size()) {
        size_t e = like.find(' ', p);
        std::string w = like.substr(p, e == std::string::npos ? std::string::npos : e - p);
        if (w == "ubuntu" || w == "arch") return w;
        if (e == std::string::npos) break;
        p = e + 1;
    }
    return id;
}

std::string cpuModel() {
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    int cores = 0, procs = 0;
    std::string model;
    while (std::getline(f, line)) {
        if (line.rfind("processor", 0) == 0) procs++;
        if (line.rfind("model name", 0) == 0) {
            cores++;
            if (model.empty()) model = trim(line.substr(line.find(':') + 1));
        }
    }
    if (cores == 0) cores = procs;
    auto slurp = [](const char* path) -> std::string {
        std::ifstream in(path, std::ios::binary);
        if (!in) return {};
        std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        size_t z = s.find('\0');
        if (z != std::string::npos) s.resize(z);
        return trim(s);
    };
    if (model.empty()) {
        std::string fam = slurp("/sys/devices/soc0/family");
        std::string mach = slurp("/sys/devices/soc0/machine");
        if (!fam.empty() && !mach.empty())
            model = (mach.rfind(fam, 0) == 0) ? mach : (fam + " " + mach);
        else if (!mach.empty()) model = mach;
        else if (!fam.empty()) model = fam;
    }
    if (model.empty()) model = slurp("/proc/device-tree/model");
    if (model.empty()) return tr("Unknown CPU");
    return cores > 0 ? trf("%1 (%2 threads)", model, cores) : model;
}

std::string memoryTotal() {
    std::ifstream f("/proc/meminfo");
    std::string key;
    long kb = 0;
    while (f >> key >> kb) {
        if (key == "MemTotal:") {
            char buf[64];
            snprintf(buf, sizeof buf, "%.0f GB", kb / 1024.0 / 1024.0);
            return buf;
        }
        f.ignore(256, '\n');
    }
    return tr("Unknown");
}

std::string kernel() {
    utsname u{};
    uname(&u);
    return std::string(u.sysname) + " " + u.release + " " + u.machine;
}

std::string hostname() {
    char buf[256] = {0};
    gethostname(buf, sizeof buf - 1);
    std::string h = buf;
    auto dot = h.find('.');
    return dot == std::string::npos ? h : h.substr(0, dot);
}

std::string username() {
    if (const char* u = getenv("USER")) return u;
    if (passwd* p = getpwuid(getuid())) return p->pw_name;
    return "user";
}

std::string homeDir() {
    if (const char* h = getenv("HOME")) return h;
    if (passwd* p = getpwuid(getuid())) return p->pw_dir;
    return "/";
}

// headless tests: VELOCITY_FAKE_BATTERY=FILE ("PERCENT STATE [MINUTES]", as System Settings reads it)
static bool fakeBattery(float& pct, std::string& state) {
    const char* f = getenv("VELOCITY_FAKE_BATTERY");
    if (!f || !*f) return false;
    std::ifstream in(f);
    return (bool)(in >> pct >> state);
}

int batteryPercent() {
    float fp;
    std::string fs;
    if (fakeBattery(fp, fs)) return (int)std::lround(fp);
    for (const char* b : {"BAT0", "BAT1", "BATT", "battery", "qcom-battery"}) {
        std::ifstream f(std::string("/sys/class/power_supply/") + b + "/capacity");
        int v;
        if (f >> v) return v;
    }
    if (DIR* d = opendir("/sys/class/power_supply")) {
        int found = -1;
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::string dir = std::string("/sys/class/power_supply/") + e->d_name;
            std::string type, scope;
            std::ifstream(dir + "/type") >> type;
            std::ifstream(dir + "/scope") >> scope;
            if (type == "Battery" && scope != "Device") {
                int v;
                if (std::ifstream(dir + "/capacity") >> v) { found = v; break; }
            }
        }
        closedir(d);
        if (found >= 0) return found;
    }
    return -1;
}

int externalPower() {
    float fp;
    std::string fs;
    if (fakeBattery(fp, fs)) return -1;
    int seen = -1;
    if (DIR* d = opendir("/sys/class/power_supply")) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::string dir = std::string("/sys/class/power_supply/") + e->d_name;
            std::string type;
            std::ifstream(dir + "/type") >> type;
            if (type != "Mains" && type.rfind("USB", 0) != 0) continue;   // (not the batteries: a mouse's either)
            int on = 0;
            if (!(std::ifstream(dir + "/online") >> on)) continue;
            seen = std::max(seen, on ? 1 : 0);
        }
        closedir(d);
    }
    return seen;
}

bool batteryCharging() {
    float fp;
    std::string fs;
    if (fakeBattery(fp, fs)) return fs == "charging" || fs == "full";
    for (const char* b : {"BAT0", "BAT1", "BATT", "battery", "qcom-battery"}) {
        std::ifstream f(std::string("/sys/class/power_supply/") + b + "/status");
        std::string v;
        if (f >> v) {
            if (v == "Charging" || v == "Full") return true;
            // the battery's own state can lag the charger by seconds (and says "Not charging" when it
            // is kept below full): the charger being there is what counts
            return externalPower() == 1;
        }
    }
    return false;
}

bool powerEvent() {
    if (const char* f = getenv("VELOCITY_FAKE_BATTERY"); f && *f) {   // tests: the file changed
        static long long last = -1;
        struct stat st{};
        long long m = stat(f, &st) == 0 ? (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec : 0;
        bool changed = last >= 0 && m != last;
        last = m;
        return changed;
    }
    static int fd = -2;
    if (fd == -2) {   // the kernel's uevents (any user may listen to them)
        fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
        if (fd >= 0) {
            sockaddr_nl a{};
            a.nl_family = AF_NETLINK;
            a.nl_groups = 1;
            if (bind(fd, (sockaddr*)&a, sizeof a) != 0) {
                close(fd);
                fd = -1;
            }
        }
    }
    if (fd < 0) return false;
    bool power = false;
    char buf[8192];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof buf - 1, MSG_DONTWAIT);
        if (n <= 0) break;
        buf[n] = 0;
        // "change@/devices/.../power_supply/ADP1\0ACTION=change\0...SUBSYSTEM=power_supply\0..."
        for (ssize_t i = 0; i < n; i += (ssize_t)strlen(buf + i) + 1)
            if (!strcmp(buf + i, "SUBSYSTEM=power_supply")) power = true;
    }
    return power;
}

static std::string shellQuote(const std::string& s) {
    std::string o = "'";
    for (char c : s) {
        if (c == '\'') o += "'\\''";
        else o += c;
    }
    return o + "'";
}

std::string runCommand(const std::string& cwd, const std::string& cmd, int timeoutSec) {
    std::string full = "cd " + shellQuote(cwd) + " && timeout " + std::to_string(timeoutSec) +
                       " sh -c " + shellQuote(cmd) + " 2>&1 </dev/null";
    FILE* p = popen(full.c_str(), "r");
    if (!p) return "sh: failed to start command\n";
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, p)) > 0 && out.size() < 256 * 1024) out.append(buf, n);
    int rc = pclose(p);
    if (WIFEXITED(rc) && WEXITSTATUS(rc) == 124) out += "[timed out after " + std::to_string(timeoutSec) + "s]\n";
    return out;
}

} // namespace sysinfo
