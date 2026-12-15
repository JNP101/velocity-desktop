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
static GDBusConnection* bus(GBusType t) {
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
            fprintf(stderr, "[sys] no %s bus: %s\n", t == G_BUS_TYPE_SYSTEM ? "system" : "session", e ? e->message : "?");
            if (e) g_error_free(e);
        }
    }
    return c;
}
static GDBusConnection* sysbus() { return bus(G_BUS_TYPE_SYSTEM); }
static GDBusConnection* sesbus() { return bus(G_BUS_TYPE_SESSION); }

// synchronous call; returns nullptr on error (logged unless quiet)
static GVariant* call(GDBusConnection* c, const char* dest, const char* path, const char* iface, const char* method,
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
static void asyncDone(GObject* src, GAsyncResult* res, gpointer data) {
    auto* a = (AsyncCall*)data;
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
    std::string err = e ? e->message : "";
    if (e) g_error_free(e);
    if (a->done) a->done(r != nullptr, err, r);
    if (r) g_variant_unref(r);
    delete a;
}
static void callAsync(GDBusConnection* c, const char* dest, const char* path, const char* iface, const char* method,
                      GVariant* args, std::function<void(bool, const std::string&, GVariant*)> done, int timeoutMs = 60000) {
    if (!c) {
        if (args) g_variant_unref(g_variant_ref_sink(args));
        if (done) done(false, "no bus", nullptr);
        return;
    }
    // interactive: let polkit ask the user (hostname, time zone...)
    g_dbus_connection_call(c, dest, path, iface, method, args, nullptr, G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
                           timeoutMs, nullptr, asyncDone, new AsyncCall{std::move(done)});
}

// all properties of an interface as a{sv}
static GVariant* props(GDBusConnection* c, const char* dest, const char* path, const char* iface, bool quiet = true) {
    GVariant* r = call(c, dest, path, "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", iface), "(a{sv})", quiet);
    if (!r) return nullptr;
    GVariant* d = g_variant_get_child_value(r, 0);
    g_variant_unref(r);
    return d;
}
static void setProp(GDBusConnection* c, const char* dest, const char* path, const char* iface, const char* name, GVariant* v) {
    GVariant* r = call(c, dest, path, "org.freedesktop.DBus.Properties", "Set", g_variant_new("(ssv)", iface, name, v));
    if (r) g_variant_unref(r);
}

static std::string vStr(GVariant* d, const char* k) {
    if (!d) return "";
    GVariant* v = g_variant_lookup_value(d, k, nullptr);
    if (!v) return "";
    std::string s;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) || g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH))
        s = g_variant_get_string(v, nullptr);
    g_variant_unref(v);
    return s;
}
static bool vBool(GVariant* d, const char* k, bool def = false) {
    if (!d) return def;
    gboolean b;
    return g_variant_lookup(d, k, "b", &b) ? b : def;
}
static double vNum(GVariant* d, const char* k, double def = 0) {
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
static std::vector<std::string> paths(GVariant* v) {   // ao (possibly inside a tuple)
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
static std::string bytesStr(GVariant* d, const char* k) {   // ay -> string (SSIDs)
    if (!d) return "";
    GVariant* v = g_variant_lookup_value(d, k, G_VARIANT_TYPE_BYTESTRING);
    if (!v) return "";
    gsize n = 0;
    const char* b = (const char*)g_variant_get_fixed_array(v, &n, 1);
    std::string s(b ? b : "", n);
    g_variant_unref(v);
    return s;
}

void pump() {
    while (g_main_context_iteration(nullptr, FALSE)) {}
}

// ================================================================ cache
static Wifi gWifi;
static std::vector<NetDev> gNet;
static bool gNetOn = true;
static Bluetooth gBt;
static std::string gBtAdapter;
static Power gPower;
static std::vector<Monitor> gMonitors;
static Audio gAudio;
static Machine gMachine;
static std::vector<User> gUsers;
static std::vector<Volume> gVolumes;
static std::vector<LoginItem> gLogin;
static std::vector<Printer> gPrinters;

// headless tests: VELOCITY_FAKE_NET=1, made-up Wi-Fi networks and Bluetooth devices (the real
// machine's are never touched); joining takes 2.5 s, connecting a device 2 s
static bool fakeNet() {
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
static FakeNet& fake() {
    static FakeNet f;
    return f;
}
static void fakeFill() {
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
static void after(int ms, std::function<void()> fn) {
    auto* p = new std::function<void()>(std::move(fn));
    g_timeout_add(ms, [](gpointer d) -> gboolean {
        auto* f = static_cast<std::function<void()>*>(d);
        (*f)();
        delete f;
        return G_SOURCE_REMOVE;
    }, p);
}

const Wifi& wifi() { return gWifi; }
const std::vector<NetDev>& netDevices() { return gNet; }
bool networkingEnabled() { return gNetOn; }
const Bluetooth& bluetooth() { return gBt; }
const Power& power() { return gPower; }
const std::vector<Monitor>& monitors() { return gMonitors; }
const Audio& audio() { return gAudio; }
const Machine& machine() { return gMachine; }
const std::vector<User>& users() { return gUsers; }
const std::vector<Volume>& volumes() { return gVolumes; }
const std::vector<LoginItem>& loginItems() { return gLogin; }
const std::vector<Printer>& printers() { return gPrinters; }

// ======================================================= NetworkManager
static const char* NM = "org.freedesktop.NetworkManager";
static const char* NMP = "/org/freedesktop/NetworkManager";
static std::string gWifiDevPath;

// English (compared by System Settings: d.kind == "Wi-Fi"); shown through tr()
static const char* nmKind(uint32_t t) {
    switch (t) {
    case 1: return N_("Ethernet");
    case 2: return "Wi-Fi";
    case 5: return N_("Bluetooth");
    case 8: return N_("Mobile");
    case 13: return N_("Bridge");
    case 16: return N_("Tunnel");
    case 29: return "WireGuard";
    case 32: return N_("Loopback");
    default: return N_("Other");
    }
}
// English (kept in NetDev::state); shown through tr()
static const char* nmState(uint32_t s) {
    if (s == 100) return N_("Connected");
    if (s >= 40 && s < 100) return N_("Connecting");
    if (s == 30) return N_("Not Connected");
    if (s == 20) return N_("Unavailable");
    if (s == 120) return N_("Failed");
    return N_("Unmanaged");
}

// SSIDs that have a saved NetworkManager profile -> profile path
static std::map<std::string, std::string> nmKnownWifi() {
    std::map<std::string, std::string> known;
    GVariant* r = call(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings", "org.freedesktop.NetworkManager.Settings",
                       "ListConnections", nullptr, "(ao)", true);
    for (auto& p : paths(r)) {
        GVariant* s = call(sysbus(), NM, p.c_str(), "org.freedesktop.NetworkManager.Settings.Connection", "GetSettings",
                           nullptr, "(a{sa{sv}})", true);
        if (!s) continue;
        GVariant* all = g_variant_get_child_value(s, 0);
        GVariant* w = g_variant_lookup_value(all, "802-11-wireless", G_VARIANT_TYPE("a{sv}"));
        if (w) {
            std::string ssid = bytesStr(w, "ssid");
            if (!ssid.empty()) known[ssid] = p;
            g_variant_unref(w);
        }
        g_variant_unref(all);
        g_variant_unref(s);
    }
    if (r) g_variant_unref(r);
    return known;
}

// a scan in progress: when it was asked for, and NetworkManager's LastScan then (it moves when one ends)
static double gScanAt = -100;
static int64_t gScanLast = -2, gLastScan = -1;
static double monoNow() { return g_get_monotonic_time() / 1e6; }

static void refreshVpns();
static void vpnActiveState(GVariant* acs);
void refreshNetwork() {
    if (fakeNet()) return fakeFill();
    gWifi = Wifi{};
    gNet.clear();
    GVariant* nm = props(sysbus(), NM, NMP, NM);
    if (!nm) return;
    gWifi.enabled = vBool(nm, "WirelessEnabled");
    gNetOn = vBool(nm, "NetworkingEnabled", true);
    GVariant* acs = g_variant_lookup_value(nm, "ActiveConnections", G_VARIANT_TYPE("ao"));
    g_variant_unref(nm);
    refreshVpns();
    vpnActiveState(acs);
    if (acs) g_variant_unref(acs);

    GVariant* devs = call(sysbus(), NM, NMP, NM, "GetDevices", nullptr, "(ao)");
    for (auto& dp : paths(devs)) {
        GVariant* d = props(sysbus(), NM, dp.c_str(), "org.freedesktop.NetworkManager.Device");
        if (!d) continue;
        uint32_t type = (uint32_t)vNum(d, "DeviceType"), state = (uint32_t)vNum(d, "State");
        NetDev n;
        n.iface = vStr(d, "Interface");
        n.kind = nmKind(type);
        n.state = nmState(state);
        n.connected = state == 100;
        n.mac = vStr(d, "HwAddress");
        std::string ip4 = vStr(d, "Ip4Config"), ac = vStr(d, "ActiveConnection");
        g_variant_unref(d);
        if (n.connected && ip4.size() > 1) {
            if (GVariant* c = props(sysbus(), NM, ip4.c_str(), "org.freedesktop.NetworkManager.IP4Config")) {
                if (GVariant* ad = g_variant_lookup_value(c, "AddressData", G_VARIANT_TYPE("aa{sv}"))) {
                    if (g_variant_n_children(ad) > 0) {
                        GVariant* a0 = g_variant_get_child_value(ad, 0);
                        n.ip4 = vStr(a0, "address");
                        g_variant_unref(a0);
                    }
                    g_variant_unref(ad);
                }
                g_variant_unref(c);
            }
        }
        if (ac.size() > 1)
            if (GVariant* a = props(sysbus(), NM, ac.c_str(), "org.freedesktop.NetworkManager.Connection.Active")) {
                n.connection = vStr(a, "Id");
                g_variant_unref(a);
            }
        if (type == 32 || type == 14 || type == 30 || type == 29) continue;   // loopback, generic, Wi-Fi P2P, WireGuard (a VPN)
        if (type == 2) {
            gWifi.present = true;
            gWifi.device = n.iface;
            gWifiDevPath = dp;
            gWifi.connecting = state >= 40 && state < 100;
            std::string activeAp;
            if (GVariant* w = props(sysbus(), NM, dp.c_str(), "org.freedesktop.NetworkManager.Device.Wireless")) {
                activeAp = vStr(w, "ActiveAccessPoint");
                gLastScan = (int64_t)vNum(w, "LastScan");   // (ms since boot; moves at each scan's end)
                g_variant_unref(w);
            }
            auto known = nmKnownWifi();
            std::map<std::string, WifiNet> best;
            GVariant* aps = call(sysbus(), NM, dp.c_str(), "org.freedesktop.NetworkManager.Device.Wireless",
                                 "GetAllAccessPoints", nullptr, "(ao)", true);
            for (auto& ap : paths(aps)) {
                GVariant* a = props(sysbus(), NM, ap.c_str(), "org.freedesktop.NetworkManager.AccessPoint");
                if (!a) continue;
                WifiNet w;
                w.ssid = bytesStr(a, "Ssid");
                w.strength = (int)vNum(a, "Strength");
                w.secure = ((uint32_t)vNum(a, "Flags") & 1) || vNum(a, "WpaFlags") != 0 || vNum(a, "RsnFlags") != 0;
                w.active = ap == activeAp;
                w.known = known.count(w.ssid) > 0;
                g_variant_unref(a);
                if (w.ssid.empty()) continue;   // hidden
                auto it = best.find(w.ssid);
                if (it == best.end() || w.strength > it->second.strength || w.active) {
                    bool act = w.active || (it != best.end() && it->second.active);
                    best[w.ssid] = w;
                    best[w.ssid].active = act;
                }
                if (w.active) gWifi.current = w.ssid;
            }
            if (aps) g_variant_unref(aps);
            for (auto& [k, v] : best) gWifi.nets.push_back(v);
            std::sort(gWifi.nets.begin(), gWifi.nets.end(), [](const WifiNet& a, const WifiNet& b) {
                if (a.active != b.active) return a.active;
                if (a.known != b.known) return a.known;
                return a.strength > b.strength;
            });
        }
        gNet.push_back(n);
    }
    if (devs) g_variant_unref(devs);
}

void setWifiEnabled(bool on) {
    if (fakeNet()) {
        fake().wifiOn = on;
        return fakeFill();
    }
    setProp(sysbus(), NM, NMP, NM, "WirelessEnabled", g_variant_new_boolean(on));
    gWifi.enabled = on;
}


bool wifiScanning() {
    double t = monoNow() - gScanAt;
    if (t > 15) return false;
    if (t < 1.2) return true;   // long enough to be seen, even when the answer is quick
    return fakeNet() ? t < 2.5 : gLastScan == gScanLast;
}

void wifiScan() {
    if (fakeNet()) {
        gScanAt = monoNow();
        return;
    }
    if (gWifiDevPath.empty()) return;
    if (!wifiScanning()) {
        gScanAt = monoNow();
        gScanLast = gLastScan;
    }
    callAsync(sysbus(), NM, gWifiDevPath.c_str(), "org.freedesktop.NetworkManager.Device.Wireless", "RequestScan",
              g_variant_new("(a{sv})", nullptr), nullptr, 10000);
}

void wifiConnect(const std::string& ssid, const std::string& password, Done done) {
    if (fakeNet()) {
        fake().joining = ssid;
        fake().current.clear();
        fakeFill();
        after(2500, [ssid] {
            if (fake().joining == ssid) {
                fake().current = ssid;
                fake().joining.clear();
            }
        });
        if (done) done(true, "");   // (NetworkManager too answers before it has joined)
        return;
    }
    if (gWifiDevPath.empty()) { if (done) done(false, tr("No Wi-Fi device")); return; }
    auto known = nmKnownWifi();
    auto finish = [done](bool ok, const std::string& err, GVariant*) {
        refreshNetwork();
        if (done) done(ok, err);
    };
    gWifi.connecting = true;
    if (auto it = known.find(ssid); it != known.end() && password.empty()) {
        callAsync(sysbus(), NM, NMP, NM, "ActivateConnection",
                  g_variant_new("(ooo)", it->second.c_str(), gWifiDevPath.c_str(), "/"), finish);
        return;
    }
    // new profile; NetworkManager fills in the rest from the access point
    GVariantBuilder conn, wl, sec, all;
    g_variant_builder_init(&all, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_init(&conn, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&conn, "{sv}", "id", g_variant_new_string(ssid.c_str()));
    g_variant_builder_add(&conn, "{sv}", "type", g_variant_new_string("802-11-wireless"));
    g_variant_builder_add(&all, "{sa{sv}}", "connection", &conn);
    g_variant_builder_init(&wl, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&wl, "{sv}", "ssid",
                          g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, ssid.data(), ssid.size(), 1));
    g_variant_builder_add(&all, "{sa{sv}}", "802-11-wireless", &wl);
    if (!password.empty()) {
        g_variant_builder_init(&sec, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&sec, "{sv}", "key-mgmt", g_variant_new_string("wpa-psk"));
        g_variant_builder_add(&sec, "{sv}", "psk", g_variant_new_string(password.c_str()));
        g_variant_builder_add(&all, "{sa{sv}}", "802-11-wireless-security", &sec);
    }
    callAsync(sysbus(), NM, NMP, NM, "AddAndActivateConnection",
              g_variant_new("(a{sa{sv}}oo)", &all, gWifiDevPath.c_str(), "/"), finish);
}

void wifiDisconnect() {
    if (gWifiDevPath.empty()) return;
    GVariant* r = call(sysbus(), NM, gWifiDevPath.c_str(), "org.freedesktop.NetworkManager.Device", "Disconnect", nullptr);
    if (r) g_variant_unref(r);
    refreshNetwork();
}

void wifiForget(const std::string& ssid) {
    auto known = nmKnownWifi();
    if (auto it = known.find(ssid); it != known.end()) {
        GVariant* r = call(sysbus(), NM, it->second.c_str(), "org.freedesktop.NetworkManager.Settings.Connection", "Delete", nullptr);
        if (r) g_variant_unref(r);
    }
    refreshNetwork();
}

// ================================================================== VPN
static std::vector<Vpn> gVpns;
const std::vector<Vpn>& vpns() { return gVpns; }

// headless tests: VELOCITY_FAKE_VPN=1, two made-up connections; connecting and importing change only the list
static bool fakeVpn() {
    static const bool f = getenv("VELOCITY_FAKE_VPN") != nullptr;
    return f;
}
static void fakeVpnInit() {
    static bool done = false;
    if (done) return;
    done = true;
    gVpns = {{"/fake/1", "11111111-1111-1111-1111-111111111111", "Office", "WireGuard", "vpn.example.com:51820", "", false, false, false},
             {"/fake/2", "22222222-2222-2222-2222-222222222222", "Travel", "OpenVPN", "nl.example.net", "alex", false, false, true}};
}

static std::string vpnLabel(const std::string& name) {
    static const std::map<std::string, std::string> labels = {
        {"openvpn", "OpenVPN"}, {"pptp", "PPTP"}, {"l2tp", "L2TP/IPsec"}, {"vpnc", "Cisco IPsec (vpnc)"},
        {"openconnect", "OpenConnect (AnyConnect)"}, {"strongswan", "IPsec (strongSwan)"}, {"libreswan", "IPsec (Libreswan)"},
        {"fortisslvpn", "Fortinet SSL"}, {"sstp", "SSTP"}, {"ssh", "SSH"}, {"iodine", "Iodine (DNS)"}, {"wireguard", "WireGuard"}};
    auto it = labels.find(name);
    if (it != labels.end()) return it->second;
    std::string l = name;
    if (!l.empty()) l[0] = (char)toupper((unsigned char)l[0]);
    return l;
}

std::vector<VpnPlugin> vpnPlugins() {
    std::vector<VpnPlugin> out;
    for (const char* dir : {"/usr/lib/NetworkManager/VPN", "/etc/NetworkManager/VPN", "/usr/lib64/NetworkManager/VPN"}) {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(dir, ec)) {
            if (e.path().extension() != ".name") continue;
            std::ifstream f(e.path());
            std::string line, name, service;
            while (std::getline(f, line)) {
                if (line.rfind("name=", 0) == 0) name = line.substr(5);
                else if (line.rfind("service=", 0) == 0) service = line.substr(8);
            }
            if (name.empty() || std::any_of(out.begin(), out.end(), [&](auto& p) { return p.name == name; })) continue;
            out.push_back({name, service, vpnLabel(name)});
        }
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.label < b.label; });
    return out;
}

// the a{ss} inside a{sv} under key k
static std::map<std::string, std::string> strDict(GVariant* d, const char* k) {
    std::map<std::string, std::string> m;
    GVariant* v = d ? g_variant_lookup_value(d, k, G_VARIANT_TYPE("a{ss}")) : nullptr;
    if (!v) return m;
    GVariantIter it;
    g_variant_iter_init(&it, v);
    const char *a, *b;
    while (g_variant_iter_next(&it, "{&s&s}", &a, &b)) m[a] = b;
    g_variant_unref(v);
    return m;
}

static void refreshVpns() {
    if (fakeVpn()) { fakeVpnInit(); return; }
    std::vector<Vpn> out;
    GVariant* r = call(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings", "org.freedesktop.NetworkManager.Settings",
                       "ListConnections", nullptr, "(ao)", true);
    for (auto& p : paths(r)) {
        GVariant* s = call(sysbus(), NM, p.c_str(), "org.freedesktop.NetworkManager.Settings.Connection", "GetSettings",
                           nullptr, "(a{sa{sv}})", true);
        if (!s) continue;
        GVariant* all = g_variant_get_child_value(s, 0);
        GVariant* con = g_variant_lookup_value(all, "connection", G_VARIANT_TYPE("a{sv}"));
        std::string type = vStr(con, "type");
        if (type == "vpn" || type == "wireguard") {
            Vpn v;
            v.path = p;
            v.name = vStr(con, "id");
            v.uuid = vStr(con, "uuid");
            if (type == "wireguard") {
                v.kind = "WireGuard";
                if (GVariant* wg = g_variant_lookup_value(all, "wireguard", G_VARIANT_TYPE("a{sv}"))) {
                    if (GVariant* peers = g_variant_lookup_value(wg, "peers", G_VARIANT_TYPE("aa{sv}"))) {
                        if (g_variant_n_children(peers) > 0) {
                            GVariant* p0 = g_variant_get_child_value(peers, 0);
                            v.server = vStr(p0, "endpoint");
                            g_variant_unref(p0);
                        }
                        g_variant_unref(peers);
                    }
                    g_variant_unref(wg);
                }
            } else if (GVariant* vpn = g_variant_lookup_value(all, "vpn", G_VARIANT_TYPE("a{sv}"))) {
                std::string svc = vStr(vpn, "service-type");
                v.kind = vpnLabel(svc.substr(svc.rfind('.') + 1));
                auto data = strDict(vpn, "data");
                for (const char* k : {"remote", "gateway", "host"})
                    if (v.server.empty() && data.count(k)) v.server = data[k];
                v.user = vStr(vpn, "user-name");
                if (v.user.empty()) v.user = data.count("username") ? data["username"] : data.count("user") ? data["user"] : "";
                std::string ct = data.count("connection-type") ? data["connection-type"] : "";
                bool usesPassword = ct == "password" || ct == "password-tls" || svc.find("pptp") != std::string::npos ||
                                    svc.find("l2tp") != std::string::npos || svc.find("sstp") != std::string::npos ||
                                    svc.find("fortisslvpn") != std::string::npos;
                // saved by NetworkManager (flags 0): nothing to ask; else (a keyring's, or "ask every time") there is
                // no secret agent in Velocity OS to ask, so Settings asks first
                std::string flags = data.count("password-flags") ? data["password-flags"] : "1";
                v.needsPassword = usesPassword && flags != "0";
                g_variant_unref(vpn);
            }
            out.push_back(v);
        }
        if (con) g_variant_unref(con);
        g_variant_unref(all);
        g_variant_unref(s);
    }
    if (r) g_variant_unref(r);
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.name < b.name; });
    gVpns = out;
}

// which VPNs are up: from the active connections (refreshStatus, every few seconds in the shell)
static void vpnActiveState(GVariant* acs) {
    if (fakeVpn()) return;
    for (auto& v : gVpns) v.active = v.connecting = false;
    for (auto& ac : paths(acs)) {
        GVariant* a = props(sysbus(), NM, ac.c_str(), "org.freedesktop.NetworkManager.Connection.Active");
        if (!a) continue;
        std::string type = vStr(a, "Type"), conn = vStr(a, "Connection");
        int st = (int)vNum(a, "State");
        g_variant_unref(a);
        if (type != "vpn" && type != "wireguard") continue;
        for (auto& v : gVpns)
            if (v.path == conn) {
                v.active = st == 2;
                v.connecting = st == 1;
            }
    }
}

static std::string activeFor(const std::string& path) {
    std::string out;
    GVariant* nm = props(sysbus(), NM, NMP, NM);
    if (!nm) return out;
    GVariant* acs = g_variant_lookup_value(nm, "ActiveConnections", G_VARIANT_TYPE("ao"));
    g_variant_unref(nm);
    for (auto& ac : paths(acs)) {
        GVariant* a = props(sysbus(), NM, ac.c_str(), "org.freedesktop.NetworkManager.Connection.Active");
        if (!a) continue;
        if (vStr(a, "Connection") == path) out = ac;
        g_variant_unref(a);
    }
    if (acs) g_variant_unref(acs);
    return out;
}

