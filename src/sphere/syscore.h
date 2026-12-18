// system.cpp and its parts, inside: the D-Bus helpers, what was last read, the made-up devices of tests
#pragma once
#include "sphere/system.h"
#include "sphere/i18n.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
#include <pulse/pulseaudio.h>
#include <alsa/asoundlib.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <fcntl.h>
#include <crypt.h>
#include <grp.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <sys/wait.h>
#include <thread>
#include <arpa/inet.h>
#include <memory>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <mntent.h>
#include <set>
#include <sstream>
#include <sys/statvfs.h>
#include <tuple>
#include <unistd.h>

namespace fs = std::filesystem;

namespace sphere::sys {

// ================================================================ D-Bus
inline GDBusConnection* bus(GBusType t) {
    static GDBusConnection* sys = nullptr;
    static GDBusConnection* ses = nullptr;
    static bool trieds = false, triedu = false;
    GDBusConnection*& c = t == G_BUS_TYPE_SYSTEM ? sys : ses;
    bool& tried = t == G_BUS_TYPE_SYSTEM ? trieds : triedu;
    if (!c && !tried) {
        tried = true;
        GError* e = nullptr;
        c = g_bus_get_sync(t, nullptr, &e);
        if (!c) {
            fprintf(stderr, "[sys] no %s bus: %s\n", t == G_BUS_TYPE_SYSTEM ? "system" : "session",
                    e ? e->message : "?");
            if (e) g_error_free(e);
        }
    }
    return c;
}
inline GDBusConnection* sysbus() { return bus(G_BUS_TYPE_SYSTEM); }
inline GDBusConnection* sesbus() { return bus(G_BUS_TYPE_SESSION); }

// synchronous call; returns nullptr on error (logged unless quiet)
inline GVariant* call(GDBusConnection* c, const char* dest, const char* path, const char* iface, const char* method,
                      GVariant* args, const char* replyType = nullptr, bool quiet = false, int timeoutMs = 1500) {
    if (!c) {
        if (args) g_variant_unref(g_variant_ref_sink(args));
        return nullptr;
    }
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_sync(c, dest, path, iface, method, args,
                                              replyType ? G_VARIANT_TYPE(replyType) : nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, timeoutMs, nullptr, &e);
    if (!r && e) {
        if (!quiet) fprintf(stderr, "[sys] %s.%s: %s\n", iface, method, e->message);
        g_error_free(e);
    }
    return r;
}

// async call: `done(ok, error, reply)` runs from pump()
struct AsyncCall { std::function<void(bool, const std::string&, GVariant*)> done; };
inline void asyncDone(GObject* src, GAsyncResult* res, gpointer data) {
    auto* a = (AsyncCall*)data;
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
    std::string err = e ? e->message : "";
    if (e) g_error_free(e);
    if (a->done) a->done(r != nullptr, err, r);
    if (r) g_variant_unref(r);
    delete a;
}
inline void callAsync(GDBusConnection* c, const char* dest, const char* path, const char* iface, const char* method,
                      GVariant* args, std::function<void(bool, const std::string&, GVariant*)> done,
                          int timeoutMs = 60000, bool interactive = true) {
    if (!c) {
        if (args) g_variant_unref(g_variant_ref_sink(args));
        if (done) done(false, "no bus", nullptr);
        return;
    }
    // interactive: let polkit ask the user (hostname, time zone...); not: allowed as it is, or refused
    g_dbus_connection_call(c, dest, path, iface, method, args, nullptr,
                           interactive ? G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION : G_DBUS_CALL_FLAGS_NONE,
                           timeoutMs, nullptr, asyncDone, new AsyncCall{std::move(done)});
}

// all properties of an interface as a{sv}
inline GVariant* props(GDBusConnection* c, const char* dest, const char* path, const char* iface, bool quiet = true) {
    GVariant* r = call(c, dest, path, "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", iface),
                       "(a{sv})", quiet);
    if (!r) return nullptr;
    GVariant* d = g_variant_get_child_value(r, 0);
    g_variant_unref(r);
    return d;
}
inline void setProp(GDBusConnection* c, const char* dest, const char* path, const char* iface, const char* name,
                    GVariant* v) {
    GVariant* r = call(c, dest, path, "org.freedesktop.DBus.Properties", "Set", g_variant_new("(ssv)", iface, name, v));
    if (r) g_variant_unref(r);
}

