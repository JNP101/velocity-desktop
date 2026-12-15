#include "drives.h"

#include <gio/gio.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include <sys/stat.h>
#include <sys/sysmacros.h>

namespace finder::drives {

namespace {

double nowSec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::vector<Drive> cache;
double cachedAt = -100;
std::set<std::string> busy;

// ---- VELOCITY_FAKE_DRIVES
struct Fake { Drive d; bool mounted = false; bool hibernated = false; };
std::vector<Fake>& fakes() {
    static std::vector<Fake> f = [] {
        std::vector<Fake> v;
        auto add = [&](const char* name, const char* fs, unsigned long long size, bool removable, bool hib) {
            Fake k;
            k.d.id = std::string("fake:") + name;
            k.d.device = std::string("/dev/fake") + std::to_string(v.size() + 1);
            k.d.name = name;
            k.d.fs = fs;
            k.d.size = size;
            k.d.removable = removable;
            k.hibernated = hib;
            v.push_back(k);
        };
        add("UserData", "ntfs", 931ull << 30, false, false);
        add("Windows", "ntfs", 210ull << 30, false, true);   // left hibernated: read-only
        add("USB Stick", "exfat", 58ull << 30, true, false);
        return v;
    }();
    return f;
}
std::string fakeRoot() {
    const char* r = getenv("XDG_RUNTIME_DIR");
    return std::string(r ? r : "/tmp") + "/velocity-fake-drives";
}

GDBusConnection* systemBus() {
    static GDBusConnection* c = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
    return c;
}

std::string str(GVariant* dict, const char* key) {
    GVariant* v = g_variant_lookup_value(dict, key, nullptr);
    if (!v) return "";
    std::string s;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) || g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH))
        s = g_variant_get_string(v, nullptr);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BYTESTRING))
        s = g_variant_get_bytestring(v);
    g_variant_unref(v);
    return s;
}
bool flag(GVariant* dict, const char* key) {
    GVariant* v = g_variant_lookup_value(dict, key, G_VARIANT_TYPE_BOOLEAN);
    bool b = v && g_variant_get_boolean(v);
    if (v) g_variant_unref(v);
    return b;
}
unsigned long long u64(GVariant* dict, const char* key) {
    GVariant* v = g_variant_lookup_value(dict, key, G_VARIANT_TYPE_UINT64);
    unsigned long long n = v ? g_variant_get_uint64(v) : 0;
    if (v) g_variant_unref(v);
    return n;
}

