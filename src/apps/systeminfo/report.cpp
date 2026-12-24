// velocity-systeminfo: reading the report's sections (see report.h)
#include "report.h"

#include "sphere/appindex.h"
#include "sphere/i18n.h"
#include "sphere/sysinfo.h"
#include "sphere/system.h"
#include "sphere/version.h"

#include <dirent.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace sysreport {

namespace sys = sphere::sys;
using u64 = unsigned long long;

namespace {

std::string gRenderer;

// ------------------------------------------------------------------------------------- small helpers

std::string trim(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// a file's text, trimmed ("" when it can't be read)
std::string readFile(const std::string& path, size_t max = 1 << 20) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";
    std::string s;
    char buf[4096];
    size_t n;
    while (s.size() < max && (n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return trim(s);
}
std::string readRaw(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::vector<std::string> listDir(const std::string& dir) {
    std::vector<std::string> v;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.') v.push_back(e->d_name);
        closedir(d);
    }
    std::sort(v.begin(), v.end());
    return v;
}

bool exists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

std::string linkName(const std::string& path) {   // the last part of where a symlink points
    char buf[4096];
    ssize_t n = readlink(path.c_str(), buf, sizeof buf - 1);
    if (n <= 0) return "";
    std::string s(buf, (size_t)n);
    size_t sl = s.rfind('/');
    return sl == std::string::npos ? s : s.substr(sl + 1);
}
std::string realPath(const std::string& path) {
    char buf[PATH_MAX];
    return realpath(path.c_str(), buf) ? buf : "";
}

// runs of spaces made one ("WDC  WDS100T2B0A", "USB Audio  Analog Stereo")
std::string oneSpace(std::string s) {
    for (size_t p; (p = s.find("  ")) != std::string::npos;) s.erase(p, 1);
    return s;
}

// firmware text that says nothing
bool meaningless(const std::string& s) {
    static const char* none[] = {"", "Default string", "To Be Filled By O.E.M.", "To be filled by O.E.M.",
                                 "System Product Name", "System manufacturer", "System Version", "Not Specified",
                                 "Not Applicable", "None", "0", "0123456789", "Type1ProductConfigId", "N/A",
                                 "Unknown", "INVALID", "O.E.M."};
    for (const char* n : none)
        if (s == n) return true;
    return false;
}

std::string group3(u64 v) {   // 12345 -> 12,345
    std::string s = std::to_string(v), o;
    for (size_t i = 0; i < s.size(); i++) {
        if (i && (s.size() - i) % 3 == 0) o += ',';
        o += s[i];
    }
    return o;
}

std::string num(double v, int maxDecimals) {   // 2.50 -> "2.5", 3.0 -> "3"
    char b[48];
    snprintf(b, sizeof b, "%.*f", maxDecimals, v);
    std::string s = b;
    if (s.find('.') != std::string::npos) {
        while (s.back() == '0') s.pop_back();
        if (s.back() == '.') s.pop_back();
    }
    return s;
}

// sizes: memory in powers of two, disks in powers of ten (as their makers count them)
std::string binSize(u64 b) {
    static const char* u[] = {"bytes", "KB", "MB", "GB", "TB"};
    double v = (double)b;
    int i = 0;
    while (v >= 1024 && i < 4) v /= 1024, i++;
    return i == 0 ? std::to_string(b) + " bytes" : num(v, v < 10 ? 2 : v < 100 ? 1 : 0) + " " + u[i];
}
std::string decSize(u64 b) {
    static const char* u[] = {"bytes", "KB", "MB", "GB", "TB", "PB"};
    double v = (double)b;
    int i = 0;
    while (v >= 999.5 && i < 5) v /= 1000, i++;
    return i == 0 ? std::to_string(b) + " bytes" : num(v, v < 10 ? 2 : v < 100 ? 1 : 0) + " " + u[i];
}

std::string yesNo(bool b) { return b ? tr("Yes") : tr("No"); }

std::string hex4(const std::string& s) {   // "0x8086" -> "0x8086" (lower case, 4 digits)
    std::string h = s.rfind("0x", 0) == 0 ? s.substr(2) : s;
    for (auto& c : h) c = (char)tolower((unsigned char)c);
    while (h.size() < 4) h = "0" + h;
    return "0x" + h;
}

// key=value files (os-release, udev's database "E:" lines)
std::map<std::string, std::string> keyValues(const std::string& text, const std::string& prefix = "") {
    std::map<std::string, std::string> m;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!prefix.empty()) {
            if (line.rfind(prefix, 0) != 0) continue;
            line = line.substr(prefix.size());
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string v = line.substr(eq + 1);
        if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'') && v.back() == v[0]) v = v.substr(1, v.size() - 2);
        m[line.substr(0, eq)] = v;
    }
    return m;
}
// a device's properties in udev's database (/run/udev/data): "b259:0", "+dmi:id", "c189:3"
std::map<std::string, std::string> udevProps(const std::string& id) {
    return keyValues(readRaw("/run/udev/data/" + id), "E:");
}
std::string blockId(const std::string& sysDir) {   // "259:0" from <dir>/dev -> "b259:0"
    std::string d = readFile(sysDir + "/dev");
    return d.empty() ? "" : "b" + d;
}

// ------------------------------------------------------------------- the PCI and USB ID databases

struct IdDb {
    std::string text;
    bool loaded = false;
};
IdDb& idDb(bool usb) {
    static IdDb pci, usbDb;
    IdDb& db = usb ? usbDb : pci;
    if (!db.loaded) {
        db.loaded = true;
        const char* name = usb ? "usb.ids" : "pci.ids";
        for (const char* dir : {"/usr/share/hwdata/", "/usr/share/misc/", "/usr/share/", "/var/lib/usbutils/",
                                "/var/lib/pciutils/"}) {
            db.text = readRaw(std::string(dir) + name);
            if (!db.text.empty()) break;
        }
    }
    return db;
}
// a line starting with `key` (at the start of the text or of a line), from `from`; npos if none
size_t findLine(const std::string& t, const std::string& key, size_t from = 0, size_t until = std::string::npos) {
    for (size_t p = from; (p = t.find(key, p)) != std::string::npos && p < until; p++)
        if (p == 0 || t[p - 1] == '\n') return p;
    return std::string::npos;
}
std::string lineRest(const std::string& t, size_t p, size_t skip) {
    size_t e = t.find('\n', p);
    return trim(t.substr(p + skip, e == std::string::npos ? std::string::npos : e - p - skip));
}
// vendor and device names ("8086", "4692"): either may come back "" when the database doesn't know it
std::pair<std::string, std::string> idNames(bool usb, std::string vendor, std::string device) {
    auto low = [](std::string s) {
        if (s.rfind("0x", 0) == 0) s = s.substr(2);
        for (auto& c : s) c = (char)tolower((unsigned char)c);
        while (s.size() < 4) s = "0" + s;
        return s;
    };
    vendor = low(vendor);
    device = low(device);
    const std::string& t = idDb(usb).text;
    if (t.empty()) return {};
    size_t v = findLine(t, vendor + "  ");
    if (v == std::string::npos) return {};
    std::string vn = lineRest(t, v, 6);
    // the vendor's devices: the tab-indented lines up to the next vendor
    size_t next = v;
    for (size_t p = t.find('\n', v); p != std::string::npos && p + 1 < t.size(); p = t.find('\n', p + 1))
        if (t[p + 1] != '\t' && t[p + 1] != '#') {
            next = p + 1;
            break;
        }
    if (next == v) next = std::string::npos;
    size_t d = findLine(t, "\t" + device + "  ", v, next);
    return {vn, d == std::string::npos ? "" : lineRest(t, d, 7)};
}
// a PCI class ("0x030000"): its subclass's name ("VGA compatible controller")
std::string pciClass(const std::string& cls) {
    if (cls.size() < 6) return "";
    std::string c = cls.substr(cls.size() - 6);
    for (auto& ch : c) ch = (char)tolower((unsigned char)ch);
    const std::string& t = idDb(false).text;
    size_t p = findLine(t, "C " + c.substr(0, 2) + "  ");
    if (p == std::string::npos) return "";
    std::string name = lineRest(t, p, 6);
    size_t end = findLine(t, "C ", p + 1);
    size_t s = findLine(t, "\t" + c.substr(2, 2) + "  ", p, end);
    return s == std::string::npos ? name : lineRest(t, s, 5);
}

// shorter vendor names for the lists ("Intel Corporation" -> "Intel")
std::string shortVendor(std::string v) {
    if (size_t a = v.rfind(" ["); a != std::string::npos && v.back() == ']') return v.substr(a + 2, v.size() - a - 3);
    for (const char* suffix : {" Corporation", " Corp.", " Corp", " Inc.", " Inc", " Co., Ltd.", " Co., Ltd",
                               " Technology", " Semiconductor", " Electronics", ", Inc.", " Ltd.", " Ltd",
                               " Limited", " International", " Systems"})
        if (v.size() > strlen(suffix) && v.compare(v.size() - strlen(suffix), strlen(suffix), suffix) == 0)
            v.erase(v.size() - strlen(suffix));
    if (v.rfind("Advanced Micro Devices", 0) == 0) return "AMD";
    if (v.rfind("NVIDIA", 0) == 0) return "NVIDIA";
    if (v.rfind("Realtek", 0) == 0) return "Realtek";
    return trim(v);
}
// a device's name from the database: "GA106 [GeForce RTX 3060]" -> "GeForce RTX 3060"
std::string marketing(const std::string& n) {
    size_t a = n.find('['), b = n.rfind(']');
    if (a != std::string::npos && b != std::string::npos && b > a + 1) return n.substr(a + 1, b - a - 1);
    return n;
}

