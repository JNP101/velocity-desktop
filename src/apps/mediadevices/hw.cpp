// velocity-mediadevices: the shared readers (see hw.h)
#include "hw.h"

#include "sphere/i18n.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace mdev::hw {

std::string trim(std::string s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string readFile(const std::string& path, size_t max) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "";
    std::string s;
    char buf[4096];
    size_t n;
    while (s.size() < max && (n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return trim(s);
}
static std::string readRaw(const std::string& path) {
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

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> v;
    std::istringstream in(text);
    std::string l;
    while (std::getline(in, l)) v.push_back(l);
    return v;
}

bool exists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

std::string realPath(const std::string& path) {
    char buf[PATH_MAX];
    return realpath(path.c_str(), buf) ? buf : "";
}

std::string linkName(const std::string& path) {
    char buf[4096];
    ssize_t n = readlink(path.c_str(), buf, sizeof buf - 1);
    if (n <= 0) return "";
    std::string s(buf, (size_t)n);
    size_t sl = s.rfind('/');
    return sl == std::string::npos ? s : s.substr(sl + 1);
}

std::map<std::string, std::string> udevProps(const std::string& id) {
    std::map<std::string, std::string> m;
    for (auto& l : lines(readRaw("/run/udev/data/" + id))) {
        if (l.rfind("E:", 0) != 0) continue;
        size_t eq = l.find('=');
        if (eq != std::string::npos) m[l.substr(2, eq - 2)] = l.substr(eq + 1);
    }
    return m;
}

std::string hex4(std::string s) {
    if (s.rfind("0x", 0) == 0) s = s.substr(2);
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    while (s.size() < 4) s = "0" + s;
    return s;
}

std::string num(double v, int maxDecimals) {
    char b[48];
    snprintf(b, sizeof b, "%.*f", maxDecimals, v);
    std::string s = b;
    if (s.find('.') != std::string::npos) {
        while (s.back() == '0') s.pop_back();
        if (s.back() == '.') s.pop_back();
    }
    return s;
}

std::string join(const std::vector<std::string>& v, const std::string& sep) {
    std::string o;
    for (auto& s : v) {
        if (s.empty()) continue;
        if (!o.empty()) o += sep;
        o += s;
    }
    return o;
}

std::string configHome() {
    const char* x = getenv("XDG_CONFIG_HOME");
    if (x && *x) return x;
    const char* h = getenv("HOME");
    return std::string(h ? h : "/tmp") + "/.config";
}

bool writeAtomic(const std::string& path, const std::string& text) {
    for (size_t p = 1; (p = path.find('/', p)) != std::string::npos; p++) mkdir(path.substr(0, p).c_str(), 0755);
    std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) return false;
        f << text;
        if (!f.good()) return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

std::string runProgram(const std::vector<std::string>& argv, int* status) {
    int fds[2];
    if (argv.empty() || pipe2(fds, O_CLOEXEC) < 0) return "";
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 1);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 2);
        }
        std::vector<char*> a;
        for (auto& s : argv) a.push_back((char*)s.c_str());
        a.push_back(nullptr);
        execvp(a[0], a.data());
        _exit(127);
    }
    close(fds[1]);
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) out.append(buf, (size_t)n);
    close(fds[0]);
    int st = -1;
    if (pid > 0) waitpid(pid, &st, 0);
    if (status) *status = st;
    return out;
}

// ------------------------------------------------------------------- the PCI and USB ID lists

static const std::string& idDb(bool usb) {
    static std::string pci, usbDb;
    static bool pciLoaded = false, usbLoaded = false;
    std::string& db = usb ? usbDb : pci;
    bool& loaded = usb ? usbLoaded : pciLoaded;
    if (!loaded) {
        loaded = true;
        const char* name = usb ? "usb.ids" : "pci.ids";
        for (const char* dir : {"/usr/share/hwdata/", "/usr/share/misc/", "/usr/share/", "/var/lib/usbutils/",
                                "/var/lib/pciutils/"}) {
            db = readRaw(std::string(dir) + name);
            if (!db.empty()) break;
        }
    }
    return db;
}
static size_t findLine(const std::string& t, const std::string& key, size_t from = 0,
                       size_t until = std::string::npos) {
    for (size_t p = from; (p = t.find(key, p)) != std::string::npos && p < until; p++)
        if (p == 0 || t[p - 1] == '\n') return p;
    return std::string::npos;
}
static std::string lineRest(const std::string& t, size_t p, size_t skip) {
    size_t e = t.find('\n', p);
    return trim(t.substr(p + skip, e == std::string::npos ? std::string::npos : e - p - skip));
}