void refresh() {
    cache.clear();
    if (fake()) {
        for (auto& f : fakes())
            if (!f.mounted) cache.push_back(f.d);
        return;
    }
    GDBusConnection* bus = systemBus();
    if (!bus) return;
    GVariant* r = g_dbus_connection_call_sync(bus, "org.freedesktop.UDisks2", "/org/freedesktop/UDisks2",
                                              "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", nullptr,
                                              G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr,
                                                  nullptr);
    if (!r) return;
    GVariant* objs = g_variant_get_child_value(r, 0);
    // the drives first: is a block on a removable one (USB)?
    std::set<std::string> removable;
    {
        GVariantIter it;
        const char* path;
        GVariant* ifaces;
        g_variant_iter_init(&it, objs);
        while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
            GVariant* drive = g_variant_lookup_value(ifaces, "org.freedesktop.UDisks2.Drive", nullptr);
            if (drive) {
                if (flag(drive, "Removable") || flag(drive, "MediaRemovable") || str(drive, "ConnectionBus") == "usb")
                    removable.insert(path);
                g_variant_unref(drive);
            }
            g_variant_unref(ifaces);
        }
    }
    static const std::set<std::string> skipParts = {
        "c12a7328-f81f-11d2-ba4b-00a0c93ec93b",   // EFI system partition
        "de94bba4-06d1-4d40-a16a-bfd50179d6ac",   // Windows recovery
        "e3c9e316-0b5c-4db8-817d-f92df00215ae",   // Microsoft reserved
        "0xef", "0x27",
    };
    GVariantIter it;
    const char* path;
    GVariant* ifaces;
    g_variant_iter_init(&it, objs);
    while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
        GVariant* block = g_variant_lookup_value(ifaces, "org.freedesktop.UDisks2.Block", nullptr);
        GVariant* fsys = g_variant_lookup_value(ifaces, "org.freedesktop.UDisks2.Filesystem", nullptr);
        GVariant* part = g_variant_lookup_value(ifaces, "org.freedesktop.UDisks2.Partition", nullptr);
        if (block && fsys) {
            GVariant* mps = g_variant_lookup_value(fsys, "MountPoints", nullptr);
            bool mounted = mps && g_variant_n_children(mps) > 0;
            if (mps) g_variant_unref(mps);
            Drive d;
            d.id = path;
            d.device = str(block, "PreferredDevice");
            if (d.device.empty()) d.device = str(block, "Device");
            d.fs = str(block, "IdType");
            d.size = u64(block, "Size");
            d.removable = removable.count(str(block, "Drive")) > 0;
            std::string label = str(block, "IdLabel");
            bool skip = mounted || flag(block, "HintIgnore") || str(block, "IdUsage") != "filesystem" ||
                d.size < (16ull << 20) ||
                        d.device.rfind("/dev/loop", 0) == 0 || d.fs == "swap" ||
                        (part && skipParts.count(str(part, "Type")));
            if (!skip) {
                d.name = label;   // none: named by its size
                cache.push_back(d);
            }
        }
        if (block) g_variant_unref(block);
        if (fsys) g_variant_unref(fsys);
        if (part) g_variant_unref(part);
        g_variant_unref(ifaces);
    }
    g_variant_unref(objs);
    g_variant_unref(r);
    std::sort(cache.begin(), cache.end(), [](const Drive& a, const Drive& b) {
        if (a.removable != b.removable) return a.removable;   // USB first, as they come and go
        return a.device < b.device;
    });
}

struct MountCall {
    Drive d;
    bool readOnly = false;
    std::function<void(bool, const std::string&, bool, const std::string&)> done;
};
void callMount(MountCall* c);

void mounted(GObject* src, GAsyncResult* res, gpointer data) {
    auto* c = static_cast<MountCall*>(data);
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
    if (r) {
        const char* where = nullptr;
        g_variant_get(r, "(&s)", &where);
        std::string path = where ? where : "";
        g_variant_unref(r);
        busy.erase(c->d.id);
        cachedAt = -100;
        c->done(true, path, c->readOnly, "");
        delete c;
        return;
    }
    std::string msg = e ? e->message : "";
    bool denied = e && (g_error_matches(e, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED) ||
                        msg.find("NotAuthorized") != std::string::npos || msg.find("dismissed") != std::string::npos);
    if (e) {
        g_dbus_error_strip_remote_error(e);
        msg = e->message;
        g_error_free(e);
    }
    // Windows hibernated / Fast Startup / not shut down cleanly: NTFS refuses to be written, not read
    if (!denied && !c->readOnly && (c->d.fs == "ntfs" || c->d.fs == "ntfs3")) {
        c->readOnly = true;
        callMount(c);
        return;
    }
    busy.erase(c->d.id);
    c->done(false, "", false, msg);
    delete c;
}

void callMount(MountCall* c) {
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    if (c->readOnly) g_variant_builder_add(&opts, "{sv}", "options", g_variant_new_string("ro"));
    g_dbus_connection_call(systemBus(), "org.freedesktop.UDisks2", c->d.id.c_str(),
                           "org.freedesktop.UDisks2.Filesystem",
                           "Mount", g_variant_new("(a{sv})", &opts), G_VARIANT_TYPE("(s)"),
                           G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, 120000, nullptr, mounted, c);
}

} // namespace

namespace {
std::string readLine(const std::filesystem::path& p) {
    std::ifstream f(p);
    std::string s;
    std::getline(f, s);
    return s;
}
// where a folder's filesystem comes from (/proc/self/mountinfo: the longest mount point above it)
std::string mountSource(const std::string& path) {
    std::ifstream f("/proc/self/mountinfo");
    std::string line, best, src;
    while (std::getline(f, line)) {
        // id parent maj:min root mountpoint opts... - fstype source superopts
        std::istringstream in(line);
        std::string id, parent, mm, root, mp;
        in >> id >> parent >> mm >> root >> mp;
        size_t dash = line.find(" - ");
        if (dash == std::string::npos) continue;
        std::istringstream rest(line.substr(dash + 3));
        std::string fstype, source;
        rest >> fstype >> source;
        bool above = path == mp || mp == "/" || path.rfind(mp + "/", 0) == 0;
        if (above && mp.size() >= best.size()) best = mp, src = source;
    }
    return src;
}
} // namespace