// ------------------------------------------------------------------------------- the machine

std::string dmi(const char* key) {
    std::string v = readFile(std::string("/sys/class/dmi/id/") + key);
    return meaningless(v) ? "" : v;
}

bool uefi() { return exists("/sys/firmware/efi"); }
// Secure Boot: 1 on, 0 off, -1 unknown (BIOS, or the variable can't be read)
int secureBoot() {
    std::string v = readRaw("/sys/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c");
    return v.size() >= 5 ? (v[4] ? 1 : 0) : -1;
}

std::string chassisName(const std::string& c) {
    if (c == "desktop") return tr("Desktop");
    if (c == "laptop") return tr("Laptop");
    if (c == "convertible") return tr("Convertible");
    if (c == "tablet") return tr("Tablet");
    if (c == "server") return tr("Server");
    if (c == "vm") return tr("Virtual Machine");
    if (c == "container") return tr("Container");
    if (c == "handset") return tr("Phone");
    if (c == "embedded") return tr("Embedded");
    return c;
}

struct Cpu {
    std::string model, vendor, family, modelNo, stepping, microcode;
    int threads = 0, cores = 0, sockets = 0;
    std::set<std::string> flags;
};
Cpu cpu() {
    Cpu c;
    std::ifstream f("/proc/cpuinfo");
    std::string line;
    std::set<std::string> cores, sockets;
    std::string phys, core;
    while (std::getline(f, line)) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) {
            if (!core.empty()) cores.insert(phys + "/" + core);
            core.clear();
            continue;
        }
        std::string k = trim(line.substr(0, colon)), v = trim(line.substr(colon + 1));
        if (k == "processor") c.threads++;
        else if (k == "model name" && c.model.empty()) c.model = v;
        else if (k == "vendor_id" && c.vendor.empty()) c.vendor = v;
        else if (k == "cpu family" && c.family.empty()) c.family = v;
        else if (k == "model" && c.modelNo.empty()) c.modelNo = v;
        else if (k == "stepping" && c.stepping.empty()) c.stepping = v;
        else if (k == "microcode" && c.microcode.empty()) c.microcode = v;
        else if (k == "physical id") phys = v, sockets.insert(v);
        else if (k == "core id") core = v;
        else if (k == "flags" && c.flags.empty()) {
            std::istringstream in(v);
            std::string w;
            while (in >> w) c.flags.insert(w);
        } else if ((k == "Hardware" || k == "Model") && c.model.empty()) {
            c.model = v;   // Arm boards
        } else if (k == "CPU implementer" && c.vendor.empty()) {
            if (v == "0x51") c.vendor = "Qualcomm";
            else if (v == "0x41") c.vendor = "ARM";
            else if (v == "0x61") c.vendor = "Apple";
        }
    }
    if (c.model.empty()) {
        std::string fam = trim(readFile("/sys/devices/soc0/family"));
        std::string mach = trim(readFile("/sys/devices/soc0/machine"));
        if (!fam.empty() && !mach.empty())
            c.model = (mach.rfind(fam, 0) == 0) ? mach : (fam + " " + mach);
        else if (!mach.empty()) c.model = mach;
        else if (!fam.empty()) c.model = fam;
    }
    if (c.model.empty()) {
        std::string dt = readFile("/proc/device-tree/model");
        dt.erase(std::find(dt.begin(), dt.end(), '\0'), dt.end());
        c.model = trim(dt);
    }
    if (!core.empty()) cores.insert(phys + "/" + core);
    c.cores = cores.empty() ? c.threads : (int)cores.size();
    c.sockets = std::max(1, (int)sockets.size());
    if (c.vendor == "GenuineIntel") c.vendor = "Intel";
    else if (c.vendor == "AuthenticAMD") c.vendor = "AMD";
    return c;
}

// "0-5,8" -> 7
int cpuCount(const std::string& list) {
    int n = 0;
    std::istringstream in(list);
    std::string part;
    while (std::getline(in, part, ',')) {
        int a = 0, b = 0;
        if (sscanf(part.c_str(), "%d-%d", &a, &b) == 2) n += b - a + 1;
        else if (sscanf(part.c_str(), "%d", &a) == 1) n++;
    }
    return n;
}

std::string mhz(const std::string& khz) {
    if (khz.empty()) return "";
    double g = atof(khz.c_str()) / 1e6;
    return g >= 1 ? num(g, 2) + " GHz" : num(g * 1000, 0) + " MHz";
}

u64 meminfo(const char* key) {   // kB -> bytes
    std::ifstream f("/proc/meminfo");
    std::string line;
    size_t n = strlen(key);
    while (std::getline(f, line))
        if (line.compare(0, n, key) == 0 && line.size() > n && line[n] == ':')
            return strtoull(line.c_str() + n + 1, nullptr, 10) * 1024;
    return 0;
}

std::vector<std::string> gpuNames() {
    std::vector<std::string> v;
    for (const auto& d : listDir("/sys/class/drm")) {
        if (d.rfind("card", 0) != 0 || d.find('-') != std::string::npos) continue;
        std::string dev = "/sys/class/drm/" + d + "/device";
        auto n = idNames(false, readFile(dev + "/vendor"), readFile(dev + "/device"));
        if (!n.second.empty()) v.push_back(shortVendor(n.first) + " " + marketing(n.second));
    }
    return v;
}

// ------------------------------------------------------------------------------------- displays

struct Edid {
    bool ok = false;
    std::string maker, name, serial;
    int year = 0, widthCm = 0, heightCm = 0, prefW = 0, prefH = 0;
};
std::string pnpName(const std::string& id) {
    std::string t = readRaw("/usr/share/hwdata/pnp.ids");
    size_t p = findLine(t, id + "\t");
    return p == std::string::npos ? id : lineRest(t, p, id.size() + 1);
}
Edid parseEdid(const std::string& e) {
    Edid d;
    if (e.size() < 128 || (unsigned char)e[0] != 0 || (unsigned char)e[1] != 0xff) return d;
    auto b = [&](size_t i) { return (unsigned)(unsigned char)e[i]; };
    unsigned m = b(8) << 8 | b(9);
    char id[4] = {(char)('A' - 1 + ((m >> 10) & 31)), (char)('A' - 1 + ((m >> 5) & 31)), (char)('A' - 1 + (m & 31)), 0};
    d.ok = true;
    d.maker = pnpName(id);
    d.year = b(17) ? 1990 + (int)b(17) : 0;
    d.widthCm = (int)b(21);
    d.heightCm = (int)b(22);
    for (size_t blk = 54; blk + 18 <= 126; blk += 18) {
        if (b(blk) || b(blk + 1)) {   // a detailed timing: the first is the preferred mode
            if (!d.prefW) {
                d.prefW = (int)(b(blk + 2) | (b(blk + 4) & 0xf0) << 4);
                d.prefH = (int)(b(blk + 5) | (b(blk + 7) & 0xf0) << 4);
            }
            continue;
        }
        std::string text;
        for (size_t i = blk + 5; i < blk + 18 && b(i) != 0x0a; i++) text += (char)b(i);
        text = trim(text);
        if (b(blk + 3) == 0xfc) d.name = text;
        else if (b(blk + 3) == 0xff) d.serial = text;
    }
    return d;
}

std::string connectorName(const std::string& c) {   // "HDMI-A-1" -> "HDMI 1", "eDP-1" -> "Built-in"
    if (c.rfind("eDP", 0) == 0 || c.rfind("LVDS", 0) == 0 || c.rfind("DSI", 0) == 0) return tr("Built-in");
    std::string s = c;
    if (size_t p = s.find("-A-"); p != std::string::npos) s.replace(p, 3, " ");
    else if (size_t q = s.rfind('-'); q != std::string::npos) s[q] = ' ';
    return s;
}

// ------------------------------------------------------------------------------- the sections

