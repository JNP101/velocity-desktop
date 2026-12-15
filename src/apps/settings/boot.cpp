// System Settings ▸ General ▸ Boot Manager's system side (boot.h).
#include "boot.h"

#include <gio/gio.h>
#include <glib.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <sys/stat.h>
#include <sys/utsname.h>

namespace fs = std::filesystem;

namespace boot {

namespace {

State gState;
std::string gBusy;

const char* fakeDir() {
    const char* d = getenv("VELOCITY_FAKE_BOOT");
    return d && *d ? d : nullptr;
}
std::string root() { return fakeDir() ? fakeDir() : ""; }

// the helpers: installed next to the programs (libexec/velocityos), else this checkout's session/
std::string helper(const char* name) {
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec).parent_path();
    for (fs::path p : {exe / ".." / "libexec" / "velocityos" / name, exe / ".." / "session" / name})
        if (fs::exists(p, ec)) return fs::weakly_canonical(p, ec).string();
    return "";
}

std::string readAll(const std::string& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    size_t a = s.find_first_not_of(" \t");
    return a == std::string::npos ? "" : s.substr(a);
}

// pkexec may run the status helper without asking (its policy says so) only once the policy is installed
bool policyInstalled() {
    std::string h = helper("velocity-boot-status");
    return !h.empty() && readAll("/usr/share/polkit-1/actions/org.velocityos.boot.policy").find(h) != std::string::npos;
}

using Cb = std::function<void(bool ok, const std::string& out, const std::string& err)>;
void run(const std::vector<std::string>& argv, Cb done) {
    GSubprocessLauncher* l = g_subprocess_launcher_new(GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                                        G_SUBPROCESS_FLAGS_STDERR_PIPE));
    if (fakeDir()) g_subprocess_launcher_setenv(l, "VELOCITY_BOOT_ROOT", fakeDir(), TRUE);
    std::vector<const char*> a;
    for (auto& s : argv) a.push_back(s.c_str());
    a.push_back(nullptr);
    GError* e = nullptr;
    GSubprocess* p = g_subprocess_launcher_spawnv(l, a.data(), &e);
    g_object_unref(l);
    if (!p) {
        std::string m = e ? e->message : "couldn't start";
        if (e) g_error_free(e);
        done(false, "", m);
        return;
    }
    g_subprocess_communicate_utf8_async(p, nullptr, nullptr, [](GObject* src, GAsyncResult* res, gpointer d) {
        std::unique_ptr<Cb> cb(static_cast<Cb*>(d));
        GSubprocess* p = G_SUBPROCESS(src);
        gchar *out = nullptr, *err = nullptr;
        g_subprocess_communicate_utf8_finish(p, res, &out, &err, nullptr);
        bool exited = g_subprocess_get_if_exited(p);
        int code = exited ? g_subprocess_get_exit_status(p) : -1;
        std::string o = out ? out : "", m = err ? err : "";
        g_free(out);
        g_free(err);
        g_object_unref(p);
        m = trim(m);
        // the last line says why (update-grub's progress comes before it)
        if (auto nl = m.rfind('\n'); nl != std::string::npos && code != 0) m = m.substr(nl + 1);
        if (code != 0 && (code == 126 || code == 127) && m.find("velocity-boot") == std::string::npos)
            m = "Not authorized";
        (*cb)(exited && code == 0, o, m);
    }, new Cb(std::move(done)));
}

