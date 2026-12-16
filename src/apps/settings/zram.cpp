// System Settings ▸ General ▸ Memory Compression: reading ZRAM's state, changing it (see zram.h)
#include "zram.h"

#include "sphere/i18n.h"

#include <gio/gio.h>
#include <glib.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

namespace fs = std::filesystem;

namespace zram {

namespace {

const char* fakeDir() {
    const char* d = getenv("VELOCITY_FAKE_ZRAM");
    return d && *d ? d : nullptr;
}
std::string R() { return fakeDir() ? fakeDir() : ""; }

std::string readAll(const std::string& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
std::string trim(std::string s) {
    while (!s.empty() && strchr(" \t\r\n", s.back())) s.pop_back();
    size_t a = s.find_first_not_of(" \t");
    return a == std::string::npos ? "" : s.substr(a);
}
bool exists(const std::string& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}
uint64_t num(const std::string& p) { return strtoull(trim(readAll(p)).c_str(), nullptr, 10); }

// the helper: installed next to the programs (libexec/velocityos), else this checkout's session/
std::string helper() {
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec).parent_path();
    for (fs::path p : {exe / ".." / "libexec" / "velocityos" / "velocity-zram",
                       exe / ".." / "session" / "velocity-zram"})
        if (fs::exists(p, ec)) return fs::weakly_canonical(p, ec).string();
    return "";
}

const char* kMark = "# Velocity OS: System Settings > General > Memory Compression";

// zram-generator's [zram0] keys from a config's text; false when it has no [zram0]
bool parseConf(const std::string& text, State& s) {
    std::istringstream in(text);
    std::string line, section;
    bool found = false;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[') {
            section = line;
            if (section == "[zram0]") found = true;
            continue;
        }
        if (section != "[zram0]") continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "zram-size" || k == "zram-fraction") s.sizeExpr = k == "zram-fraction" ? "ram * " + v : v;
        else if (k == "compression-algorithm") s.algorithm = v.substr(0, v.find(' '));
    }
    return found;
}

// "ram * 0.5" -> 50, "ram / 2" -> 50, "ram" -> 100; -1 for anything else
int percentOf(const std::string& e) {
    std::string x;
    for (char c : e)
        if (c != ' ') x += c;
    if (x == "ram") return 100;
    if (x.rfind("ram*", 0) == 0) return (int)std::lround(atof(x.c_str() + 4) * 100);
    if (x.rfind("ram/", 0) == 0) {
        double d = atof(x.c_str() + 4);
        return d > 0 ? (int)std::lround(100 / d) : -1;
    }
    return -1;
}

std::string gBusy;

using Cb = std::function<void(bool ok, const std::string& err)>;
void run(const std::vector<std::string>& argv, Cb done) {
    GSubprocessLauncher* l = g_subprocess_launcher_new(GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                                        G_SUBPROCESS_FLAGS_STDERR_PIPE));
    if (fakeDir()) g_subprocess_launcher_setenv(l, "VELOCITY_ZRAM_ROOT", fakeDir(), TRUE);
    std::vector<const char*> a;
    for (auto& s : argv) a.push_back(s.c_str());
    a.push_back(nullptr);
    GError* e = nullptr;
    GSubprocess* p = g_subprocess_launcher_spawnv(l, a.data(), &e);
    g_object_unref(l);
    if (!p) {
        std::string m = e ? e->message : "couldn't start";
        if (e) g_error_free(e);
        done(false, m);
        return;
    }
    g_subprocess_communicate_utf8_async(p, nullptr, nullptr, [](GObject* src, GAsyncResult* res, gpointer d) {
        std::unique_ptr<Cb> cb(static_cast<Cb*>(d));
        GSubprocess* p = G_SUBPROCESS(src);
        gchar *out = nullptr, *err = nullptr;
        g_subprocess_communicate_utf8_finish(p, res, &out, &err, nullptr);
        bool exited = g_subprocess_get_if_exited(p);
        int code = exited ? g_subprocess_get_exit_status(p) : -1;
        std::string m = trim(err ? err : "");
        g_free(out);
        g_free(err);
        g_object_unref(p);
        // the last line says why (the package manager's progress comes before it)
        if (auto nl = m.rfind('\n'); nl != std::string::npos && code != 0) m = m.substr(nl + 1);
        if (m.rfind("velocity-zram: ", 0) == 0) m = m.substr(15);
        else if (code == 126 || code == 127) m = "Not authorized";
        (*cb)(exited && code == 0, m);
    }, new Cb(std::move(done)));
}