// the memory modules in their slots, as udev reads the firmware's tables (systemd 253 and later):
// MEMORY_DEVICE_<n>_SIZE and so on
std::map<std::string, std::string> dmiMemory() {
    auto p = udevProps("+dmi:id");
    if (p.empty()) {
        std::istringstream in(::sysinfo::runCommand("/", "udevadm info -q property /sys/devices/virtual/dmi/id"));
        std::string line;
        while (std::getline(in, line))
            if (size_t eq = line.find('='); eq != std::string::npos) p[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return p;
}
// the memory installed (the modules' sizes added up), 0 when they aren't known
u64 installedMemory() {
    u64 sum = 0;
    for (const auto& [k, v] : dmiMemory())
        if (k.rfind("MEMORY_DEVICE_", 0) == 0 && k.size() > 19 && k.compare(k.size() - 5, 5, "_SIZE") == 0 &&
            k.find_first_not_of("0123456789", 14) == k.size() - 5)
            sum += strtoull(v.c_str(), nullptr, 10);
    return sum;
}

Section overview() {
    Section s;
    Group g;
    sys::refreshMachine();
    const sys::Machine& m = sys::machine();
    std::string model = dmi("product_name"), maker = dmi("sys_vendor");
    std::string version = dmi("product_version"), family = dmi("product_family");
    if (model.empty()) model = m.model;
    if (maker.empty()) maker = m.vendor;
    if (!model.empty()) g.rows.push_back({tr("Model Name"), model});
    if (!family.empty() && family != model) g.rows.push_back({tr("Model Family"), family});
    if (!maker.empty()) g.rows.push_back({tr("Manufacturer"), maker});
    if (!m.chassis.empty()) g.rows.push_back({tr("Kind"), chassisName(m.chassis)});
    Cpu c = cpu();
    g.rows.push_back({tr("Processor"), tidy(c.model)});
    g.rows.push_back({tr("Cores"), trf("%1 (%2 threads)", c.cores, c.threads)});
    u64 installed = installedMemory();
    g.rows.push_back({tr("Memory"), binSize(installed ? installed : meminfo("MemTotal"))});
    std::string gpus;
    for (const auto& n : gpuNames()) gpus += (gpus.empty() ? "" : ", ") + n;
    if (gpus.empty()) gpus = tidy(gRenderer);
    if (!gpus.empty()) g.rows.push_back({tr("Graphics"), gpus});
    s.groups.push_back(g);

    Group fw{tr("Firmware"), "", {}};
    std::string bv = dmi("bios_vendor"), bver = dmi("bios_version"), bdate = dmi("bios_date");
    if (!bv.empty()) fw.rows.push_back({tr("Vendor"), bv});
    if (!bver.empty()) fw.rows.push_back({tr("Version"), bver});
    if (!bdate.empty()) fw.rows.push_back({tr("Release Date"), bdate});
    fw.rows.push_back({tr("Boot Mode"), uefi() ? "UEFI" : tr("Legacy BIOS")});
    if (uefi()) {
        int sb = secureBoot();
        fw.rows.push_back({tr("Secure Boot"), sb < 0 ? tr("Unknown") : sb ? tr("On") : tr("Off")});
    }
    s.groups.push_back(fw);

    Group board{tr("Motherboard"), "", {}};
    std::string bn = dmi("board_name"), bm = dmi("board_vendor"), bver2 = dmi("board_version");
    if (!bn.empty()) board.rows.push_back({tr("Model"), bn});
    if (!bm.empty()) board.rows.push_back({tr("Manufacturer"), bm});
    if (!bver2.empty()) board.rows.push_back({tr("Version"), bver2});
    if (!board.rows.empty()) s.groups.push_back(board);

    // serial number and UUID: readable by root only on most machines
    std::string serial = dmi("product_serial"), uuid = dmi("product_uuid");
    Group ids{tr("Identifiers"), "", {}};
    if (!serial.empty()) ids.rows.push_back({tr("Serial Number"), serial});
    if (!uuid.empty()) ids.rows.push_back({tr("Hardware UUID"), uuid});
    std::string mid = readFile("/etc/machine-id");
    if (!mid.empty()) ids.rows.push_back({tr("Machine ID"), mid});
    s.groups.push_back(ids);
    if (serial.empty()) s.note = tr("The serial number can be read only by an administrator.");
    return s;
}

Section processor() {
    Section s;
    Cpu c = cpu();
    struct utsname u;
    uname(&u);
    Group g;
    g.rows.push_back({tr("Name"), tidy(c.model)});
    if (!c.vendor.empty()) g.rows.push_back({tr("Manufacturer"), c.vendor});
    g.rows.push_back({tr("Architecture"), u.machine});
    if (c.sockets > 1) g.rows.push_back({tr("Processors"), std::to_string(c.sockets)});
    g.rows.push_back({tr("Cores"), std::to_string(c.cores)});
    g.rows.push_back({tr("Threads"), std::to_string(c.threads)});
    // hybrid processors: their performance and efficiency cores (as threads)
    int pc = cpuCount(readFile("/sys/devices/cpu_core/cpus")), ec = cpuCount(readFile("/sys/devices/cpu_atom/cpus"));
    if (pc && ec) {
        g.rows.push_back({tr("Performance Threads"), std::to_string(pc)});
        g.rows.push_back({tr("Efficiency Threads"), std::to_string(ec)});
    }
    std::string freq = "/sys/devices/system/cpu/cpu0/cpufreq/";
    std::string mx = mhz(readFile(freq + "cpuinfo_max_freq")), mn = mhz(readFile(freq + "cpuinfo_min_freq"));
    if (!mx.empty()) g.rows.push_back({tr("Maximum Speed"), mx});
    if (!mn.empty()) g.rows.push_back({tr("Minimum Speed"), mn});
    std::string drv = readFile(freq + "scaling_driver"), gov = readFile(freq + "scaling_governor");
    if (!drv.empty()) g.rows.push_back({tr("Frequency Driver"), gov.empty() ? drv : drv + " (" + gov + ")"});
    if (!c.family.empty())
        g.rows.push_back({tr("Family / Model / Stepping"), c.family + " / " + c.modelNo + " / " + c.stepping});
    if (!c.microcode.empty()) g.rows.push_back({tr("Microcode"), c.microcode});
    s.groups.push_back(g);

    Group cache{tr("Caches"), "", {}};
    std::string cdir = "/sys/devices/system/cpu/cpu0/cache/";
    for (const auto& idx : listDir(cdir)) {
        if (idx.rfind("index", 0) != 0) continue;
        std::string d = cdir + idx + "/";
        std::string level = readFile(d + "level"), type = readFile(d + "type"), size = readFile(d + "size");
        if (level.empty() || size.empty()) continue;
        int shared = cpuCount(readFile(d + "shared_cpu_list"));
        std::string label = "L" + level + (type == "Data" ? " " + tr("Data") : type == "Instruction"
                                           ? " " + tr("Instruction") : "");
        u64 kb = strtoull(size.c_str(), nullptr, 10) * (size.back() == 'M' ? 1024 : 1);
        std::string v = binSize(kb * 1024);
        if (shared > 0 && shared < c.threads) v += " " + trf("(shared by %1 threads)", shared);
        else if (shared >= c.threads && c.threads > 1) v += " " + tr("(shared by all)");
        cache.rows.push_back({label, v});
    }
    if (!cache.rows.empty()) s.groups.push_back(cache);

    Group feat{tr("Features"), "", {}};
    if (c.flags.count("vmx")) feat.rows.push_back({tr("Virtualization"), "Intel VT-x"});
    else if (c.flags.count("svm")) feat.rows.push_back({tr("Virtualization"), "AMD-V"});
    else if (c.flags.count("hypervisor"))
        feat.rows.push_back({tr("Virtualization"), tr("Running in a virtual machine")});
    std::string sets;
    for (auto [flag, name] : std::vector<std::pair<const char*, const char*>>{
             {"sse4_2", "SSE4.2"}, {"avx", "AVX"}, {"avx2", "AVX2"}, {"fma", "FMA3"}, {"avx512f", "AVX-512"},
             {"avx_vnni", "AVX-VNNI"}, {"aes", "AES"}, {"sha_ni", "SHA"}, {"neon", "NEON"}, {"asimd", "ASIMD"}})
        if (c.flags.count(flag)) sets += (sets.empty() ? "" : ", ") + std::string(name);
    if (!sets.empty()) feat.rows.push_back({tr("Instruction Sets"), sets});
    if (c.flags.count("ht")) feat.rows.push_back({tr("Hyper-Threading"), yesNo(c.threads > c.cores)});
    if (!feat.rows.empty()) s.groups.push_back(feat);
    return s;
}

Section memory() {
    Section s;
    Group g;
    u64 total = meminfo("MemTotal"), avail = meminfo("MemAvailable");
    if (u64 installed = installedMemory()) g.rows.push_back({tr("Installed"), binSize(installed)});
    g.rows.push_back({tr("Usable"), binSize(total)});
    g.rows.push_back({tr("Available"), binSize(avail)});
    g.rows.push_back({tr("In Use"), binSize(total > avail ? total - avail : 0)});
    u64 swap = meminfo("SwapTotal"), swapFree = meminfo("SwapFree");
    g.rows.push_back({tr("Swap"), swap ? trf("%1 (%2 used)", binSize(swap), binSize(swap - swapFree)) : tr("None")});
    s.groups.push_back(g);

    // the modules in their slots
    auto p = dmiMemory();
    int slots = 0, used = 0;
    for (int i = 0; i < 64; i++) {
        std::string k = "MEMORY_DEVICE_" + std::to_string(i) + "_";
        if (!p.count(k + "LOCATOR")) {
            if (i > 8) break;
            continue;
        }
        slots++;
        std::string locator = p[k + "LOCATOR"];
        Group m{locator, "", {}};
        u64 size = strtoull(p[k + "SIZE"].c_str(), nullptr, 10);
        if (p[k + "PRESENT"] == "0" || !size) {
            m.detail = tr("Empty");
            m.rows.push_back({tr("Size"), tr("Empty")});
        } else {
            used++;
            m.detail = binSize(size);
            m.rows.push_back({tr("Size"), binSize(size)});
            std::string type = p[k + "TYPE"];
            if (!meaningless(type)) m.rows.push_back({tr("Type"), type});
            std::string sp = p[k + "CONFIGURED_SPEED_MTS"], rated = p[k + "SPEED_MTS"];
            if (!sp.empty()) {
                std::string v = sp + " MT/s";
                if (!rated.empty() && rated != sp) v += " " + trf("(rated %1 MT/s)", rated);
                m.rows.push_back({tr("Speed"), v});
            }
            for (auto [key, label] : std::vector<std::pair<const char*, const char*>>{
                     {"MANUFACTURER", "Manufacturer"}, {"PART_NUMBER", "Part Number"},
                     {"SERIAL_NUMBER", "Serial Number"}, {"FORM_FACTOR", "Form Factor"}, {"RANK", "Rank"}}) {
                std::string v = trim(p[k + key]);
                if (!meaningless(v)) m.rows.push_back({tr(label), v});
            }
            std::string bank = p[k + "BANK_LOCATOR"];
            if (!meaningless(bank)) m.rows.push_back({tr("Bank"), bank});
        }
        s.groups.push_back(m);
    }
    if (slots) {
        s.groups[0].rows.push_back({tr("Slots"), trf("%1 of %2 in use", used, slots)});
        if (p.count("MEMORY_ARRAY_MAX_CAPACITY"))
            s.groups[0].rows.push_back(
                {tr("Maximum Supported"), binSize(strtoull(p["MEMORY_ARRAY_MAX_CAPACITY"].c_str(), nullptr, 10))});
        std::string ecc = p["MEMORY_ARRAY_EC_TYPE"];
        if (!ecc.empty() && !meaningless(ecc)) s.groups[0].rows.push_back({tr("Error Correction"), ecc});
    } else {
        s.note = tr("The memory modules aren't listed: udev doesn't read them on this system.");
    }

    // swap devices and compressed swap
    std::ifstream f("/proc/swaps");
    std::string line;
    std::getline(f, line);
    Group sw{tr("Swap Space"), "", {}};
    while (std::getline(f, line)) {
        std::istringstream in(line);
        std::string dev, type;
        u64 size = 0, usedKb = 0;
        if (!(in >> dev >> type >> size >> usedKb)) continue;
        std::string kind = dev.find("zram") != std::string::npos ? tr("Compressed (zram)")
                         : type == "file" ? tr("File") : tr("Partition");
        sw.rows.push_back({dev, trf("%1, %2 used", binSize(size * 1024), binSize(usedKb * 1024)) + " · " + kind});
    }
    if (!sw.rows.empty()) s.groups.push_back(sw);
    return s;
}

Section graphics() {
    Section s;
    for (const auto& d : listDir("/sys/class/drm")) {
        if (d.rfind("card", 0) != 0 || d.find('-') != std::string::npos) continue;
        std::string dev = "/sys/class/drm/" + d + "/device";
        std::string vid = readFile(dev + "/vendor"), did = readFile(dev + "/device");
        auto n = idNames(false, vid, did);
        std::string driver = linkName(dev + "/driver");
        Group g;
        g.title = n.second.empty() ? (driver.empty() ? d : driver) : marketing(n.second);
        g.detail = shortVendor(n.first);
        if (!n.second.empty() && marketing(n.second) != n.second) g.rows.push_back({tr("Chip"), n.second});
        if (!driver.empty()) g.rows.push_back({tr("Driver"), driver});
        std::string bus = linkName(dev);
        if (!bus.empty()) g.rows.push_back({tr("Bus"), "PCI " + bus});
        std::string ls = readFile(dev + "/current_link_speed"), lw = readFile(dev + "/current_link_width");
        if (!ls.empty() && !lw.empty() && lw != "0") g.rows.push_back({tr("Link"), "x" + lw + ", " + ls});
        u64 vram = strtoull(readFile(dev + "/mem_info_vram_total").c_str(), nullptr, 10);
        if (vram) g.rows.push_back({tr("Video Memory"), binSize(vram)});
        if (driver == "nvidia") {
            std::string q = trim(::sysinfo::runCommand("/",
                "nvidia-smi --query-gpu=memory.total,driver_version --format=csv,noheader,nounits", 3));
            size_t comma = q.find(',');
            if (comma != std::string::npos) {
                u64 mb = strtoull(q.c_str(), nullptr, 10);
                if (mb) g.rows.push_back({tr("Video Memory"), binSize(mb << 20)});
                g.rows.push_back({tr("Driver Version"), trim(q.substr(comma + 1))});
            }
        } else if (driver == "i915" || driver == "xe") {
            g.rows.push_back({tr("Video Memory"), tr("Shared with the system")});
        }
        if (readFile(dev + "/boot_vga") == "1") g.rows.push_back({tr("Main Graphics"), tr("Yes")});
        g.rows.push_back({tr("Vendor ID"), hex4(vid)});
        g.rows.push_back({tr("Device ID"), hex4(did)});
        s.groups.push_back(g);
    }
    if (!gRenderer.empty()) {
        sys::GraphicsInfo gi = sys::graphicsInfo();
        Group r{tr("Drawing"), "", {}};
        r.rows.push_back({tr("Renderer"), gRenderer});
        if (gi.known) {
            if (!gi.driver.empty()) r.rows.push_back({"OpenGL", gi.driver});
            r.rows.push_back({tr("Effects"), gi.mode == "lite" ? tr("Reduced") : tr("Full")});
        }
        s.groups.push_back(r);
    }

    // the screens: connectors with something plugged in, their EDID, and the mode in use
    sys::refreshMonitors();
    for (const auto& d : listDir("/sys/class/drm")) {
        size_t dash = d.find('-');
        if (d.rfind("card", 0) != 0 || dash == std::string::npos) continue;
        std::string dir = "/sys/class/drm/" + d;
        if (readFile(dir + "/status") != "connected") continue;
        std::string conn = d.substr(dash + 1);
        Edid e = parseEdid(readRaw(dir + "/edid"));
        Group g;
        g.title = !e.name.empty() ? e.name : connectorName(conn);
        g.detail = e.ok ? e.maker : "";
        g.rows.push_back({tr("Connection"), connectorName(conn)});
        for (const auto& m : sys::monitors()) {
            if (m.connector != conn || !m.active) continue;
            g.rows.push_back({tr("Resolution"), std::to_string(m.width) + " × " + std::to_string(m.height)});
            if (m.refresh > 0) g.rows.push_back({tr("Refresh Rate"), num(m.refresh, 2) + " Hz"});
            if (m.scale > 0) g.rows.push_back({tr("Scale"), num(m.scale * 100, 0) + "%"});
            if (m.primary) g.rows.push_back({tr("Main Display"), tr("Yes")});
        }
        if (e.prefW)
            g.rows.push_back({tr("Native Resolution"), std::to_string(e.prefW) + " × " + std::to_string(e.prefH)});
        if (e.widthCm && e.heightCm) {
            double inch = std::sqrt((double)e.widthCm * e.widthCm + (double)e.heightCm * e.heightCm) / 2.54;
            g.rows.push_back({tr("Size"), trf("%1-inch (%2 × %3 cm)", num(inch, 0), e.widthCm, e.heightCm)});
        }
        if (e.year) g.rows.push_back({tr("Year Made"), std::to_string(e.year)});
        if (!e.serial.empty()) g.rows.push_back({tr("Serial Number"), e.serial});
        s.groups.push_back(g);
    }
    if (s.groups.empty()) s.note = tr("No graphics cards were found.");
    return s;
}

Section storage() {
    Section s;
    // mounts: /dev/<name> -> where, which file system
    std::map<std::string, std::pair<std::string, std::string>> mounts;
    {
        std::ifstream f("/proc/self/mounts");
        std::string dev, where, fs, rest;
        while (f >> dev >> where >> fs && std::getline(f, rest)) {
            std::string real = dev.rfind("/dev/", 0) == 0 ? realPath(dev) : dev;
            if (real.rfind("/dev/", 0) != 0) continue;
            std::string name = real.substr(5);
            for (size_t p; (p = where.find("\\040")) != std::string::npos;) where.replace(p, 4, " ");
            if (!mounts.count(name)) mounts[name] = {where, fs};
        }
    }
    auto partRows = [&](const std::string& name, const std::string& sysDir, Group& g) {
        u64 size = strtoull(readFile(sysDir + "/size").c_str(), nullptr, 10) * 512;
        auto props = udevProps(blockId(sysDir));
        std::string fs = props["ID_FS_TYPE"], label = props["ID_FS_LABEL"];
        std::string v = decSize(size);
        if (!fs.empty()) v += ", " + fs;
        if (mounts.count(name)) {
            const auto& [where, mfs] = mounts[name];
            v += " · " + where;
            struct statvfs st;
            if (statvfs(where.c_str(), &st) == 0)
                v += " " + trf("(%1 free)", decSize((u64)st.f_bavail * st.f_frsize));
        }
        g.rows.push_back({label.empty() ? name : name + " (" + label + ")", v});
    };
    for (const auto& b : listDir("/sys/block")) {
        if (b.rfind("loop", 0) == 0 || b.rfind("ram", 0) == 0 || b.rfind("zram", 0) == 0 || b.rfind("dm-", 0) == 0 ||
            b.rfind("md", 0) == 0 || b.rfind("nbd", 0) == 0)
            continue;
        std::string dir = "/sys/block/" + b;
        u64 size = strtoull(readFile(dir + "/size").c_str(), nullptr, 10) * 512;
        bool optical = b.rfind("sr", 0) == 0;
        if (!size && !optical) continue;
        std::string model = readFile(dir + "/device/model"), vendor = readFile(dir + "/device/vendor");
        std::string path = realPath(dir);
        bool usb = path.find("/usb") != std::string::npos;
        std::string bus = b.rfind("nvme", 0) == 0 ? "NVMe" : b.rfind("mmcblk", 0) == 0 ? tr("SD Card")
                        : usb ? "USB" : optical ? "SATA" : path.find("/ata") != std::string::npos ? "SATA"
                        : b.rfind("vd", 0) == 0 ? tr("Virtual") : "";
        bool rotational = readFile(dir + "/queue/rotational") == "1";
        auto props = udevProps(blockId(dir));
        if (model.empty()) model = props["ID_MODEL"];
        for (auto& ch : model)
            if (ch == '_') ch = ' ';
        model = oneSpace(trim(model));
        Group g;
        g.title = model.empty() ? b : model;
        g.detail = size ? decSize(size) : tr("No disc");
        if (!vendor.empty() && vendor != "ATA" && model.rfind(vendor, 0) != 0) g.rows.push_back({tr("Vendor"), vendor});
        g.rows.push_back({tr("Device"), "/dev/" + b});
        if (size) g.rows.push_back({tr("Capacity"), decSize(size) + " (" + group3(size) + " " + tr("bytes") + ")"});
        std::string kind = optical ? tr("Optical Drive") : b.rfind("mmcblk", 0) == 0 ? tr("Memory Card")
                         : rotational ? tr("Hard Disk") : tr("Solid State");
        g.rows.push_back({tr("Kind"), kind});
        if (!bus.empty()) g.rows.push_back({tr("Connection"), bus});
        g.rows.push_back({tr("Removable"), yesNo(readFile(dir + "/removable") == "1" || usb)});
        std::string fw = readFile(dir + "/device/firmware_rev");
        if (fw.empty()) fw = readFile(dir + "/device/rev");
        if (fw.empty()) fw = props["ID_REVISION"];
        if (!fw.empty()) g.rows.push_back({tr("Firmware"), fw});
        std::string serial = readFile(dir + "/device/serial");
        if (serial.empty()) serial = props["ID_SERIAL_SHORT"];
        if (!serial.empty()) g.rows.push_back({tr("Serial Number"), serial});
        std::string table = props["ID_PART_TABLE_TYPE"];
        if (!table.empty())
            g.rows.push_back({tr("Partition Map"), table == "gpt" ? "GPT" : table == "dos" ? "MBR" : table});
        if (b.rfind("nvme", 0) == 0) {
            std::string ctl = dir + "/device";   // nvme0n1/device = the controller (nvme0)
            std::string tr2 = readFile(ctl + "/transport");
            std::string ls = readFile(ctl + "/device/current_link_speed"),
                lw = readFile(ctl + "/device/current_link_width");
            if (!ls.empty() && !lw.empty()) g.rows.push_back({tr("Link"), "x" + lw + ", " + ls});
        }
        bool any = false;
        for (const auto& p : listDir(dir))
            if (p.rfind(b, 0) == 0 && exists(dir + "/" + p + "/partition")) {
                partRows(p, dir + "/" + p, g);
                any = true;
            }
        if (!any && size) partRows(b, dir, g);   // a file system on the whole disk
        s.groups.push_back(g);
    }
    if (s.groups.empty()) s.note = tr("No disks were found.");
    return s;
}

Section pci() {
    Section s;
    std::string base = "/sys/bus/pci/devices/";
    for (const auto& a : listDir(base)) {
        std::string d = base + a;
        std::string vid = readFile(d + "/vendor"), did = readFile(d + "/device");
        auto n = idNames(false, vid, did);
        std::string cls = pciClass(readFile(d + "/class"));
        Group g;
        g.title = n.second.empty() ? (cls.empty() ? a : cls) : marketing(n.second);
        g.detail = shortVendor(n.first);
        if (!cls.empty()) g.rows.push_back({tr("Kind"), cls});
        g.rows.push_back({tr("Slot"), a});
        std::string driver = linkName(d + "/driver");
        g.rows.push_back({tr("Driver"), driver.empty() ? tr("None") : driver});
        std::string ls = readFile(d + "/current_link_speed"), lw = readFile(d + "/current_link_width");
        if (!ls.empty() && !lw.empty() && lw != "0" && ls.find("Unknown") == std::string::npos)
            g.rows.push_back({tr("Link"), "x" + lw + ", " + ls});
        auto sub = idNames(false, readFile(d + "/subsystem_vendor"), "ffff");
        if (!sub.first.empty() && sub.first != n.first) g.rows.push_back({tr("Made For"), shortVendor(sub.first)});
        g.rows.push_back({tr("ID"), hex4(vid).substr(2) + ":" + hex4(did).substr(2) + " (rev " +
                                    hex4(readFile(d + "/revision")).substr(4) + ")"});
        s.groups.push_back(g);
    }
    if (s.groups.empty()) s.note = tr("No PCI devices were found.");
    return s;
}

std::string usbSpeed(const std::string& mbps) {
    int v = atoi(mbps.c_str());
    if (!v) return "";
    std::string what = v >= 20000 ? "USB 3.2 Gen 2×2" : v >= 10000 ? "USB 3.2 Gen 2" : v >= 5000 ? "USB 3.2 Gen 1"
                     : v >= 480 ? "USB 2.0" : v >= 12 ? "USB 1.1" : "USB 1.0";
    std::string rate = v >= 1000 ? num(v / 1000.0, 1) + " Gb/s" : num(v, 1) + " Mb/s";
    return rate + " (" + what + ")";
}

Section usb() {
    Section s;
    std::string base = "/sys/bus/usb/devices/";
    Group buses{tr("Buses"), "", {}};
    for (const auto& a : listDir(base)) {
        if (a.find(':') != std::string::npos) continue;
        std::string d = base + a;
        if (a.rfind("usb", 0) == 0) {
            buses.rows.push_back({trf("Bus %1", a.substr(3)), usbSpeed(readFile(d + "/speed"))});
            continue;
        }
        std::string vid = readFile(d + "/idVendor"), pid = readFile(d + "/idProduct");
        auto n = idNames(true, vid, pid);
        std::string product = readFile(d + "/product"), maker = readFile(d + "/manufacturer");
        bool hub = readFile(d + "/bDeviceClass") == "09";
        Group g;
        g.title = !product.empty() ? product : !n.second.empty() ? n.second : hub ? tr("USB Hub") : a;
        g.detail = !maker.empty() ? maker : shortVendor(n.first);
        if (hub) g.rows.push_back({tr("Kind"), tr("Hub")});
        std::string sp = usbSpeed(readFile(d + "/speed"));
        if (!sp.empty()) g.rows.push_back({tr("Speed"), sp});
        g.rows.push_back({tr("Port"), a});
        g.rows.push_back({tr("ID"), vid + ":" + pid});
        std::string ver = readFile(d + "/version");
        if (!ver.empty()) g.rows.push_back({tr("USB Version"), ver});
        std::string power = readFile(d + "/bMaxPower");
        if (!power.empty() && power != "0mA") g.rows.push_back({tr("Power Needed"), power});
        std::string serial = readFile(d + "/serial");
        if (!serial.empty()) g.rows.push_back({tr("Serial Number"), serial});
        std::set<std::string> drivers;
        for (const auto& i : listDir(d))
            if (i.rfind(a + ":", 0) == 0) {
                std::string drv = linkName(d + "/" + i + "/driver");
                if (!drv.empty()) drivers.insert(drv);
            }
        std::string dl;
        for (const auto& x : drivers) dl += (dl.empty() ? "" : ", ") + x;
        g.rows.push_back({tr("Driver"), dl.empty() ? tr("None") : dl});
        s.groups.push_back(g);
    }
    if (!buses.rows.empty()) s.groups.insert(s.groups.begin(), buses);
    if (s.groups.size() <= 1) s.note = tr("Nothing is plugged into USB.");
    return s;
}

Section audio() {
    Section s;
    sys::refreshAudio();
    const sys::Audio& a = sys::audio();
    std::ifstream f("/proc/asound/cards");
    std::string line;
    while (std::getline(f, line)) {
        int idx = -1;
        char id[64] = {}, rest[512] = {};
        if (sscanf(line.c_str(), " %d [%63[^]]]: %511[^\n]", &idx, id, rest) < 3) continue;
        std::string desc;
        std::getline(f, desc);
        std::string r = rest;   // "HDA-Intel - HDA Intel PCH"
        size_t dash = r.find(" - ");
        Group g;
        g.title = dash == std::string::npos ? r : r.substr(dash + 3);
        g.detail = trim(id);
        if (dash != std::string::npos) g.rows.push_back({tr("Driver"), r.substr(0, dash)});
        g.rows.push_back({tr("Card"), std::to_string(idx)});
        for (const auto* list : {&a.alsa, &a.alsaIn})
            for (const auto& o : *list) {
                if (o.card != idx) continue;
                std::string v = o.capture ? tr("Input") : tr("Output");
                if (!o.detail.empty() && o.detail != g.title) v += " · " + o.detail;
                if (!o.plugged) v += " · " + tr("not connected");
                if (o.active) v += " · " + tr("in use");
                g.rows.push_back({o.name, v});
            }
        std::string longName = trim(desc);
        if (!longName.empty()) g.rows.push_back({tr("Location"), longName});
        s.groups.push_back(g);
    }
    if (a.ok) {
        Group srv{tr("Sound Server"), "", {}};
        for (const auto& o : a.outputs)
            if (o.isDefault) srv.rows.push_back({tr("Default Output"), oneSpace(o.description)});
        for (const auto& i : a.inputs)
            if (i.isDefault) srv.rows.push_back({tr("Default Input"), oneSpace(i.description)});
        srv.rows.push_back({tr("Outputs"), std::to_string(a.outputs.size())});
        srv.rows.push_back({tr("Inputs"), std::to_string(a.inputs.size())});
        s.groups.push_back(srv);
    }
    if (s.groups.empty()) s.note = tr("No sound cards were found.");
    return s;
}

Section bluetooth() {
    Section s;
    sys::refreshBluetooth();
    const sys::Bluetooth& b = sys::bluetooth();
    for (const auto& h : listDir("/sys/class/bluetooth")) {
        if (h.find(':') != std::string::npos) continue;
        std::string dev = "/sys/class/bluetooth/" + h + "/device";
        Group g;
        std::string product = readFile(dev + "/../product");
        std::string vid = readFile(dev + "/../idVendor"), pid = readFile(dev + "/../idProduct");
        auto n = vid.empty() ? std::pair<std::string, std::string>{} : idNames(true, vid, pid);
        g.title = !product.empty() ? product : !n.second.empty() ? n.second : tr("Bluetooth Controller");
        g.detail = h;
        if (!b.alias.empty()) g.rows.push_back({tr("Name"), b.alias});
        std::string addr = readFile("/sys/class/bluetooth/" + h + "/address");
        if (!addr.empty()) g.rows.push_back({tr("Address"), addr});
        g.rows.push_back({tr("State"), b.powered ? tr("On") : tr("Off")});
        if (!n.first.empty()) g.rows.push_back({tr("Chipset"), shortVendor(n.first)});
        std::string drv = linkName(dev + "/driver");
        if (!drv.empty()) g.rows.push_back({tr("Driver"), drv});
        s.groups.push_back(g);
    }
    if (s.groups.empty() && b.present) {
        Group g{tr("Bluetooth Controller"), "", {}};
        if (!b.alias.empty()) g.rows.push_back({tr("Name"), b.alias});
        g.rows.push_back({tr("State"), b.powered ? tr("On") : tr("Off")});
        s.groups.push_back(g);
    }
    Group devs{tr("Devices"), "", {}};
    for (const auto& d : b.devices) {
        if (!d.paired && !d.connected) continue;
        std::string v = d.address + " · " + (d.connected ? tr("Connected") : tr("Not Connected"));
        if (d.battery >= 0) v += " · " + trf("battery %1%%", d.battery);
        devs.rows.push_back({d.name, v});
    }
    if (!devs.rows.empty()) s.groups.push_back(devs);
    if (s.groups.empty()) s.note = tr("This computer has no Bluetooth.");
    return s;
}

Section power() {
    Section s;
    sys::refreshPower();
    const sys::Power& p = sys::power();
    if (p.hasBattery) {
        Group g{tr("Battery"), "", {}};
        g.rows.push_back({tr("Charge"), num(p.percent, 0) + "%"});
        g.rows.push_back({tr("State"), p.full ? tr("Charged") : p.charging ? tr("Charging") : p.onAC
                                        ? tr("Not Charging") : tr("On Battery")});
        if (p.health >= 0) {
            g.rows.push_back({tr("Condition"), p.health >= 80 ? tr("Normal") : tr("Service Recommended")});
            g.rows.push_back({tr("Maximum Capacity"), num(p.health, 0) + "%"});
        }
        if (p.cycles >= 0) g.rows.push_back({tr("Cycle Count"), std::to_string(p.cycles)});
        for (const auto& ps : listDir("/sys/class/power_supply")) {
            std::string d = "/sys/class/power_supply/" + ps + "/";
            if (readFile(d + "type") != "Battery" || readFile(d + "scope") == "Device") continue;
            for (auto [file, label] : std::vector<std::pair<const char*, const char*>>{
                     {"manufacturer", "Manufacturer"}, {"model_name", "Model"}, {"technology", "Chemistry"},
                     {"serial_number", "Serial Number"}}) {
                std::string v = readFile(d + file);
                if (!meaningless(v)) g.rows.push_back({tr(label), v});
            }
            auto wh = [&](const char* e, const char* c) {   // µWh, or µAh × the design voltage
                double v = atof(readFile(d + e).c_str());
                if (v <= 0) {
                    double ah = atof(readFile(d + c).c_str()), volt = atof(readFile(d + "voltage_min_design").c_str());
                    v = ah * volt / 1e6;
                }
                return v / 1e6;
            };
            double design = wh("energy_full_design", "charge_full_design"), full = wh("energy_full", "charge_full");
            if (design > 0) g.rows.push_back({tr("Design Capacity"), num(design, 1) + " Wh"});
            if (full > 0) g.rows.push_back({tr("Full Charge Capacity"), num(full, 1) + " Wh"});
            break;
        }
        s.groups.push_back(g);
    }
    Group src{tr("Power"), "", {}};
    src.rows.push_back({tr("Power Source"), p.onAC ? tr("Power Adapter") : tr("Battery")});
    for (const auto& ps : listDir("/sys/class/power_supply")) {
        std::string d = "/sys/class/power_supply/" + ps + "/";
        std::string type = readFile(d + "type");
        if (type == "Mains" || type == "USB")
            src.rows.push_back({ps, readFile(d + "online") == "1" ? tr("Connected") : tr("Not Connected")});
    }
    if (!p.profile.empty()) {
        std::string pr = p.profile == "power-saver" ? tr("Low Power") : p.profile == "performance"
                       ? tr("High Performance") : tr("Automatic");
        src.rows.push_back({tr("Power Mode"), pr});
    }
    // how the computer sleeps: "s2idle [deep]"
    std::string ms = readFile("/sys/power/mem_sleep");
    size_t a = ms.find('['), b = ms.find(']');
    if (a != std::string::npos && b > a) {
        std::string mode = ms.substr(a + 1, b - a - 1);
        src.rows.push_back({tr("Sleep"), mode == "deep" ? tr("Suspend to RAM (S3)") : mode == "s2idle"
                                          ? tr("Modern Standby (s2idle)") : mode});
    }
    src.rows.push_back({tr("Hibernation"), yesNo(readFile("/sys/power/state").find("disk") != std::string::npos &&
                                                 meminfo("SwapTotal") > 0)});
    s.groups.push_back(src);
    return s;
}

Section cameras() {
    Section s;
    std::set<std::string> seen;
    for (const auto& v : listDir("/sys/class/video4linux")) {
        std::string d = "/sys/class/video4linux/" + v;
        std::string name = readFile(d + "/name");
        std::string parent = realPath(d + "/device/..");   // one camera has several nodes
        if (!seen.insert(parent.empty() ? name : parent).second) continue;
        Group g;
        g.title = name.empty() ? v : name;
        g.rows.push_back({tr("Device"), "/dev/" + v});
        std::string vid = readFile(d + "/device/../idVendor"), pid = readFile(d + "/device/../idProduct");
        if (!vid.empty()) {
            auto n = idNames(true, vid, pid);
            if (!n.first.empty()) g.detail = shortVendor(n.first);
            g.rows.push_back({tr("Connection"), "USB"});
            g.rows.push_back({tr("ID"), vid + ":" + pid});
        }
        std::string drv = linkName(d + "/device/driver");
        if (!drv.empty()) g.rows.push_back({tr("Driver"), drv});
        s.groups.push_back(g);
    }
    if (s.groups.empty()) s.note = tr("No cameras are connected.");
    return s;
}

Section input() {
    Section s;
    Group kb{tr("Keyboards"), "", {}}, ptr{tr("Mice and Touchpads"), "", {}}, pad{tr("Game Controllers"), "", {}},
        other{tr("Other"), "", {}};
    std::ifstream f("/proc/bus/input/devices");
    std::string line, name, handlers, bus, sysfs, ev;
    auto flush = [&] {
        if (name.empty()) return;
        bool acpi = sysfs.find("LNXSYSTM") != std::string::npos || sysfs.find("/platform/") != std::string::npos ||
                    bus == "0000" || bus == "0010" || bus == "0019";   // jacks, PC speaker, ACPI buttons
        bool repeats = strtoull(ev.c_str(), nullptr, 16) & 0x100000;      // EV_REP
        std::string b = bus == "0003" ? "USB" : bus == "0005" ? "Bluetooth" : bus == "0011" ? "PS/2"
                      : bus == "0018" ? "I²C" : bus == "0019" ? tr("Built-in") : bus == "0006" ? tr("Virtual") : "";
        Row r{name, b};
        std::string low = name;
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        if (handlers.find("js") != std::string::npos) pad.rows.push_back(r);
        else if (handlers.find("mouse") != std::string::npos || low.find("touchpad") != std::string::npos)
            ptr.rows.push_back(r);
        else if (acpi || low.find("consumer control") != std::string::npos ||
                 low.find("system control") != std::string::npos)
            ;   // the keys on a keyboard's other interfaces, the jacks, the power button
        else if (handlers.find("kbd") != std::string::npos && repeats)
            kb.rows.push_back(r);
        else
            other.rows.push_back(r);
        name.clear();
        ev.clear();
        handlers.clear();
        bus.clear();
        sysfs.clear();
    };
    while (std::getline(f, line)) {
        if (line.empty()) flush();
        else if (line.rfind("N: Name=", 0) == 0) name = trim(line.substr(8)), name = name.substr(1, name.size() - 2);
        else if (line.rfind("H: Handlers=", 0) == 0) handlers = line.substr(12);
        else if (line.rfind("S: Sysfs=", 0) == 0) sysfs = line.substr(9);
        else if (line.rfind("I: Bus=", 0) == 0) bus = line.substr(7, 4);
        else if (line.rfind("B: EV=", 0) == 0) ev = line.substr(6);
    }
    flush();
    for (Group* g : {&kb, &ptr, &pad, &other})
        if (!g->rows.empty()) {
            for (auto& r : g->rows) r.label = oneSpace(trim(r.label));
            // one line for a device with several interfaces of the same kind
            g->rows.erase(std::unique(g->rows.begin(), g->rows.end(), [](const Row& a, const Row& b) {
                              return a.label == b.label && a.value == b.value;
                          }), g->rows.end());
            s.groups.push_back(*g);
        }
    if (s.groups.empty()) s.note = tr("No input devices were found.");
    return s;
}

Section printers() {
    Section s;
    sys::refreshPrinters();
    Group g;
    for (const auto& p : sys::printers())
        g.rows.push_back({p.name, (p.state.empty() ? "" : p.state) + (p.isDefault ? " · " + tr("Default") : "")});
    if (!g.rows.empty()) s.groups.push_back(g);
    else s.note = tr("No printers are set up.");
    return s;
}

// ------------------------------------------------------------------------------------ network

// IPv6 addresses (not link-local) per interface
std::map<std::string, std::vector<std::string>> ip6() {
    std::map<std::string, std::vector<std::string>> m;
    ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) != 0) return m;
    for (ifaddrs* i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET6) continue;
        auto* a = (sockaddr_in6*)i->ifa_addr;
        if (IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr) || IN6_IS_ADDR_LOOPBACK(&a->sin6_addr)) continue;
        char buf[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &a->sin6_addr, buf, sizeof buf);
        m[i->ifa_name].push_back(buf);
    }
    freeifaddrs(ifs);
    return m;
}
// the default route's gateway per interface (/proc/net/route)
std::map<std::string, std::string> gateways() {
    std::map<std::string, std::string> m;
    std::ifstream f("/proc/net/route");
    std::string line;
    std::getline(f, line);
    while (std::getline(f, line)) {
        char iface[64];
        unsigned dest = 0, gw = 0;
        if (sscanf(line.c_str(), "%63s %x %x", iface, &dest, &gw) != 3 || dest != 0 || !gw) continue;
        in_addr a{gw};
        m[iface] = inet_ntoa(a);
    }
    return m;
}