void parseStatus(const std::string& out, Grub& g) {
    g = Grub{};
    std::istringstream in(out);
    std::string line;
    std::string parentValue;
    g.entriesKnown = true;
    while (std::getline(in, line)) {
        if (line == "bootloader grub") g.present = true;
        else if (line.rfind("version ", 0) == 0) g.version = line.substr(8);
        else if (line.rfind("writes ", 0) == 0) g.writes = line.substr(7);
        else if (line == "entries unreadable") g.entriesKnown = false;
        else if (line.rfind("key ", 0) == 0) {
            auto eq = line.find('=');
            if (eq != std::string::npos) g.keys[line.substr(4, eq - 4)] = line.substr(eq + 1);
        } else if (line.rfind("entry ", 0) == 0) {
            std::vector<std::string> f;
            std::string rest = line.substr(6), cell;
            std::istringstream cells(rest);
            while (std::getline(cells, cell, '\t')) f.push_back(cell);
            if (f.size() < 4) continue;
            Entry e;
            e.id = f[1];
            e.title = f[2];
            std::string self = e.id.empty() ? e.title : e.id;
            if (f[0] == "0") {
                e.submenu = f[3] == "submenu";
                e.value = self;
                if (e.submenu) parentValue = self;
            } else {
                e.inside = true;
                e.value = parentValue + ">" + self;
            }
            g.entries.push_back(e);
        } else if (line.rfind("linux ", 0) == 0 || line.rfind("initrd ", 0) == 0) {
            bool lx = line[0] == 'l';
            std::vector<std::string> f;
            std::string cell;
            std::istringstream cells(line.substr(lx ? 6 : 7));
            while (std::getline(cells, cell, '\t')) f.push_back(cell);
            if (f.size() < 2) continue;
            for (auto it = g.entries.rbegin(); it != g.entries.rend(); ++it)
                if (it->id == f[0]) {
                    if (lx) {
                        it->kernel = f[1];
                        it->params = f.size() > 2 ? f[2] : "";
                    } else it->initrd = f[1];
                    break;
                }
        }
    }
    if (!g.present) g.entriesKnown = false;
}

void readKernels(State& s) {
    s.kernels.clear();
    struct utsname u{};
    uname(&u);
    std::error_code ec;
    auto add = [&](const std::string& version, const fs::path& image, const fs::path& initrd) {
        Kernel k;
        k.version = version;
        k.running = version == u.release;
        struct stat st;
        if (stat(image.c_str(), &st) == 0) {
            k.installed = st.st_mtime;
            k.size = st.st_size;
        }
        if (stat(initrd.c_str(), &st) == 0) k.size += st.st_size;
        s.kernels.push_back(k);
    };
    // Debian / Ubuntu: /boot/vmlinuz-<version>
    for (auto it = fs::directory_iterator("/boot", ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::string n = it->path().filename().string();
        if (n.rfind("vmlinuz-", 0) == 0) add(n.substr(8), it->path(), "/boot/initrd.img-" + n.substr(8));
    }
    // Arch: /usr/lib/modules/<version>/vmlinuz (copied to /boot as vmlinuz-<package>)
    if (s.kernels.empty())
        for (auto it = fs::directory_iterator("/usr/lib/modules", ec); !ec &&
             it != fs::directory_iterator(); it.increment(ec))
            if (fs::exists(it->path() / "vmlinuz", ec)) {
                std::string pkg = trim(readAll((it->path() / "pkgbase").string()));
                add(it->path().filename().string(), it->path() / "vmlinuz",
                    "/boot/initramfs-" + (pkg.empty() ? "linux" : pkg) + ".img");
            }
    std::sort(s.kernels.begin(), s.kernels.end(), [](const Kernel& a, const Kernel& b) {
        return strverscmp(a.version.c_str(), b.version.c_str()) > 0;
    });
}

void readModules(State& s) {
    s.loaded.clear();
    std::ifstream in("/proc/modules");
    std::string line;
    while (std::getline(in, line)) {   // name size users used-by state address
        std::istringstream w(line);
        Module m;
        std::string by;
        w >> m.name >> m.size >> m.users >> by;
        if (by != "-") {
            std::istringstream b(by);
            std::string one;
            while (std::getline(b, one, ','))
                if (!one.empty()) m.usedBy.push_back(one);
        }
        s.loaded.push_back(m);
    }
    std::sort(s.loaded.begin(), s.loaded.end(), [](const Module& a, const Module& b) { return a.name < b.name; });

    std::string R = root();
    s.blocked.clear();
    s.autoload.clear();
    s.options.clear();
    {
        std::istringstream f(readAll(R + "/etc/modprobe.d/velocityos-blacklist.conf"));
        while (std::getline(f, line)) {
            std::istringstream w(line);
            std::string k, m;
            if (w >> k >> m && k == "blacklist") s.blocked.push_back(m);
        }
    }
    {
        std::istringstream f(readAll(R + "/etc/modules-load.d/velocityos.conf"));
        while (std::getline(f, line)) {
            line = trim(line);
            if (!line.empty() && line[0] != '#') s.autoload.push_back(line);
        }
    }
    {
        s.items.clear();
        std::istringstream f(readAll(R + "/etc/velocityos/boot-entries"));
        while (std::getline(f, line)) {
            if (line.rfind("velocityos-", 0) != 0) continue;
            std::vector<std::string> c;
            size_t from = 0;
            for (;;) {
                size_t at = line.find('\037', from);
                c.push_back(line.substr(from, at == std::string::npos ? std::string::npos : at - from));
                if (at == std::string::npos) break;
                from = at + 1;
            }
            c.resize(6);
            s.items.push_back(Item{c[0], c[1], c[2], c[3], c[4], c[5]});
        }
        std::error_code ec;
        s.itemsFirst = fs::exists(R + "/etc/grub.d/09_velocityos", ec);
    }
    {
        std::istringstream f(readAll(R + "/etc/modprobe.d/velocityos-options.conf"));
        while (std::getline(f, line)) {
            std::istringstream w(line);
            std::string k, m;
            if (w >> k >> m && k == "options") {
                std::string rest;
                std::getline(w, rest);
                s.options[m] = trim(rest);
            }
        }
    }
}

} // namespace

