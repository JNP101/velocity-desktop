#include "disks.h"

#include <gio/gio.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>

namespace dk {

namespace {

const char* kUD = "org.freedesktop.UDisks2";
const char* kRoot = "/org/freedesktop/UDisks2";
const char* kManager = "/org/freedesktop/UDisks2/Manager";
const u64 kMiB = 1ull << 20;

State gState;
bool gChanged = true;

GDBusConnection* bus() {
    static GDBusConnection* c = [] {
        GDBusConnection* b = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
        if (b) {   // anything UDisks2 says (a disk came or went, a mount, a property): read it again
            auto any = [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant*, gpointer) {
                gChanged = true;
            };
            g_dbus_connection_signal_subscribe(b, kUD, nullptr, nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
                                               any,
                                               nullptr, nullptr);
        }
        return b;
    }();
    return c;
}

// ---- reading GVariant dictionaries
std::string str(GVariant* d, const char* key) {
    if (!d) return "";
    GVariant* v = g_variant_lookup_value(d, key, nullptr);
    if (!v) return "";
    std::string s;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) || g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH))
        s = g_variant_get_string(v, nullptr);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BYTESTRING))
        s = g_variant_get_bytestring(v);
    g_variant_unref(v);
    return s;
}
bool flag(GVariant* d, const char* key) {
    if (!d) return false;
    GVariant* v = g_variant_lookup_value(d, key, G_VARIANT_TYPE_BOOLEAN);
    bool b = v && g_variant_get_boolean(v);
    if (v) g_variant_unref(v);
    return b;
}
u64 num(GVariant* d, const char* key) {
    if (!d) return 0;
    GVariant* v = g_variant_lookup_value(d, key, nullptr);
    if (!v) return 0;
    u64 n = 0;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT64)) n = g_variant_get_uint64(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) n = g_variant_get_uint32(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) n = (u64)(long long)g_variant_get_int32(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64)) n = (u64)g_variant_get_int64(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE)) n = (u64)g_variant_get_double(v);
    g_variant_unref(v);
    return n;
}
int inum(GVariant* d, const char* key) { return (int)(long long)num(d, key); }
std::vector<std::string> byteArrays(GVariant* d, const char* key) {   // aay (mount points)
    std::vector<std::string> out;
    if (!d) return out;
    GVariant* v = g_variant_lookup_value(d, key, G_VARIANT_TYPE("aay"));
    if (!v) return out;
    for (gsize i = 0; i < g_variant_n_children(v); i++) {
        GVariant* c = g_variant_get_child_value(v, i);
        out.push_back(g_variant_get_bytestring(c));
        g_variant_unref(c);
    }
    g_variant_unref(v);
    return out;
}

void usage(const std::vector<std::string>& mounts, bool& has, u64& used, u64& avail) {
    has = false;
    for (auto& m : mounts) {
        struct statvfs s;
        if (statvfs(m.c_str(), &s) != 0) continue;
        has = true;
        used = (u64)(s.f_blocks - s.f_bfree) * s.f_frsize;
        avail = (u64)s.f_bavail * s.f_frsize;
        return;
    }
}

// ---- calling UDisks2
struct Call { std::function<void(GVariant*, const std::string&)> cb; };
void call(const std::string& path, const char* iface, const char* method, GVariant* params, const char* reply,
          std::function<void(GVariant*, const std::string&)> cb) {
    if (!bus()) {
        cb(nullptr, "The system bus isn't there.");
        return;
    }
    g_dbus_connection_call(bus(), kUD, path.c_str(), iface, method, params, reply ? G_VARIANT_TYPE(reply) : nullptr,
                           G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, 60 * 60 * 1000, nullptr,
                           [](GObject* src, GAsyncResult* res, gpointer p) {
                               auto* c = static_cast<Call*>(p);
                               GError* e = nullptr;
                               GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
                               std::string err;
                               if (e) {
                                   g_dbus_error_strip_remote_error(e);
                                   err = e->message;
                                   g_error_free(e);
                               }
                               gChanged = true;
                               c->cb(r, err);
                               if (r) g_variant_unref(r);
                               delete c;
                           },
                           new Call{std::move(cb)});
}
void callDone(const std::string& path, const char* iface, const char* method, GVariant* params, Done done) {
    call(path, iface, method, params, nullptr, [done](GVariant*, const std::string& err) {
        if (done) done(err.empty(), err);
    });
}
GVariant* noOpts() { return g_variant_new("a{sv}", nullptr); }

// steps one after the other; the first that fails stops it
using Step = std::function<void(Done)>;
void chain(std::vector<Step> steps, Done done, size_t i = 0) {
    if (i >= steps.size()) {
        if (done) done(true, "");
        return;
    }
    Step s = steps[i];
    s([steps, done, i](bool ok, const std::string& err) {
        if (!ok) {
            if (done) done(false, err);
            return;
        }
        chain(steps, done, i + 1);
    });
}

// ---- running zpool / zfs
std::string runOut(const std::vector<std::string>& argv, bool* ok = nullptr) {
    std::vector<char*> a;
    for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
    a.push_back(nullptr);
    gchar* out = nullptr;
    gint status = 1;
    gboolean r = g_spawn_sync(nullptr, a.data(), nullptr, GSpawnFlags(G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL),
                              nullptr, nullptr,
                              &out, nullptr, &status, nullptr);
    std::string s = out ? out : "";
    g_free(out);
    if (ok) *ok = r && g_spawn_check_wait_status(status, nullptr);
    return s;
}
std::vector<std::vector<std::string>> rows(const std::string& out) {   // -H output: tab-separated
    std::vector<std::vector<std::string>> r;
    std::istringstream in(out);
    for (std::string line; std::getline(in, line);) {
        if (line.empty()) continue;
        std::vector<std::string> f(1);
        for (char c : line) {
            if (c == '\t') f.emplace_back();
            else f.back() += c;
        }
        r.push_back(f);
    }
    return r;
}
// pkexec CMD...: an administrator says yes; done with what it printed on stderr when it fails
void privileged(std::vector<std::string> argv, Done done) {
    argv.insert(argv.begin(), "pkexec");
    std::vector<const char*> a;
    for (auto& s : argv) a.push_back(s.c_str());
    a.push_back(nullptr);
    GError* e = nullptr;
    GSubprocess* p = g_subprocess_newv(a.data(), G_SUBPROCESS_FLAGS_STDERR_PIPE, &e);
    if (!p) {
        std::string m = e ? e->message : "pkexec";
        if (e) g_error_free(e);
        done(false, m);
        return;
    }
    g_subprocess_communicate_utf8_async(p, nullptr, nullptr, [](GObject* src, GAsyncResult* res, gpointer d) {
        auto* done = static_cast<Done*>(d);
        GSubprocess* p = G_SUBPROCESS(src);
        gchar* err = nullptr;
        g_subprocess_communicate_utf8_finish(p, res, nullptr, &err, nullptr);
        bool ok = g_subprocess_get_if_exited(p) && g_subprocess_get_exit_status(p) == 0;
        std::string m = err ? err : "";
        g_free(err);
        while (!m.empty() && (m.back() == '\n' || m.back() == ' ')) m.pop_back();
        if (!ok && g_subprocess_get_if_exited(p) &&
            (g_subprocess_get_exit_status(p) == 126 || g_subprocess_get_exit_status(p) == 127))
            m = m.empty() ? "Not authorized." : m;
        g_object_unref(p);
        gChanged = true;
        (*done)(ok, ok ? "" : m);
        delete done;
    }, new Done(std::move(done)));
}