std::pair<std::string, std::string> idNames(bool usb, const std::string& vendorId, const std::string& deviceId) {
    std::string vendor = hex4(vendorId), device = deviceId.empty() ? "" : hex4(deviceId);
    const std::string& t = idDb(usb);
    if (t.empty() || vendor.empty()) return {};
    size_t v = findLine(t, vendor + "  ");
    if (v == std::string::npos) return {};
    std::string vn = lineRest(t, v, 6);
    if (device.empty()) return {vn, ""};
    size_t next = std::string::npos;
    for (size_t p = t.find('\n', v); p != std::string::npos && p + 1 < t.size(); p = t.find('\n', p + 1))
        if (t[p + 1] != '\t' && t[p + 1] != '#') {
            next = p + 1;
            break;
        }
    size_t d = findLine(t, "\t" + device + "  ", v, next);
    return {vn, d == std::string::npos ? "" : lineRest(t, d, 7)};
}

std::string pciVendor(const std::string& vendor) { return idNames(false, vendor, "").first; }

std::string shortVendor(std::string v) {
    if (size_t a = v.rfind(" ["); a != std::string::npos && v.back() == ']') return v.substr(a + 2, v.size() - a - 3);
    for (int pass = 0; pass < 2; pass++)
        for (const char* suffix : {" Corporation", " Corp.", " Corp", " Inc.", " Inc", " Co., Ltd.", " Co., Ltd",
                                   " Co.,Ltd.", " Co.,Ltd", " Technology", " Technologies", " Semiconductor",
                                   " Electronics", ", Inc.", ", Inc", " Ltd.", " Ltd", " Limited", " International",
                                   " Systems", " Company", " GmbH", " AG", " AB", " S.A.", " SA", " Microelectronics",
                                   " Multimedia", " Communications", " Audio", ","})
            if (v.size() > strlen(suffix) && v.compare(v.size() - strlen(suffix), strlen(suffix), suffix) == 0)
                v.erase(v.size() - strlen(suffix));
    if (v.rfind("Advanced Micro Devices", 0) == 0) return "AMD";
    if (v.rfind("NVIDIA", 0) == 0) return "NVIDIA";
    if (v.rfind("Realtek", 0) == 0) return "Realtek";
    if (v.rfind("Hewlett-Packard", 0) == 0 || v == "HP Inc") return "HP";
    if (v.rfind("Logitech", 0) == 0) return "Logitech";
    if (v.rfind("Microsoft", 0) == 0) return "Microsoft";
    if (v.rfind("C-Media", 0) == 0) return "C-Media";
    if (v.rfind("Creative", 0) == 0) return "Creative";
    if (v.rfind("Roland", 0) == 0) return "Roland";
    if (v.rfind("Yamaha", 0) == 0) return "Yamaha";
    return trim(v);
}

std::string marketing(const std::string& n) {
    size_t a = n.find('['), b = n.rfind(']');
    if (a != std::string::npos && b != std::string::npos && b > a + 1) return n.substr(a + 1, b - a - 1);
    return n;
}

bool meaningless(const std::string& s) {
    std::string l = trim(s);
    for (auto& c : l) c = (char)tolower((unsigned char)c);
    for (const char* n : {"", "generic", "default string", "to be filled by o.e.m.", "not specified", "none",
                          "unknown", "usb audio", "usb audio device", "usb device", "usb video", "n/a", "0",
                          "manufacturer", "default", "usb2.0 device", "usb 2.0 device"})
        if (l == n) return true;
    return false;
}

// ------------------------------------------------------------------------------------- the bus