void vpnConnect(const std::string& path, Done done) {
    if (fakeVpn()) {
        for (auto& v : gVpns)
            if (v.path == path) {
                if (v.needsPassword && v.user.empty()) { if (done) done(false, "No valid secrets"); return; }
                v.active = true;
            }
        if (done) done(true, "");
        return;
    }
    for (auto& v : gVpns)
        if (v.path == path) v.connecting = true;
    callAsync(sysbus(), NM, NMP, NM, "ActivateConnection", g_variant_new("(ooo)", path.c_str(), "/", "/"),
              [done](bool ok, const std::string& e, GVariant*) {
                  if (done) done(ok, e);
              });
}

void vpnDisconnect(const std::string& path, Done done) {
    if (fakeVpn()) {
        for (auto& v : gVpns)
            if (v.path == path) v.active = v.connecting = false;
        if (done) done(true, "");
        return;
    }
    std::string ac = activeFor(path);
    if (ac.empty()) { if (done) done(true, ""); return; }
    callAsync(sysbus(), NM, NMP, NM, "DeactivateConnection", g_variant_new("(o)", ac.c_str()),
              [done](bool ok, const std::string& e, GVariant*) {
                  if (done) done(ok, e);
              });
}

void vpnDelete(const std::string& path, Done done) {
    if (fakeVpn()) {
        gVpns.erase(std::remove_if(gVpns.begin(), gVpns.end(), [&](auto& v) { return v.path == path; }), gVpns.end());
        if (done) done(true, "");
        return;
    }
    callAsync(sysbus(), NM, path.c_str(), "org.freedesktop.NetworkManager.Settings.Connection", "Delete", nullptr,
              [done](bool ok, const std::string& e, GVariant*) {
                  refreshVpns();
                  if (done) done(ok, e);
              });
}

// ---- WireGuard: the connection NetworkManager keeps (not autoconnecting: the VPN switch starts it)
static std::string trim(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    size_t a = 0;
    while (a < s.size() && isspace((unsigned char)s[a])) a++;
    return s.substr(a);
}
static std::vector<std::string> splitList(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s + ",") {
        if (c == ',' || c == ' ') {
            if (!trim(cur).empty()) out.push_back(trim(cur));
            cur.clear();
        } else cur += c;
    }
    return out;
}