void readZfs(State& st) {
    bool ok = false;
    std::string pools = runOut({"zpool", "list", "-H", "-p", "-o", "name,size,alloc,free,frag,health"}, &ok);
    st.zfsTools = ok || !runOut({"sh", "-c", "command -v zpool"}).empty();
    if (!ok) return;
    std::map<std::string, int> snaps;
    for (auto& r : rows(runOut({"zfs", "list", "-H", "-t", "snapshot", "-o", "name"})))
        if (!r.empty()) snaps[r[0].substr(0, r[0].find('@'))]++;
    auto sets = rows(runOut({"zfs", "list", "-H", "-p", "-t", "filesystem,volume", "-o",
                             "name,type,used,avail,refer,mountpoint,mounted,compression"}));
    for (auto& r : rows(pools)) {
        if (r.size() < 6) continue;
        Pool p;
        p.name = r[0];
        p.size = strtoull(r[1].c_str(), nullptr, 10);
        p.alloc = strtoull(r[2].c_str(), nullptr, 10);
        p.free = strtoull(r[3].c_str(), nullptr, 10);
        p.frag = atoi(r[4].c_str());
        p.health = r[5];
        for (auto& d : sets) {
            if (d.size() < 8 || (d[0] != p.name && d[0].rfind(p.name + "/", 0) != 0)) continue;
            Dataset s;
            s.name = d[0];
            s.type = d[1];
            s.used = strtoull(d[2].c_str(), nullptr, 10);
            s.avail = strtoull(d[3].c_str(), nullptr, 10);
            s.refer = strtoull(d[4].c_str(), nullptr, 10);
            s.mountpoint = d[5] == "-" ? "" : d[5];
            s.mounted = d[6] == "yes";
            s.compression = d[7];
            s.snapshots = snaps[s.name];
            p.datasets.push_back(s);
        }
        // the vdevs: "config:" of zpool status, the lines under the pool's own
        std::istringstream in(runOut({"zpool", "status", "-P", p.name}));
        bool cfg = false;
        std::string cur;
        for (std::string line; std::getline(in, line);) {
            if (line.find("config:") != std::string::npos) { cfg = true; continue; }
            if (!cfg) continue;
            if (line.find("errors:") != std::string::npos) break;
            size_t ind = line.find_first_not_of(" \t");
            if (ind == std::string::npos) continue;
            std::istringstream w(line.substr(ind));
            std::string name;
            w >> name;
            if (name == "NAME" || name == p.name) continue;
            if (ind <= 3) continue;
            bool group = name.find('-') != std::string::npos && name[0] != '/';   // mirror-0, raidz1-0, logs...
            if (group || name == "logs" || name == "cache" || name == "spares") {
                p.vdevs.push_back(name + ":");
            } else if (!p.vdevs.empty() && p.vdevs.back().back() != '\n' && ind > 4 &&
                       p.vdevs.back().find(':') != std::string::npos) {
                p.vdevs.back() += " " + name;
            } else {
                p.vdevs.push_back(name);
            }
        }
        st.pools.push_back(p);
    }
}

std::map<std::string, std::pair<bool, u64>> gResize;
// the fake's Windows partition checks clean once repaired // fs -> (available, mode flags)
std::set<std::string> gFakeRepaired;
std::map<std::string, bool> gCheck;

} // namespace

std::string Volume::name() const {
    if (!label.empty()) return label;
    if (!clearLabel.empty()) return clearLabel;
    if (!partName.empty()) return partName;
    return device.empty() ? "" : device.substr(device.rfind('/') + 1);
}

std::string Disk::name() const {
    std::string n = vendor.empty() || model.rfind(vendor, 0) == 0 ? model : vendor + " " + model;
    while (!n.empty() && n.back() == ' ') n.pop_back();
    if (loop && !backingFile.empty()) return backingFile.substr(backingFile.rfind('/') + 1);
    return n.empty() ? device.substr(device.rfind('/') + 1) : n;
}

bool fake() {
    static bool f = [] {
        const char* e = getenv("VELOCITY_FAKE_DISKS");
        return e && *e && strcmp(e, "0");
    }();
    return f;
}

const State& state() { return fake() ? fakedisk::model() : gState; }

bool changed() {
    if (fake()) return false;
    bus();
    bool c = gChanged;
    gChanged = false;
    return c;
}