inline std::string vStr(GVariant* d, const char* k) {
    if (!d) return "";
    GVariant* v = g_variant_lookup_value(d, k, nullptr);
    if (!v) return "";
    std::string s;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) || g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH))
        s = g_variant_get_string(v, nullptr);
    g_variant_unref(v);
    return s;
}
inline bool vBool(GVariant* d, const char* k, bool def = false) {
    if (!d) return def;
    gboolean b;
    return g_variant_lookup(d, k, "b", &b) ? b : def;
}
inline double vNum(GVariant* d, const char* k, double def = 0) {
    if (!d) return def;
    GVariant* v = g_variant_lookup_value(d, k, nullptr);
    if (!v) return def;
    double r = def;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE)) r = g_variant_get_double(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) r = g_variant_get_uint32(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) r = g_variant_get_int32(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64)) r = (double)g_variant_get_int64(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT64)) r = (double)g_variant_get_uint64(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_BYTE)) r = g_variant_get_byte(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT16)) r = g_variant_get_int16(v);
    g_variant_unref(v);
    return r;
}
inline std::vector<std::string> paths(GVariant* v) {   // ao (possibly inside a tuple)
    std::vector<std::string> out;
    if (!v) return out;
    GVariant* a = g_variant_is_of_type(v, G_VARIANT_TYPE_TUPLE) ? g_variant_get_child_value(v, 0) : g_variant_ref(v);
    GVariantIter it;
    g_variant_iter_init(&it, a);
    const char* p;
    while (g_variant_iter_next(&it, "&o", &p)) out.push_back(p);
    g_variant_unref(a);
    return out;
}
inline std::string bytesStr(GVariant* d, const char* k) {   // ay -> string (SSIDs)
    if (!d) return "";
    GVariant* v = g_variant_lookup_value(d, k, G_VARIANT_TYPE_BYTESTRING);
    if (!v) return "";
    gsize n = 0;
    const char* b = (const char*)g_variant_get_fixed_array(v, &n, 1);
    std::string s(b ? b : "", n);
    g_variant_unref(v);
    return s;
}

// ================================================================ cache
inline Wifi gWifi;
inline std::vector<NetDev> gNet;
inline bool gNetOn = true;
inline Bluetooth gBt;
inline std::string gBtAdapter;
inline Power gPower;
inline std::vector<Monitor> gMonitors;
inline Audio gAudio;
inline Machine gMachine;
inline std::vector<User> gUsers;
inline std::vector<Volume> gVolumes;
inline std::vector<LoginItem> gLogin;
inline std::vector<Printer> gPrinters;

// headless tests: VELOCITY_FAKE_NET=1, made-up Wi-Fi networks and Bluetooth devices (the real
// machine's are never touched); joining takes 2.5 s, connecting a device 2 s
inline bool fakeNet() {
    static const bool f = getenv("VELOCITY_FAKE_NET") != nullptr;
    return f;
}
struct FakeNet {
    bool wifiOn = true, btOn = true;
    std::string current = "Home", joining;
    std::vector<BtDev> devs;
    FakeNet() {
        devs = {{"/fake/bt/1", "Studio Headphones", "audio-headphones", "11:22:33:44:55:01", true, false, false, 80},
                {"/fake/bt/2", "Desk Keyboard", "input-keyboard", "11:22:33:44:55:02", true, true, false, -1},
                {"/fake/bt/3", "Travel Mouse", "input-mouse", "11:22:33:44:55:03", true, false, false, -1}};
    }
};
inline FakeNet& fake() {
    static FakeNet f;
    return f;
}
inline void fakeFill() {
    FakeNet& f = fake();
    gWifi = Wifi{};
    gWifi.present = true;
    gWifi.enabled = f.wifiOn;
    gWifi.device = "wlan0";
    gWifi.connecting = !f.joining.empty();
    if (f.wifiOn) {
        gWifi.current = f.current;
        gWifi.nets = {{"Home", 92, true, true, false}, {"Cafe Guest", 70, false, false, false},
                      {"Office 5G", 58, true, true, false}, {"Neighbour", 31, true, false, false}};
        for (auto& n : gWifi.nets) n.active = n.ssid == f.current;
    }
    gBt = Bluetooth{};
    gBt.present = true;
    gBt.powered = f.btOn;
    gBt.alias = "velocity";
    gBt.devices = f.devs;
}
inline void after(int ms, std::function<void()> fn) {
    auto* p = new std::function<void()>(std::move(fn));
    g_timeout_add(ms, [](gpointer d) -> gboolean {
        auto* f = static_cast<std::function<void()>*>(d);
        (*f)();
        delete f;
        return G_SOURCE_REMOVE;
    }, p);
}

// ---- shared by the parts (sysnet.cpp, sysadmin.cpp, system.cpp)
inline const char* NM = "org.freedesktop.NetworkManager";
inline const char* NMP = "/org/freedesktop/NetworkManager";
inline std::string gWifiDevPath;
bool fakeVpn();
void refreshVpns();
void vpnActiveState(GVariant* acs);
void refreshVolumes();
void refreshLoginItems();
bool nameHasOwner(GDBusConnection* c, const char* name);   // (system.cpp)

} // namespace sphere::sys