static bool parseWireGuard(const std::string& text, WireGuardConf& c) {
    std::istringstream in(text);
    std::string line, section;
    bool peerSeen = false, any = false;
    while (std::getline(in, line)) {
        line = trim(line.substr(0, line.find('#')));
        if (line.empty()) continue;
        if (line[0] == '[') {
            section = line;
            if (section == "[Peer]") {
                if (peerSeen) break;   // the first peer: a client's server
                peerSeen = true;
            }
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        auto add = [&](std::string& dst) { dst = dst.empty() ? v : dst + ", " + v; };
        if (section == "[Interface]") {
            any = true;
            if (k == "PrivateKey") c.privateKey = v;
            else if (k == "Address") add(c.address);
            else if (k == "DNS") add(c.dns);
        } else if (section == "[Peer]") {
            if (k == "PublicKey") c.publicKey = v;
            else if (k == "Endpoint") c.endpoint = v;
            else if (k == "AllowedIPs") add(c.allowedIps);
            else if (k == "PresharedKey") c.presharedKey = v;
        }
    }
    return any && !c.privateKey.empty() && !c.publicKey.empty();
}

void vpnAddWireGuard(const WireGuardConf& c, Done done) {
    if (c.privateKey.empty() || c.publicKey.empty() || c.endpoint.empty()) {
        if (done) done(false, tr("The private key, the server's public key and its address are needed."));
        return;
    }
    if (fakeVpn()) {
        gVpns.push_back({"/fake/" + std::to_string(gVpns.size() + 10), "33333333-3333-3333-3333-33333333333" + std::to_string(gVpns.size() % 10),
                         c.name, "WireGuard", c.endpoint, "", false, false, false});
        if (done) done(true, gVpns.back().uuid);
        return;
    }
    // its interface: wg-<name>, as Linux allows (15 bytes)
    std::string ifn = "wg-";
    for (char ch : c.name)
        if (isalnum((unsigned char)ch) && ifn.size() < 15) ifn += (char)tolower((unsigned char)ch);
    if (ifn.size() == 3) ifn += "vpn";
    GVariantBuilder all, con, wg, peers, peer, v4, v6, a4, a6, d4, d6;
    g_variant_builder_init(&all, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_init(&con, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&con, "{sv}", "id", g_variant_new_string(c.name.empty() ? ifn.c_str() : c.name.c_str()));
    g_variant_builder_add(&con, "{sv}", "type", g_variant_new_string("wireguard"));
    g_variant_builder_add(&con, "{sv}", "interface-name", g_variant_new_string(ifn.c_str()));
    g_variant_builder_add(&con, "{sv}", "autoconnect", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&all, "{s@a{sv}}", "connection", g_variant_builder_end(&con));

    g_variant_builder_init(&peer, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&peer, "{sv}", "public-key", g_variant_new_string(c.publicKey.c_str()));
    g_variant_builder_add(&peer, "{sv}", "endpoint", g_variant_new_string(c.endpoint.c_str()));
    GVariantBuilder ips;
    g_variant_builder_init(&ips, G_VARIANT_TYPE("as"));
    auto allowed = splitList(c.allowedIps.empty() ? "0.0.0.0/0, ::/0" : c.allowedIps);
    for (auto& ip : allowed) g_variant_builder_add(&ips, "s", ip.c_str());
    g_variant_builder_add(&peer, "{sv}", "allowed-ips", g_variant_builder_end(&ips));
    if (!c.presharedKey.empty()) {
        g_variant_builder_add(&peer, "{sv}", "preshared-key", g_variant_new_string(c.presharedKey.c_str()));
        g_variant_builder_add(&peer, "{sv}", "preshared-key-flags", g_variant_new_uint32(0));
    }
    g_variant_builder_add(&peer, "{sv}", "persistent-keepalive", g_variant_new_uint32(25));
    g_variant_builder_init(&peers, G_VARIANT_TYPE("aa{sv}"));
    g_variant_builder_add_value(&peers, g_variant_builder_end(&peer));
    g_variant_builder_init(&wg, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&wg, "{sv}", "private-key", g_variant_new_string(c.privateKey.c_str()));
    g_variant_builder_add(&wg, "{sv}", "private-key-flags", g_variant_new_uint32(0));
    g_variant_builder_add(&wg, "{sv}", "peers", g_variant_builder_end(&peers));
    g_variant_builder_add(&all, "{s@a{sv}}", "wireguard", g_variant_builder_end(&wg));

    // addresses and DNS, IPv4 and IPv6
    g_variant_builder_init(&a4, G_VARIANT_TYPE("aa{sv}"));
    g_variant_builder_init(&a6, G_VARIANT_TYPE("aa{sv}"));
    bool any4 = false, any6 = false;
    for (auto& a : splitList(c.address)) {
        size_t sl = a.find('/');
        std::string ip = a.substr(0, sl);
        bool six = ip.find(':') != std::string::npos;
        uint32_t prefix = sl == std::string::npos ? (six ? 128 : 32) : (uint32_t)atoi(a.c_str() + sl + 1);
        GVariantBuilder ad;
        g_variant_builder_init(&ad, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&ad, "{sv}", "address", g_variant_new_string(ip.c_str()));
        g_variant_builder_add(&ad, "{sv}", "prefix", g_variant_new_uint32(prefix));
        g_variant_builder_add_value(six ? &a6 : &a4, g_variant_builder_end(&ad));
        (six ? any6 : any4) = true;
    }
    g_variant_builder_init(&d4, G_VARIANT_TYPE("au"));
    g_variant_builder_init(&d6, G_VARIANT_TYPE("aay"));
    bool dns4 = false, dns6 = false;
    for (auto& d : splitList(c.dns)) {
        unsigned char buf[16];
        if (inet_pton(AF_INET, d.c_str(), buf) == 1) {
            uint32_t v;
            memcpy(&v, buf, 4);
            g_variant_builder_add(&d4, "u", v);
            dns4 = true;
        } else if (inet_pton(AF_INET6, d.c_str(), buf) == 1) {
            g_variant_builder_add_value(&d6, g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, buf, 16, 1));
            dns6 = true;
        }
    }
    g_variant_builder_init(&v4, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&v4, "{sv}", "method", g_variant_new_string(any4 ? "manual" : "disabled"));
    g_variant_builder_add(&v4, "{sv}", "address-data", g_variant_builder_end(&a4));
    g_variant_builder_add(&v4, "{sv}", "dns", g_variant_builder_end(&d4));
    if (dns4) g_variant_builder_add(&v4, "{sv}", "dns-priority", g_variant_new_int32(-50));   // its DNS wins while it is up
    g_variant_builder_add(&all, "{s@a{sv}}", "ipv4", g_variant_builder_end(&v4));
    g_variant_builder_init(&v6, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&v6, "{sv}", "method", g_variant_new_string(any6 ? "manual" : "disabled"));
    g_variant_builder_add(&v6, "{sv}", "address-data", g_variant_builder_end(&a6));
    g_variant_builder_add(&v6, "{sv}", "dns", g_variant_builder_end(&d6));
    if (dns6) g_variant_builder_add(&v6, "{sv}", "dns-priority", g_variant_new_int32(-50));
    g_variant_builder_add(&all, "{s@a{sv}}", "ipv6", g_variant_builder_end(&v6));

    callAsync(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings", "org.freedesktop.NetworkManager.Settings", "AddConnection",
              g_variant_new("(@a{sa{sv}})", g_variant_builder_end(&all)), [done](bool ok, const std::string& e, GVariant*) {
                  refreshVpns();
                  if (done) done(ok, e);
              });
}

void vpnAdd(const VpnSettings& c, Done done) {
    if (c.server.empty()) { if (done) done(false, tr("Enter the server's address.")); return; }
    if (fakeVpn()) {
        gVpns.push_back({"/fake/" + std::to_string(gVpns.size() + 30), "55555555-5555-5555-5555-55555555555" + std::to_string(gVpns.size() % 10),
                         c.name.empty() ? c.server : c.name, vpnLabel(c.plugin), c.server, c.user, false, false, true});
        if (done) done(true, gVpns.back().uuid);
        return;
    }
    std::string service;
    for (auto& p : vpnPlugins())
        if (p.name == c.plugin) service = p.service;
    if (service.empty()) { if (done) done(false, tr("No VPN plugin is installed for this file.")); return; }
    std::map<std::string, std::string> data, secrets;
    if (c.plugin == "openconnect") {
        data = {{"gateway", c.server}, {"protocol", "anyconnect"}};
    } else {
        data = {{"gateway", c.server}, {"user", c.user}, {"password-flags", c.password.empty() ? "2" : "0"}};
        if (!c.password.empty()) secrets["password"] = c.password;
        if (c.plugin == "l2tp" && !c.sharedSecret.empty()) {
            data["ipsec-enabled"] = "yes";
            data["ipsec-psk-flags"] = "0";
            secrets["ipsec-psk"] = c.sharedSecret;
        }
        if (c.plugin == "pptp") data["require-mppe"] = "yes";
    }
    GVariantBuilder all, con, vpn, db, sb, v4;
    g_variant_builder_init(&all, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_init(&con, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&con, "{sv}", "id", g_variant_new_string(c.name.empty() ? c.server.c_str() : c.name.c_str()));
    g_variant_builder_add(&con, "{sv}", "type", g_variant_new_string("vpn"));
    g_variant_builder_add(&con, "{sv}", "autoconnect", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&all, "{s@a{sv}}", "connection", g_variant_builder_end(&con));
    g_variant_builder_init(&vpn, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&vpn, "{sv}", "service-type", g_variant_new_string(service.c_str()));
    if (!c.user.empty()) g_variant_builder_add(&vpn, "{sv}", "user-name", g_variant_new_string(c.user.c_str()));
    g_variant_builder_init(&db, G_VARIANT_TYPE("a{ss}"));
    for (auto& [k, v] : data) g_variant_builder_add(&db, "{ss}", k.c_str(), v.c_str());
    g_variant_builder_add(&vpn, "{sv}", "data", g_variant_builder_end(&db));
    g_variant_builder_init(&sb, G_VARIANT_TYPE("a{ss}"));
    for (auto& [k, v] : secrets) g_variant_builder_add(&sb, "{ss}", k.c_str(), v.c_str());
    g_variant_builder_add(&vpn, "{sv}", "secrets", g_variant_builder_end(&sb));
    g_variant_builder_add(&all, "{s@a{sv}}", "vpn", g_variant_builder_end(&vpn));
    g_variant_builder_init(&v4, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&v4, "{sv}", "method", g_variant_new_string("auto"));
    g_variant_builder_add(&all, "{s@a{sv}}", "ipv4", g_variant_builder_end(&v4));
    callAsync(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings", "org.freedesktop.NetworkManager.Settings", "AddConnection",
              g_variant_new("(@a{sa{sv}})", g_variant_builder_end(&all)), [done](bool ok, const std::string& e, GVariant*) {
                  refreshVpns();
                  if (done) done(ok, e);
              });
}

// WireGuard keys are X25519: `wg` if it is there, else openssl (DER: a fixed prefix, then the 32 raw bytes)
static std::string keyFile() {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    return std::string(rt && *rt ? rt : "/tmp") + "/velocity-wgkey-" + std::to_string(getpid());
}
static std::string last32Base64(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::string der((std::istreambuf_iterator<char>(f)), {});
    unlink(path.c_str());
    if (der.size() < 32) return "";
    gchar* b = g_base64_encode((const guchar*)der.data() + der.size() - 32, 32);
    std::string out = b;
    g_free(b);
    return out;
}
static bool haveWg() { return system("command -v wg >/dev/null 2>&1") == 0; }
static bool haveOpenssl() { return system("command -v openssl >/dev/null 2>&1") == 0; }

std::string wireguardGenerateKey() {
    if (haveWg()) {
        std::string k = sysinfo::runCommand("/", "wg genkey 2>/dev/null");
        while (!k.empty() && isspace((unsigned char)k.back())) k.pop_back();
        return k;
    }
    if (!haveOpenssl()) return "";
    std::string f = keyFile();
    std::string cmd = "umask 077; openssl genpkey -algorithm X25519 -outform DER -out '" + f + "' 2>/dev/null";
    if (system(cmd.c_str()) != 0) { unlink(f.c_str()); return ""; }
    return last32Base64(f);
}

static std::string wireguardPublicKeyOf(const std::string& privateKey);
std::string wireguardPublicKey(const std::string& privateKey) {
    // a page shows it on every redraw: one run of wg / openssl per key
    static std::string lastKey, lastPub;
    if (privateKey != lastKey) {
        lastKey = privateKey;
        lastPub = wireguardPublicKeyOf(privateKey);
    }
    return lastPub;
}
static std::string wireguardPublicKeyOf(const std::string& privateKey) {
    gsize n = 0;
    guchar* raw = g_base64_decode(privateKey.c_str(), &n);
    std::string key(raw ? (const char*)raw : "", raw ? n : 0);
    g_free(raw);
    if (key.size() != 32) return "";
    if (haveWg()) {
        for (char c : privateKey)
            if (!isalnum((unsigned char)c) && c != '+' && c != '/' && c != '=') return "";   // it goes to a shell
        std::string k = sysinfo::runCommand("/", "printf '%s' '" + privateKey + "' | wg pubkey 2>/dev/null");
        while (!k.empty() && isspace((unsigned char)k.back())) k.pop_back();
        return k;
    }
    if (!haveOpenssl()) return "";
    std::string in = keyFile() + ".der", out = keyFile() + ".pub";
    {
        int fd = open(in.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return "";
        static const unsigned char prefix[] = {0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06, 0x03, 0x2b,
                                               0x65, 0x6e, 0x04, 0x22, 0x04, 0x20};
        bool ok = write(fd, prefix, sizeof prefix) == (ssize_t)sizeof prefix && write(fd, key.data(), 32) == 32;
        close(fd);
        if (!ok) { unlink(in.c_str()); return ""; }
    }
    std::string cmd = "openssl pkey -inform DER -in '" + in + "' -pubout -outform DER -out '" + out + "' 2>/dev/null";
    int rc = system(cmd.c_str());
    unlink(in.c_str());
    if (rc != 0) { unlink(out.c_str()); return ""; }
    return last32Base64(out);
}

// a program's output, without blocking the window
static void runAsync(std::vector<std::string> argv, std::function<void(bool ok, const std::string& out)> done) {
    std::vector<const char*> a;
    for (auto& s : argv) a.push_back(s.c_str());
    a.push_back(nullptr);
    GError* err = nullptr;
    GSubprocess* p = g_subprocess_newv(a.data(), (GSubprocessFlags)(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE), &err);
    if (!p) {
        std::string m = err ? err->message : "failed";
        if (err) g_error_free(err);
        if (done) done(false, m);
        return;
    }
    auto* cb = new std::function<void(bool, const std::string&)>(std::move(done));
    g_subprocess_communicate_utf8_async(p, nullptr, nullptr, [](GObject* o, GAsyncResult* r, gpointer d) {
        auto* cb = static_cast<std::function<void(bool, const std::string&)>*>(d);
        char* out = nullptr;
        bool ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(o), r, &out, nullptr, nullptr);
        ok = ok && g_subprocess_get_if_exited(G_SUBPROCESS(o)) && g_subprocess_get_exit_status(G_SUBPROCESS(o)) == 0;
        std::string s = out ? out : "";
        g_free(out);
        g_object_unref(o);
        if (*cb) (*cb)(ok, s);
        delete cb;
    }, cb);
}

void vpnImport(const std::string& file, Done done) {
    std::ifstream f(file);
    std::stringstream ss;
    ss << f.rdbuf();
    std::string text = ss.str();
    if (text.empty()) { if (done) done(false, tr("The file can't be read.")); return; }
    std::string stem = fs::path(file).stem().string();
    // WireGuard: read here (nmcli would name the interface after the file and connect it at once)
    if (text.find("[Interface]") != std::string::npos) {
        WireGuardConf c;
        if (!parseWireGuard(text, c)) { if (done) done(false, tr("This WireGuard file has no private key or no peer.")); return; }
        c.name = stem;
        vpnAddWireGuard(c, done);
        return;
    }
    if (fakeVpn()) {
        gVpns.push_back({"/fake/" + std::to_string(gVpns.size() + 20), "44444444-4444-4444-4444-444444444444", stem, "OpenVPN", "", "", false, false, true});
        if (done) done(true, gVpns.back().uuid);
        return;
    }
    // the plugins that read files: the likely one first (OpenVPN for .ovpn, vpnc for .pcf)
    std::vector<std::string> types;
    std::string ext = fs::path(file).extension().string();
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    if (ext == ".ovpn" || text.find("\nremote ") != std::string::npos || text.rfind("remote ", 0) == 0) types.push_back("openvpn");
    if (ext == ".pcf") types.push_back("vpnc");
    for (auto& p : vpnPlugins())
        if (std::find(types.begin(), types.end(), p.name) == types.end()) types.push_back(p.name);
    if (types.empty()) { if (done) done(false, tr("No VPN plugin is installed for this file.")); return; }
    auto tryNext = std::make_shared<std::function<void(size_t, std::string)>>();
    std::weak_ptr<std::function<void(size_t, std::string)>> weak = tryNext;
    *tryNext = [types, file, done, weak](size_t i, std::string lastErr) {
        if (i >= types.size()) { if (done) done(false, lastErr); return; }
        auto self = weak.lock();
        runAsync({"nmcli", "connection", "import", "type", types[i], "file", file}, [types, i, done, self](bool ok, const std::string& out) {
            if (ok) {
                // "Connection 'x' (uuid) successfully added."
                std::string uuid;
                size_t a = out.rfind('('), b = out.rfind(')');
                if (a != std::string::npos && b != std::string::npos && b > a) uuid = out.substr(a + 1, b - a - 1);
                refreshVpns();
                if (done) done(true, uuid);
                return;
            }
            if (self) (*self)(i + 1, trim(out));
        });
    };
    // keep the chain alive while it runs
    static std::vector<std::shared_ptr<std::function<void(size_t, std::string)>>> running;
    running.push_back(tryNext);
    (*tryNext)(0, "");
}

void vpnSetPassword(const std::string& uuid, const std::string& user, const std::string& password, Done done) {
    if (fakeVpn()) {
        for (auto& v : gVpns)
            if (v.uuid == uuid) {
                v.user = user.empty() ? "user" : user;
                v.needsPassword = false;
            }
        if (done) done(true, "");
        return;
    }
    GVariant* pr = call(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings", "org.freedesktop.NetworkManager.Settings",
                        "GetConnectionByUuid", g_variant_new("(s)", uuid.c_str()), "(o)");
    if (!pr) { if (done) done(false, tr("The VPN connection wasn't found.")); return; }
    const char* path = nullptr;
    g_variant_get(pr, "(&o)", &path);
    std::string cpath = path;
    g_variant_unref(pr);
    GVariant* s = call(sysbus(), NM, cpath.c_str(), "org.freedesktop.NetworkManager.Settings.Connection", "GetSettings", nullptr,
                       "(a{sa{sv}})");
    if (!s) { if (done) done(false, tr("The VPN connection wasn't found.")); return; }
    GVariant* all = g_variant_get_child_value(s, 0);
    g_variant_unref(s);
    GVariantBuilder out;
    g_variant_builder_init(&out, G_VARIANT_TYPE("a{sa{sv}}"));
    GVariantIter it;
    g_variant_iter_init(&it, all);
    const char* group;
    GVariant* gv;
    while (g_variant_iter_next(&it, "{&s@a{sv}}", &group, &gv)) {
        if (strcmp(group, "vpn") != 0) {
            g_variant_builder_add(&out, "{s@a{sv}}", group, gv);
            g_variant_unref(gv);
            continue;
        }
        GVariantBuilder vb;
        g_variant_builder_init(&vb, G_VARIANT_TYPE("a{sv}"));
        GVariantIter vi;
        g_variant_iter_init(&vi, gv);
        const char* k;
        GVariant* v;
        while (g_variant_iter_next(&vi, "{&sv}", &k, &v)) {
            if (strcmp(k, "data") && strcmp(k, "secrets") && strcmp(k, "user-name")) g_variant_builder_add(&vb, "{sv}", k, v);
            g_variant_unref(v);
        }
        auto data = strDict(gv, "data");
        data["password-flags"] = "0";   // kept by NetworkManager: connecting asks nothing
        if (!user.empty()) {
            if (data.count("user")) data["user"] = user;
            else data["username"] = user;
        }
        GVariantBuilder db, sb;
        g_variant_builder_init(&db, G_VARIANT_TYPE("a{ss}"));
        for (auto& [a, b] : data) g_variant_builder_add(&db, "{ss}", a.c_str(), b.c_str());
        g_variant_builder_add(&vb, "{sv}", "data", g_variant_builder_end(&db));
        g_variant_builder_init(&sb, G_VARIANT_TYPE("a{ss}"));
        g_variant_builder_add(&sb, "{ss}", "password", password.c_str());
        g_variant_builder_add(&vb, "{sv}", "secrets", g_variant_builder_end(&sb));
        if (!user.empty()) g_variant_builder_add(&vb, "{sv}", "user-name", g_variant_new_string(user.c_str()));
        g_variant_builder_add(&out, "{s@a{sv}}", group, g_variant_builder_end(&vb));
        g_variant_unref(gv);
    }
    g_variant_unref(all);
    callAsync(sysbus(), NM, cpath.c_str(), "org.freedesktop.NetworkManager.Settings.Connection", "Update",
              g_variant_new("(@a{sa{sv}})", g_variant_builder_end(&out)), [done](bool ok, const std::string& e, GVariant*) {
                  refreshVpns();
                  if (done) done(ok, e);
              });
}

void setNetworkingEnabled(bool on) {
    GVariant* r = call(sysbus(), NM, NMP, NM, "Enable", g_variant_new("(b)", on));
    if (r) g_variant_unref(r);
    refreshNetwork();
}

// ================================================================ BlueZ
static bool nameHasOwner(GDBusConnection* c, const char* name);

void refreshBluetooth() {
    if (fakeNet()) return fakeFill();
    gBt = Bluetooth{};
    gBtAdapter.clear();
    // No bluetoothd running: no Bluetooth. Asked anyway, the bus tries to start it, and on a machine
    // without an adapter that start hangs until the call times out - 1.5 s on the caller's thread, which
    // froze the shell at every status refresh (every 3 s).
    if (!nameHasOwner(sysbus(), "org.bluez")) return;
    GVariant* r = call(sysbus(), "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", nullptr,
                       "(a{oa{sa{sv}}})", true);
    if (!r) return;
    GVariant* objs = g_variant_get_child_value(r, 0);
    GVariantIter it;
    g_variant_iter_init(&it, objs);
    const char* path;
    GVariant* ifaces;
    while (g_variant_iter_next(&it, "{&o@a{sa{sv}}}", &path, &ifaces)) {
        if (GVariant* a = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE("a{sv}"))) {
            if (gBtAdapter.empty()) {
                gBtAdapter = path;
                gBt.present = true;
                gBt.powered = vBool(a, "Powered");
                gBt.discovering = vBool(a, "Discovering");
                gBt.alias = vStr(a, "Alias");
            }
            g_variant_unref(a);
        }
        if (GVariant* d = g_variant_lookup_value(ifaces, "org.bluez.Device1", G_VARIANT_TYPE("a{sv}"))) {
            BtDev b;
            b.path = path;
            b.name = vStr(d, "Alias");
            if (b.name.empty()) b.name = vStr(d, "Name");
            b.icon = vStr(d, "Icon");
            b.address = vStr(d, "Address");
            b.paired = vBool(d, "Paired");
            b.connected = vBool(d, "Connected");
            bool named = g_variant_lookup_value(d, "Name", nullptr) != nullptr;
            g_variant_unref(d);
            if (GVariant* bat = g_variant_lookup_value(ifaces, "org.bluez.Battery1", G_VARIANT_TYPE("a{sv}"))) {
                b.battery = (int)vNum(bat, "Percentage", -1);
                g_variant_unref(bat);
            }
            // nearby devices without a name are noise (beacons)
            if (b.paired || named) gBt.devices.push_back(b);
        }
        g_variant_unref(ifaces);
    }
    g_variant_unref(objs);
    g_variant_unref(r);
    std::stable_sort(gBt.devices.begin(), gBt.devices.end(), [](const BtDev& a, const BtDev& b) {
        if (a.paired != b.paired) return a.paired;
        if (a.connected != b.connected) return a.connected;
        return a.name < b.name;
    });
}

void setBluetoothPowered(bool on) {
    if (fakeNet()) {
        fake().btOn = on;
        return fakeFill();
    }
    if (gBtAdapter.empty()) return;
    setProp(sysbus(), "org.bluez", gBtAdapter.c_str(), "org.bluez.Adapter1", "Powered", g_variant_new_boolean(on));
    refreshBluetooth();
}

void setBluetoothDiscovering(bool on) {
    if (gBtAdapter.empty() || on == gBt.discovering) return;
    GVariant* r = call(sysbus(), "org.bluez", gBtAdapter.c_str(), "org.bluez.Adapter1", on ? "StartDiscovery" : "StopDiscovery",
                       nullptr, nullptr, true);
    if (r) g_variant_unref(r);
    gBt.discovering = on;
}

static void markBusy(const std::string& path, bool b) {
    for (auto& d : gBt.devices)
        if (d.path == path) d.busy = b;
}

void btConnect(const std::string& path, bool connect, Done done) {
    if (fakeNet()) {
        after(2000, [path, connect, done] {
            for (auto& d : fake().devs)
                if (d.path == path) d.connected = connect;
            fakeFill();
            if (done) done(true, "");
        });
        return;
    }
    markBusy(path, true);
    callAsync(sysbus(), "org.bluez", path.c_str(), "org.bluez.Device1", connect ? "Connect" : "Disconnect", nullptr,
              [done](bool ok, const std::string& e, GVariant*) {
                  refreshBluetooth();
                  if (done) done(ok, e);
              });
}

void btPair(const std::string& path, Done done) {
    markBusy(path, true);
    // the desktop's Bluetooth agent (gnome-shell's) answers PIN prompts
    callAsync(sysbus(), "org.bluez", path.c_str(), "org.bluez.Device1", "Pair", nullptr,
              [path, done](bool ok, const std::string& e, GVariant*) {
                  if (ok) {
                      setProp(sysbus(), "org.bluez", path.c_str(), "org.bluez.Device1", "Trusted", g_variant_new_boolean(true));
                      btConnect(path, true, done);
                      return;
                  }
                  refreshBluetooth();
                  if (done) done(ok, e);
              });
}

void btRemove(const std::string& path) {
    if (gBtAdapter.empty()) return;
    GVariant* r = call(sysbus(), "org.bluez", gBtAdapter.c_str(), "org.bluez.Adapter1", "RemoveDevice",
                       g_variant_new("(o)", path.c_str()));
    if (r) g_variant_unref(r);
    refreshBluetooth();
}

// =============================================== UPower / power profiles
void refreshPower() {
    gPower = Power{};
    // headless tests: VELOCITY_FAKE_BATTERY=FILE holding "PERCENT STATE [MINUTES]" (STATE: discharging | charging | full),
    // read at every refresh so a test can change it as it runs
    if (const char* fake = getenv("VELOCITY_FAKE_BATTERY"); fake && *fake) {
        if (FILE* f = fopen(fake, "r")) {
            float pct = 0;
            char st[32] = {};
            int mins = 0;
            if (fscanf(f, "%f %31s %d", &pct, st, &mins) >= 2) {
                gPower.hasBattery = true;
                gPower.percent = pct;
                gPower.charging = !strcmp(st, "charging");
                gPower.full = !strcmp(st, "full");
                gPower.onAC = strcmp(st, "discharging") != 0;
                gPower.secondsLeft = (int64_t)mins * 60;
            }
            fclose(f);
        }
        return;
    }
    const char* UP = "org.freedesktop.UPower";
    if (GVariant* u = props(sysbus(), UP, "/org/freedesktop/UPower", UP)) {
        gPower.onAC = !vBool(u, "OnBattery");
        g_variant_unref(u);
    }
    if (GVariant* d = props(sysbus(), UP, "/org/freedesktop/UPower/devices/DisplayDevice", "org.freedesktop.UPower.Device")) {
        gPower.hasBattery = vBool(d, "IsPresent") && (int)vNum(d, "Type") == 2;
        gPower.percent = (float)vNum(d, "Percentage");
        int st = (int)vNum(d, "State");
        gPower.charging = st == 1 || st == 5;
        gPower.full = st == 4;
        gPower.secondsLeft = (int64_t)(st == 1 ? vNum(d, "TimeToFull") : vNum(d, "TimeToEmpty"));
        g_variant_unref(d);
    }
    GVariant* devs = call(sysbus(), UP, "/org/freedesktop/UPower", UP, "EnumerateDevices", nullptr, "(ao)", true);
    for (auto& p : paths(devs)) {
        GVariant* d = props(sysbus(), UP, p.c_str(), "org.freedesktop.UPower.Device");
        if (!d) continue;
        if ((int)vNum(d, "Type") == 2 && vBool(d, "PowerSupply")) {
            gPower.health = (float)vNum(d, "Capacity", -1);
            gPower.cycles = (int)vNum(d, "ChargeCycles", -1);
        }
        g_variant_unref(d);
    }
    if (devs) g_variant_unref(devs);
    // power-profiles-daemon (new and old bus names)
    for (auto [n, p] : {std::pair{"org.freedesktop.UPower.PowerProfiles", "/org/freedesktop/UPower/PowerProfiles"},
                        std::pair{"net.hadess.PowerProfiles", "/net/hadess/PowerProfiles"}}) {
        GVariant* d = props(sysbus(), n, p, n);
        if (!d) continue;
        gPower.profile = vStr(d, "ActiveProfile");
        if (GVariant* ps = g_variant_lookup_value(d, "Profiles", G_VARIANT_TYPE("aa{sv}"))) {
            for (gsize i = 0; i < g_variant_n_children(ps); i++) {
                GVariant* e = g_variant_get_child_value(ps, i);
                gPower.profiles.push_back(vStr(e, "Profile"));
                g_variant_unref(e);
            }
            g_variant_unref(ps);
        }
        g_variant_unref(d);
        break;
    }
}

// the laptop battery's object path (the history lives there, not on the DisplayDevice)
static std::string batteryPath() {
    std::string out;
    const char* UP = "org.freedesktop.UPower";
    GVariant* devs = call(sysbus(), UP, "/org/freedesktop/UPower", UP, "EnumerateDevices", nullptr, "(ao)", true);
    for (auto& p : paths(devs)) {
        GVariant* d = props(sysbus(), UP, p.c_str(), "org.freedesktop.UPower.Device");
        if (!d) continue;
        bool hit = (int)vNum(d, "Type") == 2 && vBool(d, "PowerSupply") && vBool(d, "HasHistory");
        g_variant_unref(d);
        if (hit) { out = p; break; }
    }
    if (devs) g_variant_unref(devs);
    return out;
}

// A made-up week for tests: plugged in at night (charging, then full) and at a desk some mornings, on
// battery by day at 4 to 12 W with the lid closed now and then, a top-up at lunch on most days and one
// in the evening. A 70 Wh battery, a sample every 5
// minutes. The last stretch on battery is bent so that it ends at the fake level.
static std::vector<PowerSample> fakeHistory(const std::string& kind, uint32_t seconds) {
    const int64_t step = 300, now = time(nullptr) / step * step, from = now - (int64_t)seconds;
    auto noise = [](int64_t t) {   // 0..1, the same for the same 15 minutes
        uint32_t x = (uint32_t)(t / 900) * 2654435761u;
        x ^= x >> 13; x *= 0x5bd1e995; x ^= x >> 15;
        return (x & 0xffff) / 65535.f;
    };
    auto plugged = [](int64_t t) {
        time_t tt = (time_t)t;
        std::tm lt{};
        localtime_r(&tt, &lt);
        float h = lt.tm_hour + lt.tm_min / 60.f;
        int day = (int)(t / 86400);
        return h >= 22.f || h < 7.f || (day % 2 == 0 && h >= 9.f && h < 11.f) || (day % 3 != 0 && h >= 12.5f && h < 13.25f) ||
               (h >= 17.75f && h < 18.75f);
    };
    auto asleep = [](int64_t t) {   // the lid closed: no samples, the level barely moves
        time_t tt = (time_t)t;
        std::tm lt{};
        localtime_r(&tt, &lt);
        float h = lt.tm_hour + lt.tm_min / 60.f;
        int day = (int)(t / 86400);
        return (h >= 19.5f && h < 21.5f) || (day % 2 && h >= 9.25f && h < 10.5f) || (day % 3 == 1 && h >= 15.f && h < 16.25f);
    };
    std::vector<PowerSample> charge, rate;
    float level = 80;
    for (int64_t t = from; t <= now; t += step) {
        bool ac = plugged(t);
        if (!ac && asleep(t)) {
            level = std::max(5.f, level - 0.4f * step / 3600.f);
            continue;
        }
        float w = ac ? (level >= 99.5f ? 0 : 22.f + 6.f * noise(t)) : 5.5f + 2.5f * std::sin((float)t / 2300.f) + 4.f * noise(t);
        int st = ac ? (level >= 99.5f ? 4 : 1) : 2;
        charge.push_back({t, std::round(level * 10) / 10, st});
        rate.push_back({t, w, st});
        level = std::clamp(level + (ac ? w * 0.92f : -w) * (step / 3600.f) / 70.f * 100.f, 5.f, 100.f);
    }
    if (!charge.empty() && charge.back().state == 2 && power().hasBattery) {
        size_t k = charge.size() - 1;
        while (k > 0 && charge[k - 1].state == 2) k--;
        float from0 = charge[k].value, end = charge.back().value, want = power().percent;
        for (size_t i = k; i < charge.size(); i++) {   // the same start, the fake level at the end
            float f = charge.size() - 1 > k ? (float)(i - k) / (charge.size() - 1 - k) : 1;
            float v = from0 + (charge[i].value - from0) * (from0 - want) / std::max(0.1f, from0 - end);
            charge[i].value = std::round(std::clamp(f >= 1 ? want : v, 1.f, 100.f) * 10) / 10;
        }
    }
    return kind == "rate" ? rate : charge;
}

std::vector<PowerSample> powerHistory(const std::string& kind, uint32_t seconds) {
    struct Cached { double at = -1e9; std::vector<PowerSample> v; };
    static std::map<std::string, Cached> cache;
    auto& c = cache[kind + ":" + std::to_string(seconds)];
    double t = g_get_monotonic_time() / 1e6;
    if (t - c.at < 60) return c.v;
    c.at = t;
    c.v.clear();
    if (const char* fake = getenv("VELOCITY_FAKE_BATTERY"); fake && *fake) return c.v = fakeHistory(kind, seconds);
    static const std::string path = batteryPath();
    if (path.empty()) return c.v;
    // the resolution caps the number of points UPower returns (it merges neighbours)
    uint32_t res = std::clamp<uint32_t>(seconds / 120, 200, 2000);
    GVariant* r = call(sysbus(), "org.freedesktop.UPower", path.c_str(), "org.freedesktop.UPower.Device", "GetHistory",
                       g_variant_new("(suu)", kind.c_str(), seconds, res), "(a(udu))", true, 3000);
    if (!r) return c.v;
    GVariant* arr = g_variant_get_child_value(r, 0);
    for (gsize i = 0; i < g_variant_n_children(arr); i++) {
        guint32 tm = 0, st = 0;
        gdouble v = 0;
        g_variant_get_child(arr, i, "(udu)", &tm, &v, &st);
        // state 0 (unknown) marks where upowerd started or lost the battery, often with a value of 0
        if (tm && st != 0) c.v.push_back({(int64_t)tm, (float)v, (int)st});
    }
    g_variant_unref(arr);
    g_variant_unref(r);
    std::sort(c.v.begin(), c.v.end(), [](const PowerSample& a, const PowerSample& b) { return a.time < b.time; });
    return c.v;
}

void setPowerProfile(const std::string& prof) {
    for (auto [n, p] : {std::pair{"org.freedesktop.UPower.PowerProfiles", "/org/freedesktop/UPower/PowerProfiles"},
                        std::pair{"net.hadess.PowerProfiles", "/net/hadess/PowerProfiles"}}) {
        GVariant* d = props(sysbus(), n, p, n);
        if (!d) continue;
        g_variant_unref(d);
        setProp(sysbus(), n, p, n, "ActiveProfile", g_variant_new_string(prof.c_str()));
        break;
    }
    refreshPower();
}

// ============================================================ backlight
static std::string backlightName() {
    static std::string name = [] {
        std::string best;
        long bestMax = 0;
        std::error_code ec;
        for (auto& e : fs::directory_iterator("/sys/class/backlight", ec)) {
            std::ifstream f(e.path() / "max_brightness");
            long m = 0;
            f >> m;
            // firmware/platform interfaces beat raw ones; else the finest
            std::string type;
            std::ifstream t(e.path() / "type");
            t >> type;
            long score = m + (type == "firmware" ? 1L << 40 : type == "platform" ? 1L << 39 : 0);
            if (score > bestMax) { bestMax = score; best = e.path().filename(); }
        }
        return best;
    }();
    return name;
}
static long readLong(const std::string& p) {
    std::ifstream f(p);
    long v = -1;
    f >> v;
    return v;
}
bool hasBacklight() { return !backlightName().empty(); }
float brightness() {
    std::string n = backlightName();
    if (n.empty()) return -1;
    long cur = readLong("/sys/class/backlight/" + n + "/brightness"), mx = readLong("/sys/class/backlight/" + n + "/max_brightness");
    return mx > 0 ? std::clamp((float)cur / mx, 0.f, 1.f) : -1;
}
void setBrightness(float v) {
    std::string n = backlightName();
    if (n.empty()) return;
    long mx = readLong("/sys/class/backlight/" + n + "/max_brightness");
    if (mx <= 0) return;
    // never fully dark from a slider
    uint32_t raw = (uint32_t)std::lround(std::clamp(v, 0.01f, 1.f) * mx);
    GVariant* r = call(sysbus(), "org.freedesktop.login1", "/org/freedesktop/login1/session/auto",
                       "org.freedesktop.login1.Session", "SetBrightness", g_variant_new("(ssu)", "backlight", n.c_str(), raw));
    if (r) g_variant_unref(r);
}

// ======================================================= Mutter displays
static const char* MDC = "org.gnome.Mutter.DisplayConfig";
static const char* MDCP = "/org/gnome/Mutter/DisplayConfig";
static uint32_t gDisplaySerial = 0, gLayoutMode = 1;
static bool gCanChangeLayout = false, gHaveMutter = false;

static double childDouble(GVariant* t, gsize i) {
    GVariant* v = g_variant_get_child_value(t, i);
    double d = g_variant_get_double(v);
    g_variant_unref(v);
    return d;
}
static int childInt(GVariant* t, gsize i) {
    GVariant* v = g_variant_get_child_value(t, i);
    int d = g_variant_get_int32(v);
    g_variant_unref(v);
    return d;
}

static void refreshSessionMonitors();

void refreshMonitors() {
    gMonitors.clear();
    gHaveMutter = false;
    GVariant* r = call(sesbus(), MDC, MDCP, MDC, "GetCurrentState", nullptr, nullptr, true);
    if (!r) { refreshSessionMonitors(); return; }
    gHaveMutter = true;
    GVariant* sv = g_variant_get_child_value(r, 0);
    gDisplaySerial = g_variant_get_uint32(sv);
    g_variant_unref(sv);
    GVariant* mons = g_variant_get_child_value(r, 1);
    GVariant* logical = g_variant_get_child_value(r, 2);
    GVariant* gprops = g_variant_get_child_value(r, 3);
    gLayoutMode = (uint32_t)vNum(gprops, "layout-mode", 1);
    gCanChangeLayout = vBool(gprops, "supports-changing-layout-mode");
    g_variant_unref(gprops);
    for (gsize i = 0; i < g_variant_n_children(mons); i++) {
        GVariant* m = g_variant_get_child_value(mons, i);
        Monitor mo;
        const char *con, *ven, *prod, *ser;
        GVariant* spec = g_variant_get_child_value(m, 0);
        g_variant_get(spec, "(&s&s&s&s)", &con, &ven, &prod, &ser);
        mo.connector = con;
        mo.vendor = ven;
        mo.product = prod;
        mo.serial = ser;
        g_variant_unref(spec);
        GVariant* modes = g_variant_get_child_value(m, 1);
        for (gsize k = 0; k < g_variant_n_children(modes); k++) {
            GVariant* md = g_variant_get_child_value(modes, k);
            DisplayMode dm;
            GVariant* idv = g_variant_get_child_value(md, 0);
            dm.id = g_variant_get_string(idv, nullptr);
            g_variant_unref(idv);
            dm.width = childInt(md, 1);
            dm.height = childInt(md, 2);
            dm.refresh = childDouble(md, 3);
            dm.preferredScale = childDouble(md, 4);
            GVariant* sc = g_variant_get_child_value(md, 5);
            gsize n = 0;
            const double* d = (const double*)g_variant_get_fixed_array(sc, &n, sizeof(double));
            dm.scales.assign(d, d + n);
            g_variant_unref(sc);
            GVariant* mp = g_variant_get_child_value(md, 6);
            dm.current = vBool(mp, "is-current");
            dm.preferred = vBool(mp, "is-preferred");
            dm.variable = vStr(mp, "refresh-rate-mode") == "variable";
            g_variant_unref(mp);
            g_variant_unref(md);
            if (dm.current) {
                mo.mode = dm.id;
                mo.width = dm.width;
                mo.height = dm.height;
                mo.refresh = dm.refresh;
                mo.active = true;
            }
            mo.modes.push_back(dm);
        }
        g_variant_unref(modes);
        GVariant* mprops = g_variant_get_child_value(m, 2);
        mo.builtin = vBool(mprops, "is-builtin");
        std::string dn = vStr(mprops, "display-name");
        if (!dn.empty()) mo.product = dn;
        g_variant_unref(mprops);
        g_variant_unref(m);
        gMonitors.push_back(mo);
    }
    for (gsize i = 0; i < g_variant_n_children(logical); i++) {
        GVariant* lm = g_variant_get_child_value(logical, i);
        int x = childInt(lm, 0), y = childInt(lm, 1);
        double sc = childDouble(lm, 2);
        GVariant* t = g_variant_get_child_value(lm, 3);
        unsigned tr = g_variant_get_uint32(t);
        g_variant_unref(t);
        t = g_variant_get_child_value(lm, 4);
        bool prim = g_variant_get_boolean(t);
        g_variant_unref(t);
        GVariant* ms = g_variant_get_child_value(lm, 5);
        for (gsize k = 0; k < g_variant_n_children(ms); k++) {
            GVariant* spec = g_variant_get_child_value(ms, k);
            const char *con, *a, *b, *c;
            g_variant_get(spec, "(&s&s&s&s)", &con, &a, &b, &c);
            for (auto& mo : gMonitors)
                if (mo.connector == con) { mo.scale = sc; mo.primary = prim; mo.x = x; mo.y = y; mo.transform = tr; }
            g_variant_unref(spec);
        }
        g_variant_unref(ms);
        g_variant_unref(lm);
    }
    g_variant_unref(logical);
    g_variant_unref(mons);
    g_variant_unref(r);
    // active monitors first, built-in first
    std::stable_sort(gMonitors.begin(), gMonitors.end(), [](const Monitor& a, const Monitor& b) {
        if (a.active != b.active) return a.active;
        return a.builtin > b.builtin;
    });
}

// ================================================ Velocity OS session displays
// Without Mutter (the Velocity OS session on Weston) monitors come straight from
// the kernel (DRM, read-only: no master needed) and changes are saved to
// ~/.config/velocityos/displays.conf, which velocityos-session turns into Weston's
// [output] sections at the next login (Weston can't switch modes while running).
static bool gSessionDisplays = false;
// velocity-compositor: velocity-displays applies changes right away, fractional scales included
static bool liveDisplays() {
    const char* c = getenv("VELOCITYOS_COMPOSITOR");
    return c && !strcmp(c, "velocity");
}
static double gnomeScale(const std::string& connector) {   // the scale GNOME used (~/.config/monitors.xml)
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string dir = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    std::ifstream f(dir + "/monitors.xml");
    std::string xml((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    for (size_t pos = 0; (pos = xml.find("<logicalmonitor>", pos)) != std::string::npos;) {
        size_t end = xml.find("</logicalmonitor>", pos);
        std::string lm = xml.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end;
        if (lm.find("<connector>" + connector + "</connector>") == std::string::npos) continue;
        size_t sc = lm.find("<scale>");
        if (sc != std::string::npos) return atof(lm.c_str() + sc + 7);
    }
    return 0;
}
static std::vector<double> sessionScales(int width) {
    std::vector<double> out;
    const double whole[] = {1, 2, 3}, fractional[] = {1, 1.25, 1.5, 1.75, 2, 2.5, 3};
    if (liveDisplays()) { for (double s : fractional) if (s == 1 || width / s >= 1024) out.push_back(s); }
    else for (double s : whole) if (s == 1 || width / s >= 1024) out.push_back(s);
    return out;
}

static std::string displaysConfPath() {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string base = x && *x ? x : std::string(getenv("HOME") ? getenv("HOME") : "") + "/.config";
    return base + "/velocityos/displays.conf";
}
// main: the main display (menu bar and Dock on velocity-compositor); pos "X,Y" and enabled are kept as
// written by hand (velocity-displays reads them)
struct OutputConf { std::string mode, modeline; double scale = 0; int transform = -1; bool main = false; std::string pos, enabled; };
// modes we made up for built-in panels (the GPU's panel fitter scales them), id -> Weston modeline
static std::map<std::string, std::string> gSynthModes;

// CVT reduced-blanking timings (VESA CVT 1.2, RB v1) as a Weston modeline:
// "clockMHz hdisp hsyncstart hsyncend htotal vdisp vsyncstart vsyncend vtotal +hsync -vsync"
static std::string cvtReducedModeline(int w, int h, int hz) {
    const double minVblankUs = 460;
    const int hBlank = 160, hSync = 32, hFront = 48, vFront = 3, vBackMin = 6;
    double ar = (double)w / h;
    int vSync = std::fabs(ar - 4.0 / 3) < 0.01 ? 4 : std::fabs(ar - 16.0 / 9) < 0.01 ? 5 : std::fabs(ar - 16.0 / 10) < 0.01 ? 6 : 10;
    double hPeriodUs = (1e6 / hz - minVblankUs) / h;
    int vbi = (int)std::ceil(minVblankUs / hPeriodUs);
    int vBlank = std::max(vbi, vFront + vSync + vBackMin);
    int hTotal = w + hBlank, vTotal = h + vBlank;
    double clock = std::floor(hz * (double)hTotal * vTotal / 1e6 / 0.25) * 0.25;
    char b[160];
    snprintf(b, sizeof b, "%.2f %d %d %d %d %d %d %d %d +hsync -vsync", clock, w, w + hFront, w + hFront + hSync, hTotal, h,
             h + vFront, h + vFront + vSync, vTotal);
    return b;
}
static const char* kTransforms[] = {"normal", "rotate-90", "rotate-180", "rotate-270"};
static int transformFromName(const std::string& n) {
    for (int i = 0; i < 4; i++)
        if (n == kTransforms[i]) return i;
    return -1;
}
// displays.conf: one line per connector, "eDP-1 mode=2880x1800@120 scale=2 transform=normal"
static std::map<std::string, OutputConf> readDisplaysConf() {
    std::map<std::string, OutputConf> out;
    std::ifstream f(displaysConfPath());
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        std::string con, kv;
        ss >> con;
        OutputConf& c = out[con];
        while (ss >> kv) {
            auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
            if (k == "mode") c.mode = v;
            else if (k == "modeline") c.modeline = v;
            else if (k == "scale") c.scale = atof(v.c_str());
            else if (k == "transform") c.transform = transformFromName(v);
            else if (k == "main" || k == "primary") c.main = v == "yes" || v == "1" || v == "true";
            else if (k == "pos") c.pos = v;
            else if (k == "enabled") c.enabled = v;
        }
    }
    return out;
}
// what the running session was started with ($XDG_RUNTIME_DIR/velocityos/weston.ini)
static std::map<std::string, OutputConf> readSessionIni() {
    std::map<std::string, OutputConf> out;
    const char* rt = getenv("XDG_RUNTIME_DIR");
    if (!rt) return out;
    std::ifstream f(std::string(rt) + "/velocityos/weston.ini");
    std::string line, sec, name;
    OutputConf cur;
    auto flush = [&] { if (sec == "output" && !name.empty()) out[name] = cur; };
    while (std::getline(f, line)) {
        if (!line.empty() && line[0] == '[') {
            flush();
            sec = line.substr(1, line.find(']') - 1);
            name.clear();
            cur = {};
            continue;
        }
        auto eq = line.find('=');
        if (eq == std::string::npos || sec != "output") continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "name") name = v;
        else if (k == "mode") cur.mode = v;
        else if (k == "scale") cur.scale = atof(v.c_str());
        else if (k == "transform") cur.transform = transformFromName(v);
    }
    flush();
    return out;
}
// EDID: manufacturer (PNP id) and the monitor name descriptor
static void edidNames(const std::string& path, std::string& vendor, std::string& product) {
    std::ifstream f(path, std::ios::binary);
    std::vector<unsigned char> e((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (e.size() < 128) return;
    unsigned id = (e[8] << 8) | e[9];
    vendor = {char('A' - 1 + ((id >> 10) & 31)), char('A' - 1 + ((id >> 5) & 31)), char('A' - 1 + (id & 31))};
    for (int d = 54; d <= 108; d += 18)
        if (e[d] == 0 && e[d + 1] == 0 && e[d + 3] == 0xFC) {
            std::string n(e.begin() + d + 5, e.begin() + d + 18);
            n = n.substr(0, n.find('\n'));
            while (!n.empty() && n.back() == ' ') n.pop_back();
            product = n;
        }
}

// velocity-displays next to this program, else on PATH
static std::string displaysTool() {
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    std::string dir = n > 0 ? std::filesystem::path(std::string(exe, n)).parent_path().string() : "";
    return !dir.empty() && access((dir + "/velocity-displays").c_str(), X_OK) == 0 ? dir + "/velocity-displays" : "velocity-displays";
}
struct LiveMode { int w = 0, h = 0; double refresh = 0; bool preferred = false, current = false; };
struct LivePlace {
    std::string description;
    int x = 0, y = 0, transform = 0;
    double scale = 0;
    bool on = false;
    std::vector<LiveMode> modes;
};
// what the compositor has now (velocity-displays list):
//   NAME "description" on|off scale S transform T at X,Y
//      WxH@R.RRR [preferred] [current]
static std::map<std::string, LivePlace> livePlaces() {
    std::map<std::string, LivePlace> out;
    std::string tool = displaysTool();
    gchar* text = nullptr;
    gint status = 0;
    const gchar* argv[] = {tool.c_str(), "list", nullptr};
    if (!g_spawn_sync(nullptr, (gchar**)argv, nullptr, (GSpawnFlags)(G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL), nullptr,
                      nullptr, &text, nullptr, &status, nullptr))
        return out;
    std::istringstream in(text ? text : "");
    g_free(text);
    std::string line;
    LivePlace* cur = nullptr;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        if (line[0] == ' ') {   // a mode of the screen above
            LiveMode m;
            if (cur && sscanf(line.c_str(), " %dx%d@%lf", &m.w, &m.h, &m.refresh) == 3) {
                m.preferred = line.find(" preferred") != std::string::npos;
                m.current = line.find(" current") != std::string::npos;
                cur->modes.push_back(m);
            }
            continue;
        }
        cur = nullptr;
        std::string name = line.substr(0, line.find(' '));
        size_t at = line.rfind(" at "), sc = line.rfind(" scale "), tr = line.rfind(" transform ");
        size_t q0 = line.find('"'), q = line.rfind('"');
        if (at == std::string::npos || q0 == std::string::npos || q == q0) continue;
        LivePlace p;
        if (sscanf(line.c_str() + at + 4, "%d,%d", &p.x, &p.y) != 2) continue;
        p.description = line.substr(q0 + 1, q - q0 - 1);
        if (sc != std::string::npos) p.scale = atof(line.c_str() + sc + 7);
        if (tr != std::string::npos) p.transform = atoi(line.c_str() + tr + 11) & 3;
        p.on = line.compare(q + 1, 4, " on ") == 0;
        cur = &(out[name] = p);
    }
    return out;
}

static void refreshSessionMonitors() {
    const char* desk = getenv("XDG_CURRENT_DESKTOP");
    gSessionDisplays = desk && !strncmp(desk, "Velocity OS", 8);
    auto saved = readDisplaysConf(), running = readSessionIni();
    for (int card = 0; card < 8; card++) {
        std::string dev = "/dev/dri/card" + std::to_string(card);
        int fd = open(dev.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        drmModeRes* res = drmModeGetResources(fd);
        for (int i = 0; res && i < res->count_connectors; i++) {
            drmModeConnector* c = drmModeGetConnector(fd, res->connectors[i]);
            if (!c) continue;
            if (c->connection != DRM_MODE_CONNECTED || c->count_modes == 0) { drmModeFreeConnector(c); continue; }
            Monitor mo;
            const char* tn = drmModeGetConnectorTypeName(c->connector_type);
            mo.connector = std::string(tn ? tn : "Unknown") + "-" + std::to_string(c->connector_type_id);
            mo.builtin = c->connector_type == DRM_MODE_CONNECTOR_eDP || c->connector_type == DRM_MODE_CONNECTOR_LVDS ||
                         c->connector_type == DRM_MODE_CONNECTOR_DSI;
            edidNames("/sys/class/drm/card" + std::to_string(card) + "-" + mo.connector + "/edid", mo.vendor, mo.product);
            if (mo.product.empty()) mo.product = mo.builtin ? "Built-in Display" : mo.connector;
            // what the CRTC shows now
            drmModeModeInfo now{};
            bool haveNow = false;
            if (drmModeEncoder* enc = c->encoder_id ? drmModeGetEncoder(fd, c->encoder_id) : nullptr) {
                if (drmModeCrtc* crtc = enc->crtc_id ? drmModeGetCrtc(fd, enc->crtc_id) : nullptr) {
                    if (crtc->mode_valid) { now = crtc->mode; haveNow = true; }
                    drmModeFreeCrtc(crtc);
                }
                drmModeFreeEncoder(enc);
            }
            OutputConf want = running.count(mo.connector) ? running[mo.connector] : OutputConf{};
            if (saved.count(mo.connector)) {   // a saved change shows as chosen (it applies at the next login)
                const OutputConf& sv = saved[mo.connector];
                if (!sv.mode.empty()) want.mode = sv.mode;
                if (sv.scale > 0) want.scale = sv.scale;
                if (sv.transform >= 0) want.transform = sv.transform;
            }
            for (int k = 0; k < c->count_modes; k++) {
                const drmModeModeInfo& m = c->modes[k];
                DisplayMode dm;
                dm.width = m.hdisplay;
                dm.height = m.vdisplay;
                dm.refresh = m.htotal && m.vtotal ? m.clock * 1000.0 / (m.htotal * (double)m.vtotal) : m.vrefresh;
                if (m.flags & DRM_MODE_FLAG_INTERLACE) dm.refresh *= 2;
                dm.id = std::to_string(m.hdisplay) + "x" + std::to_string(m.vdisplay) + "@" + std::to_string(m.vrefresh);
                bool dup = false;
                for (auto& o : mo.modes) dup |= o.id == dm.id;
                if (dup) continue;
                dm.preferred = m.type & DRM_MODE_TYPE_PREFERRED;
                dm.scales = sessionScales(dm.width);   // keep the desktop >= 1024 px wide
                dm.preferredScale = dm.width >= 2560 && dm.scales.size() > 1 ? 2 : 1;
                mo.modes.push_back(dm);
            }
            // built-in panels only have their native timings; like Mutter, offer the common smaller
            // sizes of the same shape (the panel fitter scales them up to the panel)
            if (mo.builtin && !mo.modes.empty()) {
                const DisplayMode nat = *std::max_element(mo.modes.begin(), mo.modes.end(), [](auto& a, auto& b) {
                    return a.width * a.height != b.width * b.height ? a.width * a.height < b.width * b.height : a.refresh < b.refresh;
                });
                static const int common[][2] = {{3840, 2400}, {3840, 2160}, {3200, 2000}, {3200, 1800}, {3000, 2000}, {2880, 1800},
                                                {2560, 1600}, {2560, 1440}, {2304, 1440}, {2256, 1504}, {2048, 1280}, {1920, 1280},
                                                {1920, 1200}, {1920, 1080}, {1680, 1050}, {1600, 1000}, {1600, 900}, {1440, 960},
                                                {1440, 900}, {1366, 768}, {1280, 800}, {1280, 720}};
                double natAr = (double)nat.width / nat.height;
                std::vector<int> rates = {(int)std::lround(nat.refresh)};
                if (rates[0] != 60) rates.push_back(60);
                for (auto& cm : common) {
                    if (cm[0] >= nat.width || cm[1] >= nat.height || cm[0] < 1024) continue;
                    if (std::fabs((double)cm[0] / cm[1] - natAr) > 0.02) continue;
                    for (int hz : rates) {
                        DisplayMode dm;
                        dm.width = cm[0];
                        dm.height = cm[1];
                        dm.refresh = hz;
                        dm.id = std::to_string(cm[0]) + "x" + std::to_string(cm[1]) + "@" + std::to_string(hz);
                        dm.scales = sessionScales(dm.width);
                        dm.preferredScale = 1;
                        gSynthModes[dm.id] = cvtReducedModeline(cm[0], cm[1], hz);
                        mo.modes.push_back(dm);
                    }
                }
            }
            // the chosen mode: saved/configured, else what the screen shows, else the preferred one
            DisplayMode* cur = nullptr;
            for (auto& dm : mo.modes) if (!want.mode.empty() && dm.id == want.mode) cur = &dm;
            if (!cur && haveNow)
                for (auto& dm : mo.modes)
                    if (dm.width == now.hdisplay && dm.height == now.vdisplay && (int)std::lround(dm.refresh) == (int)now.vrefresh) { cur = &dm; break; }
            if (!cur)
                for (auto& dm : mo.modes) if (dm.preferred) { cur = &dm; break; }
            if (!cur) cur = &mo.modes[0];
            cur->current = true;
            mo.mode = cur->id;
            mo.width = cur->width;
            mo.height = cur->height;
            mo.refresh = cur->refresh;
            double gs = want.scale > 0 || !liveDisplays() ? 0 : gnomeScale(mo.connector);
            mo.scale = want.scale > 0 ? want.scale : gs > 0 ? gs : cur->preferredScale;
            mo.transform = want.transform >= 0 ? (unsigned)want.transform : 0;
            mo.active = true;
            mo.primary = gMonitors.empty();
            gMonitors.push_back(mo);
            drmModeFreeConnector(c);
        }
        if (res) drmModeFreeResources(res);
        close(fd);
    }
    // screens the compositor has that the kernel doesn't show us (nested in another desktop, headless
    // tests, a card we can't open): as velocity-displays lists them
    auto live = liveDisplays() ? livePlaces() : std::map<std::string, LivePlace>{};
    for (auto& [name, lp] : live) {
        if (!lp.on || lp.modes.empty() ||
            std::any_of(gMonitors.begin(), gMonitors.end(), [&](const Monitor& m) { return m.connector == name; }))
            continue;
        Monitor mo;
        mo.connector = name;
        mo.product = lp.description.empty() ? name : lp.description;
        for (auto& lm : lp.modes) {
            DisplayMode dm;
            dm.width = lm.w;
            dm.height = lm.h;
            dm.refresh = lm.refresh;
            dm.id = std::to_string(lm.w) + "x" + std::to_string(lm.h) + "@" + std::to_string((int)std::lround(lm.refresh));
            if (std::any_of(mo.modes.begin(), mo.modes.end(), [&](const DisplayMode& o) { return o.id == dm.id; })) continue;
            dm.preferred = lm.preferred;
            dm.current = lm.current;
            dm.scales = sessionScales(dm.width);
            dm.preferredScale = 1;
            if (dm.current) {
                mo.mode = dm.id;
                mo.width = dm.width;
                mo.height = dm.height;
                mo.refresh = dm.refresh;
            }
            mo.modes.push_back(dm);
        }
        if (mo.mode.empty()) {
            mo.modes[0].current = true;
            mo.mode = mo.modes[0].id;
            mo.width = mo.modes[0].width;
            mo.height = mo.modes[0].height;
            mo.refresh = mo.modes[0].refresh;
        }
        mo.scale = lp.scale > 0 ? lp.scale : 1;
        mo.transform = (unsigned)lp.transform;
        mo.active = true;
        gMonitors.push_back(mo);
    }
    if (!live.empty()) {   // the compositor drives these: a connector it doesn't list isn't ours (nested), one it turned off is off
        gMonitors.erase(std::remove_if(gMonitors.begin(), gMonitors.end(), [&](const Monitor& m) { return !live.count(m.connector); }),
                        gMonitors.end());
        for (auto& m : gMonitors) m.active = live[m.connector].on;
    }
    std::stable_sort(gMonitors.begin(), gMonitors.end(), [](const Monitor& a, const Monitor& b) {
        if (a.active != b.active) return a.active;
        return a.builtin > b.builtin;
    });
    // the main display: the one saved as such (Use as: Main display), else the built-in one / the first
    std::string mainCon;
    for (auto& [con, c] : saved)
        if (c.main) mainCon = con;
    if (mainCon.empty() && liveDisplays()) {   // none saved: the one velocity-shell has its menu bar on
        const char* rt = getenv("XDG_RUNTIME_DIR");
        const char* wd = getenv("WAYLAND_DISPLAY");
        if (rt) std::ifstream(std::string(rt) + "/velocityos/main-display-" + (wd ? wd : "wayland-0")) >> mainCon;
    }
    bool found = false;
    for (auto& mo : gMonitors) found |= mo.connector == mainCon && mo.active;
    for (size_t i = 0; i < gMonitors.size(); i++) gMonitors[i].primary = found ? gMonitors[i].connector == mainCon : i == 0;
    // where they are: what the compositor has now (live), else as velocity-displays places them (saved
    // pos= first, then the main display, then the others, side by side)
    std::vector<Monitor*> order;
    for (auto& mo : gMonitors)
        if (saved.count(mo.connector) && !saved[mo.connector].pos.empty()) order.push_back(&mo);
    for (auto& mo : gMonitors)
        if (mo.primary && std::find(order.begin(), order.end(), &mo) == order.end()) order.push_back(&mo);
    for (auto& mo : gMonitors)
        if (std::find(order.begin(), order.end(), &mo) == order.end()) order.push_back(&mo);
    int x = 0;
    for (Monitor* mo : order) {
        int px = 0, py = 0;
        if (live.count(mo->connector) && live[mo->connector].on) {
            mo->x = live[mo->connector].x;
            mo->y = live[mo->connector].y;
        } else if (saved.count(mo->connector) && sscanf(saved[mo->connector].pos.c_str(), "%d,%d", &px, &py) == 2) {
            mo->x = px;
            mo->y = py;
        } else {
            mo->x = x;
            mo->y = 0;
        }
        x = std::max(x, mo->x + layoutWidth(*mo));
    }
}

int layoutWidth(const Monitor& m) {
    int w = m.transform % 2 ? m.height : m.width;
    bool physical = gHaveMutter && gLayoutMode == 2;
    return physical || m.scale <= 0 ? w : (int)std::lround(w / m.scale);
}
int layoutHeight(const Monitor& m) {
    int h = m.transform % 2 ? m.width : m.height;
    bool physical = gHaveMutter && gLayoutMode == 2;
    return physical || m.scale <= 0 ? h : (int)std::lround(h / m.scale);
}

bool displaysApplyAtLogin() { return !gHaveMutter && gSessionDisplays && !gMonitors.empty() && !liveDisplays(); }
bool displaysLive() { return !gHaveMutter && gSessionDisplays && !gMonitors.empty() && liveDisplays(); }

// ---------------------------------------------------------------------------- graphics
static std::string compositorFile(const char* ext) {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    if (!rt || !*rt || !wd || !*wd || wd[0] == '/') return "";
    return std::string(rt) + "/velocity-compositor-" + wd + ext;
}

static bool compositorCtl(const std::string& line) {
    std::string path = compositorFile(".ctl");
    if (path.empty()) return false;
    int fd = open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    std::string l = line + "\n";
    bool ok = write(fd, l.data(), l.size()) == (ssize_t)l.size();
    close(fd);
    return ok;
}

GraphicsInfo graphicsInfo() {
    GraphicsInfo g;
    std::string path = compositorFile(".graphics");
    std::ifstream f(path);
    if (path.empty() || !f) return g;
    std::string line;
    while (std::getline(f, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "mode") g.mode = v;
        else if (k == "want") g.want = v;
        else if (k == "why") g.why = v;
        else if (k == "gpu") g.gpu = v;
        else if (k == "driver") g.driver = v;
        else if (k == "renderer") g.renderer = v;
        else if (k == "blur-ms") g.blurMs = (float)atof(v.c_str());
        else if (k == "budget-ms") g.budgetMs = (float)atof(v.c_str());
    }
    g.known = !g.mode.empty();
    return g;
}

static std::string sessionConfPath() {
    const char* c = getenv("XDG_CONFIG_HOME");
    std::string base = c && *c ? c : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.config";
    return base + "/velocityos/session.conf";
}

std::string sessionConf(const std::string& key) {
    std::ifstream f(sessionConfPath());
    std::string line, val;
    while (std::getline(f, line)) {
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos || line[a] == '#') continue;
        std::string l = line.substr(a);
        if (l.rfind("export ", 0) == 0) l = l.substr(7);
        if (l.rfind(key + "=", 0) != 0) continue;
        val = l.substr(key.size() + 1);
        if (val.size() >= 2 && (val[0] == '"' || val[0] == '\'') && val.back() == val[0]) val = val.substr(1, val.size() - 2);
    }
    return val;   // the last one wins, as in the shell
}

// session.conf is a shell file the user may have written: only KEY's lines change, the rest is kept
bool setSessionConf(const std::string& key, const std::string& value) {
    std::string path = sessionConfPath();
    std::ifstream in(path);
    std::string line, out;
    bool put = false;
    while (std::getline(in, line)) {
        size_t a = line.find_first_not_of(" \t");
        std::string l = a == std::string::npos ? "" : line.substr(a);
        if (l.rfind("export ", 0) == 0) l = l.substr(7);
        if (l.rfind(key + "=", 0) == 0) {
            if (!value.empty() && !put) out += key + "=" + value + "\n";
            put = true;
            continue;
        }
        out += line + "\n";
    }
    if (!value.empty() && !put) out += key + "=" + value + "\n";
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::string tmp = path + ".new";
    {
        std::ofstream f(tmp);
        if (!f) return false;
        f << out;
        if (!f) return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool setGraphicsMode(const std::string& want) {
    bool saved = setSessionConf("VELOCITY_GRAPHICS", want == "auto" ? "" : want);
    compositorCtl("graphics " + want);
    return saved;
}

bool measureGraphicsAgain() {
    const char* c = getenv("XDG_CACHE_HOME");
    std::string base = c && *c ? c : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.cache";
    std::error_code ec;
    fs::remove(base + "/velocityos/graphics-lite", ec);
    setSessionConf("VELOCITY_GRAPHICS", "");
    return compositorCtl("graphics measure");
}

static bool writeSessionDisplays(const std::map<std::string, OutputConf>& all, std::string* error);

static bool saveSessionDisplay(const DisplayChange& c, bool verify, std::string* error) {
    const Monitor* m = nullptr;
    for (auto& mo : gMonitors) if (mo.connector == c.connector) m = &mo;
    if (!m) { if (error) *error = trf("Display %1 is not connected.", c.connector); return false; }
    OutputConf oc;
    oc.mode = m->mode;
    oc.scale = m->scale;
    oc.transform = (int)m->transform;
    if (!c.mode.empty()) {
        bool ok = false;
        for (auto& md : m->modes) ok |= md.id == c.mode;
        if (!ok) { if (error) *error = trf("The display doesn't offer %1.", c.mode); return false; }
        oc.mode = c.mode;
    }
    auto syn = gSynthModes.find(oc.mode);
    oc.modeline = syn != gSynthModes.end() ? syn->second : "";
    for (char& ch : oc.modeline) if (ch == ' ') ch = ',';   // one word in displays.conf
    if (c.scale > 0) oc.scale = liveDisplays() ? c.scale : std::max(1.0, std::round(c.scale));
    if (c.transform >= 0) oc.transform = c.transform & 3;
    for (auto& md : m->modes)   // the scale must suit the (new) mode
        if (md.id == oc.mode && !md.scales.empty() &&
            std::find(md.scales.begin(), md.scales.end(), oc.scale) == md.scales.end())
            oc.scale = c.scale > 0 ? md.scales.back() : md.scales.front() == 1 && md.scales.size() == 1 ? 1 : md.preferredScale;
    if (verify) return true;
    auto all = readDisplaysConf();
    if (all.count(c.connector)) {   // what Settings doesn't change stays
        oc.main = all[c.connector].main;
        oc.pos = all[c.connector].pos;
        oc.enabled = all[c.connector].enabled;
    }
    if (c.makePrimary) {   // one main display; velocity-compositor moves the menu bar and the Dock there
        for (auto& [con, o] : all) o.main = false;
        for (auto& mo : gMonitors)   // screens never changed get a line, so the main one is the only main=yes
            if (!all.count(mo.connector)) {
                OutputConf k;
                k.mode = mo.mode;
                k.scale = mo.scale;
                k.transform = (int)mo.transform;
                all[mo.connector] = k;
            }
        oc.main = true;
    }
    all[c.connector] = oc;
    return writeSessionDisplays(all, error);
}

static bool writeSessionDisplays(const std::map<std::string, OutputConf>& all, std::string* error) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(displaysConfPath()).parent_path(), ec);
    std::ofstream f(displaysConfPath(), std::ios::trunc);
    if (!f) { if (error) *error = trf("Couldn't write %1.", displaysConfPath()); return false; }
    f << "# Velocity OS displays (System Settings > Displays); applied at login by velocityos-session\n";
    for (auto& [con, o] : all) {
        f << con;
        if (!o.mode.empty()) f << " mode=" << o.mode;
        if (!o.modeline.empty()) f << " modeline=" << o.modeline;
        if (o.scale > 0) { char b[32]; snprintf(b, sizeof b, "%g", o.scale); f << " scale=" << b; }
        if (o.transform >= 0) f << " transform=" << kTransforms[o.transform & 3];
        if (!o.pos.empty()) f << " pos=" << o.pos;
        if (!o.enabled.empty()) f << " enabled=" << o.enabled;
        if (o.main) f << " main=yes";
        f << "\n";
    }
    f.close();
    if (liveDisplays()) {   // apply now
        std::string tool = displaysTool();
        gchar* errOut = nullptr;
        gint status = 0;
        const gchar* argv[] = {tool.c_str(), "apply", nullptr};
        bool ran = g_spawn_sync(nullptr, (gchar**)argv, nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr, nullptr, &errOut,
                                &status, nullptr);
        bool ok = ran && g_spawn_check_wait_status(status, nullptr);
        if (!ok && error) {
            std::string e = errOut ? errOut : "";
            auto p = e.rfind("[displays] ");
            *error = !ran ? trf("%1 isn't installed.", "velocity-displays")
                     : p != std::string::npos ? trf("The screen: %1", e.substr(p + 11)) : tr("The screen refused the setting.");
            while (!error->empty() && error->back() == '\n') error->pop_back();
        }
        g_free(errOut);
        refreshMonitors();
        return ok;
    }
    refreshMonitors();
    return true;
}

bool canConfigureDisplays() {
    if (displaysApplyAtLogin() || displaysLive()) return true;
    if (!gHaveMutter) return false;
    GVariant* p = props(sesbus(), MDC, MDCP, MDC);
    bool ok = vBool(p, "ApplyMonitorsConfigAllowed", true);
    if (p) g_variant_unref(p);
    return ok;
}

// one logical monitor per active monitor (mirroring is not handled here)
struct MutterLM { const Monitor* m; std::string mode; int w, h; double scale; unsigned tr; bool primary; int x, y; };

static bool mutterApply(const std::vector<MutterLM>& lms, bool verify, std::string* error) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiduba(ssa{sv}))"));
    for (auto& l : lms) {
        GVariantBuilder mb;
        g_variant_builder_init(&mb, G_VARIANT_TYPE("a(ssa{sv})"));
        g_variant_builder_add(&mb, "(ss@a{sv})", l.m->connector.c_str(), l.mode.c_str(), g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0));
        g_variant_builder_add(&b, "(iidub@a(ssa{sv}))", l.x, l.y, l.scale, l.tr, l.primary, g_variant_builder_end(&mb));
    }
    GVariantBuilder pb;
    g_variant_builder_init(&pb, G_VARIANT_TYPE("a{sv}"));
    if (gCanChangeLayout) g_variant_builder_add(&pb, "{sv}", "layout-mode", g_variant_new_uint32(gLayoutMode));
    GError* e = nullptr;
    GVariant* r = sesbus() ? g_dbus_connection_call_sync(sesbus(), MDC, MDCP, MDC, "ApplyMonitorsConfig",
                                                         g_variant_new("(uua(iiduba(ssa{sv}))a{sv})", gDisplaySerial, verify ? 0u : 2u, &b, &pb),
                                                         nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, &e)
                           : nullptr;
    bool ok = r != nullptr;
    if (r) g_variant_unref(r);
    if (e) {
        if (error) {
            *error = e->message;
            if (auto p = error->find(": "); g_dbus_error_is_remote_error(e) && p != std::string::npos) *error = error->substr(p + 2);
        }
        g_error_free(e);
    }
    if (!verify) refreshMonitors();
    return ok;
}