void refresh() {
    if (fake()) return;
    State st;
    GDBusConnection* b = bus();
    GVariant* r = b ? g_dbus_connection_call_sync(b, kUD, kRoot, "org.freedesktop.DBus.ObjectManager",
                                                  "GetManagedObjects",
                                                  nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE,
                                                      3000,
                                                  nullptr, nullptr)
                    : nullptr;
    if (r) {
        st.udisks = true;
        struct Obj { std::map<std::string, GVariant*> ifs; };
        std::map<std::string, Obj> objs;
        GVariant* all = g_variant_get_child_value(r, 0);
        GVariantIter it;
        const char* path;
        GVariant* ifaces;
        g_variant_iter_init(&it, all);
        while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
            Obj& o = objs[path];
            GVariantIter ii;
            const char* iname;
            GVariant* props;
            g_variant_iter_init(&ii, ifaces);
            while (g_variant_iter_next(&ii, "{&s@a{sv}}", &iname, &props)) {
                std::string n = iname;
                const std::string pre = "org.freedesktop.UDisks2.";
                o.ifs[n.rfind(pre, 0) == 0 ? n.substr(pre.size()) : n] = props;   // kept until the end
            }
            g_variant_unref(ifaces);
        }
        auto get = [&](const std::string& p, const char* i) -> GVariant* {
            auto o = objs.find(p);
            if (o == objs.end()) return nullptr;
            auto f = o->second.ifs.find(i);
            return f == o->second.ifs.end() ? nullptr : f->second;
        };
        // volume groups and logical volumes (the lvm2 module)
        std::map<std::string, size_t> vgAt;
        for (auto& [p, o] : objs)
            if (GVariant* v = get(p, "VolumeGroup")) {
                VG g;
                g.id = p;
                g.name = str(v, "Name");
                g.uuid = str(v, "UUID");
                g.size = num(v, "Size");
                g.free = num(v, "FreeSize");
                g.extent = num(v, "ExtentSize");
                vgAt[p] = st.vgs.size();
                st.vgs.push_back(g);
                st.lvmModule = true;
            }
        std::map<std::string, std::string> lvBlock;   // LogicalVolume object -> its block
        for (auto& [p, o] : objs)
            if (GVariant* l = get(p, "Block.LVM2")) lvBlock[str(l, "LogicalVolume")] = p;
        for (auto& [p, o] : objs)
            if (GVariant* l = get(p, "LogicalVolume")) {
                auto g = vgAt.find(str(l, "VolumeGroup"));
                if (g == vgAt.end()) continue;
                LV v;
                v.id = p;
                v.name = str(l, "Name");
                v.vg = st.vgs[g->second].name;
                v.size = num(l, "Size");
                v.active = flag(l, "Active");
                v.type = str(l, "Type");
                if (auto bl = lvBlock.find(p); bl != lvBlock.end()) {
                    v.blockId = bl->second;
                    GVariant* blk = get(bl->second, "Block");
                    v.device = str(blk, "PreferredDevice");
                    if (v.device.empty()) v.device = str(blk, "Device");
                    v.fs = str(blk, "IdType");
                    v.label = str(blk, "IdLabel");
                    v.mounts = byteArrays(get(bl->second, "Filesystem"), "MountPoints");
                    usage(v.mounts, v.hasUsage, v.used, v.avail);
                }
                st.vgs[g->second].lvs.push_back(v);
            }
        // drives
        std::map<std::string, GVariant*> drives;
        for (auto& [p, o] : objs)
            if (GVariant* d = get(p, "Drive")) drives[p] = d;
        // the volumes of each partitioned disk
        std::map<std::string, std::vector<Volume>> parts;
        auto fill = [&](Volume& v, const std::string& p) {
            GVariant* blk = get(p, "Block");
            v.id = p;
            v.device = str(blk, "PreferredDevice");
            if (v.device.empty()) v.device = str(blk, "Device");
            v.fs = str(blk, "IdType");
            v.fsVersion = str(blk, "IdVersion");
            v.uuid = str(blk, "IdUUID");
            v.label = str(blk, "IdLabel");
            v.readOnly = flag(blk, "ReadOnly");
            v.size = num(blk, "Size");
            v.mounts = byteArrays(get(p, "Filesystem"), "MountPoints");
            usage(v.mounts, v.hasUsage, v.used, v.avail);
            if (GVariant* sw = get(p, "Swapspace")) v.swapOn = flag(sw, "Active");
            // UDisks2's HintSystem is "not removable" (every internal disk): in use by the running system is
            // what is mounted where it runs from
            if (GVariant* pv = get(p, "PhysicalVolume")) {
                std::string g = str(pv, "VolumeGroup");
                if (auto at = vgAt.find(g); at != vgAt.end()) {
                    v.vg = st.vgs[at->second].name;
                    st.vgs[at->second].pvs.push_back(v.device);
                }
            }
            if (v.fs == "LVM2_member") st.lvmSeen = true;
            if (v.fs == "zfs_member") v.pool = v.label;
            if (GVariant* enc = get(p, "Encrypted")) {
                std::string c = str(enc, "CleartextDevice");
                if (!c.empty() && c != "/") {
                    GVariant* cb = get(c, "Block");
                    v.clearId = c;
                    v.clearDevice = str(cb, "PreferredDevice");
                    if (v.clearDevice.empty()) v.clearDevice = str(cb, "Device");
                    v.clearFs = str(cb, "IdType");
                    v.clearLabel = str(cb, "IdLabel");
                    v.clearMounts = byteArrays(get(c, "Filesystem"), "MountPoints");
                    usage(v.clearMounts, v.clearUsage, v.clearUsed, v.clearAvail);
                }
            }
        };
        auto systemMount = [](const std::vector<std::string>& ms) {
            for (auto& m : ms)
                if (m == "/" || m == "/usr" || m == "/var" || m == "/home" || m == "/boot" || m == "/boot/efi" ||
                    m == "/efi")
                    return true;
            return false;
        };
        for (auto& [p, o] : objs) {
            GVariant* pt = get(p, "Partition");
            if (!pt || !get(p, "Block")) continue;
            Volume v;
            fill(v, p);
            v.kind = flag(pt, "IsContainer") ? VKind::Extended : VKind::Partition;
            v.number = inum(pt, "Number");
            v.offset = num(pt, "Offset");
            v.size = num(pt, "Size");
            v.partType = str(pt, "Type");
            v.partName = str(pt, "Name");
            v.bootable = (num(pt, "Flags") & 0x80) || v.partType == "c12a7328-f81f-11d2-ba4b-00a0c93ec93b" ||
                v.partType == "0xef";
            v.system = systemMount(v.mounts) || systemMount(v.clearMounts);
            parts[str(pt, "Table")].push_back(v);
        }
        for (auto& [p, o] : objs) {
            GVariant* blk = get(p, "Block");
            if (!blk || get(p, "Partition")) continue;
            std::string drv = str(blk, "Drive");
            GVariant* loop = get(p, "Loop");
            bool isLoop = loop != nullptr;
            if ((drv.empty() || drv == "/") && !isLoop) continue;   // dm, zram, md (shown as their parts)
            if (num(blk, "Size") == 0) continue;
            if (str(blk, "CryptoBackingDevice") != "/" && !str(blk, "CryptoBackingDevice").empty()) continue;
            Disk d;
            d.id = p;
            d.device = str(blk, "PreferredDevice");
            if (d.device.empty()) d.device = str(blk, "Device");
            d.size = num(blk, "Size");
            d.readOnly = flag(blk, "ReadOnly");
            if (isLoop) {
                d.loop = true;
                d.bus = "loop";
                d.backingFile = str(loop, "BackingFile");
                if (d.backingFile.empty() || d.backingFile.find("/snapd/") != std::string::npos ||
                    (d.backingFile.size() > 5 && d.backingFile.compare(d.backingFile.size() - 5, 5, ".snap") == 0))
                    continue;   // unused, or a snap's squashfs
            }
            if (auto dv = drives.find(drv); dv != drives.end()) {
                GVariant* D = dv->second;
                d.driveId = drv;
                d.model = str(D, "Model");
                d.vendor = str(D, "Vendor");
                d.serial = str(D, "Serial");
                d.bus = str(D, "ConnectionBus");
                d.removable = flag(D, "Removable") || flag(D, "MediaRemovable");
                d.ejectable = flag(D, "Ejectable");
                d.canPowerOff = flag(D, "CanPowerOff");
                d.rotational = inum(D, "RotationRate") > 0;
            }
            if (d.bus.empty()) {
                if (d.device.find("nvme") != std::string::npos) d.bus = "nvme";
                else if (d.device.find("mmcblk") != std::string::npos) d.bus = "sdio";
                else d.bus = "sata";
            }
            if (GVariant* tb = get(p, "PartitionTable")) {
                d.table = str(tb, "Type");
                auto vs = parts[p];
                std::sort(vs.begin(), vs.end(), [](const Volume& a, const Volume& b) { return a.offset < b.offset; });
                // the gaps: free space (the first MiB and GPT's backup at the end aren't usable)
                u64 at = kMiB, end = d.size > 2 * kMiB ? d.size - kMiB : d.size;
                const u64 minGap = 8 * kMiB;
                for (auto& v : vs) {
                    if (v.kind == VKind::Extended) continue;   // its logical partitions are listed
                    if (v.offset > at && v.offset - at >= minGap) {
                        Volume f;
                        f.kind = VKind::Free;
                        f.offset = at;
                        f.size = v.offset - at;
                        d.vols.push_back(f);
                    }
                    d.vols.push_back(v);
                    at = std::max(at, v.offset + v.size);
                }
                if (end > at && end - at >= minGap) {
                    Volume f;
                    f.kind = VKind::Free;
                    f.offset = at;
                    f.size = end - at;
                    d.vols.push_back(f);
                }
            } else if (!str(blk, "IdType").empty()) {   // a filesystem on the whole disk
                Volume v;
                fill(v, p);
                v.kind = VKind::Whole;
                v.system = systemMount(v.mounts) || systemMount(v.clearMounts);
                d.vols.push_back(v);
            }
            st.disks.push_back(d);
        }
        std::sort(st.disks.begin(), st.disks.end(), [](const Disk& a, const Disk& b) {
            if (a.external() != b.external()) return !a.external();
            if (a.loop != b.loop) return !a.loop;
            return a.device < b.device;
        });
        std::sort(st.vgs.begin(), st.vgs.end(), [](const VG& a, const VG& b) { return a.name < b.name; });
        for (auto& [p, o] : objs)
            for (auto& [n, v] : o.ifs) g_variant_unref(v);
        g_variant_unref(all);
        g_variant_unref(r);
        // what can be made (asked once)
        static std::vector<std::string> formats;
        static bool asked = false;
        if (!asked) {
            asked = true;
            for (const char* f : {"ext4", "btrfs", "xfs", "exfat", "vfat", "ntfs", "f2fs", "swap"}) {
                GVariant* c = g_dbus_connection_call_sync(b, kUD, kManager, "org.freedesktop.UDisks2.Manager",
                                                          "CanFormat",
                                                          g_variant_new("(s)", f), G_VARIANT_TYPE("((bs))"),
                                                          G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
                if (!c) continue;
                gboolean yes = false;
                const char* util = nullptr;
                g_variant_get(c, "((b&s))", &yes, &util);
                if (yes) formats.push_back(f);
                g_variant_unref(c);
                GVariant* rz = g_dbus_connection_call_sync(b, kUD, kManager, "org.freedesktop.UDisks2.Manager",
                                                           "CanResize",
                                                           g_variant_new("(s)", f), G_VARIANT_TYPE("((bts))"),
                                                           G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
                if (rz) {
                    gboolean av = false;
                    guint64 mode = 0;
                    const char* u = nullptr;
                    g_variant_get(rz, "((bt&s))", &av, &mode, &u);
                    gResize[f] = {(bool)av, mode};
                    g_variant_unref(rz);
                }
                GVariant* ck = g_dbus_connection_call_sync(b, kUD, kManager, "org.freedesktop.UDisks2.Manager",
                                                           "CanCheck",
                                                           g_variant_new("(s)", f), G_VARIANT_TYPE("((bs))"),
                                                           G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
                if (ck) {
                    gboolean av = false;
                    const char* u = nullptr;
                    g_variant_get(ck, "((b&s))", &av, &u);
                    gCheck[f] = av;
                    g_variant_unref(ck);
                }
            }
        }
        st.formats = formats;
        // LVM partitions but no module answering: load it (quietly; no password prompt for this)
        static bool triedLvm = false;
        if (st.lvmSeen && !st.lvmModule && !triedLvm) {
            triedLvm = true;
            g_dbus_connection_call(b, kUD, kManager, "org.freedesktop.UDisks2.Manager", "EnableModule",
                                   g_variant_new("(sb)", "lvm2", TRUE), nullptr, G_DBUS_CALL_FLAGS_NONE, 10000, nullptr,
                                   [](GObject*, GAsyncResult*, gpointer) { gChanged = true; }, nullptr);
        }
    }
    readZfs(st);
    gState = std::move(st);
}

// ===================================================================== actions
namespace {

const Volume* findVol(const std::string& id, const Disk** disk = nullptr) {
    for (auto& d : state().disks)
        for (auto& v : d.vols)
            if (!id.empty() && (v.id == id || v.clearId == id)) {
                if (disk) *disk = &d;
                return &v;
            }
    return nullptr;
}

// unmount what is mounted on `id` (its unlocked inside too); lock = close the LUKS mapping as well
Step unmountStep(const std::string& id, bool lockToo = false) {
    return [id, lockToo](Done next) {
        const Volume* v = findVol(id);
        std::vector<Step> s;
        if (v && !v->clearMounts.empty()) {
            std::string c = v->clearId;
            s.push_back([c](Done d) {
                callDone(c, "org.freedesktop.UDisks2.Filesystem", "Unmount", g_variant_new("(@a{sv})", noOpts()), d);
            });
        }
        if (v && !v->mounts.empty()) {
            std::string p = v->id;
            s.push_back([p](Done d) {
                callDone(p, "org.freedesktop.UDisks2.Filesystem", "Unmount", g_variant_new("(@a{sv})", noOpts()), d);
            });
        }
        if (v && v->swapOn) {
            std::string p = v->id;
            s.push_back([p](Done d) {
                callDone(p, "org.freedesktop.UDisks2.Swapspace", "Stop", g_variant_new("(@a{sv})", noOpts()), d);
            });
        }
        if (v && lockToo && !v->clearId.empty()) {
            std::string p = v->id;
            s.push_back([p](Done d) {
                callDone(p, "org.freedesktop.UDisks2.Encrypted", "Lock", g_variant_new("(@a{sv})", noOpts()), d);
            });
        }
        chain(s, next);
    };
}

std::string gptType(const std::string& fs, bool dos) {
    if (dos) {
        if (fs == "ntfs" || fs == "exfat") return "0x07";
        if (fs == "vfat") return "0x0c";
        if (fs == "swap") return "0x82";
        return "0x83";
    }
    if (fs == "ntfs" || fs == "exfat" || fs == "vfat") return "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7";
    if (fs == "swap") return "0657fd6d-a4ab-43c4-84e5-0933c84b4f4f";
    return "0fc63daf-8483-4772-8e79-3d69d8477de4";
}

GVariant* formatOpts(const std::string& label, bool encrypt, const std::string& pass) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    if (!label.empty()) g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string(label.c_str()));
    g_variant_builder_add(&b, "{sv}", "update-partition-type", g_variant_new_boolean(TRUE));
    if (encrypt) {
        g_variant_builder_add(&b, "{sv}", "encrypt.passphrase", g_variant_new_string(pass.c_str()));
        g_variant_builder_add(&b, "{sv}", "encrypt.type", g_variant_new_string("luks2"));
    }
    return g_variant_builder_end(&b);
}

// the fake: each action changes the model after a moment
using Change = std::function<std::string(State&)>;
Volume* fvol(State& s, const std::string& id, Disk** disk = nullptr) {
    for (auto& d : s.disks)
        for (auto& v : d.vols)
            if (!id.empty() && (v.id == id || v.clearId == id)) {
                if (disk) *disk = &d;
                return &v;
            }
    return nullptr;
}
Disk* fdisk(State& s, const std::string& id) {
    for (auto& d : s.disks)
        if (d.id == id) return &d;
    return nullptr;
}
} // namespace

