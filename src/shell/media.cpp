// Control Center's Now Playing: whatever plays, from any MPRIS player on the session bus - music and
// video players, and web browsers (Chromium / Brave / Chrome / Firefox export each playing tab).
// Plain synchronous D-Bus calls, a few milliseconds each, made only while Control Center is open.

#include "shell/shell.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>
#include <sys/stat.h>

#include <cstring>
#include <functional>
#include <set>

namespace shell {

namespace {

constexpr const char* kPrefix = "org.mpris.MediaPlayer2.";
constexpr const char* kPath = "/org/mpris/MediaPlayer2";

GDBusConnection* sessionBus() {
    static GDBusConnection* c = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    return c;
}

// Properties.GetAll(iface) of a player, as a{sv} (null if it did not answer in time)
GVariant* getAll(const std::string& dest, const char* iface) {
    GDBusConnection* c = sessionBus();
    if (!c) return nullptr;
    GVariant* r = g_dbus_connection_call_sync(c, dest.c_str(), kPath, "org.freedesktop.DBus.Properties", "GetAll",
                                              g_variant_new("(s)", iface), G_VARIANT_TYPE("(a{sv})"),
                                              G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, nullptr, nullptr);
    if (!r) return nullptr;
    GVariant* dict = g_variant_get_child_value(r, 0);
    g_variant_unref(r);
    return dict;
}

std::string str(GVariant* dict, const char* key) {
    std::string out;
    if (GVariant* v = g_variant_lookup_value(dict, key, nullptr)) {
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) || g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH))
            out = g_variant_get_string(v, nullptr);
        else if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING_ARRAY)) {   // xesam:artist is a list
            gsize n = 0;
            const gchar** a = g_variant_get_strv(v, &n);
            for (gsize i = 0; i < n; i++)
                if (a[i] && *a[i]) out += (out.empty() ? "" : ", ") + std::string(a[i]);
            g_free(a);
        }
        g_variant_unref(v);
    }
    return out;
}

bool flag(GVariant* dict, const char* key, bool def) {
    bool out = def;
    if (GVariant* v = g_variant_lookup_value(dict, key, G_VARIANT_TYPE_BOOLEAN)) {
        out = g_variant_get_boolean(v);
        g_variant_unref(v);
    }
    return out;
}

// a picture of the track as a local file: file:// as it is, http(s) fetched once into the cache
// (in the background: "" until it has come)
std::string artFile(const std::string& url) {
    if (url.rfind("file://", 0) == 0) {
        gchar* f = g_filename_from_uri(url.c_str(), nullptr, nullptr);
        std::string p = f ? f : "";
        g_free(f);
        return p;
    }
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return "";
    std::string dir = sysinfo::homeDir() + "/.cache/velocityos/media-art";
    std::string path = dir + "/" + std::to_string(std::hash<std::string>{}(url));
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && st.st_size > 0) return path;
    static std::set<std::string> asked;
    if (asked.insert(url).second) {
        g_mkdir_with_parents(dir.c_str(), 0700);
        // the URL and path go in as arguments, never into the command text
        spawnDetached({"sh", "-c", "curl -sfL --max-time 8 -o \"$1.part\" \"$2\" && mv \"$1.part\" \"$1\"", "sh", path,
                       url});
    }
    return "";
}

} // namespace