bool applyDisplay(const DisplayChange& c, bool verify, std::string* error) {
    refreshMonitors();   // fresh serial, or Mutter refuses the config
    if (displaysApplyAtLogin() || displaysLive()) return saveSessionDisplay(c, verify, error);
    if (!gHaveMutter) { if (error) *error = tr("Changing displays needs GNOME's Mutter (DisplayConfig)."); return false; }
    std::vector<MutterLM> lms;
    bool found = false, row = true;
    for (auto& m : gMonitors) {
        if (!m.active) continue;
        MutterLM l{&m, m.mode, m.width, m.height, m.scale, m.transform, m.primary, m.x, m.y};
        row &= m.y == 0;
        if (m.connector == c.connector) {
            found = true;
            if (!c.mode.empty()) {
                for (auto& md : m.modes)
                    if (md.id == c.mode) { l.mode = md.id; l.w = md.width; l.h = md.height; }
            }
            if (c.scale > 0) l.scale = c.scale;
            if (c.transform >= 0) l.tr = (unsigned)c.transform;
            if (c.makePrimary) l.primary = true;
        } else if (c.makePrimary) {
            l.primary = false;
        }
        // the scale must be one the (possibly new) mode supports: snap to the nearest
        for (auto& md : m.modes)
            if (md.id == l.mode && !md.scales.empty()) {
                double best = md.scales[0];
                for (double s : md.scales)
                    if (std::fabs(s - l.scale) < std::fabs(best - l.scale)) best = s;
                l.scale = best;
            }
        lms.push_back(l);
    }
    if (!found) { if (error) *error = trf("Display %1 is not active.", c.connector); return false; }
    // screens in one row: re-pack left to right in the old order so they stay adjacent after a size
    // change (an arrangement of the user's own stays as it is)
    if (row) {
        std::sort(lms.begin(), lms.end(), [](const MutterLM& a, const MutterLM& b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
        int x = 0;
        for (auto& l : lms) {
            bool rot = l.tr % 2 == 1;
            int w = rot ? l.h : l.w;
            if (gLayoutMode == 1) w = (int)std::lround(w / l.scale);   // logical layout: sizes in logical px
            l.x = x;
            l.y = 0;
            x += w;
        }
    }
    return mutterApply(lms, verify, error);
}

bool arrangeDisplays(const std::vector<DisplayPos>& pos, std::string* error) {
    refreshMonitors();
    if (pos.empty()) return true;
    int x0 = INT_MAX, y0 = INT_MAX;   // the layout starts at 0,0
    for (auto& p : pos) x0 = std::min(x0, p.x), y0 = std::min(y0, p.y);
    auto placeOf = [&](const std::string& con) -> const DisplayPos* {
        for (auto& p : pos)
            if (p.connector == con) return &p;
        return nullptr;
    };
    if (displaysApplyAtLogin() || displaysLive()) {
        auto all = readDisplaysConf();
        for (auto& mo : gMonitors) {
            const DisplayPos* p = placeOf(mo.connector);
            if (!p) continue;
            OutputConf& oc = all[mo.connector];
            if (oc.mode.empty()) {   // a screen never changed: what it has now
                oc.mode = mo.mode;
                oc.scale = mo.scale;
                oc.transform = (int)mo.transform;
                auto syn = gSynthModes.find(oc.mode);
                if (syn != gSynthModes.end()) {
                    oc.modeline = syn->second;
                    for (char& ch : oc.modeline) if (ch == ' ') ch = ',';
                }
            }
            oc.pos = std::to_string(p->x - x0) + "," + std::to_string(p->y - y0);
        }
        return writeSessionDisplays(all, error);
    }
    if (!gHaveMutter) { if (error) *error = tr("Changing displays needs GNOME's Mutter (DisplayConfig)."); return false; }
    std::vector<MutterLM> lms;
    for (auto& m : gMonitors) {
        if (!m.active) continue;
        MutterLM l{&m, m.mode, m.width, m.height, m.scale, m.transform, m.primary, m.x, m.y};
        if (const DisplayPos* p = placeOf(m.connector)) l.x = p->x - x0, l.y = p->y - y0;
        lms.push_back(l);
    }
    if (!mutterApply(lms, true, error)) return false;
    return mutterApply(lms, false, error);
}

// ======================================================= PulseAudio API
// One connection on its own thread (pa_threaded_mainloop); each operation
// waits for its reply, which takes well under a millisecond locally.
namespace {
struct Pulse {
    pa_threaded_mainloop* ml = nullptr;
    pa_context* ctx = nullptr;
    bool ready = false, failed = false;
    std::string defSink, defSource;
    std::map<std::string, int> channels;   // per sink/source name

    static void stateCb(pa_context* c, void* d) {
        auto* p = (Pulse*)d;
        auto s = pa_context_get_state(c);
        if (s == PA_CONTEXT_READY || s == PA_CONTEXT_FAILED || s == PA_CONTEXT_TERMINATED) pa_threaded_mainloop_signal(p->ml, 0);
    }
    bool connect() {
        if (ready) {
            if (pa_context_get_state(ctx) == PA_CONTEXT_READY) return true;
            close();   // server restarted: reconnect
        }
        if (failed) return false;
        ml = pa_threaded_mainloop_new();
        ctx = pa_context_new(pa_threaded_mainloop_get_api(ml), "Velocity OS Settings");
        pa_context_set_state_callback(ctx, stateCb, this);
        pa_threaded_mainloop_lock(ml);
        pa_threaded_mainloop_start(ml);
        pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr);
        for (;;) {
            auto s = pa_context_get_state(ctx);
            if (s == PA_CONTEXT_READY) { ready = true; break; }
            if (!PA_CONTEXT_IS_GOOD(s)) { failed = true; break; }
            pa_threaded_mainloop_wait(ml);
        }
        pa_threaded_mainloop_unlock(ml);
        if (failed) {
            fprintf(stderr, "[sys] no PulseAudio/PipeWire sound server\n");
            close();
            failed = true;
        }
        return ready;
    }
    void close() {
        if (ml) pa_threaded_mainloop_stop(ml);
        if (ctx) { pa_context_disconnect(ctx); pa_context_unref(ctx); }
        if (ml) pa_threaded_mainloop_free(ml);
        ml = nullptr;
        ctx = nullptr;
        ready = false;
    }
    void wait(pa_operation* o) {
        if (!o) return;
        while (pa_operation_get_state(o) == PA_OPERATION_RUNNING) pa_threaded_mainloop_wait(ml);
        pa_operation_unref(o);
    }
    static void signal(pa_context*, int, void* d) { pa_threaded_mainloop_signal(((Pulse*)d)->ml, 0); }
};
Pulse gPulse;

struct Collect { Pulse* p; Audio* a; bool sinks; };
void serverCb(pa_context*, const pa_server_info* i, void* d) {
    auto* p = (Pulse*)d;
    if (i) {
        p->defSink = i->default_sink_name ? i->default_sink_name : "";
        p->defSource = i->default_source_name ? i->default_source_name : "";
    }
    pa_threaded_mainloop_signal(p->ml, 0);
}
void sinkCb(pa_context*, const pa_sink_info* i, int eol, void* d) {
    auto* c = (Collect*)d;
    if (eol || !i) { pa_threaded_mainloop_signal(c->p->ml, 0); return; }
    bool def = c->p->defSink == i->name;
    AudioDev dev{i->name, i->description ? i->description : i->name, def};
    // which ALSA PCM: the server's properties, or the name we gave the sinks we opened
    auto prop = [&](const char* k) { const char* v = pa_proplist_gets(i->proplist, k); return v ? v : ""; };
    std::string card = prop("alsa.card"), pcmDev = prop("alsa.device");
    dev.alsaPath = prop("api.alsa.path");
    if (card.empty()) card = prop("api.alsa.card");
    if (pcmDev.empty()) pcmDev = prop("api.alsa.pcm.device");
    if (!card.empty() && !pcmDev.empty()) {
        dev.alsaCard = atoi(card.c_str());
        dev.alsaDevice = atoi(pcmDev.c_str());
    } else {
        sscanf(i->name, "sphere_alsa_%d_%d", &dev.alsaCard, &dev.alsaDevice);
    }
    c->a->outputs.push_back(dev);
    c->p->channels[i->name] = i->volume.channels;
    if (def) {
        c->a->volume = (float)pa_cvolume_avg(&i->volume) / PA_VOLUME_NORM;
        c->a->muted = i->mute;
    }
}
void sourceCb(pa_context*, const pa_source_info* i, int eol, void* d) {
    auto* c = (Collect*)d;
    if (eol || !i) { pa_threaded_mainloop_signal(c->p->ml, 0); return; }
    if (i->monitor_of_sink != PA_INVALID_INDEX) return;   // "Monitor of ..." loopbacks
    bool def = c->p->defSource == i->name;
    AudioDev dev{i->name, i->description ? i->description : i->name, def};
    auto prop = [&](const char* k) { const char* v = pa_proplist_gets(i->proplist, k); return v ? v : ""; };
    std::string card = prop("alsa.card"), pcmDev = prop("alsa.device");
    dev.alsaPath = prop("api.alsa.path");
    if (card.empty()) card = prop("api.alsa.card");
    if (pcmDev.empty()) pcmDev = prop("api.alsa.pcm.device");
    if (!card.empty() && !pcmDev.empty()) {
        dev.alsaCard = atoi(card.c_str());
        dev.alsaDevice = atoi(pcmDev.c_str());
    } else {
        sscanf(i->name, "sphere_alsa_in_%d_%d", &dev.alsaCard, &dev.alsaDevice);
    }
    c->a->inputs.push_back(dev);
    c->p->channels[i->name] = i->volume.channels;
    if (def) {
        c->a->inputVolume = (float)pa_cvolume_avg(&i->volume) / PA_VOLUME_NORM;
        c->a->inputMuted = i->mute;
    }
}
}  // namespace

// ---- ALSA: the hardware's playback devices
namespace {
bool endsWith(const std::string& s, const char* t) {
    size_t n = strlen(t);
    return s.size() >= n && s.compare(s.size() - n, n, t) == 0;
}
// the monitor's name from an HDMI / DisplayPort PCM's ELD (byte 4: its length, from byte 20)
std::string eldMonitor(snd_ctl_t* ctl, int dev) {
    snd_ctl_elem_id_t* id;
    snd_ctl_elem_info_t* info;
    snd_ctl_elem_value_t* val;
    snd_ctl_elem_id_alloca(&id);
    snd_ctl_elem_info_alloca(&info);
    snd_ctl_elem_value_alloca(&val);
    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_PCM);
    snd_ctl_elem_id_set_name(id, "ELD");
    snd_ctl_elem_id_set_device(id, dev);
    snd_ctl_elem_info_set_id(info, id);
    if (snd_ctl_elem_info(ctl, info) < 0 || snd_ctl_elem_info_get_type(info) != SND_CTL_ELEM_TYPE_BYTES) return "";
    unsigned n = snd_ctl_elem_info_get_count(info);
    snd_ctl_elem_value_set_id(val, id);
    if (n < 21 || snd_ctl_elem_read(ctl, val) < 0) return "";
    const auto* b = (const unsigned char*)snd_ctl_elem_value_get_bytes(val);
    unsigned len = b[4] & 0x1f;
    std::string name;
    for (unsigned k = 0; k < len && 20 + k < n; k++)
        if (b[20 + k] >= 0x20 && b[20 + k] < 0x7f) name += (char)b[20 + k];
    while (!name.empty() && name.back() == ' ') name.pop_back();
    return name;
}

std::vector<AlsaOutput> readAlsa(bool capture) {
    std::vector<AlsaOutput> out;
    int card = -1;
    while (snd_card_next(&card) == 0 && card >= 0) {
        std::string hw = "hw:" + std::to_string(card);
        snd_ctl_t* ctl = nullptr;
        if (snd_ctl_open(&ctl, hw.c_str(), SND_CTL_NONBLOCK) < 0) continue;
        snd_ctl_card_info_t* ci;
        snd_ctl_card_info_alloca(&ci);
        if (snd_ctl_card_info(ctl, ci) < 0) { snd_ctl_close(ctl); continue; }
        std::string cardId = snd_ctl_card_info_get_id(ci), cardName = snd_ctl_card_info_get_name(ci);
        std::string driver = snd_ctl_card_info_get_driver(ci);
        // jacks: "HDMI/DP,pcm=3 Jack", "Headphone Jack"
        std::map<int, bool> hdmiJack;
        int headphones = -1, mic = -1;
        snd_ctl_elem_list_t* list;
        snd_ctl_elem_list_alloca(&list);
        if (snd_ctl_elem_list(ctl, list) == 0) {
            unsigned count = snd_ctl_elem_list_get_count(list);
            if (snd_ctl_elem_list_alloc_space(list, count) == 0 && snd_ctl_elem_list(ctl, list) == 0) {
                for (unsigned k = 0; k < snd_ctl_elem_list_get_used(list); k++) {
                    std::string nm = snd_ctl_elem_list_get_name(list, k);
                    if (!endsWith(nm, " Jack")) continue;
                    snd_ctl_elem_id_t* id;
                    snd_ctl_elem_value_t* val;
                    snd_ctl_elem_id_alloca(&id);
                    snd_ctl_elem_value_alloca(&val);
                    snd_ctl_elem_list_get_id(list, k, id);
                    snd_ctl_elem_value_set_id(val, id);
                    if (snd_ctl_elem_read(ctl, val) < 0) continue;
                    bool on = snd_ctl_elem_value_get_boolean(val, 0);
                    int pcm = -1;
                    if (sscanf(nm.c_str(), "HDMI/DP,pcm=%d", &pcm) == 1) hdmiJack[pcm] = on;
                    else if (nm.find("Headphone") != std::string::npos) headphones = on;
                    else if (nm.find("Mic") != std::string::npos && nm.find("Phantom") == std::string::npos)
                        mic = std::max(mic, (int)on);   // "Mic Jack", "Headset Mic Jack"
                }
                snd_ctl_elem_list_free_space(list);
            }
        }
        int dev = -1;
        while (snd_ctl_pcm_next_device(ctl, &dev) == 0 && dev >= 0) {
            snd_pcm_info_t* pi;
            snd_pcm_info_alloca(&pi);
            snd_pcm_info_set_device(pi, dev);
            snd_pcm_info_set_subdevice(pi, 0);
            snd_pcm_info_set_stream(pi, capture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK);
            if (snd_ctl_pcm_info(ctl, pi) < 0) continue;   // the other direction only
            std::string pid = snd_pcm_info_get_id(pi), pname = snd_pcm_info_get_name(pi);
            if (auto p = pid.find(" (*)"); p != std::string::npos) pid.erase(p);
            if (pid.find("Deepbuffer") != std::string::npos) continue;   // the same speakers, a low-power path
            AlsaOutput o;
            o.card = card;
            o.device = dev;
            o.capture = capture;
            o.pcm = "hw:CARD=" + cardId + ",DEV=" + std::to_string(dev);
            if (capture) {
                if (pid.find("DMIC16k") != std::string::npos) continue;   // the same microphones at 16 kHz
                if (pid.find("DMIC") != std::string::npos) {
                    o.kind = AlsaOutput::BuiltInMic;
                    o.name = N_("Built-in Microphone");   // English (also the sound server's name); shown through tr()
                } else if (driver == "USB-Audio") {
                    o.kind = AlsaOutput::Usb;
                    o.name = cardName;
                    if (dev > 0) o.name += " " + std::to_string(dev + 1);
                } else if (pid.find("HDMI") != std::string::npos) {
                    continue;
                } else if (pid.find("Analog") != std::string::npos || pid.find("ALC") != std::string::npos) {
                    o.kind = AlsaOutput::MicJack;
                    o.name = N_("External Microphone");   // the mic / headset jack
                    if (mic >= 0) o.plugged = mic > 0;
                } else {
                    o.name = pname.empty() ? pid : pname;
                    o.detail = cardName;
                }
                out.push_back(o);
                continue;
            }
            bool hdmi = pid.find("HDMI") != std::string::npos || pname.find("HDMI") != std::string::npos ||
                        pid.find("DisplayPort") != std::string::npos || hdmiJack.count(dev);
            if (hdmi) {
                o.kind = AlsaOutput::Hdmi;
                o.name = !pname.empty() && pname != pid ? pname : pid;   // "HDMI 1"
                if (hdmiJack.count(dev)) o.plugged = hdmiJack[dev];
                o.detail = o.plugged ? eldMonitor(ctl, dev) : "";
            } else if (driver == "USB-Audio") {
                o.kind = AlsaOutput::Usb;
                o.name = cardName;
                if (dev > 0) o.name += " " + std::to_string(dev + 1);
            } else if (pid.find("Analog") != std::string::npos || pid.find("ALC") != std::string::npos ||
                       pid.find("Speaker") != std::string::npos || pid.find("Headphone") != std::string::npos) {
                o.kind = headphones > 0 ? AlsaOutput::Headphones : AlsaOutput::Speaker;
                o.name = headphones > 0 ? N_("Headphones") : N_("Speakers");   // English; shown through tr()
            } else {
                o.name = pname.empty() ? pid : pname;
                o.detail = cardName;
            }
            out.push_back(o);
        }
        snd_ctl_close(ctl);
    }
    return out;
}

// the module-alsa-sink / -source instances we loaded (found again on each pick)
struct ModQuery { pa_threaded_mainloop* ml; std::set<uint32_t>* mods; bool capture; };
void moduleCb(pa_context*, const pa_module_info* i, int eol, void* d) {
    auto* q = (ModQuery*)d;
    if (eol || !i) { pa_threaded_mainloop_signal(q->ml, 0); return; }
    const char* mod = q->capture ? "module-alsa-source" : "module-alsa-sink";
    const char* tag = q->capture ? "source_name=sphere_alsa_in_" : "sink_name=sphere_alsa_";
    if (i->name && !strcmp(i->name, mod) && i->argument && strstr(i->argument, tag)) q->mods->insert(i->index);
}
void loadedCb(pa_context*, uint32_t idx, void* d) {
    auto* p = (std::pair<pa_threaded_mainloop*, uint32_t*>*)d;
    *p->second = idx;
    pa_threaded_mainloop_signal(p->first, 0);
}
}  // namespace