void fakeRelayout(Disk& d);   // fake.cpp: the free space between the partitions again

void mount(const std::string& id, Done done) {
    if (fake())
        return fakedisk::run("mount", [id](State& s) -> std::string {
            Volume* v = fvol(s, id);
            if (!v) return "No such volume.";
            if (!v->clearId.empty()) v->clearMounts = {"/media/user/" + v->name()};
            else v->mounts = {"/media/user/" + v->name()};
            v->hasUsage = v->clearUsage = true;
            if (!v->used) v->used = v->size / 3, v->avail = v->size - v->used;
            if (!v->clearUsed) v->clearUsed = v->size / 4, v->clearAvail = v->size - v->clearUsed;
            return "";
        }, done);
    const Volume* v = findVol(id);
    std::string target = v && !v->clearId.empty() ? v->clearId : id;
    call(target, "org.freedesktop.UDisks2.Filesystem", "Mount", g_variant_new("(@a{sv})", noOpts()), "(s)",
         [done](GVariant*, const std::string& err) { done(err.empty(), err); });
}

void unmount(const std::string& id, Done done) {
    if (fake())
        return fakedisk::run("unmount", [id](State& s) -> std::string {
            Volume* v = fvol(s, id);
            if (!v) return "No such volume.";
            v->mounts.clear();
            v->clearMounts.clear();
            v->hasUsage = v->clearUsage = false;
            return "";
        }, done);
    chain({unmountStep(id)}, done);
}