Bus busOf(const std::string& sysDevice) {
    Bus b;
    std::string p = realPath(sysDevice);
    if (p.empty()) return b;
    if (p.rfind("/sys/devices/virtual", 0) == 0) {
        b.kind = Bus::Virtual;
        return b;
    }
    // the driver bound closest to the device (a USB interface's, a platform device's)
    for (std::string q = p; q.size() > strlen("/sys/devices"); q = q.substr(0, q.rfind('/'))) {
        std::string d = linkName(q + "/driver");
        if (!d.empty() && d != "usb" && d != "pcieport") {
            b.driver = d;
            break;
        }
    }
    for (std::string q = p; q.size() > strlen("/sys/devices"); q = q.substr(0, q.rfind('/'))) {
        if (exists(q + "/idVendor")) {   // a USB device (not an interface)
            b.kind = Bus::Usb;
            b.path = q;
            b.address = q.substr(q.rfind('/') + 1);
            b.vendorId = hex4(readFile(q + "/idVendor"));
            b.productId = hex4(readFile(q + "/idProduct"));
            b.manufacturer = readFile(q + "/manufacturer");
            b.product = readFile(q + "/product");
            b.serial = readFile(q + "/serial");
            b.speed = readFile(q + "/speed");
            b.usbVersion = readFile(q + "/version");
            b.fixed = readFile(q + "/removable") == "fixed";
            auto n = idNames(true, b.vendorId, b.productId);
            b.vendorDb = n.first;
            b.productDb = n.second;
            return b;
        }
        std::string base = q.substr(q.rfind('/') + 1);
        if (exists(q + "/vendor") && exists(q + "/class") && base.size() == 12 && base[4] == ':') {   // PCI
            b.kind = Bus::Pci;
            b.path = q;
            b.address = base;
            b.vendorId = hex4(readFile(q + "/vendor"));
            b.productId = hex4(readFile(q + "/device"));
            b.subVendor = hex4(readFile(q + "/subsystem_vendor"));
            b.subDevice = hex4(readFile(q + "/subsystem_device"));
            auto n = idNames(false, b.vendorId, b.productId);
            b.vendorDb = n.first;
            b.productDb = n.second;
            return b;
        }
        if (base.rfind("hci", 0) == 0 && q.find("/bluetooth/") != std::string::npos) {
            b.kind = Bus::Bluetooth;
            return b;
        }
    }
    b.kind = p.find("/platform/") != std::string::npos ? Bus::Platform : Bus::None;
    return b;
}

std::string Bus::brand() const {
    if (kind == Usb && !meaningless(manufacturer)) {
        // the maker's own words, unless the list knows the company by a cleaner name ("SAMSUNG" vs a chip maker)
        std::string m = shortVendor(manufacturer);
        return m;
    }
    return vendorDb.empty() ? "" : shortVendor(vendorDb);
}

std::string Bus::model() const {
    if (kind == Usb && !meaningless(product)) return trim(product);
    return productDb.empty() ? "" : marketing(productDb);
}

std::string Bus::connection() const {
    switch (kind) {
    case Usb: {
        double mbit = atof(speed.c_str());
        std::string gen = mbit >= 20000 ? "USB 3.2 Gen 2×2" : mbit >= 10000 ? "USB 3.2 Gen 2" : mbit >= 5000
                        ? "USB 3.0" : mbit >= 480 ? "USB 2.0" : mbit >= 12 ? "USB 1.1" : "USB";
        std::string rate = mbit >= 1000 ? num(mbit / 1000, 1) + " Gbit/s" : mbit > 0 ? num(mbit, 1) + " Mbit/s" : "";
        std::string s = rate.empty() ? gen : gen + " (" + rate + ")";
        return fixed ? tr("Built-in") + " · " + s : s;
    }
    case Pci: {
        std::string w = readFile(path + "/current_link_width"), sp = readFile(path + "/current_link_speed");
        bool onboard = address.rfind("0000:00:", 0) == 0;
        if (onboard) return tr("Built-in") + " (PCI)";
        std::string s = "PCI Express";
        if (!w.empty() && w != "0") s += " ×" + w;
        if (!sp.empty() && sp.find("Unknown") == std::string::npos) s += " · " + sp;
        return s;
    }
    case Platform: return tr("Built-in");
    case Virtual: return tr("Virtual");
    case Bluetooth: return "Bluetooth";
    default: return "";
    }
}

std::string Bus::id() const { return vendorId.empty() ? "" : vendorId + ":" + productId; }

// ------------------------------------------------------------------------------------- ALSA cards

std::vector<Card> cards() {
    std::vector<Card> v;
    auto ls = lines(readRaw("/proc/asound/cards"));
    for (size_t i = 0; i < ls.size(); i++) {
        int idx = -1;
        char id[64] = {}, rest[512] = {};
        if (sscanf(ls[i].c_str(), " %d [%63[^]]]: %511[^\n]", &idx, id, rest) < 3) continue;
        Card c;
        c.index = idx;
        c.id = trim(id);
        std::string r = rest;   // "HDA-Intel - HDA Intel PCH"
        size_t dash = r.find(" - ");
        c.driver = dash == std::string::npos ? "" : trim(r.substr(0, dash));
        c.shortName = trim(dash == std::string::npos ? r : r.substr(dash + 3));
        if (i + 1 < ls.size() && !ls[i + 1].empty() && ls[i + 1][0] == ' ') c.longName = trim(ls[++i]);
        c.sysDevice = realPath("/sys/class/sound/card" + std::to_string(idx) + "/device");
        v.push_back(c);
    }
    return v;
}

} // namespace mdev::hw