Section network() {
    Section s;
    sys::refreshNetwork();
    auto v6 = ip6();
    auto gw = gateways();
    std::set<std::string> done;
    auto add = [&](const std::string& iface, const sys::NetDev* nd) {
        std::string d = "/sys/class/net/" + iface;
        Group g;
        std::string kind = nd ? nd->kind : exists(d + "/wireless") ? "wifi" : "ethernet";
        g.title = kind == "wifi" ? "Wi-Fi" : kind == "ethernet" ? tr("Ethernet") : kind == "bridge" ? tr("Bridge")
                : kind == "tun" || kind == "wireguard" ? "VPN" : kind == "bt" ? "Bluetooth" : kind;
        g.detail = iface;
        bool up = nd ? nd->connected : readFile(d + "/operstate") == "up";
        g.rows.push_back({tr("State"), up ? tr("Connected") : tr("Not Connected")});
        if (nd && !nd->connection.empty()) g.rows.push_back({tr("Connection"), nd->connection});
        if (nd && !nd->ip4.empty()) g.rows.push_back({tr("IPv4 Address"), nd->ip4});
        if (gw.count(iface)) g.rows.push_back({tr("Router"), gw[iface]});
        for (const auto& a : v6[iface]) g.rows.push_back({tr("IPv6 Address"), a});
        std::string hw = readFile(d + "/address");
        if (!hw.empty() && hw != "00:00:00:00:00:00") g.rows.push_back({tr("Hardware Address"), hw});
        int speed = atoi(readFile(d + "/speed").c_str());
        if (speed > 0) g.rows.push_back({tr("Link Speed"), speed >= 1000 ? num(speed / 1000.0, 1) + " Gb/s"
                                                                       : std::to_string(speed) + " Mb/s"});
        std::string mtu = readFile(d + "/mtu");
        if (!mtu.empty()) g.rows.push_back({"MTU", mtu});
        std::string dev = d + "/device";
        std::string drv = linkName(dev + "/driver");
        if (!drv.empty()) g.rows.push_back({tr("Driver"), drv});
        auto n = idNames(false, readFile(dev + "/vendor"), readFile(dev + "/device"));
        if (n.second.empty() && exists(dev + "/idVendor"))
            n = idNames(true, readFile(dev + "/idVendor"), readFile(dev + "/idProduct"));
        if (n.second.empty() && exists(dev + "/../idVendor"))
            n = idNames(true, readFile(dev + "/../idVendor"), readFile(dev + "/../idProduct"));
        if (!n.second.empty()) g.rows.push_back({tr("Adapter"), shortVendor(n.first) + " " + marketing(n.second)});
        s.groups.push_back(g);
    };
    for (const auto& nd : sys::netDevices()) {
        if (nd.iface.empty() || nd.iface == "lo" || nd.kind == "loopback") continue;
        if (done.insert(nd.iface).second) add(nd.iface, &nd);
    }
    for (const auto& i : listDir("/sys/class/net"))   // without NetworkManager
        if (i != "lo" && exists("/sys/class/net/" + i + "/device") && done.insert(i).second) add(i, nullptr);
    if (s.groups.empty()) s.note = tr("No network interfaces were found.");
    return s;
}