void unlock(const std::string& id, const std::string& pass, Done done) {
    if (fake())
        return fakedisk::run("unlock", [id, pass](State& s) -> std::string {
            Volume* v = fvol(s, id);
            if (!v) return "No such volume.";
            // the fake's passphrase
            if (pass != "sphere") return "Failed to activate device: Operation not permitted";
            v->clearId = v->id + "/clear";
            v->clearDevice = "/dev/mapper/luks-" + v->uuid;
            v->clearFs = "ext4";
            v->clearLabel = "Private";
            return "";
        }, done);
    call(id, "org.freedesktop.UDisks2.Encrypted", "Unlock", g_variant_new("(s@a{sv})", pass.c_str(), noOpts()), "(o)",
         [done](GVariant*, const std::string& err) { done(err.empty(), err); });
}

void lock(const std::string& id, Done done) {
    if (fake())
        return fakedisk::run("lock", [id](State& s) -> std::string {
            Volume* v = fvol(s, id);
            if (!v) return "No such volume.";
            v->clearId.clear();
            v->clearMounts.clear();
            v->clearFs.clear();
            v->clearLabel.clear();
            return "";
        }, done);
    const Volume* v = findVol(id);
    std::string outer = v ? v->id : id;
    chain({unmountStep(outer, true)}, done);
}

void setLabel(const std::string& id, const std::string& label, Done done) {
    if (fake())
        return fakedisk::run("label", [id, label](State& s) -> std::string {
            Volume* v = fvol(s, id);
            if (!v) return "No such volume.";
            if (!v->clearId.empty()) v->clearLabel = label;
            else v->label = label;
            return "";
        }, done);
    const Volume* v = findVol(id);
    std::string target = v && !v->clearId.empty() ? v->clearId : id;
    callDone(target, "org.freedesktop.UDisks2.Filesystem", "SetLabel",
             g_variant_new("(s@a{sv})", label.c_str(), noOpts()), done);
}

void format(const std::string& id, const std::string& fs, const std::string& label, bool encrypt,
            const std::string& pass,
            Done done) {
    if (fake())
        return fakedisk::run("format", [=](State& s) -> std::string {
            Volume* v = fvol(s, id);
            if (!v) return "No such volume.";
            v->mounts.clear();
            v->clearId.clear();
            v->clearMounts.clear();
            v->hasUsage = false;
            v->fs = encrypt ? "crypto_LUKS" : fs;
            v->label = encrypt ? "" : label;
            v->uuid = "f00d-" + std::to_string(rand() % 9000 + 1000);
            v->used = 0;
            v->vg.clear();
            v->pool.clear();
            if (encrypt) {
                v->clearId = v->id + "/clear";
                v->clearDevice = "/dev/mapper/luks-" + v->uuid;
                v->clearFs = fs;
                v->clearLabel = label;
            }
            return "";
        }, done);
    std::string i = id;
    chain({unmountStep(id, true),
           [i, fs, label, encrypt, pass](Done d) {
               callDone(i, "org.freedesktop.UDisks2.Block", "Format",
                        g_variant_new("(s@a{sv})", fs.c_str(), formatOpts(label, encrypt, pass)), d);
           }},
          done);
}

void eraseDisk(const std::string& diskId, const std::string& scheme, const std::string& fs, const std::string& label,
               bool encrypt, const std::string& pass, Done done) {
    if (fake())
        return fakedisk::run("erase", [=](State& s) -> std::string {
            Disk* d = fdisk(s, diskId);
            if (!d) return "No such disk.";
            d->table = scheme;
            d->vols.clear();
            if (!fs.empty()) {
                Volume v;
                v.id = diskId + "/p1";
                v.device = d->device + (d->device.find("nvme") != std::string::npos ? "p1" : "1");
                v.number = 1;
                v.offset = kMiB;
                v.size = d->size - 2 * kMiB;
                v.fs = encrypt ? "crypto_LUKS" : fs;
                v.label = encrypt ? "" : label;
                v.uuid = "f00d-" + std::to_string(rand() % 9000 + 1000);
                v.partType = gptType(fs, scheme == "dos");
                if (encrypt) {
                    v.clearId = v.id + "/clear";
                    v.clearFs = fs;
                    v.clearLabel = label;
                }
                d->vols.push_back(v);
            }
            fakeRelayout(*d);
            return "";
        }, done);
    std::vector<Step> steps;
    for (auto& d : state().disks)
        if (d.id == diskId)
            for (auto& v : d.vols)
                if (v.kind != VKind::Free && (v.mounted() || v.swapOn || !v.clearId.empty()))
                    steps.push_back(unmountStep(v.id, true));
    steps.push_back([diskId, scheme](Done d) {
        callDone(diskId, "org.freedesktop.UDisks2.Block", "Format",
                 g_variant_new("(s@a{sv})", scheme.c_str(), noOpts()), d);
    });
    if (!fs.empty())
        steps.push_back([=](Done d) {
            call(diskId, "org.freedesktop.UDisks2.PartitionTable", "CreatePartitionAndFormat",
                 g_variant_new("(ttss@a{sv}s@a{sv})", (guint64)kMiB, (guint64)0, gptType(fs, scheme == "dos").c_str(),
                               scheme == "gpt" ? label.c_str() : "", noOpts(), fs.c_str(),
                                   formatOpts(label, encrypt, pass)),
                 "(o)", [d](GVariant*, const std::string& err) { d(err.empty(), err); });
        });
    chain(steps, done);
}