// every player now, the one to show picked: playing first (the last one that played wins a tie),
// then paused ones with a track; nothing that has stopped with no track
bool Shell::refreshMedia() {
    ccMedia_.checkAt = -1;
    Media old = ccMedia_;
    Media best;
    int bestScore = 0;
    GDBusConnection* c = sessionBus();
    GVariant* names = c ? g_dbus_connection_call_sync(c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                      "org.freedesktop.DBus",
                                                      "ListNames", nullptr, G_VARIANT_TYPE("(as)"),
                                                      G_DBUS_CALL_FLAGS_NONE,
                                                      300, nullptr, nullptr)
                        : nullptr;
    int count = 0;
    if (names) {
        GVariantIter* it = nullptr;
        g_variant_get(names, "(as)", &it);
        const gchar* n = nullptr;
        while (g_variant_iter_next(it, "&s", &n)) {
            std::string bus = n;
            // playerctld only mirrors
            if (bus.rfind(kPrefix, 0) != 0 || bus == std::string(kPrefix) + "playerctld") continue;
            GVariant* pl = getAll(bus, "org.mpris.MediaPlayer2.Player");
            if (!pl) continue;
            Media m;
            m.bus = bus;
            std::string status = str(pl, "PlaybackStatus");
            m.playing = status == "Playing";
            if (GVariant* md = g_variant_lookup_value(pl, "Metadata", G_VARIANT_TYPE("a{sv}"))) {
                m.title = str(md, "xesam:title");
                m.artist = str(md, "xesam:artist");
                if (m.artist.empty()) m.artist = str(md, "xesam:album");
                m.art = artFile(str(md, "mpris:artUrl"));
                if (m.title.empty()) {   // a video file without tags: its name
                    std::string url = str(md, "xesam:url");
                    if (!url.empty()) {
                        gchar* f = g_filename_from_uri(url.c_str(), nullptr, nullptr);
                        std::string p = f ? f : url;
                        g_free(f);
                        m.title = p.substr(p.find_last_of('/') + 1);
                    }
                }
                g_variant_unref(md);
            }
            m.canNext = flag(pl, "CanGoNext", false);
            m.canPrev = flag(pl, "CanGoPrevious", false);
            m.canPlay = flag(pl, "CanPlay", true) || flag(pl, "CanPause", true);
            g_variant_unref(pl);
            int score = m.playing ? 4 : !m.title.empty() && status == "Paused" ? 2 : 0;
            if (score == 0) continue;
            count++;
            if (bus == mediaLastPlaying_) score++;
            if (score <= bestScore) continue;
            // whose it is: the player's name, and an icon for it. The bus name first (org.mpris.MediaPlayer2.
            // brave.instance123 -> "brave-browser", "brave"): Brave and other Chromium browsers all give
            // "chromium-browser" as their desktop entry
            if (GVariant* root = getAll(bus, "org.mpris.MediaPlayer2")) {
                m.app = str(root, "Identity");
                m.desktop = str(root, "DesktopEntry");
                g_variant_unref(root);
            }
            std::string tail = bus.substr(strlen(kPrefix));
            tail = tail.substr(0, tail.find('.'));
            for (const std::string& id : {tail + "-browser", m.desktop, tail})
                if (!id.empty() && m.icon.empty()) m.icon = appMenus_.info(id).icon;
            best = m;
            bestScore = score;
        }
        g_variant_iter_free(it);
        g_variant_unref(names);
    }
    best.have = bestScore > 0;
    best.sources = count;
    if (best.have && best.playing) mediaLastPlaying_ = best.bus;
    ccMedia_ = best;
    return ccMedia_.have != old.have || ccMedia_.playing != old.playing || ccMedia_.title != old.title ||
           ccMedia_.artist != old.artist || ccMedia_.art != old.art || ccMedia_.bus != old.bus ||
           ccMedia_.canNext != old.canNext || ccMedia_.canPrev != old.canPrev;
}

// the shown player's PlayPause / Next / Previous
void Shell::mediaControl(const char* method) {
    GDBusConnection* c = sessionBus();
    if (!c || ccMedia_.bus.empty()) return;
    GVariant* r = g_dbus_connection_call_sync(c, ccMedia_.bus.c_str(), kPath, "org.mpris.MediaPlayer2.Player", method,
                                              nullptr,
                                              nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, nullptr);
    if (r) g_variant_unref(r);
    if (!strcmp(method, "PlayPause")) ccMedia_.playing = !ccMedia_.playing;   // at once; the next poll confirms
}

} // namespace shell