Section wifi() {
    Section s;
    sys::refreshNetwork();
    const sys::Wifi& w = sys::wifi();
    if (!w.present) {
        s.note = tr("This computer has no Wi-Fi.");
        return s;
    }
    Group g{tr("Interface"), w.device, {}};
    g.rows.push_back({tr("State"), !w.enabled ? tr("Off") : !w.current.empty() ? tr("Connected") : tr("On")});
    std::string d = "/sys/class/net/" + w.device;
    std::string hw = readFile(d + "/address");
    if (!hw.empty()) g.rows.push_back({tr("Hardware Address"), hw});
    std::string drv = linkName(d + "/device/driver");
    if (!drv.empty()) g.rows.push_back({tr("Driver"), drv});
    auto n = idNames(false, readFile(d + "/device/vendor"), readFile(d + "/device/device"));
    if (n.second.empty() && exists(d + "/device/../idVendor"))
        n = idNames(true, readFile(d + "/device/../idVendor"), readFile(d + "/device/../idProduct"));
    if (!n.second.empty()) g.rows.push_back({tr("Adapter"), shortVendor(n.first) + " " + marketing(n.second)});
    s.groups.push_back(g);
    if (sys::WifiDetails c = sys::wifiDetails(); c.ok) {
        Group cur{tr("Current Network"), w.current, {}};
        cur.rows.push_back({tr("Network Name"), w.current});
        if (!c.ip.empty()) cur.rows.push_back({tr("IP Address"), c.ip});
        if (!c.router.empty()) cur.rows.push_back({tr("Router"), c.router});
        cur.rows.push_back({tr("Security"), c.security == "None" ? tr("None") : c.security});
        if (!c.bssid.empty()) cur.rows.push_back({"BSSID", c.bssid});
        if (c.channel)
            cur.rows.push_back({tr("Channel"), trf("%1 (%2 GHz)", c.channel, c.frequency >= 5925 ? "6"
                                                   : c.frequency >= 4900 ? "5" : "2.4")});
        cur.rows.push_back({tr("Signal"), std::to_string(c.strength) + "%"});
        if (c.txRate > 0) cur.rows.push_back({tr("Transmit Rate"), trf("%1 Mb/s", c.txRate)});
        s.groups.push_back(cur);
    }
    Group other{tr("Other Networks"), "", {}};
    for (const auto& net : w.nets) {
        if (net.active || net.ssid.empty()) continue;
        std::string v = std::to_string(net.strength) + "%";
        v += " · " + (net.secure ? tr("Secured") : tr("Open"));
        if (net.known) v += " · " + tr("Known");
        other.rows.push_back({net.ssid, v});
    }
    if (!other.rows.empty()) s.groups.push_back(other);
    return s;
}