void createPartition(const std::string& diskId, u64 offset, u64 size, const std::string& fs, const std::string& label,
                     Done done) {
    if (fake())
        return fakedisk::run("create", [=](State& s) -> std::string {
            Disk* d = fdisk(s, diskId);
            if (!d) return "No such disk.";
            int n = 0;
            for (auto& v : d->vols) n = std::max(n, v.number);
            Volume v;
            v.number = n + 1;
            v.id = diskId + "/p" + std::to_string(v.number);
            v.device = d->device + (d->device.find("nvme") != std::string::npos ? "p" : "") + std::to_string(v.number);
            v.offset = (offset + kMiB - 1) / kMiB * kMiB;
            v.size = size / kMiB * kMiB;
            v.fs = fs;
            v.label = label;
            v.partType = gptType(fs, d->table == "dos");
            v.uuid = "f00d-" + std::to_string(rand() % 9000 + 1000);
            for (auto& o : d->vols)
                if (o.kind != VKind::Free && v.offset < o.offset + o.size && o.offset < v.offset + v.size)
                    return "The partition would overlap another one.";
            d->vols.push_back(v);
            fakeRelayout(*d);
            return "";
        }, done);
    std::string table;
    for (auto& d : state().disks)
        if (d.id == diskId) table = d.table;
    bool dos = table == "dos";
    if (fs.empty())
        call(diskId, "org.freedesktop.UDisks2.PartitionTable", "CreatePartition",
             g_variant_new("(ttss@a{sv})", (guint64)offset, (guint64)size, gptType("ext4", dos).c_str(), "", noOpts()),
                 "(o)",
             [done](GVariant*, const std::string& err) { done(err.empty(), err); });
    else
        call(diskId, "org.freedesktop.UDisks2.PartitionTable", "CreatePartitionAndFormat",
             g_variant_new("(ttss@a{sv}s@a{sv})", (guint64)offset, (guint64)size, gptType(fs, dos).c_str(),
                           dos ? "" : label.c_str(), noOpts(), fs.c_str(), formatOpts(label, false, "")),
             "(o)", [done](GVariant*, const std::string& err) { done(err.empty(), err); });
}

void deletePartition(const std::string& id, Done done) {
    if (fake())
        return fakedisk::run("delete", [id](State& s) -> std::string {
            Disk* d = nullptr;
            Volume* v = fvol(s, id, &d);
            if (!v || !d) return "No such partition.";
            d->vols.erase(d->vols.begin() + (v - d->vols.data()));
            fakeRelayout(*d);
            return "";
        }, done);
    std::string i = id;
    chain({unmountStep(id, true),
           [i](Done d) { callDone(i, "org.freedesktop.UDisks2.Partition", "Delete", g_variant_new("(@a{sv})", noOpts()),
                                  d); }},
          done);
}

void resizePartition(const std::string& id, u64 size, Done done) {
    if (fake())
        return fakedisk::run("resize", [id, size](State& s) -> std::string {
            Disk* d = nullptr;
            Volume* v = fvol(s, id, &d);
            if (!v || !d) return "No such partition.";
            u64 nsize = size / kMiB * kMiB;
            for (auto& o : d->vols)
                if (o.kind != VKind::Free && &o != v && v->offset < o.offset + o.size && o.offset < v->offset + nsize)
                    return "There isn't room after the partition.";
            if (v->used > nsize) return "The filesystem holds more than that.";
            v->size = nsize;
            if (v->hasUsage) v->avail = nsize - v->used;
            fakeRelayout(*d);
            return "";
        }, done);
    const Volume* v = findVol(id);
    if (!v) return done(false, "No such partition.");
    bool shrink = size < v->size;
    std::string i = id, fs = v->fs;
    bool hasFs = !fs.empty() && fs != "crypto_LUKS" && fs != "LVM2_member" && fs != "zfs_member" && fs != "swap";
    Step fsStep = [i, size, shrink](Done d) {
        callDone(i, "org.freedesktop.UDisks2.Filesystem", "Resize",
                 g_variant_new("(t@a{sv})", (guint64)(shrink ? size : 0), noOpts()), d);
    };
    Step partStep = [i, size](Done d) {
        callDone(i, "org.freedesktop.UDisks2.Partition", "Resize", g_variant_new("(t@a{sv})", (guint64)size, noOpts()),
                 d);
    };
    std::vector<Step> steps = {unmountStep(id)};
    if (shrink) {
        if (hasFs) steps.push_back(fsStep);
        steps.push_back(partStep);
    } else {
        steps.push_back(partStep);
        if (hasFs) steps.push_back(fsStep);
    }
    chain(steps, done);
}

void setPartitionName(const std::string& id, const std::string& name, Done done) {
    if (fake())
        return fakedisk::run("name", [id, name](State& s) -> std::string {
            Volume* v = fvol(s, id);
            if (!v) return "No such partition.";
            v->partName = name;
            return "";
        }, done);
    callDone(id, "org.freedesktop.UDisks2.Partition", "SetName", g_variant_new("(s@a{sv})", name.c_str(), noOpts()),
             done);
}

void check(const std::string& id, std::function<void(bool, bool, const std::string&)> done) {
    if (fake()) {
        fakedisk::run("check", [id](State& s) -> std::string { return fvol(s, id) ? "" : "No such volume."; },
                      [id, done](bool ok, const std::string& err) {
                          Volume* v = fvol(fakedisk::model(), id);
                          // the fake's Windows needs repair
                          done(ok, ok && v && (v->label != "Windows" || gFakeRepaired.count(id)), err);
                      });
        return;
    }
    const Volume* v = findVol(id);
    std::string target = v && !v->clearId.empty() ? v->clearId : id;
    bool wasMounted = v && v->mounted();
    chain({unmountStep(id)}, [target, wasMounted, done](bool ok, const std::string& err) {
        if (!ok) return done(false, false, err);
        call(target, "org.freedesktop.UDisks2.Filesystem", "Check", g_variant_new("(@a{sv})", noOpts()), "(b)",
             [target, wasMounted, done](GVariant* r, const std::string& err) {
                 gboolean clean = false;
                 if (r) g_variant_get(r, "(b)", &clean);
                 auto finish = [done, r, clean, err](bool, const std::string&) { done(r != nullptr, clean, err); };
                 if (wasMounted && clean)   // put it back as it was
                     call(target, "org.freedesktop.UDisks2.Filesystem", "Mount", g_variant_new("(@a{sv})", noOpts()),
                          "(s)",
                          [finish](GVariant*, const std::string& e) { finish(e.empty(), e); });
                 else
                     finish(true, "");
             });
    });
}

