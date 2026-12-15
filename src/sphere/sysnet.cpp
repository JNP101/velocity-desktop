// sphere::sys: NetworkManager (Wi-Fi, wired) and VPNs (WireGuard, OpenVPN...)
#include "syscore.h"

namespace sphere::sys {

// ======================================================= NetworkManager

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
    GVariant* r = call(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings",
                       "org.freedesktop.NetworkManager.Settings",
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
        // loopback, generic, Wi-Fi P2P, WireGuard (a VPN)
        if (type == 32 || type == 14 || type == 30 || type == 29) continue;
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


// the channel a frequency (MHz) is: 2.4 GHz, 5 GHz, 6 GHz
static int wifiChannel(int f) {
    if (f == 2484) return 14;
    if (f >= 2412 && f < 2484) return (f - 2407) / 5;
    if (f >= 5955 && f <= 7115) return (f - 5950) / 5;
    if (f >= 5000 && f < 5955) return (f - 5000) / 5;
    return 0;
}

// what the access point asks for, from its WPA / RSN flags (NetworkManager's NM80211ApSecurityFlags)
static std::string wifiSecurity(uint32_t flags, uint32_t wpa, uint32_t rsn) {
    const uint32_t psk = 0x100, eap = 0x200, sae = 0x400, owe = 0x800 | 0x1000, suiteB = 0x2000;
    if (rsn & (eap | suiteB)) return rsn & suiteB ? "WPA3 Enterprise" : "WPA2 Enterprise";
    if (rsn & sae) return rsn & psk ? "WPA2/WPA3 Personal" : "WPA3 Personal";
    if (rsn & psk) return wpa & psk ? "WPA/WPA2 Personal" : "WPA2 Personal";
    if (rsn & owe) return "Enhanced Open";
    if (wpa & eap) return "WPA Enterprise";
    if (wpa & psk) return "WPA Personal";
    if (flags & 1) return "WEP";
    return "None";
}

WifiDetails wifiDetails() {
    WifiDetails d;
    if (fakeNet()) {
        if (fake().current.empty() || !fake().wifiOn) return d;
        return {true, "192.168.1.24", "192.168.1.1", "a4:2b:b0:3c:11:5e", "WPA2/WPA3 Personal", 5180, 36, 92, 866};
    }
    if (gWifiDevPath.empty()) return d;
    std::string ap, ip4;
    if (GVariant* w = props(sysbus(), NM, gWifiDevPath.c_str(), "org.freedesktop.NetworkManager.Device.Wireless")) {
        ap = vStr(w, "ActiveAccessPoint");
        d.txRate = (int)(vNum(w, "Bitrate") / 1000);   // (kb/s)
        g_variant_unref(w);
    }
    if (ap.size() <= 1) return d;
    if (GVariant* a = props(sysbus(), NM, ap.c_str(), "org.freedesktop.NetworkManager.AccessPoint")) {
        d.ok = true;
        d.bssid = vStr(a, "HwAddress");
        d.frequency = (int)vNum(a, "Frequency");
        d.channel = wifiChannel(d.frequency);
        d.strength = (int)vNum(a, "Strength");
        d.security = wifiSecurity((uint32_t)vNum(a, "Flags"), (uint32_t)vNum(a, "WpaFlags"),
                                  (uint32_t)vNum(a, "RsnFlags"));
        g_variant_unref(a);
    }
    if (GVariant* dev = props(sysbus(), NM, gWifiDevPath.c_str(), "org.freedesktop.NetworkManager.Device")) {
        ip4 = vStr(dev, "Ip4Config");
        g_variant_unref(dev);
    }
    if (ip4.size() > 1)
        if (GVariant* c = props(sysbus(), NM, ip4.c_str(), "org.freedesktop.NetworkManager.IP4Config")) {
            d.router = vStr(c, "Gateway");
            if (GVariant* ad = g_variant_lookup_value(c, "AddressData", G_VARIANT_TYPE("aa{sv}"))) {
                if (g_variant_n_children(ad) > 0) {
                    GVariant* a0 = g_variant_get_child_value(ad, 0);
                    d.ip = vStr(a0, "address");
                    g_variant_unref(a0);
                }
                g_variant_unref(ad);
            }
            g_variant_unref(c);
        }
    return d;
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
    GVariant* r = call(sysbus(), NM, gWifiDevPath.c_str(), "org.freedesktop.NetworkManager.Device", "Disconnect",
                       nullptr);
    if (r) g_variant_unref(r);
    refreshNetwork();
}

void wifiForget(const std::string& ssid) {
    auto known = nmKnownWifi();
    if (auto it = known.find(ssid); it != known.end()) {
        GVariant* r = call(sysbus(), NM, it->second.c_str(), "org.freedesktop.NetworkManager.Settings.Connection",
                           "Delete", nullptr);
        if (r) g_variant_unref(r);
    }
    refreshNetwork();
}

// ================================================================== VPN
static std::vector<Vpn> gVpns;
const std::vector<Vpn>& vpns() { return gVpns; }

// headless tests: VELOCITY_FAKE_VPN=1, two made-up connections; connecting and importing change only the list
bool fakeVpn() {
    static const bool f = getenv("VELOCITY_FAKE_VPN") != nullptr;
    return f;
}
static void fakeVpnInit() {
    static bool done = false;
    if (done) return;
    done = true;
    gVpns = {{"/fake/1", "11111111-1111-1111-1111-111111111111", "Office", "WireGuard", "vpn.example.com:51820", "",
              false, false, false},
             {"/fake/2", "22222222-2222-2222-2222-222222222222", "Travel", "OpenVPN", "nl.example.net", "alex", false,
              false, true}};
}

static std::string vpnLabel(const std::string& name) {
    static const std::map<std::string, std::string> labels = {
        {"openvpn", "OpenVPN"}, {"pptp", "PPTP"}, {"l2tp", "L2TP/IPsec"}, {"vpnc", "Cisco IPsec (vpnc)"},
        {"openconnect", "OpenConnect (AnyConnect)"}, {"strongswan", "IPsec (strongSwan)"},
        {"libreswan", "IPsec (Libreswan)"},
        {"fortisslvpn", "Fortinet SSL"}, {"sstp", "SSTP"}, {"ssh", "SSH"}, {"iodine", "Iodine (DNS)"},
        {"wireguard", "WireGuard"}};
    auto it = labels.find(name);
    if (it != labels.end()) return it->second;
    std::string l = name;
    if (!l.empty()) l[0] = (char)toupper((unsigned char)l[0]);
    return l;
}

std::vector<VpnPlugin> vpnPlugins() {
    std::vector<VpnPlugin> out;
    for (const char* dir : {"/usr/lib/NetworkManager/VPN", "/etc/NetworkManager/VPN",
                            "/usr/lib64/NetworkManager/VPN"}) {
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

void refreshVpns() {
    if (fakeVpn()) { fakeVpnInit(); return; }
    std::vector<Vpn> out;
    GVariant* r = call(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings",
                       "org.freedesktop.NetworkManager.Settings",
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
                if (v.user.empty())
                    v.user = data.count("username") ? data["username"] : data.count("user") ? data["user"] : "";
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
void vpnActiveState(GVariant* acs) {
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
        gVpns.push_back({"/fake/" + std::to_string(gVpns.size() + 10),
                         "33333333-3333-3333-3333-33333333333" + std::to_string(gVpns.size() % 10),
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
    // its DNS wins while it is up
    if (dns4) g_variant_builder_add(&v4, "{sv}", "dns-priority", g_variant_new_int32(-50));
    g_variant_builder_add(&all, "{s@a{sv}}", "ipv4", g_variant_builder_end(&v4));
    g_variant_builder_init(&v6, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&v6, "{sv}", "method", g_variant_new_string(any6 ? "manual" : "disabled"));
    g_variant_builder_add(&v6, "{sv}", "address-data", g_variant_builder_end(&a6));
    g_variant_builder_add(&v6, "{sv}", "dns", g_variant_builder_end(&d6));
    if (dns6) g_variant_builder_add(&v6, "{sv}", "dns-priority", g_variant_new_int32(-50));
    g_variant_builder_add(&all, "{s@a{sv}}", "ipv6", g_variant_builder_end(&v6));

    callAsync(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings", "org.freedesktop.NetworkManager.Settings",
              "AddConnection",
              g_variant_new("(@a{sa{sv}})", g_variant_builder_end(&all)),
                  [done](bool ok, const std::string& e, GVariant*) {
                  refreshVpns();
                  if (done) done(ok, e);
              });
}

void vpnAdd(const VpnSettings& c, Done done) {
    if (c.server.empty()) { if (done) done(false, tr("Enter the server's address.")); return; }
    if (fakeVpn()) {
        gVpns.push_back({"/fake/" + std::to_string(gVpns.size() + 30),
                         "55555555-5555-5555-5555-55555555555" + std::to_string(gVpns.size() % 10),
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
    callAsync(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings", "org.freedesktop.NetworkManager.Settings",
              "AddConnection",
              g_variant_new("(@a{sa{sv}})", g_variant_builder_end(&all)),
                  [done](bool ok, const std::string& e, GVariant*) {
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
    GSubprocess* p = g_subprocess_newv(a.data(),
                                       (GSubprocessFlags)(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                          G_SUBPROCESS_FLAGS_STDERR_MERGE), &err);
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
        if (!parseWireGuard(text, c)) {
            if (done) done(false, tr("This WireGuard file has no private key or no peer."));
            return;
        }
        c.name = stem;
        vpnAddWireGuard(c, done);
        return;
    }
    if (fakeVpn()) {
        gVpns.push_back({"/fake/" + std::to_string(gVpns.size() + 20), "44444444-4444-4444-4444-444444444444", stem,
                         "OpenVPN", "", "", false, false, true});
        if (done) done(true, gVpns.back().uuid);
        return;
    }
    // the plugins that read files: the likely one first (OpenVPN for .ovpn, vpnc for .pcf)
    std::vector<std::string> types;
    std::string ext = fs::path(file).extension().string();
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    if (ext == ".ovpn" || text.find("\nremote ") != std::string::npos || text.rfind("remote ", 0) == 0)
        types.push_back("openvpn");
    if (ext == ".pcf") types.push_back("vpnc");
    for (auto& p : vpnPlugins())
        if (std::find(types.begin(), types.end(), p.name) == types.end()) types.push_back(p.name);
    if (types.empty()) { if (done) done(false, tr("No VPN plugin is installed for this file.")); return; }
    auto tryNext = std::make_shared<std::function<void(size_t, std::string)>>();
    std::weak_ptr<std::function<void(size_t, std::string)>> weak = tryNext;
    *tryNext = [types, file, done, weak](size_t i, std::string lastErr) {
        if (i >= types.size()) { if (done) done(false, lastErr); return; }
        auto self = weak.lock();
        runAsync({"nmcli", "connection", "import", "type", types[i], "file", file},
                 [types, i, done, self](bool ok, const std::string& out) {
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
    GVariant* pr = call(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings",
                        "org.freedesktop.NetworkManager.Settings",
                        "GetConnectionByUuid", g_variant_new("(s)", uuid.c_str()), "(o)");
    if (!pr) { if (done) done(false, tr("The VPN connection wasn't found.")); return; }
    const char* path = nullptr;
    g_variant_get(pr, "(&o)", &path);
    std::string cpath = path;
    g_variant_unref(pr);
    GVariant* s = call(sysbus(), NM, cpath.c_str(), "org.freedesktop.NetworkManager.Settings.Connection", "GetSettings",
                       nullptr,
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
            if (strcmp(k, "data") && strcmp(k, "secrets") && strcmp(k, "user-name"))
                g_variant_builder_add(&vb, "{sv}", k, v);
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
              g_variant_new("(@a{sa{sv}})", g_variant_builder_end(&out)),
                  [done](bool ok, const std::string& e, GVariant*) {
                  refreshVpns();
                  if (done) done(ok, e);
              });
}

void setNetworkingEnabled(bool on) {
    GVariant* r = call(sysbus(), NM, NMP, NM, "Enable", g_variant_new("(b)", on));
    if (r) g_variant_unref(r);
    refreshNetwork();
}

} // namespace sphere::sys