// A device Velocity OS opened itself (module-alsa-sink on the raw PCM, when the sound server has no
// devices of its own) has no hardware mixer behind its volume: the sink's volume is software only, so
// the card's own controls would keep the sound down however high the slider goes (an HDA headphone
// output left at -28 dB). The controls on the way to this output go to 0 dB (never above) and on; the
// other analog output's switch goes off (as auto-mute would). Returns how many dB louder the path got.
// dry: only says what it would do (velocity-audio-probe).
static void pulseVolume(bool sink, float v);
float alsaHardwareGain(const AlsaOutput& o, bool dry) {
    if (o.card < 0 || o.kind == AlsaOutput::Hdmi) return 0;
    snd_mixer_t* m = nullptr;
    if (snd_mixer_open(&m, 0) < 0) return 0;
    std::string hw = "hw:" + std::to_string(o.card);
    if (snd_mixer_attach(m, hw.c_str()) < 0 || snd_mixer_selem_register(m, nullptr, nullptr) < 0 || snd_mixer_load(m) < 0) {
        snd_mixer_close(m);
        return 0;
    }
    const bool hp = o.kind == AlsaOutput::Headphones, spk = o.kind == AlsaOutput::Speaker;
    float gained = 0;
    for (snd_mixer_elem_t* e = snd_mixer_first_elem(m); e; e = snd_mixer_elem_next(e)) {
        if (!snd_mixer_selem_is_active(e) || snd_mixer_selem_get_index(e) != 0) continue;
        const std::string n = snd_mixer_selem_get_name(e);
        // 1: on this output's path, 2: the other analog output
        int role = n == "Master" || n == "PCM" || n == "Front" ? 1
                 : n == "Headphone" ? (hp ? 1 : spk ? 2 : 0)
                 : n == "Speaker" || n == "Bass Speaker" ? (spk ? 1 : hp ? 2 : 0) : 0;
        if (!role) continue;
        if (role == 2) {
            if (snd_mixer_selem_has_playback_switch(e)) {
                if (dry) fprintf(stderr, "[audio] %s: switch off\n", n.c_str());
                else snd_mixer_selem_set_playback_switch_all(e, 0);
            }
            continue;
        }
        if (snd_mixer_selem_has_playback_volume(e)) {
            long lo = 0, hi = 0, before = 0, after = 0;
            bool db = snd_mixer_selem_get_playback_dB_range(e, &lo, &hi) == 0 && hi > lo &&
                      snd_mixer_selem_get_playback_dB(e, SND_MIXER_SCHN_FRONT_LEFT, &before) == 0;
            if (db) {
                long target = lo <= 0 && hi >= 0 ? 0 : hi < 0 ? hi : lo;   // 0 dB, else the nearest to it
                if (dry) {
                    fprintf(stderr, "[audio] %s: %.2f dB -> %.2f dB\n", n.c_str(), before / 100.f, target / 100.f);
                    after = target;
                } else {
                    snd_mixer_selem_set_playback_dB_all(e, target, -1);
                    snd_mixer_selem_get_playback_dB(e, SND_MIXER_SCHN_FRONT_LEFT, &after);
                }
                gained += (after - before) / 100.f;
            } else {   // no dB scale: the top of the range
                long vlo = 0, vhi = 0;
                snd_mixer_selem_get_playback_volume_range(e, &vlo, &vhi);
                if (dry) fprintf(stderr, "[audio] %s: (no dB) -> %ld\n", n.c_str(), vhi);
                else snd_mixer_selem_set_playback_volume_all(e, vhi);
            }
        }
        if (snd_mixer_selem_has_playback_switch(e)) {
            if (dry) fprintf(stderr, "[audio] %s: switch on\n", n.c_str());
            else snd_mixer_selem_set_playback_switch_all(e, 1);
        }
    }
    snd_mixer_close(m);
    return gained;
}