// ------------------------------------------------------------------------------------ software

std::string uptime() {
    double up = atof(readFile("/proc/uptime").c_str());
    long m = (long)up / 60, h = m / 60, d = h / 24;
    m %= 60;
    h %= 24;
    std::string s;
    if (d) s = trn("%1 day", "%1 days", d) + " ";
    char b[16];
    snprintf(b, sizeof b, "%ld:%02ld", h, m);
    return s + b;
}

std::string packageCounts() {
    std::vector<std::string> parts;
    if (std::string st = readRaw("/var/lib/dpkg/status"); !st.empty()) {
        size_t n = 0;
        for (size_t p = 0; (p = st.find("\nStatus: install ok installed", p)) != std::string::npos; p++) n++;
        if (n) parts.push_back(group3(n) + " (deb)");
    }
    if (size_t n = listDir("/var/lib/pacman/local").size(); n > 1) parts.push_back(group3(n - 1) + " (pacman)");
    size_t fp = listDir("/var/lib/flatpak/app").size();
    if (const char* h = getenv("HOME")) fp += listDir(std::string(h) + "/.local/share/flatpak/app").size();
    if (fp) parts.push_back(group3(fp) + " Flatpak");
    if (size_t n = listDir("/snap").size(); n > 2) {
        size_t real = 0;
        for (const auto& x : listDir("/snap"))
            if (x != "bin" && x != "README") real++;
        if (real) parts.push_back(group3(real) + " Snap");
    }
    std::string s;
    for (const auto& p : parts) s += (s.empty() ? "" : ", ") + p;
    return s;
}