void change(std::vector<std::string> args, const char* doing, Done done) {
    std::string h = helper();
    if (h.empty()) {
        if (done) done(false, "velocity-zram isn't installed");
        return;
    }
    if (!gBusy.empty()) {
        if (done) done(false, "Busy");
        return;
    }
    args.insert(args.begin(), h);
    if (!fake()) args.insert(args.begin(), "pkexec");
    gBusy = doing;
    run(args, [done](bool ok, const std::string& err) {
        gBusy.clear();
        if (done) done(ok, ok ? "" : err.empty() ? "The change couldn't be made" : err);
    });
}

} // namespace

bool fake() { return fakeDir() != nullptr; }

State read() {
    State s;
    const std::string r = R();
    // zram-generator, and what would install it
    s.generator = fake() ? exists(r + "/generator")
                         : exists("/usr/lib/systemd/system-generators/zram-generator") ||
                               exists("/lib/systemd/system-generators/zram-generator");
    for (auto [bin, name] : {std::pair<const char*, const char*>{"apt-get", "apt"}, {"pacman", "pacman"},
                             {"dnf", "dnf"}, {"zypper", "zypper"}})
        if (s.installer.empty())
            for (const char* dir : {"/usr/bin/", "/usr/sbin/", "/bin/"})
                if (exists(std::string(dir) + bin)) {
                    s.installer = name;
                    break;
                }
    // the config: /etc's overrides the distribution's
    std::string etc = readAll(r + "/etc/systemd/zram-generator.conf");
    bool etcExists = exists(r + "/etc/systemd/zram-generator.conf");
    s.ours = etc.find(kMark) != std::string::npos;
    std::string text = etcExists ? etc : readAll(r + "/usr/lib/systemd/zram-generator.conf");
    s.sizeExpr = "min(ram / 2, 4096)";   // zram-generator's default
    s.configured = parseConf(text, s) && s.generator;
    s.percent = percentOf(s.sizeExpr);
    if (!s.configured && s.percent < 0) s.percent = 50;
    // memory
    std::istringstream mi(readAll("/proc/meminfo"));
    std::string k;
    uint64_t kb = 0;
    while (mi >> k >> kb) {
        if (k == "MemTotal:") s.memory = kb * 1024;
        mi.ignore(64, '\n');
    }
    // the kernel's algorithms (the device's list; zram's usual ones when there is no device yet)
    std::string algs = readAll(r + "/sys/block/zram0/comp_algorithm");
    std::istringstream ai(algs);
    std::string a;
    while (ai >> a) {
        if (a.front() == '[' && a.back() == ']') {
            a = a.substr(1, a.size() - 2);
            s.algorithmNow = a;
        }
        s.algorithms.push_back(a);
    }
    if (s.algorithms.empty()) s.algorithms = {"zstd", "lz4", "lzo-rle", "lzo"};
    if (std::find(s.algorithms.begin(), s.algorithms.end(), s.algorithm) == s.algorithms.end())
        s.algorithms.push_back(s.algorithm);
    // swappiness: ours, else what the kernel has
    std::string sysctl = readAll(r + "/etc/sysctl.d/99-velocityos-zram.conf");
    s.swappiness = (int)num(fake() ? r + "/proc/sys/vm/swappiness" : "/proc/sys/vm/swappiness");
    if (size_t p = sysctl.find("vm.swappiness"); p != std::string::npos) {
        s.swappinessOurs = true;
        size_t eq = sysctl.find('=', p);
        if (eq != std::string::npos) s.swappiness = atoi(sysctl.c_str() + eq + 1);
    }
    // the swap now: /proc/swaps
    std::istringstream sw(readAll(fake() ? r + "/proc/swaps" : "/proc/swaps"));
    std::string line;
    std::getline(sw, line);
    while (std::getline(sw, line)) {
        std::istringstream in(line);
        Swap d;
        if (!(in >> d.name >> d.type >> d.size >> d.used >> d.priority)) continue;
        d.size *= 1024;
        d.used *= 1024;
        if (d.name.find("/zram") != std::string::npos) {
            if (d.name == "/dev/zram0") {
                s.active = true;
                s.priority = d.priority;
            }
            continue;
        }
        s.disks.push_back(d);
    }
    if (s.active) {
        std::string dev = r + "/sys/block/zram0/";
        s.disksize = num(dev + "disksize");
        std::istringstream mm(readAll(dev + "mm_stat"));   // orig_data_size compr_data_size mem_used_total ...
        mm >> s.stored >> s.compressed >> s.used;
    }
    return s;
}

const std::string& busy() { return gBusy; }

void set(bool on, int percent, const std::string& algorithm, int swappiness, Done done) {
    change({"set", on ? "on" : "off", std::to_string(std::clamp(percent, 10, 200)), algorithm,
            swappiness < 0 ? "default" : std::to_string(std::min(swappiness, 200))},
           on ? N_("Turning on memory compression…") : N_("Turning off memory compression…"), std::move(done));
}

void install(Done done) { change({"install"}, N_("Installing zram-generator…"), std::move(done)); }

} // namespace zram