std::string diskKind(const std::string& pathOrDevice) {
    namespace fs = std::filesystem;
    std::string dev = pathOrDevice.rfind("/dev/", 0) == 0 ? pathOrDevice : mountSource(pathOrDevice);
    struct stat st{};
    if (dev.rfind("/dev/", 0) != 0 || stat(dev.c_str(), &st) != 0 || !S_ISBLK(st.st_mode)) return "";
    std::error_code ec;
    fs::path p = fs::canonical("/sys/dev/block/" + std::to_string(major(st.st_rdev)) + ":" +
                               std::to_string(minor(st.st_rdev)), ec);
    for (int depth = 0; !ec && depth < 4; depth++) {
        if (fs::exists(p / "partition", ec)) p = p.parent_path();   // a partition: its disk
        if (fs::is_directory(p / "slaves", ec) && !fs::is_empty(p / "slaves", ec)) {   // LUKS, LVM: the disk below
            fs::path below = fs::directory_iterator(p / "slaves", ec)->path();
            p = fs::canonical(below, ec);
            continue;
        }
        break;
    }
    if (ec) return "";
    std::string name = p.filename().string();
    if (p.string().find("/usb") != std::string::npos || readLine(p / "removable") == "1") return "usb";
    if (name.rfind("nvme", 0) == 0) return "nvme";
    if (name.rfind("loop", 0) == 0 || name.rfind("dm-", 0) == 0) return "";
    return readLine(p / "queue/rotational") == "1" ? "hdd" : "ssd";
}

bool fake() {
    static bool f = getenv("VELOCITY_FAKE_DRIVES") && *getenv("VELOCITY_FAKE_DRIVES") &&
        strcmp(getenv("VELOCITY_FAKE_DRIVES"), "0");
    return f;
}

const std::vector<Drive>& unmounted() {
    double t = nowSec();
    if (t - cachedAt > 3) {
        cachedAt = t;
        refresh();
    }
    return cache;
}

bool mounting(const std::string& id) { return busy.count(id) > 0; }

void mount(const Drive& d, std::function<void(bool, const std::string&, bool, const std::string&)> done) {
    if (busy.count(d.id)) return;
    busy.insert(d.id);
    if (fake()) {   // a moment, then a folder with a few files in it
        struct J { Drive d; std::function<void(bool, const std::string&, bool, const std::string&)> done; };
        g_timeout_add(700, [](gpointer p) -> gboolean {
            auto* j = static_cast<J*>(p);
            busy.erase(j->d.id);
            for (auto& f : fakes()) {
                if (f.d.id != j->d.id) continue;
                std::string dir = fakeRoot() + "/" + f.d.name;
                std::error_code ec;
                std::filesystem::create_directories(dir + "/Documents", ec);
                std::filesystem::create_directories(dir + "/Pictures", ec);
                std::ofstream(dir + "/Readme.txt") << "A drive for testing (VELOCITY_FAKE_DRIVES).\n";
                f.mounted = true;
                cachedAt = -100;
                j->done(true, dir, f.hibernated, "");
            }
            delete j;
            return G_SOURCE_REMOVE;
        }, new J{d, std::move(done)});
        return;
    }
    callMount(new MountCall{d, false, std::move(done)});
}

std::vector<Mounted> fakeMounted() {
    std::vector<Mounted> out;
    if (!fake()) return out;
    for (auto& f : fakes())
        if (f.mounted) out.push_back({f.d.name, fakeRoot() + "/" + f.d.name});
    return out;
}

bool fakeUnmount(const std::string& path) {
    for (auto& f : fakes())
        if (f.mounted && fakeRoot() + "/" + f.d.name == path) {
            f.mounted = false;
            cachedAt = -100;
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            return true;
        }
    return false;
}

} // namespace finder::drives