Section software() {
    Section s;
    sys::refreshMachine();
    const sys::Machine& m = sys::machine();
    struct utsname u;
    uname(&u);
    Group g;
    auto osr = keyValues(readRaw("/etc/os-release"));
    std::string os = !osr["PRETTY_NAME"].empty() ? osr["PRETTY_NAME"] : m.os;
    std::string rel = sphere::version::full();
    if (::sysinfo::isVelocityOS()) {
        g.rows.push_back({tr("System Version"), "Velocity OS " + rel});
    } else {
        g.rows.push_back({tr("System Version"), os});
        g.rows.push_back({"Velocity Shell", rel});
    }
    g.rows.push_back({tr("Kernel Version"), std::string(u.sysname) + " " + u.release});
    g.rows.push_back({tr("Architecture"), u.machine});
    g.rows.push_back({tr("Boot Mode"), uefi() ? "UEFI" : tr("Legacy BIOS")});
    if (uefi()) {
        int sb = secureBoot();
        g.rows.push_back({tr("Secure Boot"), sb < 0 ? tr("Unknown") : sb ? tr("On") : tr("Off")});
    }
    g.rows.push_back({tr("Computer Name"), !m.prettyName.empty() ? m.prettyName : m.hostname});
    if (!m.hostname.empty() && m.hostname != m.prettyName) g.rows.push_back({tr("Host Name"), m.hostname});
    std::string user = ::sysinfo::username();
    if (passwd* pw = getpwuid(getuid()); pw && pw->pw_gecos && *pw->pw_gecos) {
        std::string full = pw->pw_gecos;
        full = full.substr(0, full.find(','));
        if (!full.empty() && full != user) user = full + " (" + user + ")";
    }
    g.rows.push_back({tr("User Name"), user});
    g.rows.push_back({tr("Time Since Boot"), uptime()});
    s.groups.push_back(g);

    Group ses{tr("Session"), "", {}};
    const char* type = getenv("XDG_SESSION_TYPE");
    ses.rows.push_back({tr("Display Server"), type && !strcmp(type, "wayland") ? "Wayland"
                                                : type && !strcmp(type, "x11") ? "X11" : type ? type : tr("Unknown")});
    if (const char* de = getenv("XDG_CURRENT_DESKTOP")) ses.rows.push_back({tr("Desktop"), de});
    sys::GraphicsInfo gi = sys::graphicsInfo();
    if (gi.known) ses.rows.push_back({tr("Compositor"), "velocity-compositor (" + gi.renderer + ")"});
    if (const char* sh = getenv("SHELL")) ses.rows.push_back({tr("Login Shell"), sh});
    std::string init = linkName("/proc/1/exe");
    if (!init.empty()) ses.rows.push_back({tr("Init System"), init == "systemd" ? "systemd" : init});
    s.groups.push_back(ses);

    Group pk{tr("Software"), "", {}};
    std::string pc = packageCounts();
    if (!pc.empty()) pk.rows.push_back({tr("Packages"), pc});
    pk.rows.push_back({tr("Applications"), std::to_string(sphere::apps::all().size())});
    s.groups.push_back(pk);
    return s;
}