const State& state() { return gState; }
bool fake() { return fakeDir() != nullptr; }
const std::string& busy() { return gBusy; }

void refreshQuick() {
    readKernels(gState);
    readModules(gState);
}

void refresh(std::function<void()> done) {
    refreshQuick();
    std::string h = helper("velocity-boot-status");
    if (h.empty()) {
        gState.read = true;
        if (done) done();
        return;
    }
    // the settings first, as this user (no password); then, where polkit lets it, the menu as root
    run({h}, [h, done](bool ok, const std::string& out, const std::string&) {
        if (ok) parseStatus(out, gState.grub);
        gState.read = true;
        if (!ok || gState.grub.entriesKnown || !gState.grub.present || fake() || !policyInstalled()) {
            if (done) done();
            return;
        }
        run({"pkexec", h}, [done](bool ok, const std::string& out, const std::string&) {
            if (ok) parseStatus(out, gState.grub);
            if (done) done();
        });
    });
}

void change(std::vector<std::string> args, const char* doing, Done done) {
    std::string h = helper("velocity-boot");
    if (h.empty()) {
        if (done) done(false, "velocity-boot isn't installed");
        return;
    }
    if (!gBusy.empty()) {
        if (done) done(false, "Busy");
        return;
    }
    args.insert(args.begin(), h);
    if (!fake()) args.insert(args.begin(), "pkexec");
    gBusy = doing;
    run(args, [done](bool ok, const std::string&, const std::string& err) {
        gBusy.clear();
        refresh([done, ok, err] { if (done) done(ok, ok ? "" : err.empty() ? "The change couldn't be made" : err); });
    });
}

std::vector<std::string> itemsArgs(const std::vector<Item>& items, bool first) {
    std::vector<std::string> a = {"items", first ? "first" : "last"};
    for (auto& it : items)
        a.push_back(it.id + "\t" + it.kind + "\t" + it.title + "\t" + it.a + "\t" + it.b + "\t" + it.params);
    return a;
}

std::string newItemId() {
    for (;;) {
        char s[32];
        snprintf(s, sizeof s, "velocityos-%08x", g_random_int());
        bool used = false;
        for (auto& it : gState.items) used |= it.id == s;
        if (!used) return s;
    }
}

std::vector<std::string> kernelFiles() {
    std::vector<std::string> v;
    std::error_code ec;
    for (auto it = fs::directory_iterator(root() + "/boot", ec); !ec &&
         it != fs::directory_iterator(); it.increment(ec)) {
        std::string n = it->path().filename().string();
        if (n.rfind("vmlinuz-", 0) == 0 || n.rfind("vmlinux-", 0) == 0) v.push_back("/boot/" + n);
    }
    std::sort(v.rbegin(), v.rend());
    return v;
}