// headless tests: VELOCITY_FAKE_VOLUME=1.5 pretends a sound server at that volume (the real one is never touched)
static float fakeVolume() {
    static float v = [] {
        const char* e = getenv("VELOCITY_FAKE_VOLUME");
        return e && *e ? (float)atof(e) : -1.f;
    }();
    return v;
}

void refreshAudio() {
    if (fakeVolume() >= 0) {
        if (!gAudio.ok) {
            gAudio.ok = true;
            gAudio.volume = fakeVolume();
            gAudio.inputVolume = 0.5f;
        }
        return;
    }
    Audio a;
    a.alsa = readAlsa(false);
    a.alsaIn = readAlsa(true);
    if (gPulse.connect()) {
        pa_threaded_mainloop_lock(gPulse.ml);
        gPulse.wait(pa_context_get_server_info(gPulse.ctx, serverCb, &gPulse));
        Collect c{&gPulse, &a, true};
        gPulse.wait(pa_context_get_sink_info_list(gPulse.ctx, sinkCb, &c));
        gPulse.wait(pa_context_get_source_info_list(gPulse.ctx, sourceCb, &c));
        pa_threaded_mainloop_unlock(gPulse.ml);
        a.ok = true;
    }
    for (auto& o : a.alsa)
        for (auto& d : a.outputs)
            if ((d.alsaCard == o.card && d.alsaDevice == o.device) || (!d.alsaPath.empty() && d.alsaPath == o.pcm)) {
                if (o.sink.empty() || d.isDefault) o.sink = d.name;
                o.active = o.active || d.isDefault;
            }
    for (auto& o : a.alsaIn)
        for (auto& d : a.inputs)
            if ((d.alsaCard == o.card && d.alsaDevice == o.device) || (!d.alsaPath.empty() && d.alsaPath == o.pcm)) {
                if (o.sink.empty() || d.isDefault) o.sink = d.name;
                o.active = o.active || d.isDefault;
            }
    gAudio = a;
    // our own ALSA sink plays: the card's hardware path at 0 dB (again when headphones go in or out)
    static std::string gained;
    for (auto& o : a.alsa) {
        if (!o.active || o.sink.rfind("sphere_alsa_", 0) != 0) continue;
        std::string key = o.pcm + "#" + std::to_string((int)o.kind);
        if (key == gained) break;
        gained = key;
        float db = alsaHardwareGain(o, false);
        // as loud as before right now: the software volume takes back what the hardware gained,
        // and the slider has the whole range above it
        if (db > 0.5f && a.volume > 0) {
            double cur = pa_sw_volume_to_dB((pa_volume_t)std::lround(a.volume * PA_VOLUME_NORM));
            float v = (float)pa_sw_volume_from_dB(cur - db) / PA_VOLUME_NORM;
            fprintf(stderr, "[audio] %s: hardware +%.1f dB, volume %.0f%% -> %.0f%%\n", o.name.c_str(), db, a.volume * 100, v * 100);
            pulseVolume(true, v);
        }
        break;
    }
}

static void pulseVolume(bool sink, float v) {
    if (fakeVolume() >= 0) {
        (sink ? gAudio.volume : gAudio.inputVolume) = std::clamp(v, 0.f, sink ? 2.f : 1.f);
        return;
    }
    if (!gPulse.connect()) return;
    const std::string& n = sink ? gPulse.defSink : gPulse.defSource;
    if (n.empty()) return;
    pa_cvolume cv;
    int ch = gPulse.channels.count(n) ? gPulse.channels[n] : 2;
    v = std::clamp(v, 0.f, sink ? 2.f : 1.f);   // output: up to 200% (callers keep to 100% unless the user allows more)
    pa_cvolume_set(&cv, ch > 0 ? ch : 2, (pa_volume_t)std::lround(v * PA_VOLUME_NORM));
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(sink ? pa_context_set_sink_volume_by_name(gPulse.ctx, n.c_str(), &cv, Pulse::signal, &gPulse)
                     : pa_context_set_source_volume_by_name(gPulse.ctx, n.c_str(), &cv, Pulse::signal, &gPulse));
    pa_threaded_mainloop_unlock(gPulse.ml);
    (sink ? gAudio.volume : gAudio.inputVolume) = v;
}
static void pulseMute(bool sink, bool m) {
    if (fakeVolume() >= 0) {
        (sink ? gAudio.muted : gAudio.inputMuted) = m;
        return;
    }
    if (!gPulse.connect()) return;
    const std::string& n = sink ? gPulse.defSink : gPulse.defSource;
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(sink ? pa_context_set_sink_mute_by_name(gPulse.ctx, n.c_str(), m, Pulse::signal, &gPulse)
                     : pa_context_set_source_mute_by_name(gPulse.ctx, n.c_str(), m, Pulse::signal, &gPulse));
    pa_threaded_mainloop_unlock(gPulse.ml);
    (sink ? gAudio.muted : gAudio.inputMuted) = m;
}
void setVolume(float v) {
    if (gAudio.muted && v > 0) pulseMute(true, false);
    pulseVolume(true, v);
}
void setMuted(bool m) { pulseMute(true, m); }
void setInputVolume(float v) { pulseVolume(false, v); }
void setInputMuted(bool m) { pulseMute(false, m); }
static void pulseDefault(bool sink, const std::string& name) {
    if (!gPulse.connect()) return;
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(sink ? pa_context_set_default_sink(gPulse.ctx, name.c_str(), Pulse::signal, &gPulse)
                     : pa_context_set_default_source(gPulse.ctx, name.c_str(), Pulse::signal, &gPulse));
    pa_threaded_mainloop_unlock(gPulse.ml);
    refreshAudio();
}
void setDefaultOutput(const std::string& n) { pulseDefault(true, n); }

// the module-alsa-sink (capture: -source) instances we loaded but `keep`'s
static void closeOurDevices(bool capture, const std::string& keep) {
    std::set<uint32_t> mods;
    ModQuery q{gPulse.ml, &mods, capture};
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(pa_context_get_module_info_list(gPulse.ctx, moduleCb, &q));
    pa_threaded_mainloop_unlock(gPulse.ml);
    // the kept one's module: its argument names the sink
    for (uint32_t m : mods) {
        bool isKeep = false;
        if (!keep.empty()) {
            struct K { pa_threaded_mainloop* ml; std::string keep; bool* yes; } k{gPulse.ml, (capture ? "source_name=" : "sink_name=") + keep, &isKeep};
            pa_threaded_mainloop_lock(gPulse.ml);
            gPulse.wait(pa_context_get_module_info(gPulse.ctx, m, [](pa_context*, const pa_module_info* i, int eol, void* d) {
                auto* k = (K*)d;
                if (!eol && i && i->argument) {
                    std::string a = i->argument;
                    size_t p = a.find(k->keep);
                    *k->yes = p != std::string::npos && (p + k->keep.size() == a.size() || a[p + k->keep.size()] == ' ');
                }
                pa_threaded_mainloop_signal(k->ml, 0);
            }, &k));
            pa_threaded_mainloop_unlock(gPulse.ml);
        }
        if (isKeep) continue;
        pa_threaded_mainloop_lock(gPulse.ml);
        gPulse.wait(pa_context_unload_module(gPulse.ctx, m, Pulse::signal, &gPulse));
        pa_threaded_mainloop_unlock(gPulse.ml);
    }
}

bool setAlsaOutput(const AlsaOutput& o, std::string* error) {
    if (!gPulse.connect()) {
        if (error) *error = tr("No sound server (PipeWire or PulseAudio) is running");
        return false;
    }
    if (!o.sink.empty()) {   // the server has it open already
        pulseDefault(true, o.sink);
        closeOurDevices(false, o.sink);
        refreshAudio();
        return true;
    }
    std::string sink = "sphere_alsa_" + std::to_string(o.card) + "_" + std::to_string(o.device);
    std::string desc = o.detail.empty() || o.kind != AlsaOutput::Hdmi ? o.name : o.name + " (" + o.detail + ")";
    for (char& c : desc)
        if (c == '"' || c == '\'' || c == '\\') c = ' ';
    std::string args = "device=" + o.pcm + " sink_name=" + sink + " sink_properties='device.description=\"" + desc +
                       "\" device.icon_name=" + (o.kind == AlsaOutput::Hdmi ? "video-display" : "audio-speakers") + "'";
    uint32_t idx = PA_INVALID_INDEX;
    std::pair<pa_threaded_mainloop*, uint32_t*> q{gPulse.ml, &idx};
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(pa_context_load_module(gPulse.ctx, "module-alsa-sink", args.c_str(), loadedCb, &q));
    pa_threaded_mainloop_unlock(gPulse.ml);
    if (idx == PA_INVALID_INDEX) {
        if (error) *error = trf("Couldn't open %1 (%2). Another app may be using it.", tr(o.name), o.pcm);
        return false;
    }
    // the new sink shows up a moment later
    for (int k = 0; k < 20; k++) {
        refreshAudio();
        bool there = std::any_of(gAudio.outputs.begin(), gAudio.outputs.end(), [&](const AudioDev& d) { return d.name == sink; });
        if (there) break;
        usleep(25000);
    }
    pulseDefault(true, sink);
    closeOurDevices(false, sink);
    refreshAudio();
    return true;
}

void restoreAlsaOutput(const std::string& pcm) {
    if (pcm.empty() || !gAudio.ok) return;
    bool realDefault = false;
    for (auto& d : gAudio.outputs)
        if (d.isDefault && d.name != "auto_null") realDefault = true;
    if (realDefault) return;
    for (auto& o : gAudio.alsa)
        if (o.pcm == pcm && o.sink.empty() && o.plugged) setAlsaOutput(o);
}
void setDefaultInput(const std::string& n) { pulseDefault(false, n); }

bool setAlsaInput(const AlsaInput& in, std::string* error) {
    if (!gPulse.connect()) {
        if (error) *error = tr("No sound server (PipeWire or PulseAudio) is running");
        return false;
    }
    if (!in.sink.empty()) {   // the server has it open already
        pulseDefault(false, in.sink);
        closeOurDevices(true, in.sink);
        refreshAudio();
        return true;
    }
    std::string src = "sphere_alsa_in_" + std::to_string(in.card) + "_" + std::to_string(in.device);
    std::string desc = in.name;
    for (char& c : desc)
        if (c == '"' || c == '\'' || c == '\\') c = ' ';
    std::string args = "device=" + in.pcm + " source_name=" + src + " source_properties='device.description=\"" + desc +
                       "\" device.icon_name=audio-input-microphone'";
    uint32_t idx = PA_INVALID_INDEX;
    std::pair<pa_threaded_mainloop*, uint32_t*> q{gPulse.ml, &idx};
    pa_threaded_mainloop_lock(gPulse.ml);
    gPulse.wait(pa_context_load_module(gPulse.ctx, "module-alsa-source", args.c_str(), loadedCb, &q));
    pa_threaded_mainloop_unlock(gPulse.ml);
    if (idx == PA_INVALID_INDEX) {
        if (error) *error = trf("Couldn't open %1 (%2). Another app may be using it.", tr(in.name), in.pcm);
        return false;
    }
    for (int k = 0; k < 20; k++) {   // the new source shows up a moment later
        refreshAudio();
        bool there = std::any_of(gAudio.inputs.begin(), gAudio.inputs.end(), [&](const AudioDev& d) { return d.name == src; });
        if (there) break;
        usleep(25000);
    }
    pulseDefault(false, src);
    closeOurDevices(true, src);
    refreshAudio();
    return true;
}

void restoreAlsaInput(const std::string& pcm) {
    if (pcm.empty() || !gAudio.ok) return;
    for (auto& d : gAudio.inputs)
        if (d.isDefault && d.name != "auto_null.monitor") return;   // a real input is the default already
    for (auto& i : gAudio.alsaIn)
        if (i.pcm == pcm && i.sink.empty() && i.plugged) setAlsaInput(i);
}

// ======================================= timedated / localed / hostnamed
static std::string unmangledDmi(const std::string& v, const char* file) {
    if (v.find('_') == std::string::npos) return v;
    std::ifstream f(std::string("/sys/class/dmi/id/") + file);
    std::string raw;
    std::getline(f, raw);
    while (!raw.empty() && (raw.back() == '\n' || raw.back() == ' ')) raw.pop_back();
    if (raw.size() != v.size()) return v;
    for (size_t i = 0; i < v.size(); i++)
        if (v[i] != raw[i] && v[i] != '_') return v;
    return raw;
}

void refreshMachine() {
    Machine m;
    m.kernel = sysinfo::kernel();
    m.hostname = sysinfo::hostname();
    if (GVariant* h = props(sysbus(), "org.freedesktop.hostname1", "/org/freedesktop/hostname1", "org.freedesktop.hostname1")) {
        m.hostname = vStr(h, "StaticHostname");
        if (m.hostname.empty()) m.hostname = vStr(h, "Hostname");
        m.prettyName = vStr(h, "PrettyHostname");
        m.chassis = vStr(h, "Chassis");
        m.os = vStr(h, "OperatingSystemPrettyName");
        m.vendor = vStr(h, "HardwareVendor");
        m.model = vStr(h, "HardwareModel");
        g_variant_unref(h);
    }
    // hostnamed takes the model from udev, which turns characters such as ( ) into _ ("Standard PC _Q35 +
    // ICH9, 2009_"): the firmware's own string, where it is the same but for those
    m.vendor = unmangledDmi(m.vendor, "sys_vendor");
    m.model = unmangledDmi(m.model, "product_name");
    if (GVariant* t = props(sysbus(), "org.freedesktop.timedate1", "/org/freedesktop/timedate1", "org.freedesktop.timedate1")) {
        m.timezone = vStr(t, "Timezone");
        m.ntp = vBool(t, "NTP");
        m.canNtp = vBool(t, "CanNTP");
        g_variant_unref(t);
    }
    if (GVariant* l = props(sysbus(), "org.freedesktop.locale1", "/org/freedesktop/locale1", "org.freedesktop.locale1")) {
        if (GVariant* loc = g_variant_lookup_value(l, "Locale", G_VARIANT_TYPE_STRING_ARRAY)) {
            gsize n = 0;
            const gchar** a = g_variant_get_strv(loc, &n);
            for (gsize i = 0; i < n; i++)
                if (!strncmp(a[i], "LANG=", 5)) m.locale = a[i] + 5;
            g_free(a);
            g_variant_unref(loc);
        }
        m.keymap = vStr(l, "X11Layout");
        if (m.keymap.empty()) m.keymap = vStr(l, "VConsoleKeymap");
        g_variant_unref(l);
    }
    gMachine = m;
}

void setNtp(bool on) {
    callAsync(sysbus(), "org.freedesktop.timedate1", "/org/freedesktop/timedate1", "org.freedesktop.timedate1", "SetNTP",
              g_variant_new("(bb)", on, TRUE), [](bool, const std::string&, GVariant*) { refreshMachine(); });
}
void setTimezone(const std::string& tz) {
    callAsync(sysbus(), "org.freedesktop.timedate1", "/org/freedesktop/timedate1", "org.freedesktop.timedate1", "SetTimezone",
              g_variant_new("(sb)", tz.c_str(), TRUE), [](bool, const std::string&, GVariant*) { refreshMachine(); });
}
std::vector<std::string> timezones() {
    std::vector<std::string> out;
    GVariant* r = call(sysbus(), "org.freedesktop.timedate1", "/org/freedesktop/timedate1", "org.freedesktop.timedate1",
                       "ListTimezones", nullptr, "(as)", true);
    if (!r) return out;
    GVariant* a = g_variant_get_child_value(r, 0);
    gsize n = 0;
    const gchar** s = g_variant_get_strv(a, &n);
    for (gsize i = 0; i < n; i++) out.push_back(s[i]);
    g_free(s);
    g_variant_unref(a);
    g_variant_unref(r);
    return out;
}
// ------------------------------------------------------------------ services and admin rights
// VELOCITY_FAKE_SERVICES=1 (headless tests): every service installed, unlocking always works, and switching only
// changes what is shown, so that tests never ask for a password or touch the real services
static bool fakeServices() {
    static const bool f = getenv("VELOCITY_FAKE_SERVICES") != nullptr;
    return f;
}
static std::map<std::string, bool>& fakeState() {
    static std::map<std::string, bool> m;
    return m;
}
static bool gFakeUnlocked = false;

void authorize(const std::string& action, bool interactive, std::function<void(bool)> done) {
    if (fakeServices()) {
        if (interactive) gFakeUnlocked = true;
        if (done) done(gFakeUnlocked);
        return;
    }
    GDBusConnection* c = sysbus();
    const char* me = c ? g_dbus_connection_get_unique_name(c) : nullptr;
    if (!me) { if (done) done(false); return; }
    GVariantBuilder subj;
    g_variant_builder_init(&subj, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&subj, "{sv}", "name", g_variant_new_string(me));
    GVariantBuilder details;
    g_variant_builder_init(&details, G_VARIANT_TYPE("a{ss}"));
    callAsync(c, "org.freedesktop.PolicyKit1", "/org/freedesktop/PolicyKit1/Authority", "org.freedesktop.PolicyKit1.Authority",
              "CheckAuthorization",
              g_variant_new("((sa{sv})sa{ss}us)", "system-bus-name", &subj, action.c_str(), &details, interactive ? 1u : 0u, ""),
              [done](bool ok, const std::string&, GVariant* r) {
                  gboolean yes = FALSE, challenge = FALSE;
                  if (ok && r) g_variant_get(r, "((bba{ss}))", &yes, &challenge, nullptr);
                  if (done) done(ok && yes);
              },
              10 * 60 * 1000);   // as long as the password dialog may stay open
}

void revokeAuthorizations() {
    if (fakeServices()) { gFakeUnlocked = false; return; }
    const char* sid = getenv("XDG_SESSION_ID");
    if (!sid || !*sid) return;
    GVariantBuilder subj;
    g_variant_builder_init(&subj, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&subj, "{sv}", "session-id", g_variant_new_string(sid));
    callAsync(sysbus(), "org.freedesktop.PolicyKit1", "/org/freedesktop/PolicyKit1/Authority", "org.freedesktop.PolicyKit1.Authority",
              "RevokeTemporaryAuthorizations", g_variant_new("((sa{sv}))", "unix-session", &subj), nullptr);
}