void repair(const std::string& id, Done done) {
    if (fake())
        return fakedisk::run("repair", [id](State& s) -> std::string {
            Volume* v = fvol(s, id);
            if (!v) return "No such volume.";
            gFakeRepaired.insert(v->id);
            return "";
        }, done);
    const Volume* v = findVol(id);
    std::string target = v && !v->clearId.empty() ? v->clearId : id;
    chain({unmountStep(id), [target](Done d) {
               call(target, "org.freedesktop.UDisks2.Filesystem", "Repair", g_variant_new("(@a{sv})", noOpts()), "(b)",
                    [d](GVariant* r, const std::string& err) {
                        gboolean fixed = false;
                        if (r) g_variant_get(r, "(b)", &fixed);
                        d(r && fixed, err.empty() && !fixed ? "Not everything could be repaired." : err);
                    });
           }},
          done);
}

void eject(const std::string& diskId, Done done) {
    if (fake())
        return fakedisk::run("eject", [diskId](State& s) -> std::string {
            for (size_t i = 0; i < s.disks.size(); i++)
                if (s.disks[i].id == diskId) {
                    s.disks.erase(s.disks.begin() + i);
                    return "";
                }
            return "No such disk.";
        }, done);
    std::vector<Step> steps;
    std::string drive;
    for (auto& d : state().disks)
        if (d.id == diskId) {
            drive = d.driveId;
            for (auto& v : d.vols)
                if (v.kind != VKind::Free && (v.mounted() || !v.clearId.empty()))
                    steps.push_back(unmountStep(v.id, true));
        }
    if (!drive.empty())
        steps.push_back([drive](Done d) {
            callDone(drive, "org.freedesktop.UDisks2.Drive", "Eject", g_variant_new("(@a{sv})", noOpts()), d);
        });
    chain(steps, done);
}

void powerOff(const std::string& diskId, Done done) {
    if (fake()) return eject(diskId, done);
    std::vector<Step> steps;
    std::string drive;
    for (auto& d : state().disks)
        if (d.id == diskId) {
            drive = d.driveId;
            for (auto& v : d.vols)
                if (v.kind != VKind::Free && (v.mounted() || !v.clearId.empty()))
                    steps.push_back(unmountStep(v.id, true));
        }
    if (!drive.empty())
        steps.push_back([drive](Done d) {
            callDone(drive, "org.freedesktop.UDisks2.Drive", "PowerOff", g_variant_new("(@a{sv})", noOpts()), d);
        });
    chain(steps, done);
}

bool canResize(const std::string& fs, bool shrink) {
    if (fake()) return fs == "ext4" || fs == "ntfs" || fs == "btrfs" || (!shrink && fs == "xfs") || fs.empty();
    if (fs.empty()) return true;   // no filesystem: just the partition
    auto it = gResize.find(fs);
    if (it == gResize.end() || !it->second.first) return false;
    // UDisksPartitionTypeInfo flags: 2 offline shrink, 4 offline grow, 8 online shrink, 16 online grow
    u64 m = it->second.second;
    return shrink ? (m & (2 | 8)) : (m & (4 | 16));
}

bool canCheck(const std::string& fs) {
    if (fake()) return fs == "ext4" || fs == "ntfs" || fs == "vfat" || fs == "exfat" || fs == "btrfs" || fs == "xfs";
    auto it = gCheck.find(fs);
    return it != gCheck.end() && it->second;
}

// ===================================================================== LVM
void createVG(const std::string& name, const std::vector<std::string>& blocks, Done done) {
    if (fake())
        return fakedisk::run("vgcreate", [=](State& s) -> std::string {
            VG g;
            g.id = "/lvm/" + name;
            g.name = name;
            g.extent = 4 * kMiB;
            for (auto& b : blocks) {
                Volume* v = fvol(s, b);
                if (!v) continue;
                v->fs = "LVM2_member";
                v->label.clear();
                v->vg = name;
                g.pvs.push_back(v->device);
                g.size += v->size / g.extent * g.extent;
            }
            g.free = g.size;
            s.vgs.push_back(g);
            return "";
        }, done);
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("ao"));
    for (auto& p : blocks) g_variant_builder_add(&b, "o", p.c_str());
    call(kManager, "org.freedesktop.UDisks2.Manager.LVM2", "VolumeGroupCreate",
         g_variant_new("(@aos@a{sv})", g_variant_builder_end(&b), name.c_str(), noOpts()), "(o)",
         [done](GVariant*, const std::string& err) { done(err.empty(), err); });
}

void deleteVG(const std::string& vgId, Done done) {
    if (fake())
        return fakedisk::run("vgremove", [vgId](State& s) -> std::string {
            for (size_t i = 0; i < s.vgs.size(); i++)
                if (s.vgs[i].id == vgId) {
                    for (auto& d : s.disks)
                        for (auto& v : d.vols)
                            if (v.vg == s.vgs[i].name) v.vg.clear(), v.fs.clear();
                    s.vgs.erase(s.vgs.begin() + i);
                    return "";
                }
            return "No such volume group.";
        }, done);
    std::vector<Step> steps;
    for (auto& g : state().vgs)
        if (g.id == vgId)
            for (auto& l : g.lvs)
                if (!l.mounts.empty()) {
                    std::string b = l.blockId;
                    steps.push_back([b](Done d) { callDone(b, "org.freedesktop.UDisks2.Filesystem", "Unmount",
                                                           g_variant_new("(@a{sv})", noOpts()), d); });
                }
    steps.push_back([vgId](Done d) {
        callDone(vgId, "org.freedesktop.UDisks2.VolumeGroup", "Delete", g_variant_new("(b@a{sv})", TRUE, noOpts()), d);
    });
    chain(steps, done);
}

