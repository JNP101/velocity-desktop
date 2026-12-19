#include "syscore.h"

namespace sphere::sys {


void pump() {
    while (g_main_context_iteration(nullptr, FALSE)) {}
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
bool gsBool(const char* schema, const char* key, bool def) {
    return gsHas(schema, key) ? g_settings_get_boolean(gs(schema), key) : def;
}
void gsWatch(const char* schema, std::function<void()> fn) {
    GSettings* s = gs(schema);
    if (!s) return;
    using Fn = std::function<void()>;
    g_signal_connect_data(
        s, "changed", G_CALLBACK(+[](GSettings*, const char*, gpointer d) { (*static_cast<Fn*>(d))(); }),
            new Fn(std::move(fn)),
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
double gsDouble(const char* schema, const char* key, double def) {
    return gsHas(schema, key) ? g_settings_get_double(gs(schema), key) : def;
}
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
        if (GSettingsSchema* sc = g_settings_schema_source_lookup(src, "org.gnome.desktop.notifications.application",
                                                                  TRUE)) {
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
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return appDisplayName(a) < appDisplayName(b);
    });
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
            for (auto& e : fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec))
                files.push_back(e.path());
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
void pickResponse(GDBusConnection* c, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params,
                  gpointer data) {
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

// FileChooser.OpenFile / SaveFile: the request (its options from `fill`), the answer from pump()
static bool fileChooser(const char* method, const std::string& title,
                        const std::function<void(GVariantBuilder&)>& fill,
                        std::function<void(std::vector<std::string>)> done) {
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
    p->sub = g_dbus_connection_signal_subscribe(c, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request",
                                                "Response",
                                                handle.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
                                                    pickResponse, p, nullptr);
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
    g_variant_builder_add(&opts, "{sv}", "modal", g_variant_new_boolean(TRUE));
    fill(opts);
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_sync(c, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                              "org.freedesktop.portal.FileChooser", method,
                                              g_variant_new("(ss@a{sv})", "", title.c_str(),
                                                            g_variant_builder_end(&opts)),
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

bool pickFiles(const std::string& title, const std::vector<std::string>& mimeTypes, const std::string& folder,
               bool multiple, std::function<void(std::vector<std::string>)> done) {
    return fileChooser("OpenFile", title, [&](GVariantBuilder& opts) {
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
    }, std::move(done));
}

bool saveFile(const std::string& title, const std::string& name, const std::string& folder,
              std::function<void(std::string)> done) {
    return fileChooser("SaveFile", title, [&](GVariantBuilder& opts) {
        if (!name.empty()) g_variant_builder_add(&opts, "{sv}", "current_name", g_variant_new_string(name.c_str()));
        if (!folder.empty())
            g_variant_builder_add(&opts, "{sv}", "current_folder", g_variant_new_bytestring(folder.c_str()));
    }, [done = std::move(done)](std::vector<std::string> paths) {
        if (done) done(paths.empty() ? std::string() : paths.front());
    });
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
            if (GVariant* st = props(sysbus(), NM, "/org/freedesktop/NetworkManager/Settings",
                                     "org.freedesktop.NetworkManager.Settings")) {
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
bool nameHasOwner(GDBusConnection* c, const char* name) {
    GVariant* r = call(c, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                       g_variant_new("(s)", name), "(b)", true);
    if (!r) return false;
    gboolean b = FALSE;
    g_variant_get(r, "(b)", &b);
    g_variant_unref(r);
    return b;
}

bool hasSessionManager() { return nameHasOwner(sesbus(), "org.gnome.SessionManager"); }

// Restart and Shut Down without logind's wall message ("Broadcast message from ...: The system will power
// off now!"): logind writes it to every terminal with a login on it, the session's VT too, which comes
// back on the screen for a moment once velocity-compositor has gone, before the shutdown splash. (What
// systemctl --no-wall does; asked for every time, as systemctl turns it back on.) logind wants an
// administrator's password for it by default: Velocity OS allows it (50-velocityos-wall.rules); elsewhere it
// is refused without asking - no password prompt to shut down - and the message goes out as before.
static void noWallThen(std::function<void()> then) {
    callAsync(sysbus(), "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
              "SetWallMessage", g_variant_new("(sb)", "", FALSE),
              [then](bool, const std::string&, GVariant*) { then(); }, 10000, false);
}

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
        else noWallThen([=] {
            callAsync(sysbus(), L1, MGR, "org.freedesktop.login1.Manager", "Reboot", g_variant_new("(b)", TRUE), cb);
        });
        break;
    case SessionAction::ShutDown:
        if (gsm) callAsync(sesbus(), GSM, "/org/gnome/SessionManager", GSM, "Shutdown", nullptr, cb);
        else noWallThen([=] {
            callAsync(sysbus(), L1, MGR, "org.freedesktop.login1.Manager", "PowerOff", g_variant_new("(b)", TRUE), cb);
        });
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

} // namespace sphere::sys