std::vector<Service> services(const std::vector<std::vector<std::string>>& names) {
    std::vector<Service> out(names.size());
    if (fakeServices()) {
        for (size_t i = 0; i < names.size(); i++) {
            if (names[i].empty()) continue;
            out[i].unit = names[i][0];
            out[i].installed = true;
            auto it = fakeState().find(out[i].unit);
            out[i].active = out[i].enabled = it != fakeState().end() ? it->second : i % 2 == 0;
        }
        return out;
    }
    // one systemctl for them all: each name, and the socket of the same name
    std::string cmd = "systemctl show -p Id,LoadState,ActiveState,UnitFileState --";
    for (auto& ns : names)
        for (auto& n : ns) {
            std::string base = n.substr(0, n.rfind('.'));
            cmd += " '" + n + "' '" + base + ".socket'";
        }
    std::map<std::string, std::map<std::string, std::string>> units;   // id -> properties
    {
        std::map<std::string, std::string> cur;
        auto flush = [&] {
            if (cur.count("Id")) units[cur["Id"]] = cur;
            cur.clear();
        };
        std::string text = sysinfo::runCommand("/", cmd + " 2>/dev/null");
        size_t a = 0;
        while (a <= text.size()) {
            size_t e = text.find('\n', a);
            if (e == std::string::npos) e = text.size();
            std::string line = text.substr(a, e - a);
            if (line.empty()) flush();
            else if (size_t eq = line.find('='); eq != std::string::npos) cur[line.substr(0, eq)] = line.substr(eq + 1);
            a = e + 1;
        }
        flush();
    }
    auto loaded = [&](const std::string& u) { auto it = units.find(u); return it != units.end() && it->second["LoadState"] == "loaded"; };
    auto on = [&](const std::string& u, const char* k, std::initializer_list<const char*> vals) {
        auto it = units.find(u);
        if (it == units.end()) return false;
        for (const char* v : vals)
            if (it->second[k] == v) return true;
        return false;
    };
    for (size_t i = 0; i < names.size(); i++) {
        Service& s = out[i];
        for (auto& n : names[i]) {
            if (!loaded(n)) continue;
            s.unit = n;
            s.installed = true;
            s.active = on(n, "ActiveState", {"active", "activating", "reloading"});
            s.enabled = on(n, "UnitFileState", {"enabled", "enabled-runtime", "alias"});
            std::string sock = n.substr(0, n.rfind('.')) + ".socket";
            if (sock != n && loaded(sock)) {
                s.sockets.push_back(sock);
                s.active |= on(sock, "ActiveState", {"active", "listening"});
                s.enabled |= on(sock, "UnitFileState", {"enabled", "enabled-runtime"});
            }
            break;
        }
        if (!s.installed && !names[i].empty()) s.unit = names[i][0];
    }
    return out;
}

// stop units[i..], then disable them all
static void stopUnits(std::vector<std::string> units, size_t i, Done done) {
    const char* SD = "org.freedesktop.systemd1";
    const char* P = "/org/freedesktop/systemd1";
    const char* M = "org.freedesktop.systemd1.Manager";
    if (i == units.size()) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        for (auto& u : units) g_variant_builder_add(&b, "s", u.c_str());
        callAsync(sysbus(), SD, P, M, "DisableUnitFiles", g_variant_new("(asb)", &b, FALSE),
                  [done](bool ok, const std::string& e, GVariant*) {
                      callAsync(sysbus(), "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                                "org.freedesktop.systemd1.Manager", "Reload", nullptr, nullptr);
                      if (done) done(ok, e);
                  });
        return;
    }
    std::string u = units[i];
    callAsync(sysbus(), SD, P, M, "StopUnit", g_variant_new("(ss)", u.c_str(), "replace"),
              [units = std::move(units), i, done](bool ok, const std::string& e, GVariant*) {
                  if (!ok) { if (done) done(false, e); return; }
                  stopUnits(units, i + 1, done);
              });
}

void setService(const Service& s, bool on, Done done) {
    if (fakeServices()) {
        if (!gFakeUnlocked) { if (done) done(false, "Not authorized"); return; }
        fakeState()[s.unit] = on;
        if (done) done(true, "");
        return;
    }
    const char* SD = "org.freedesktop.systemd1";
    const char* P = "/org/freedesktop/systemd1";
    const char* M = "org.freedesktop.systemd1.Manager";
    auto files = [](const std::vector<std::string>& us) {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
        for (auto& u : us) g_variant_builder_add(&b, "s", u.c_str());
        return g_variant_builder_end(&b);
    };
    std::string unit = s.unit;
    if (on) {   // enable (so that it starts at boot), reload, start
        callAsync(sysbus(), SD, P, M, "EnableUnitFiles", g_variant_new("(@asbb)", files({unit}), FALSE, FALSE),
                  [=](bool ok, const std::string& e, GVariant*) {
                      if (!ok) { if (done) done(false, e); return; }
                      callAsync(sysbus(), SD, P, M, "Reload", nullptr, [=](bool, const std::string&, GVariant*) {
                          callAsync(sysbus(), SD, P, M, "StartUnit", g_variant_new("(ss)", unit.c_str(), "replace"),
                                    [=](bool ok2, const std::string& e2, GVariant*) { if (done) done(ok2, e2); });
                      });
                  });
        return;
    }
    // off: stop the sockets first (a socket would start the service again), then the service; disable them all
    std::vector<std::string> all = s.sockets;
    all.push_back(unit);
    stopUnits(all, 0, std::move(done));
}

void setHostname(const std::string& name, Done done) {
    // pretty name as typed; static name reduced to a valid host name
    std::string host;
    for (char c : name) {
        if (isalnum((unsigned char)c)) host += (char)tolower((unsigned char)c);
        else if ((c == ' ' || c == '-' || c == '_') && !host.empty() && host.back() != '-') host += '-';
    }
    while (!host.empty() && host.back() == '-') host.pop_back();
    if (host.empty()) { if (done) done(false, tr("Invalid name")); return; }
    callAsync(sysbus(), "org.freedesktop.hostname1", "/org/freedesktop/hostname1", "org.freedesktop.hostname1", "SetPrettyHostname",
              g_variant_new("(sb)", name.c_str(), TRUE), [host, done](bool ok, const std::string& e, GVariant*) {
                  if (!ok) { if (done) done(false, e); return; }
                  callAsync(sysbus(), "org.freedesktop.hostname1", "/org/freedesktop/hostname1", "org.freedesktop.hostname1",
                            "SetStaticHostname", g_variant_new("(sb)", host.c_str(), TRUE),
                            [done](bool ok2, const std::string& e2, GVariant*) {
                                refreshMachine();
                                if (done) done(ok2, e2);
                            });
              });
}

// ======================================================= AccountsService
static bool fakeUsers() {
    static const bool f = getenv("VELOCITY_FAKE_USERS") != nullptr;
    return f;
}
static std::vector<User>& fakeUserList() {
    static std::vector<User> v = [] {
        std::vector<User> u(2);
        u[0].login = sysinfo::username();
        const char* nm = getenv("VELOCITY_FAKE_NAME");   // the README's screenshots: a neutral name
        u[0].name = nm && *nm ? nm : "Ari Kami";
        u[0].admin = u[0].current = true;
        u[0].uid = getuid();
        u[0].home = "/home/" + u[0].login;
        u[0].shell = "/bin/bash";
        u[0].lastLogin = time(nullptr) - 3600;
        u[0].path = "/fake/" + u[0].login;
        u[1].login = "somchai";
        u[1].name = "Somchai Jaidee";
        u[1].uid = 1001;
        u[1].home = "/home/somchai";
        u[1].shell = "/bin/bash";
        u[1].lastLogin = time(nullptr) - 86400 * 3;
        u[1].path = "/fake/somchai";
        return u;
    }();
    return v;
}

void refreshUsers() {
    gUsers.clear();
    if (fakeUsers()) {
        gUsers = fakeUserList();
        return;
    }
    const char* AS = "org.freedesktop.Accounts";
    std::vector<std::string> ps;
    if (GVariant* r = call(sysbus(), AS, "/org/freedesktop/Accounts", AS, "ListCachedUsers", nullptr, "(ao)", true)) {
        ps = paths(r);
        g_variant_unref(r);
    }
    if (GVariant* r = call(sysbus(), AS, "/org/freedesktop/Accounts", AS, "FindUserById",
                           g_variant_new("(x)", (gint64)getuid()), "(o)", true)) {
        const char* p;
        g_variant_get(r, "(&o)", &p);
        if (std::find(ps.begin(), ps.end(), p) == ps.end()) ps.insert(ps.begin(), p);
        g_variant_unref(r);
    }
    for (auto& p : ps) {
        GVariant* u = props(sysbus(), AS, p.c_str(), "org.freedesktop.Accounts.User");
        if (!u) continue;
        User x;
        x.login = vStr(u, "UserName");
        x.name = vStr(u, "RealName");
        x.icon = vStr(u, "IconFile");
        x.admin = (int)vNum(u, "AccountType") == 1;
        x.uid = (uint64_t)vNum(u, "Uid");
        x.current = x.uid == getuid();
        x.path = p;
        x.home = vStr(u, "HomeDirectory");
        x.shell = vStr(u, "Shell");
        x.locked = vBool(u, "Locked");
        x.autoLogin = vBool(u, "AutomaticLogin");
        x.passwordMode = (int)vNum(u, "PasswordMode");
        x.lastLogin = (int64_t)vNum(u, "LoginTime");
        if (vBool(u, "SystemAccount")) x.login.clear();   // not one of the people
        if (access(x.icon.c_str(), R_OK) != 0) x.icon.clear();
        g_variant_unref(u);
        if (!x.login.empty()) gUsers.push_back(x);
    }
    std::stable_sort(gUsers.begin(), gUsers.end(), [](const User& a, const User& b) { return a.current > b.current; });
}

const char* const kUserAdminAction = "org.freedesktop.accounts.user-administration";

bool usersManageable() {
    if (fakeUsers()) return true;
    GVariant* r = call(sysbus(), "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                       g_variant_new("(s)", "org.freedesktop.Accounts"), "(b)", true);
    gboolean has = FALSE;
    if (r) {
        g_variant_get(r, "(b)", &has);
        g_variant_unref(r);
    }
    return has;
}

std::string checkLogin(const std::string& login) {
    if (login.empty()) return tr("Enter an account name.");
    if (login.size() > 32) return tr("The account name is too long (32 characters at most).");
    if (!(login[0] >= 'a' && login[0] <= 'z') && login[0] != '_')
        return tr("The account name must start with a lowercase letter.");
    for (char c : login)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return tr("Use only lowercase letters, digits, - and _ in the account name.");
    bool taken = getpwnam(login.c_str()) != nullptr || getgrnam(login.c_str()) != nullptr;
    if (fakeUsers()) {
        taken = false;
        for (auto& u : fakeUserList()) taken |= u.login == login;
    }
    if (taken) return tr("This account name is already taken.");
    return "";
}

// "Somchai Jaidee" -> "somchai"; Thai or other scripts give nothing to go on: "user", then numbered
std::string suggestLogin(const std::string& fullName) {
    std::string out;
    for (char c : fullName) {
        if (c == ' ' && !out.empty()) break;
        if (c >= 'A' && c <= 'Z') out += (char)(c - 'A' + 'a');
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
    }
    if (out.empty() || !(out[0] >= 'a' && out[0] <= 'z')) out = "user" + out;
    std::string base = out;
    for (int n = 2; !checkLogin(out).empty() && n < 100; n++) out = base + std::to_string(n);
    return out;
}

// SetPassword wants it hashed: yescrypt (libxcrypt), else SHA-512
static std::string hashPassword(const std::string& pw) {
    char* salt = crypt_gensalt_ra("$y$", 0, nullptr, 0);
    if (!salt) salt = crypt_gensalt_ra("$6$", 0, nullptr, 0);
    if (!salt) return "";
    struct crypt_data* cd = (struct crypt_data*)calloc(1, sizeof(struct crypt_data));
    const char* h = cd ? crypt_r(pw.c_str(), salt, cd) : nullptr;
    std::string out = h && h[0] != '*' ? h : "";
    free(cd);
    free(salt);
    return out;
}

static User* fakeUser(const User& u) {
    for (auto& x : fakeUserList())
        if (x.login == u.login) return &x;
    return nullptr;
}

// one AccountsService call on a user; polkit asks when it has to (interactive)
static void userCall(const User& u, const char* method, GVariant* args, Done done) {
    callAsync(sysbus(), "org.freedesktop.Accounts", u.path.c_str(), "org.freedesktop.Accounts.User", method, args,
              [done](bool ok, const std::string& e, GVariant*) {
                  refreshUsers();
                  if (done) done(ok, ok ? "" : e);
              });
}

void createUser(const std::string& login, const std::string& fullName, bool admin, const std::string& password, Done done) {
    if (std::string why = checkLogin(login); !why.empty()) { if (done) done(false, why); return; }
    if (fakeUsers()) {
        User u;
        u.login = login;
        u.name = fullName;
        u.admin = admin;
        u.uid = 1000 + fakeUserList().size();
        u.home = "/home/" + login;
        u.shell = "/bin/bash";
        u.path = "/fake/" + login;
        u.passwordMode = password.empty() ? 1 : 0;
        fakeUserList().push_back(u);
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    std::string hash = password.empty() ? "" : hashPassword(password);
    if (!password.empty() && hash.empty()) { if (done) done(false, tr("The password couldn't be encrypted.")); return; }
    callAsync(sysbus(), "org.freedesktop.Accounts", "/org/freedesktop/Accounts", "org.freedesktop.Accounts", "CreateUser",
              g_variant_new("(ssi)", login.c_str(), fullName.c_str(), admin ? 1 : 0),
              [hash, done](bool ok, const std::string& e, GVariant* r) {
                  if (!ok || !r) {
                      refreshUsers();
                      if (done) done(false, e);
                      return;
                  }
                  const char* p = nullptr;
                  g_variant_get(r, "(&o)", &p);
                  User u;
                  u.path = p ? p : "";
                  if (hash.empty()) {   // no password yet: they choose one when they first log in
                      userCall(u, "SetPasswordMode", g_variant_new("(i)", 1), done);
                      return;
                  }
                  userCall(u, "SetPassword", g_variant_new("(ss)", hash.c_str(), ""), done);
              });
}

void deleteUser(const User& u, bool removeHome, Done done) {
    if (u.current) { if (done) done(false, tr("You can't delete the account you are using.")); return; }
    if (fakeUsers()) {
        auto& v = fakeUserList();
        v.erase(std::remove_if(v.begin(), v.end(), [&](const User& x) { return x.login == u.login; }), v.end());
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    callAsync(sysbus(), "org.freedesktop.Accounts", "/org/freedesktop/Accounts", "org.freedesktop.Accounts", "DeleteUser",
              g_variant_new("(xb)", (gint64)u.uid, removeHome), [done](bool ok, const std::string& e, GVariant*) {
                  refreshUsers();
                  if (done) done(ok, ok ? "" : e);
              });
}

void setUserName(const User& u, const std::string& fullName, Done done) {
    if (fakeUsers()) { if (User* x = fakeUser(u)) x->name = fullName; refreshUsers(); if (done) done(true, ""); return; }
    userCall(u, "SetRealName", g_variant_new("(s)", fullName.c_str()), done);
}

void setUserAdmin(const User& u, bool admin, Done done) {
    if (!admin) {   // someone must stay an administrator
        int admins = 0;
        for (auto& x : gUsers) admins += x.admin && !x.locked;
        if (u.admin && admins <= 1) { if (done) done(false, tr("This is the only administrator: make another user an administrator first.")); return; }
    }
    if (fakeUsers()) { if (User* x = fakeUser(u)) x->admin = admin; refreshUsers(); if (done) done(true, ""); return; }
    userCall(u, "SetAccountType", g_variant_new("(i)", admin ? 1 : 0), done);
}

void setUserPassword(const User& u, const std::string& password, Done done) {
    if (fakeUsers()) { if (User* x = fakeUser(u)) x->passwordMode = 0; refreshUsers(); if (done) done(true, ""); return; }
    std::string hash = hashPassword(password);
    if (hash.empty()) { if (done) done(false, tr("The password couldn't be encrypted.")); return; }
    userCall(u, "SetPassword", g_variant_new("(ss)", hash.c_str(), ""), done);
}

void setUserLocked(const User& u, bool locked, Done done) {
    if (u.current && locked) { if (done) done(false, tr("You can't turn off the account you are using.")); return; }
    if (fakeUsers()) { if (User* x = fakeUser(u)) x->locked = locked; refreshUsers(); if (done) done(true, ""); return; }
    userCall(u, "SetLocked", g_variant_new("(b)", locked), done);
}

void setUserAutoLogin(const User& u, bool on, Done done) {
    if (fakeUsers()) {
        for (auto& x : fakeUserList()) x.autoLogin = on && x.login == u.login;
        refreshUsers();
        if (done) done(true, "");
        return;
    }
    userCall(u, "SetAutomaticLogin", g_variant_new("(b)", on), done);
}

void setUserIcon(const User& u, const std::string& file, Done done) {
    if (fakeUsers()) { if (User* x = fakeUser(u)) x->icon = file; refreshUsers(); if (done) done(true, ""); return; }
    userCall(u, "SetIconFile", g_variant_new("(s)", file.c_str()), done);
}

std::vector<std::string> userGroups(const User& u) {
    std::vector<std::string> out;
    if (fakeUsers()) {
        out = {u.login, "users"};
        if (u.admin) out.push_back("wheel");
        return out;
    }
    struct passwd* pw = getpwnam(u.login.c_str());
    if (!pw) return out;
    int n = 64;
    std::vector<gid_t> gs(n);
    if (getgrouplist(u.login.c_str(), pw->pw_gid, gs.data(), &n) < 0) {
        gs.resize(n);
        getgrouplist(u.login.c_str(), pw->pw_gid, gs.data(), &n);
    }
    for (int i = 0; i < n; i++)
        if (struct group* g = getgrgid(gs[i])) out.push_back(g->gr_name);
    return out;
}

// passwd on a pseudo-terminal (it reads the passwords from one), in a thread; the answer comes back on
// the UI thread (pump()). Prompts are read in the C locale.
void changeOwnPassword(const std::string& current, const std::string& fresh, Done done) {
    if (fakeUsers()) {
        bool ok = current == "old";   // tests: "old" is the current password
        if (done) done(ok, ok ? "" : tr("The current password is not correct."));
        return;
    }
    struct Job { std::string cur, fresh; Done done; bool ok = false; std::string err; };
    auto* job = new Job{current, fresh, std::move(done)};
    std::thread([job] {
        int master = -1;
        pid_t pid = forkpty(&master, nullptr, nullptr, nullptr);
        if (pid == 0) {
            setenv("LC_ALL", "C", 1);
            execlp("passwd", "passwd", (char*)nullptr);
            _exit(127);
        }
        std::string out;
        int stage = 0;   // 0 current, 1 new, 2 again
        size_t answered = 0;
        if (pid > 0) {
            char buf[512];
            for (;;) {
                pollfd pf{master, POLLIN, 0};
                if (poll(&pf, 1, 20000) <= 0) break;
                ssize_t n = read(master, buf, sizeof buf);
                if (n <= 0) break;
                out.append(buf, (size_t)n);
                // what came since the last answer, ending in "...: " = a prompt
                std::string low = out.substr(answered);
                while (!low.empty() && (low.back() == ' ' || low.back() == '\r')) low.pop_back();
                if (low.empty() || low.back() != ':') continue;
                for (char& c : low) c = (char)tolower((unsigned char)c);
                std::string line;
                if (low.find("current") != std::string::npos || (stage == 0 && low.find("password") != std::string::npos &&
                                                                 low.find("new") == std::string::npos))
                    line = job->cur, stage = 1;
                else if (low.find("retype") != std::string::npos || low.find("again") != std::string::npos)
                    line = job->fresh, stage = 3;
                else if (low.find("new") != std::string::npos)
                    line = job->fresh, stage = 2;
                else
                    continue;
                line += "\n";
                if (write(master, line.data(), line.size()) < 0) break;
                out += "\n";
                answered = out.size();
            }
            int st = 0;
            waitpid(pid, &st, 0);
            job->ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
            close(master);
        }
        if (!job->ok) {
            // the last thing passwd said that isn't a prompt
            std::istringstream in(out);
            std::string l, last;
            while (std::getline(in, l)) {
                while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
                if (!l.empty() && l.back() != ':') last = l;
            }
            std::string low = out;   // everything it said: the reason comes before "password unchanged"
            for (char& c : low) c = (char)tolower((unsigned char)c);
            if (low.find("do not match") != std::string::npos)
                job->err = tr("The new passwords don't match.");
            else if (low.find("authentication token manipulation") != std::string::npos || low.find("authentication failure") != std::string::npos)
                job->err = tr("The current password is not correct.");
            else if (low.find("bad password") != std::string::npos || low.find("too short") != std::string::npos ||
                     low.find("dictionary") != std::string::npos || low.find("palindrome") != std::string::npos ||
                     low.find("simplistic") != std::string::npos)
                job->err = tr("The new password is too simple: make it longer, or mix letters, digits and symbols.");
            else
                job->err = last.empty() ? tr("The password couldn't be changed.") : last;
        }
        g_idle_add([](gpointer d) -> gboolean {
            auto* j = static_cast<Job*>(d);
            if (j->done) j->done(j->ok, j->err);
            delete j;
            return G_SOURCE_REMOVE;
        }, job);
    }).detach();
}

// ============================================================== storage
static void refreshVolumes() {
    gVolumes.clear();
    FILE* f = setmntent("/proc/self/mounts", "r");
    if (!f) return;
    std::set<std::string> seen;
    while (mntent* m = getmntent(f)) {
        std::string dev = m->mnt_fsname, dir = m->mnt_dir, type = m->mnt_type;
        if (dev.rfind("/dev/", 0) != 0 || dev.rfind("/dev/loop", 0) == 0) continue;   // real disks only (no snaps)
        if (dir.rfind("/boot", 0) == 0 || dir.rfind("/snap", 0) == 0 || dir.rfind("/var/snap", 0) == 0) continue;
        if (!seen.insert(dev).second) continue;
        struct statvfs s {};
        if (statvfs(dir.c_str(), &s) != 0 || s.f_blocks == 0) continue;
        gVolumes.push_back({dir, dev, type, (uint64_t)s.f_blocks * s.f_frsize, (uint64_t)s.f_bavail * s.f_frsize});
    }
    endmntent(f);
}

// ========================================================== login items
static std::string desktopValue(const std::string& file, const char* key) {
    std::ifstream f(file);
    std::string line, k = std::string(key) + "=";
    bool inEntry = false;
    while (std::getline(f, line)) {
        if (!line.empty() && line[0] == '[') inEntry = line == "[Desktop Entry]";
        else if (inEntry && line.rfind(k, 0) == 0) return line.substr(k.size());
    }
    return "";
}
static std::string userAutostart() {
    const char* x = getenv("XDG_CONFIG_HOME");
    return (x && *x ? std::string(x) : sysinfo::homeDir() + "/.config") + "/autostart";
}
static void refreshLoginItems() {
    gLogin.clear();
    std::map<std::string, std::string> files;   // id -> winning file (user overrides system)
    std::error_code ec;
    for (const char* dir : {"/etc/xdg/autostart"})
        for (auto& e : fs::directory_iterator(dir, ec))
            if (e.path().extension() == ".desktop") files[e.path().filename()] = e.path();
    for (auto& e : fs::directory_iterator(userAutostart(), ec))
        if (e.path().extension() == ".desktop") files[e.path().filename()] = e.path();
    for (auto& [id, file] : files) {
        if (desktopValue(file, "NoDisplay") == "true") continue;
        std::string only = desktopValue(file, "OnlyShowIn");
        if (!only.empty() && only.find("GNOME") == std::string::npos) continue;
        LoginItem li;
        li.id = id;
        li.name = desktopValue(file, "Name");
        li.exec = desktopValue(file, "Exec");
        li.enabled = desktopValue(file, "Hidden") != "true" && desktopValue(file, "X-GNOME-Autostart-enabled") != "false";
        if (!li.name.empty()) gLogin.push_back(li);
    }
    std::sort(gLogin.begin(), gLogin.end(), [](const LoginItem& a, const LoginItem& b) { return a.name < b.name; });
}
void setLoginItemEnabled(const std::string& id, bool on) {
    // copy the system entry into the user's autostart dir and flip Hidden
    std::string user = userAutostart() + "/" + id, src = user;
    if (access(user.c_str(), R_OK) != 0) src = "/etc/xdg/autostart/" + id;
    std::ifstream in(src);
    std::string line, out;
    bool inEntry = false, wrote = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') {
            if (inEntry && !wrote) { out += std::string("Hidden=") + (on ? "false" : "true") + "\n"; wrote = true; }
            inEntry = line == "[Desktop Entry]";
        } else if (inEntry && (line.rfind("Hidden=", 0) == 0 || line.rfind("X-GNOME-Autostart-enabled=", 0) == 0)) {
            if (line.rfind("Hidden=", 0) == 0) { out += std::string("Hidden=") + (on ? "false" : "true") + "\n"; wrote = true; }
            continue;
        }
        out += line + "\n";
    }
    if (inEntry && !wrote) out += std::string("Hidden=") + (on ? "false" : "true") + "\n";
    std::error_code ec;
    fs::create_directories(userAutostart(), ec);
    std::ofstream(user) << out;
    refreshLoginItems();
}

// ============================================================= printers
static std::string run(const std::string& cmd) {
    std::string out;
    if (FILE* p = popen(cmd.c_str(), "r")) {
        char buf[512];
        while (fgets(buf, sizeof buf, p)) out += buf;
        pclose(p);
    }
    return out;
}
void refreshPrinters() {
    gPrinters.clear();
    std::string def = run("LC_ALL=C lpstat -d 2>/dev/null");
    auto c = def.find(": ");
    std::string defName = c == std::string::npos ? "" : def.substr(c + 2);
    while (!defName.empty() && (defName.back() == '\n' || defName.back() == ' ')) defName.pop_back();
    std::string all = run("LC_ALL=C lpstat -p 2>/dev/null");
    size_t pos = 0;
    while ((pos = all.find("printer ", pos)) != std::string::npos) {
        size_t e = all.find('\n', pos);
        std::string line = all.substr(pos + 8, e - pos - 8);
        std::string name = line.substr(0, line.find(' '));
        // English (kept in Printer::state); shown through tr()
        std::string state = line.find("idle") != std::string::npos ? N_("Idle")
                          : line.find("printing") != std::string::npos ? N_("Printing")
                          : line.find("disabled") != std::string::npos ? N_("Paused") : N_("Ready");
        gPrinters.push_back({name, state, name == defName});
        pos = e == std::string::npos ? all.size() : e;
    }
}
void setDefaultPrinter(const std::string& name) {
    std::string safe;
    for (char ch : name)
        if (isalnum((unsigned char)ch) || ch == '_' || ch == '-' || ch == '.') safe += ch;
    if (safe.empty()) return;
    run("lpoptions -d '" + safe + "' >/dev/null 2>&1");
    refreshPrinters();
}

// ============================================================ GSettings
static GSettings* gs(const char* schema) {
    static std::map<std::string, GSettings*> cache;
    auto it = cache.find(schema);
    if (it != cache.end()) return it->second;
    GSettings* s = nullptr;
    if (GSettingsSchemaSource* src = g_settings_schema_source_get_default())
        if (GSettingsSchema* sc = g_settings_schema_source_lookup(src, schema, TRUE)) {
            g_settings_schema_unref(sc);
            s = g_settings_new(schema);
        }
    cache[schema] = s;
    return s;
}
static GSettingsSchemaKey* gsKey(const char* schema, const char* key) {
    GSettings* s = gs(schema);
    if (!s) return nullptr;
    GSettingsSchema* sc = nullptr;
    g_object_get(s, "settings-schema", &sc, nullptr);
    GSettingsSchemaKey* k = sc && g_settings_schema_has_key(sc, key) ? g_settings_schema_get_key(sc, key) : nullptr;
    if (sc) g_settings_schema_unref(sc);
    return k;
}
bool gsHas(const char* schema, const char* key) {
    GSettingsSchemaKey* k = gsKey(schema, key);
    if (k) g_settings_schema_key_unref(k);
    return k != nullptr;
}
bool gsBool(const char* schema, const char* key, bool def) { return gsHas(schema, key) ? g_settings_get_boolean(gs(schema), key) : def; }
void gsWatch(const char* schema, std::function<void()> fn) {
    GSettings* s = gs(schema);
    if (!s) return;
    using Fn = std::function<void()>;
    g_signal_connect_data(
        s, "changed", G_CALLBACK(+[](GSettings*, const char*, gpointer d) { (*static_cast<Fn*>(d))(); }), new Fn(std::move(fn)),
        [](gpointer d, GClosure*) { delete static_cast<Fn*>(d); }, (GConnectFlags)0);
}
void gsSetBool(const char* schema, const char* key, bool v) {
    if (!gsHas(schema, key)) return;
    g_settings_set_boolean(gs(schema), key, v);
    g_settings_sync();
}
int gsInt(const char* schema, const char* key, int def) {
    GSettingsSchemaKey* k = gsKey(schema, key);
    if (!k) return def;
    const GVariantType* t = g_settings_schema_key_get_value_type(k);
    int r = g_variant_type_equal(t, G_VARIANT_TYPE_UINT32) ? (int)g_settings_get_uint(gs(schema), key)
          : g_variant_type_equal(t, G_VARIANT_TYPE_INT32) ? g_settings_get_int(gs(schema), key) : def;
    g_settings_schema_key_unref(k);
    return r;
}
void gsSetInt(const char* schema, const char* key, int v) {
    GSettingsSchemaKey* k = gsKey(schema, key);
    if (!k) return;
    const GVariantType* t = g_settings_schema_key_get_value_type(k);
    if (g_variant_type_equal(t, G_VARIANT_TYPE_UINT32)) g_settings_set_uint(gs(schema), key, (guint)std::max(0, v));
    else if (g_variant_type_equal(t, G_VARIANT_TYPE_INT32)) g_settings_set_int(gs(schema), key, v);
    g_settings_schema_key_unref(k);
    g_settings_sync();
}
double gsDouble(const char* schema, const char* key, double def) { return gsHas(schema, key) ? g_settings_get_double(gs(schema), key) : def; }
void gsSetDouble(const char* schema, const char* key, double v) {
    if (!gsHas(schema, key)) return;
    g_settings_set_double(gs(schema), key, v);
    g_settings_sync();
}
std::string gsString(const char* schema, const char* key, const std::string& def) {
    if (!gsHas(schema, key)) return def;
    GVariant* v = g_settings_get_value(gs(schema), key);
    std::string r = g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ? g_variant_get_string(v, nullptr) : def;
    g_variant_unref(v);
    return r;
}
void gsSetString(const char* schema, const char* key, const std::string& v) {
    if (!gsHas(schema, key)) return;
    g_settings_set_value(gs(schema), key, g_variant_new_string(v.c_str()));
    g_settings_sync();
}
void gsReset(const char* schema, const char* key) {
    if (!gsHas(schema, key)) return;
    g_settings_reset(gs(schema), key);
    g_settings_sync();
}
bool gsUserSet(const char* schema, const char* key) {
    if (!gsHas(schema, key)) return false;
    GVariant* v = g_settings_get_user_value(gs(schema), key);
    if (v) g_variant_unref(v);
    return v != nullptr;
}
std::vector<std::string> gsChoices(const char* schema, const char* key) {
    std::vector<std::string> out;
    GSettingsSchemaKey* k = gsKey(schema, key);
    if (!k) return out;
    GVariant* range = g_settings_schema_key_get_range(k);
    const char* kind;
    GVariant* vals;
    g_variant_get(range, "(&sv)", &kind, &vals);
    if (!strcmp(kind, "enum")) {
        GVariantIter it;
        g_variant_iter_init(&it, vals);
        const char* s;
        while (g_variant_iter_next(&it, "&s", &s)) out.push_back(s);
    }
    g_variant_unref(vals);
    g_variant_unref(range);
    g_settings_schema_key_unref(k);
    return out;
}

// ======================================================= notifications
static GSettings* appNotif(const std::string& id) {
    static std::map<std::string, GSettings*> cache;
    if (auto it = cache.find(id); it != cache.end()) return it->second;
    GSettings* s = nullptr;
    if (GSettingsSchemaSource* src = g_settings_schema_source_get_default())
        if (GSettingsSchema* sc = g_settings_schema_source_lookup(src, "org.gnome.desktop.notifications.application", TRUE)) {
            g_settings_schema_unref(sc);
            std::string path = "/org/gnome/desktop/notifications/application/" + id + "/";
            s = g_settings_new_with_path("org.gnome.desktop.notifications.application", path.c_str());
        }
    cache[id] = s;
    return s;
}
std::vector<std::string> notificationApps() {
    std::vector<std::string> out;
    if (!gsHas("org.gnome.desktop.notifications", "application-children")) return out;
    gchar** v = g_settings_get_strv(gs("org.gnome.desktop.notifications"), "application-children");
    for (gchar** p = v; p && *p; p++) out.push_back(*p);
    g_strfreev(v);
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return appDisplayName(a) < appDisplayName(b); });
    return out;
}
std::string appDisplayName(const std::string& id) {
    static std::map<std::string, std::string> cache;
    if (auto it = cache.find(id); it != cache.end()) return it->second;
    std::string name;
    if (GSettings* s = appNotif(id)) {
        gchar* d = g_settings_get_string(s, "application-id");
        if (d && *d) {
            GDesktopAppInfo* ai = g_desktop_app_info_new(d);
            if (ai) { name = g_app_info_get_display_name(G_APP_INFO(ai)); g_object_unref(ai); }
        }
        g_free(d);
    }
    if (name.empty()) {
        name = id;   // "org-gnome-nautilus" -> "nautilus"
        if (auto p = name.rfind('-'); p != std::string::npos) name = name.substr(p + 1);
        if (!name.empty()) name[0] = (char)toupper((unsigned char)name[0]);
    }
    return cache[id] = name;
}
bool notificationsEnabled(const std::string& app) {
    GSettings* s = appNotif(app);
    return s ? g_settings_get_boolean(s, "enable") : true;
}
void setNotificationsEnabled(const std::string& app, bool on) {
    if (GSettings* s = appNotif(app)) { g_settings_set_boolean(s, "enable", on); g_settings_sync(); }
}
std::vector<std::pair<std::string, std::string>> inputSources() {
    std::vector<std::pair<std::string, std::string>> out;
    if (!gsHas("org.gnome.desktop.input-sources", "sources")) return out;
    GVariant* v = g_settings_get_value(gs("org.gnome.desktop.input-sources"), "sources");
    GVariantIter it;
    g_variant_iter_init(&it, v);
    const char *a, *b;
    while (g_variant_iter_next(&it, "(&s&s)", &a, &b)) out.push_back({a, b});
    g_variant_unref(v);
    return out;
}