Section applications() {
    Section s;
    std::map<int, Group> byCat;
    for (const auto& a : sphere::apps::all()) {
        std::string src = a.sphere ? "Velocity OS" : a.exec == "flatpak" ? "Flatpak"
                        : a.exec == "snap" || a.id.find("snap") != std::string::npos ? "Snap"
                        : a.exec.empty() ? "" : a.exec.substr(0, a.exec.find_first_of("\"' "));
        Group& g = byCat[a.category];
        if (g.title.empty()) g.title = tr(sphere::apps::categoryName(a.category));
        g.rows.push_back({a.displayName(), src});
    }
    for (auto& [c, g] : byCat) {
        std::sort(g.rows.begin(), g.rows.end(), [](const Row& a, const Row& b) { return a.label < b.label; });
        g.detail = std::to_string(g.rows.size());
        s.groups.push_back(g);
    }
    if (s.groups.empty()) s.note = tr("No applications were found.");
    return s;
}

Section modules() {
    Section s;
    std::ifstream f("/proc/modules");
    std::string line;
    Group g;
    while (std::getline(f, line)) {
        std::istringstream in(line);
        std::string name, size, refs, users;
        if (!(in >> name >> size >> refs >> users)) continue;
        std::string v = binSize(strtoull(size.c_str(), nullptr, 10));
        if (users != "-") {
            if (users.back() == ',') users.pop_back();
            for (auto& c : users)
                if (c == ',') c = ' ';
            v += " · " + trf("used by %1", users);
        }
        std::string ver = readFile("/sys/module/" + name + "/version");
        if (!ver.empty()) v = ver + " · " + v;
        g.rows.push_back({name, v});
    }
    std::sort(g.rows.begin(), g.rows.end(), [](const Row& a, const Row& b) { return a.label < b.label; });
    g.detail = std::to_string(g.rows.size());
    if (!g.rows.empty()) s.groups.push_back(g);
    else s.note = tr("No kernel modules are loaded.");
    return s;
}

Section fonts() {
    Section s;
    std::string out = ::sysinfo::runCommand("/", "fc-list --format '%{family[0]}|%{style[0]}\\n'", 8);
    std::map<std::string, std::set<std::string>> fam;
    std::istringstream in(out);
    std::string line;
    while (std::getline(in, line)) {
        size_t bar = line.find('|');
        std::string f = trim(line.substr(0, bar));
        if (f.empty()) continue;
        fam[f].insert(bar == std::string::npos ? "" : trim(line.substr(bar + 1)));
    }
    Group g;
    for (const auto& [f, styles] : fam) g.rows.push_back({f, trn("%1 style", "%1 styles", (long long)styles.size())});
    g.detail = std::to_string(g.rows.size());
    if (!g.rows.empty()) s.groups.push_back(g);
    else s.note = tr("Fonts couldn't be listed (fc-list is missing).");
    return s;
}

Section loginItems() {
    Section s;
    Group g;
    for (const auto& it : sys::loginItems())
        g.rows.push_back({it.name.empty() ? it.id : it.name, (it.enabled ? tr("On") : tr("Off")) + " · " + it.exec});
    if (!g.rows.empty()) s.groups.push_back(g);
    else s.note = tr("No apps open at login.");
    return s;
}

Section locale() {
    Section s;
    sys::refreshMachine();
    const sys::Machine& m = sys::machine();
    Group g;
    g.rows.push_back({tr("Language"), i18n::nativeName(i18n::lang())});
    if (!m.locale.empty()) g.rows.push_back({tr("System Locale"), m.locale});
    if (const char* l = getenv("LANG")) g.rows.push_back({"LANG", l});
    if (!m.timezone.empty()) g.rows.push_back({tr("Time Zone"), m.timezone});
    g.rows.push_back({tr("Set Time Automatically"), yesNo(m.ntp)});
    if (!m.keymap.empty()) g.rows.push_back({tr("Console Keyboard"), m.keymap});
    s.groups.push_back(g);
    Group in{tr("Input Sources"), "", {}};
    for (const auto& [kind, id] : sys::inputSources()) in.rows.push_back({id, kind});
    if (!in.rows.empty()) s.groups.push_back(in);
    return s;
}

} // namespace

// ------------------------------------------------------------------------------------- the API

const std::vector<Entry>& entries() {
    static const std::vector<Entry> e = {
        {"overview", N_("Hardware Overview"), "desktopcomputer", Hardware},
        {"cpu", N_("Processor"), "cpu", Hardware},
        {"memory", N_("Memory"), "rectangle.split.3x1", Hardware},
        {"graphics", N_("Graphics & Displays"), "display", Hardware},
        {"storage", N_("Storage"), "internaldrive", Hardware},
        {"pci", N_("PCI"), "server.rack", Hardware},
        {"usb", N_("USB"), "cable.connector", Hardware},
        {"audio", N_("Audio"), "speaker.wave.2.fill", Hardware},
        {"bluetooth", N_("Bluetooth"), "bluetooth", Hardware},
        {"power", N_("Power"), "battery.100percent", Hardware},
        {"cameras", N_("Cameras"), "video", Hardware},
        {"input", N_("Input Devices"), "keyboard", Hardware},
        {"printers", N_("Printers"), "printer.fill", Hardware},
        {"network", N_("Interfaces"), "network", Network},
        {"wifi", N_("Wi-Fi"), "wifi", Network},
        {"software", N_("System Software"), "gearshape", Software},
        {"apps", N_("Applications"), "square.grid.2x2", Software},
        {"modules", N_("Kernel Modules"), "shippingbox", Software},
        {"fonts", N_("Fonts"), "textformat.size", Software},
        {"login", N_("Login Items"), "person.fill", Software},
        {"locale", N_("Language & Region"), "globe", Software},
    };
    return e;
}

const Entry* entry(const std::string& id) {
    for (const auto& e : entries())
        if (id == e.id) return &e;
    return nullptr;
}

Section read(const std::string& id) {
    if (id == "overview") return overview();
    if (id == "cpu") return processor();
    if (id == "memory") return memory();
    if (id == "graphics") return graphics();
    if (id == "storage") return storage();
    if (id == "pci") return pci();
    if (id == "usb") return usb();
    if (id == "audio") return audio();
    if (id == "bluetooth") return bluetooth();
    if (id == "power") return power();
    if (id == "cameras") return cameras();
    if (id == "input") return input();
    if (id == "printers") return printers();
    if (id == "network") return network();
    if (id == "wifi") return wifi();
    if (id == "software") return software();
    if (id == "apps") return applications();
    if (id == "modules") return modules();
    if (id == "fonts") return fonts();
    if (id == "login") return loginItems();
    if (id == "locale") return locale();
    return {};
}

std::string asText(const std::string& title, const Section& s) {
    std::string o = title + "\n\n";
    for (const auto& g : s.groups) {
        std::string ind = "  ";
        if (!g.title.empty()) {
            o += "  " + g.title + (g.detail.empty() ? "" : " (" + g.detail + ")") + "\n";
            ind = "    ";
        }
        for (const auto& r : g.rows) o += ind + r.label + ": " + r.value + "\n";
        o += "\n";
    }
    if (!s.note.empty()) o += "  " + s.note + "\n\n";
    return o;
}

std::string report() {
    std::string o;
    for (const auto& e : entries()) o += asText(tr(e.title), read(e.id));
    return o;
}

void setRenderer(const std::string& name) { gRenderer = name; }

std::string tidy(std::string s) {
    for (const char* mark : {"(R)", "(r)", "(TM)", "(tm)", "®", "™"})
        for (size_t p; (p = s.find(mark)) != std::string::npos;) s.erase(p, strlen(mark));
    if (size_t p = s.find('/'); p != std::string::npos && s.find('(') > p) s.erase(p);
    if (size_t p = s.find(" ("); p != std::string::npos &&
        (s.find("LLVM", p) != std::string::npos || s.find("DRM", p) != std::string::npos))
        s.erase(p);
    for (size_t p; (p = s.find("  ")) != std::string::npos;) s.erase(p, 1);
    return trim(s);
}

} // namespace sysreport
