// sphere::sys: Bluetooth (BlueZ), power (UPower, power profiles) and the backlight
#include "syscore.h"

namespace sphere::sys {

// ================================================================ BlueZ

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
    GVariant* r = call(sysbus(), "org.bluez", gBtAdapter.c_str(), "org.bluez.Adapter1",
                       on ? "StartDiscovery" : "StopDiscovery",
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
                      setProp(sysbus(), "org.bluez", path.c_str(), "org.bluez.Device1", "Trusted",
                              g_variant_new_boolean(true));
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
    // headless tests: VELOCITY_FAKE_BATTERY=FILE holding "PERCENT STATE [MINUTES]" (STATE: discharging | charging |
    // full),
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
                gPower.health = 94;   // (the menu bar's ⌥ details)
                gPower.cycles = 212;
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
    if (GVariant* d = props(sysbus(), UP, "/org/freedesktop/UPower/devices/DisplayDevice",
                            "org.freedesktop.UPower.Device")) {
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
        return h >= 22.f || h < 7.f || (day % 2 == 0 && h >= 9.f && h < 11.f) ||
            (day % 3 != 0 && h >= 12.5f && h < 13.25f) ||
               (h >= 17.75f && h < 18.75f);
    };
    auto asleep = [](int64_t t) {   // the lid closed: no samples, the level barely moves
        time_t tt = (time_t)t;
        std::tm lt{};
        localtime_r(&tt, &lt);
        float h = lt.tm_hour + lt.tm_min / 60.f;
        int day = (int)(t / 86400);
        return (h >= 19.5f && h < 21.5f) || (day % 2 && h >= 9.25f && h < 10.5f) ||
            (day % 3 == 1 && h >= 15.f && h < 16.25f);
    };
    std::vector<PowerSample> charge, rate;
    float level = 80;
    for (int64_t t = from; t <= now; t += step) {
        bool ac = plugged(t);
        if (!ac && asleep(t)) {
            level = std::max(5.f, level - 0.4f * step / 3600.f);
            continue;
        }
        float w = ac ? (level >= 99.5f ? 0 : 22.f + 6.f * noise(t))
            : 5.5f + 2.5f * std::sin((float)t / 2300.f) + 4.f * noise(t);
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
    long cur = readLong("/sys/class/backlight/" + n + "/brightness"),
        mx = readLong("/sys/class/backlight/" + n + "/max_brightness");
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
                       "org.freedesktop.login1.Session", "SetBrightness",
                       g_variant_new("(ssu)", "backlight", n.c_str(), raw));
    if (r) g_variant_unref(r);
}

} // namespace sphere::sys