// ============================================================ wallpaper
void setWallpaper(const std::string& path) {
    gchar* uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
    if (!uri) return;
    gsSetString("org.gnome.desktop.background", "picture-uri", uri);
    gsSetString("org.gnome.desktop.background", "picture-uri-dark", uri);
    if (gsString("org.gnome.desktop.background", "picture-options") == "none")
        gsSetString("org.gnome.desktop.background", "picture-options", "zoom");
    g_free(uri);
}
bool isPicture(const std::string& path) {
    std::string ext = fs::path(path).extension().string();
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    for (const char* e : {".jpg", ".jpeg", ".png", ".webp", ".bmp", ".gif", ".tif", ".tiff", ".avif", ".heic"})
        if (ext == e) return true;
    return false;
}

std::vector<std::string> wallpaperChoices() {
    std::vector<std::string> out;
    std::error_code ec;
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    std::string exeDir = n > 0 ? fs::path(std::string(exe, n)).parent_path().string() : ".";
    std::string home = sysinfo::homeDir();
    auto add = [&](const fs::path& f) {
        if (!isPicture(f.string()) || !fs::is_regular_file(f, ec)) return;
        std::string p = fs::weakly_canonical(f, ec).string();
        if (std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
    };
    // dir, recursive, cap for this dir
    const std::tuple<std::string, bool, size_t> dirs[] = {
        // Velocity OS's own (CC-licensed photos, data/wallpapers/CREDITS.md): installed, or next to the build
        {exeDir + "/../share/velocityos/wallpapers", false, 60}, {exeDir + "/../data/wallpapers", false, 60},
        {"data/wallpapers", false, 60},
        {home + "/Pictures/Wallpapers", true, 60}, {home + "/Pictures", false, 40},
        {exeDir + "/../wallpapers", true, 60},     {"wallpapers", true, 60},
        {"/usr/share/backgrounds", true, 60}};
    for (auto& [dir, rec, cap] : dirs) {
        if (!fs::is_directory(dir, ec)) continue;
        size_t start = out.size();
        if (rec) {
            for (auto& e : fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) {
                add(e.path());
                if (out.size() - start >= cap) break;
            }
        } else {
            std::vector<fs::path> files;
            for (auto& e : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec)) files.push_back(e.path());
            std::sort(files.begin(), files.end());
            for (auto& f : files) {
                add(f);
                if (out.size() - start >= cap) break;
            }
        }
        if (out.size() >= 200) break;
    }
    return out;
}

// ------------------------------------------------------------ file chooser
namespace {
struct Pick {
    std::function<void(std::vector<std::string>)> done;
    guint sub = 0;
};
void pickResponse(GDBusConnection* c, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params, gpointer data) {
    auto* p = static_cast<Pick*>(data);
    guint32 code = 2;
    GVariant* results = nullptr;
    g_variant_get(params, "(u@a{sv})", &code, &results);
    std::vector<std::string> paths;
    if (code == 0 && results) {
        if (GVariant* uris = g_variant_lookup_value(results, "uris", G_VARIANT_TYPE("as"))) {
            gsize n = 0;
            const gchar** v = g_variant_get_strv(uris, &n);
            for (gsize i = 0; i < n; i++)
                if (gchar* f = g_filename_from_uri(v[i], nullptr, nullptr)) {
                    paths.push_back(f);
                    g_free(f);
                }
            g_free(v);
            g_variant_unref(uris);
        }
    }
    if (results) g_variant_unref(results);
    g_dbus_connection_signal_unsubscribe(c, p->sub);
    auto done = std::move(p->done);
    delete p;
    if (done) done(paths);
}
} // namespace

bool pickFiles(const std::string& title, const std::vector<std::string>& mimeTypes, const std::string& folder,
               bool multiple, std::function<void(std::vector<std::string>)> done) {
    GDBusConnection* c = sesbus();
    if (!c) return false;
    // the Response signal comes on a path made from our bus name and a token: subscribe first
    static int serial = 0;
    std::string token = "sphere" + std::to_string(getpid()) + "_" + std::to_string(++serial);
    std::string sender = g_dbus_connection_get_unique_name(c) + 1;   // without ':'
    for (auto& ch : sender)
        if (ch == '.') ch = '_';
    std::string handle = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;
    auto* p = new Pick{std::move(done)};
    p->sub = g_dbus_connection_signal_subscribe(c, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
                                                handle.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE, pickResponse, p, nullptr);
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
    g_variant_builder_add(&opts, "{sv}", "modal", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&opts, "{sv}", "multiple", g_variant_new_boolean(multiple));
    if (!mimeTypes.empty()) {
        GVariantBuilder pats;
        g_variant_builder_init(&pats, G_VARIANT_TYPE("a(us)"));
        for (auto& m : mimeTypes) g_variant_builder_add(&pats, "(us)", 1u, m.c_str());
        GVariantBuilder filters;
        g_variant_builder_init(&filters, G_VARIANT_TYPE("a(sa(us))"));
        g_variant_builder_add(&filters, "(s@a(us))", "Pictures", g_variant_builder_end(&pats));
        g_variant_builder_add(&opts, "{sv}", "filters", g_variant_builder_end(&filters));
    }
    if (!folder.empty())
        g_variant_builder_add(&opts, "{sv}", "current_folder", g_variant_new_bytestring(folder.c_str()));
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_sync(c, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                              "org.freedesktop.portal.FileChooser", "OpenFile",
                                              g_variant_new("(ss@a{sv})", "", title.c_str(), g_variant_builder_end(&opts)),
                                              G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &e);
    if (!r) {
        fprintf(stderr, "[sys] file chooser: %s\n", e ? e->message : "?");
        if (e) g_error_free(e);
        g_dbus_connection_signal_unsubscribe(c, p->sub);
        delete p;
        return false;
    }
    g_variant_unref(r);
    return true;
}

// ============================================================== refresh
void refreshStatus() {
    if (fakeNet()) {
        fakeFill();
        refreshAudio();
        return;
    }
    if (GVariant* nm = props(sysbus(), NM, NMP, NM)) {
        gWifi.enabled = vBool(nm, "WirelessEnabled");
        GVariant* acs = g_variant_lookup_value(nm, "ActiveConnections", G_VARIANT_TYPE("ao"));
        g_variant_unref(nm);
        gWifi.current.clear();   // the SSID of the active Wi-Fi connection, if any
        gWifi.connecting = false;  // one on its way up (1: activating)
        for (auto& ac : paths(acs)) {
            GVariant* a = props(sysbus(), NM, ac.c_str(), "org.freedesktop.NetworkManager.Connection.Active");
            if (!a) continue;
            if (vStr(a, "Type") == "802-11-wireless" && (int)vNum(a, "State") == 2) gWifi.current = vStr(a, "Id");
            if (vStr(a, "Type") == "802-11-wireless" && (int)vNum(a, "State") == 1) gWifi.connecting = true;
            g_variant_unref(a);
        }
        // a connection added or removed (a VPN from System Settings): the VPN list again
        static std::vector<std::string> known;
        if (!fakeVpn())
            if (GVariant* st = props(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings", "org.freedesktop.NetworkManager.Settings")) {
                GVariant* cs = g_variant_lookup_value(st, "Connections", G_VARIANT_TYPE("ao"));
                auto now = paths(cs);
                if (cs) g_variant_unref(cs);
                g_variant_unref(st);
                if (now != known) {
                    known = now;
                    refreshVpns();
                }
            }
        vpnActiveState(acs);
        if (acs) g_variant_unref(acs);
        if (gWifiDevPath.empty()) refreshNetwork();   // first time: find the device
    }
    if (gBtAdapter.empty()) refreshBluetooth();
    else if (GVariant* a = props(sysbus(), "org.bluez", gBtAdapter.c_str(), "org.bluez.Adapter1")) {
        gBt.powered = vBool(a, "Powered");
        g_variant_unref(a);
    }
    refreshAudio();
}

void refresh() {
    refreshNetwork();
    refreshBluetooth();
    refreshPower();
    refreshMonitors();
    refreshAudio();
    refreshMachine();
    refreshUsers();
    refreshVolumes();
    refreshLoginItems();
}

// ================================================================ session
static bool nameHasOwner(GDBusConnection* c, const char* name) {
    GVariant* r = call(c, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                       g_variant_new("(s)", name), "(b)", true);
    if (!r) return false;
    gboolean b = FALSE;
    g_variant_get(r, "(b)", &b);
    g_variant_unref(r);
    return b;
}

bool hasSessionManager() { return nameHasOwner(sesbus(), "org.gnome.SessionManager"); }

void sessionAction(SessionAction a, Done done) {
    auto cb = [done](bool ok, const std::string& err, GVariant*) { if (done) done(ok, err); };
    const char* L1 = "org.freedesktop.login1";
    const char* MGR = "/org/freedesktop/login1";
    const char* SES = "/org/freedesktop/login1/session/auto";
    bool gsm = a != SessionAction::Sleep && a != SessionAction::Lock && hasSessionManager();
    const char* GSM = "org.gnome.SessionManager";
    switch (a) {
    case SessionAction::Sleep:
        callAsync(sysbus(), L1, MGR, "org.freedesktop.login1.Manager", "Suspend", g_variant_new("(b)", TRUE), cb);
        break;
    case SessionAction::Lock:
        callAsync(sysbus(), L1, SES, "org.freedesktop.login1.Session", "Lock", nullptr, cb);
        break;
    case SessionAction::Restart:
        if (gsm) callAsync(sesbus(), GSM, "/org/gnome/SessionManager", GSM, "Reboot", nullptr, cb);
        else callAsync(sysbus(), L1, MGR, "org.freedesktop.login1.Manager", "Reboot", g_variant_new("(b)", TRUE), cb);
        break;
    case SessionAction::ShutDown:
        if (gsm) callAsync(sesbus(), GSM, "/org/gnome/SessionManager", GSM, "Shutdown", nullptr, cb);
        else callAsync(sysbus(), L1, MGR, "org.freedesktop.login1.Manager", "PowerOff", g_variant_new("(b)", TRUE), cb);
        break;
    case SessionAction::LogOut:
        if (gsm) callAsync(sesbus(), GSM, "/org/gnome/SessionManager", GSM, "Logout", g_variant_new("(u)", 0u), cb);
        else callAsync(sysbus(), L1, SES, "org.freedesktop.login1.Session", "Terminate", nullptr, cb);
        break;
    }
}

// ================================================================== trash
static std::string trashDir() {
    const char* xh = getenv("XDG_DATA_HOME");
    return (xh && *xh ? std::string(xh) : sysinfo::homeDir() + "/.local/share") + "/Trash";
}

size_t trashCount() {
    std::error_code ec;
    size_t n = 0;
    for (fs::directory_iterator it(trashDir() + "/files", ec), end; !ec && it != end; it.increment(ec)) n++;
    return n;
}

size_t emptyTrash() {
    size_t n = 0;
    std::error_code ec;
    for (const char* sub : {"/files", "/info", "/expunged"}) {
        std::vector<fs::path> items;
        for (fs::directory_iterator it(trashDir() + sub, ec), end; !ec && it != end; it.increment(ec))
            items.push_back(it->path());
        for (auto& p : items) {
            std::error_code e2;
            fs::remove_all(p, e2);
            if (!e2 && std::string(sub) == "/files") n++;
        }
        ec.clear();
    }
    return n;
}

}  // namespace sphere::sys