std::string initrdFor(const std::string& kernel) {
    auto slash = kernel.rfind('/');
    std::string dir = kernel.substr(0, slash + 1), n = kernel.substr(slash + 1);
    std::string ver = n.size() > 8 ? n.substr(8) : "";
    std::error_code ec;
    for (std::string c : {"initrd.img-" + ver, "initramfs-" + ver + ".img", "initrd-" + ver})
        if (!ver.empty() && fs::exists(root() + dir + c, ec)) return dir + c;
    return "";
}

std::string itemProblem(const Item& it) {
    if (it.title.empty()) return "The item needs a name.";
    if (it.title.size() > 200) return "That name is too long.";
    for (unsigned char c : it.title)
        if (c < 32 || c == 127 || c == '\'' || c == '"' || c == '\\' || c == '$' || c == '`')
            return "A name can't have quotes, backslashes, $ or `.";
    auto pathOk = [](const std::string& p) {
        return !p.empty() && p[0] == '/' && p.size() <= 250 && p.find("..") == std::string::npos &&
               p.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._/+-") == std::string::npos;
    };
    if (it.kind == "linux") {
        if (!pathOk(it.a)) return "Choose a kernel.";
        if (!it.b.empty() && !pathOk(it.b)) return "The initramfs's path can't be used.";
        if (it.params.size() > 1024) return "The kernel parameters are too long.";
        if (it.params.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._,:=/+@%~-") != std::string::npos)
            return "Only letters, digits, spaces and . _ , : = / + @ % ~ - can be used.";
    } else if (it.kind == "efi") {
        std::string low = it.a;
        for (auto& c : low) c = (char)tolower((unsigned char)c);
        if (!pathOk(it.a) || low.size() < 4 || low.compare(low.size() - 4, 4, ".efi") != 0)
            return "An EFI program's path starts with / and ends in .efi.";
    } else if (it.kind != "firmware" && it.kind != "reboot" && it.kind != "halt") return "Choose what the item does.";
    return "";
}

Item copyOf(const Entry& e) {
    Item it;
    it.kind = "linux";
    // grub.cfg's paths are from the root of their partition: /vmlinuz-… when /boot is one of its own
    auto onDisk = [](const std::string& p) {
        std::error_code ec;
        if (p.empty() || fs::exists(root() + p, ec)) return p;
        if (fs::exists(root() + "/boot" + p, ec)) return "/boot" + p;
        return p;
    };
    it.a = onDisk(e.kernel);
    it.b = onDisk(e.initrd);
    // GRUB's own variables ($vt_handoff) are left out: they only mean something in its menu
    std::istringstream w(e.params);
    std::string x;
    while (w >> x)
        if (x.find('$') == std::string::npos) it.params += (it.params.empty() ? "" : " ") + x;
    return it;
}

ModInfo info(const std::string& module) {
    ModInfo m;
    if (module.empty() || module.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
        return m;
    gchar* out = nullptr;
    const gchar* argv[] = {"modinfo", module.c_str(), nullptr};
    if (!g_spawn_sync(nullptr, (gchar**)argv, nullptr, GSpawnFlags(G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL),
                      nullptr, nullptr, &out,
                      nullptr, nullptr, nullptr))
        return m;
    std::istringstream in(out ? out : "");
    g_free(out);
    std::string line;
    while (std::getline(in, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = line.substr(0, colon), v = trim(line.substr(colon + 1));
        if (k == "description" && m.description.empty()) m.description = v;
        else if (k == "filename") m.file = v;
        else if (k == "license") m.license = v;
        else if (k == "version") m.version = v;
        else if (k == "parm") {   // "name:what it is (type)"
            auto c = v.find(':');
            m.params.push_back(c == std::string::npos ? std::make_pair(v, std::string())
                               : std::make_pair(v.substr(0, c), trim(v.substr(c + 1))));
        }
    }
    return m;
}

} // namespace boot