void createLV(const std::string& vgId, const std::string& name, u64 size, const std::string& fs, Done done) {
    if (fake())
        return fakedisk::run("lvcreate", [=](State& s) -> std::string {
            for (auto& g : s.vgs)
                if (g.id == vgId) {
                    u64 sz = (size + g.extent - 1) / g.extent * g.extent;
                    if (sz > g.free)
                        return "Insufficient free space: the volume group has " + std::to_string(g.free / kMiB) +
                        " MiB free.";
                    for (auto& l : g.lvs)
                        if (l.name == name) return "A logical volume with that name already exists.";
                    LV l;
                    l.id = g.id + "/" + name;
                    l.blockId = l.id + "/block";
                    l.name = name;
                    l.vg = g.name;
                    l.device = "/dev/" + g.name + "/" + name;
                    l.size = sz;
                    l.fs = fs;
                    l.active = true;
                    l.type = "block";
                    g.lvs.push_back(l);
                    g.free -= sz;
                    return "";
                }
            return "No such volume group.";
        }, done);
    std::string n = name, f = fs;
    call(vgId, "org.freedesktop.UDisks2.VolumeGroup", "CreatePlainVolume",
         g_variant_new("(st@a{sv})", name.c_str(), (guint64)size, noOpts()), "(o)",
         [n, f, done](GVariant* r, const std::string& err) {
             if (!r) return done(false, err);
             if (f.empty()) return done(true, "");
             const char* lv = nullptr;
             g_variant_get(r, "(&o)", &lv);
             std::string lvPath = lv ? lv : "";
             // its block device: the one whose Block.LVM2 names it (it shows up a moment later)
             struct Try { std::string lv, fs, label; Done done; int left = 20; };
             auto* t = new Try{lvPath, f, n, done};
             g_timeout_add(250, [](gpointer p) -> gboolean {
                 auto* t = static_cast<Try*>(p);
                 refresh();
                 for (auto& g : state().vgs)
                     for (auto& l : g.lvs)
                         if (l.id == t->lv && !l.blockId.empty()) {
                             format(l.blockId, t->fs, t->label, false, "", t->done);
                             delete t;
                             return G_SOURCE_REMOVE;
                         }
                 if (--t->left > 0) return G_SOURCE_CONTINUE;
                 t->done(false, "The new logical volume's device didn't appear.");
                 delete t;
                 return G_SOURCE_REMOVE;
             }, t);
         });
}

void deleteLV(const std::string& lvId, Done done) {
    if (fake())
        return fakedisk::run("lvremove", [lvId](State& s) -> std::string {
            for (auto& g : s.vgs)
                for (size_t i = 0; i < g.lvs.size(); i++)
                    if (g.lvs[i].id == lvId) {
                        g.free += g.lvs[i].size;
                        g.lvs.erase(g.lvs.begin() + i);
                        return "";
                    }
            return "No such logical volume.";
        }, done);
    std::vector<Step> steps;
    for (auto& g : state().vgs)
        for (auto& l : g.lvs)
            if (l.id == lvId && !l.mounts.empty()) {
                std::string b = l.blockId;
                steps.push_back([b](Done d) { callDone(b, "org.freedesktop.UDisks2.Filesystem", "Unmount",
                                                       g_variant_new("(@a{sv})", noOpts()), d); });
            }
    steps.push_back([lvId](Done d) {
        callDone(lvId, "org.freedesktop.UDisks2.LogicalVolume", "Delete", g_variant_new("(@a{sv})", noOpts()), d);
    });
    chain(steps, done);
}

void resizeLV(const std::string& lvId, u64 size, Done done) {
    if (fake())
        return fakedisk::run("lvresize", [lvId, size](State& s) -> std::string {
            for (auto& g : s.vgs)
                for (auto& l : g.lvs)
                    if (l.id == lvId) {
                        u64 sz = (size + g.extent - 1) / g.extent * g.extent;
                        if (sz > l.size && sz - l.size > g.free) return "Insufficient free space in the volume group.";
                        if (l.hasUsage && l.used > sz) return "The filesystem holds more than that.";
                        g.free = g.free + l.size - sz;
                        l.size = sz;
                        if (l.hasUsage) l.avail = sz - l.used;
                        return "";
                    }
            return "No such logical volume.";
        }, done);
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "resize_fsys", g_variant_new_boolean(TRUE));
    callDone(lvId, "org.freedesktop.UDisks2.LogicalVolume", "Resize",
             g_variant_new("(t@a{sv})", (guint64)size, g_variant_builder_end(&b)), done);
}

void activateLV(const std::string& lvId, bool on, Done done) {
    if (fake())
        return fakedisk::run("lvchange", [lvId, on](State& s) -> std::string {
            for (auto& g : s.vgs)
                for (auto& l : g.lvs)
                    if (l.id == lvId) {
                        l.active = on;
                        if (!on) l.mounts.clear(), l.hasUsage = false;
                        return "";
                    }
            return "No such logical volume.";
        }, done);
    if (on)
        call(lvId, "org.freedesktop.UDisks2.LogicalVolume", "Activate", g_variant_new("(@a{sv})", noOpts()), "(o)",
             [done](GVariant*, const std::string& err) { done(err.empty(), err); });
    else
        callDone(lvId, "org.freedesktop.UDisks2.LogicalVolume", "Deactivate", g_variant_new("(@a{sv})", noOpts()),
                 done);
}

// ===================================================================== ZFS
namespace {
Pool* fpool(State& s, const std::string& ds) {
    std::string pool = ds.substr(0, ds.find('/'));
    for (auto& p : s.pools)
        if (p.name == pool) return &p;
    return nullptr;
}
}

void createDataset(const std::string& name, Done done) {
    if (fake())
        return fakedisk::run("zfs create", [name](State& s) -> std::string {
            Pool* p = fpool(s, name);
            if (!p) return "no such pool";
            for (auto& d : p->datasets)
                if (d.name == name) return "cannot create '" + name + "': dataset already exists";
            Dataset d;
            d.name = name;
            d.type = "filesystem";
            d.mountpoint = "/" + name;
            d.mounted = true;
            d.compression = "lz4";
            d.used = d.refer = 96 * 1024;
            d.avail = p->free;
            p->datasets.push_back(d);
            std::sort(p->datasets.begin(), p->datasets.end(), [](const Dataset& a, const Dataset& b) {
                return a.name < b.name;
            });
            return "";
        }, done);
    privileged({"zfs", "create", name}, done);
}

void destroyDataset(const std::string& name, Done done) {
    if (fake())
        return fakedisk::run("zfs destroy", [name](State& s) -> std::string {
            Pool* p = fpool(s, name);
            if (!p) return "no such pool";
            auto& v = p->datasets;
            size_t n = v.size();
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Dataset& d) {
                return d.name == name || d.name.rfind(name + "/", 0) == 0;
            }),
                    v.end());
            return n == v.size() ? "dataset does not exist" : "";
        }, done);
    privileged({"zfs", "destroy", "-r", name}, done);
}

void snapshotDataset(const std::string& name, const std::string& snap, Done done) {
    if (fake())
        return fakedisk::run("zfs snapshot", [name](State& s) -> std::string {
            Pool* p = fpool(s, name);
            if (!p) return "no such pool";
            for (auto& d : p->datasets)
                if (d.name == name) {
                    d.snapshots++;
                    return "";
                }
            return "dataset does not exist";
        }, done);
    privileged({"zfs", "snapshot", name + "@" + snap}, done);
}

void scrubPool(const std::string& pool, Done done) {
    if (fake()) return fakedisk::run("zpool scrub", [](State&) -> std::string { return ""; }, done);
    privileged({"zpool", "scrub", pool}, done);
}

void mountDataset(const std::string& name, bool on, Done done) {
    if (fake())
        return fakedisk::run("zfs mount", [name, on](State& s) -> std::string {
            Pool* p = fpool(s, name);
            if (!p) return "no such pool";
            for (auto& d : p->datasets)
                if (d.name == name) d.mounted = on;
            return "";
        }, done);
    privileged({"zfs", on ? "mount" : "unmount", name}, done);
}

} // namespace dk
