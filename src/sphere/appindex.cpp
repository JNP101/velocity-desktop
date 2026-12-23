#include "sphere/appindex.h"
#include "sphere/app.h"
#include "sphere/i18n.h"
#include "sphere/sysinfo.h"

#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace sphere::apps {

const char* categoryName(int c) {
    // English: shown through tr()
    static const char* names[] = {N_("All"), N_("Productivity"), N_("Creativity"), N_("Utilities"), N_("Developer"),
                                  N_("Entertainment"), N_("Social"), N_("Games"), N_("Other")};
    return c >= 0 && c < CategoryCount ? names[c] : "Other";
}

static std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static bool exists(const std::string& p) { return access(p.c_str(), R_OK) == 0; }

const std::string& App::displayName() const {
    if (const std::string& n = localName(); !n.empty()) return n;
    return sphere ? tr(name) : name;
}
const std::string& App::displayGeneric() const {
    const std::string& g = genericIn[(int)i18n::lang()];
    return g.empty() ? generic : g;
}
const std::string& App::displayComment() const {
    const std::string& c = commentIn[(int)i18n::lang()];
    return c.empty() ? comment : c;
}

// ------------------------------------------------------------------ icons
static std::vector<std::string> dataDirs() {
    std::vector<std::string> out;
    const char* xh = getenv("XDG_DATA_HOME");
    out.push_back(xh && *xh ? xh : sysinfo::homeDir() + "/.local/share");
    const char* xd = getenv("XDG_DATA_DIRS");
    std::string dirs = xd && *xd ? xd : "/usr/local/share:/usr/share";
    size_t a = 0;
    while (a <= dirs.size()) {
        size_t b = dirs.find(':', a);
        if (b == std::string::npos) b = dirs.size();
        std::string d = dirs.substr(a, b - a);
        while (d.size() > 1 && d.back() == '/') d.pop_back();
        if (!d.empty() && std::find(out.begin(), out.end(), d) == out.end()) out.push_back(d);
        a = b + 1;
    }
    // headless tests (the README's screenshots): VELOCITY_XDG_STRICT=1 reads only the folders above
    if (getenv("VELOCITY_XDG_STRICT")) return out;
    for (const char* extra : {"/var/lib/flatpak/exports/share", "/var/lib/snapd/desktop"}) {
        if (std::find(out.begin(), out.end(), extra) == out.end()) out.push_back(extra);
    }
    return out;
}

static std::string currentIconTheme() {
    GSettingsSchemaSource* src = g_settings_schema_source_get_default();
    GSettingsSchema* sc = src ? g_settings_schema_source_lookup(src, "org.gnome.desktop.interface", TRUE) : nullptr;
    if (!sc) return "hicolor";
    g_settings_schema_unref(sc);
    GSettings* gs = g_settings_new("org.gnome.desktop.interface");
    gchar* v = g_settings_get_string(gs, "icon-theme");
    std::string t = v ? v : "";
    g_free(v);
    g_object_unref(gs);
    return t.empty() ? "hicolor" : t;
}

// One icon theme: its directories that hold application icons, best first.
struct ThemeDirs {
    std::vector<std::string> dirs;
    std::vector<std::string> inherits;
};

static int sizeScore(const std::string& sizeDir) {
    if (sizeDir == "scalable") return 1000;
    int n = atoi(sizeDir.c_str());
    if (sizeDir.find("@2x") != std::string::npos) n *= 2;
    if (n >= 256) return 900 - (n - 256) / 8;     // 256 best, then larger
    return n * 3;                                 // 128 → 384, 48 → 144
}

static ThemeDirs scanTheme(const std::string& name, const std::vector<std::string>& bases) {
    ThemeDirs td;
    std::vector<std::pair<int, std::string>> found;
    for (const auto& base : bases) {
        std::string root = base + "/" + name;
        std::error_code ec;
        if (!fs::is_directory(root, ec)) continue;
        if (td.inherits.empty()) {
            std::ifstream in(root + "/index.theme");
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("Inherits=", 0) != 0) continue;
                std::string v = line.substr(9);
                size_t a = 0;
                while (a <= v.size()) {
                    size_t b = v.find(',', a);
                    if (b == std::string::npos) b = v.size();
                    if (b > a) td.inherits.push_back(v.substr(a, b - a));
                    a = b + 1;
                }
                break;
            }
        }
        // <size>/<context> (hicolor, Yaru, Adwaita) and <context>/<size> (some older themes)
        for (auto& d1 : fs::directory_iterator(root, ec)) {
            if (!d1.is_directory(ec)) continue;
            std::string n1 = d1.path().filename();
            for (auto& d2 : fs::directory_iterator(d1.path(), ec)) {
                if (!d2.is_directory(ec)) continue;
                std::string n2 = d2.path().filename();
                std::string size, ctx;
                if (n1 == "scalable" || isdigit((unsigned char)n1[0])) { size = n1; ctx = n2; }
                else if (n2 == "scalable" || isdigit((unsigned char)n2[0])) { size = n2; ctx = n1; }
                else continue;
                if (size.find("symbolic") != std::string::npos || ctx == "symbolic") continue;
                // application icons first; categories/devices/places as a fallback for
                // entries that name a generic icon (preferences-system-network)
                int ctxScore = ctx == "apps" || ctx == "applications" ? 10000
                             : ctx == "categories" || ctx == "devices" || ctx == "places" || ctx == "legacy" ? 5000
                                 : -1;
                if (ctxScore < 0) continue;
                found.push_back({ctxScore + sizeScore(size), d2.path().string()});
            }
        }
    }
    std::stable_sort(found.begin(), found.end(), [](auto& a, auto& b) { return a.first > b.first; });
    for (auto& f : found) td.dirs.push_back(f.second);
    return td;
}

class IconResolver {
public:
    IconResolver() {
        for (const auto& d : dataDirs()) bases_.push_back(d + "/icons");
        bases_.insert(bases_.begin() + 1, sysinfo::homeDir() + "/.icons");
        std::vector<std::string> queue = {currentIconTheme()};
        std::set<std::string> seen;
        while (!queue.empty()) {
            std::string t = queue.front();
            queue.erase(queue.begin());
            if (!seen.insert(t).second) continue;
            ThemeDirs td = scanTheme(t, bases_);
            chain_.push_back(td.dirs);
            for (auto& i : td.inherits) queue.push_back(i);
        }
        if (!seen.count("hicolor")) chain_.push_back(scanTheme("hicolor", bases_).dirs);
        for (const auto& d : dataDirs()) pixmaps_.push_back(d + "/pixmaps");
    }
    std::string find(const std::string& name) const {
        if (name.empty()) return "";
        if (name[0] == '/') return exists(name) ? name : "";
        for (const auto& dirs : chain_)
            for (const auto& d : dirs)
                for (const char* ext : {".svg", ".png"}) {
                    std::string p = d + "/" + name + ext;
                    if (exists(p)) return p;
                }
        for (const auto& d : pixmaps_)
            for (const char* ext : {".svg", ".png", ".xpm", ""}) {
                std::string p = d + "/" + name + ext;
                if (exists(p) && !fs::is_directory(p)) return p;
            }
        return "";
    }

private:
    std::vector<std::string> bases_, pixmaps_;
    std::vector<std::vector<std::string>> chain_;
};

static std::string iconFor(GAppInfo* info, const IconResolver& res) {
    GIcon* ic = g_app_info_get_icon(info);
    if (!ic) return "";
    if (G_IS_FILE_ICON(ic)) {
        gchar* p = g_file_get_path(g_file_icon_get_file(G_FILE_ICON(ic)));
        std::string s = p ? p : "";
        g_free(p);
        return exists(s) ? s : "";
    }
    if (G_IS_THEMED_ICON(ic)) {
        const gchar* const* names = g_themed_icon_get_names(G_THEMED_ICON(ic));
        // full-colour icons first; the "-symbolic" names GIO adds are monochrome glyphs
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; names && names[i]; i++) {
                std::string n = names[i];
                bool sym = n.size() > 9 && n.compare(n.size() - 9, 9, "-symbolic") == 0;
                if (sym != (pass == 1)) continue;
                if (std::string p = res.find(n); !p.empty() && (pass == 1 || p.find("-symbolic") == std::string::npos))
                    return p;
            }
    }
    return "";
}

// Outside apps that have a tile of ours in data/appicons (by desktop id, then by name).
static std::string themeFileFor(const std::string& id, const std::string& name) {
    static const std::vector<std::pair<const char*, const char*>> byId = {
        {"tuxmanager", "Activity Monitor"}, {"gnome-system-monitor", "Activity Monitor"},
        {"org.gnome.systemmonitor", "Activity Monitor"}, {"org.archlacos.installer", "Installer"},
    };
    std::string base = lower(id);
    if (base.size() > 8 && base.compare(base.size() - 8, 8, ".desktop") == 0) base.resize(base.size() - 8);
    if (size_t u = base.find('_'); u != std::string::npos) base = base.substr(u + 1);   // snap: firefox_firefox
    for (auto& [k, f] : byId)
        if (base == k || base.rfind(std::string(k) + "-", 0) == 0) return f;
    std::string n = lower(name);
    for (auto& [k, f] : byId)
        if (*f && n == lower(f)) return f;
    return "";
}

static int categoryFrom(const std::string& cats, const std::string& name) {
    auto has = [&](const char* c) {
        std::string k = std::string(";") + c + ";";
        return (";" + cats).find(k) != std::string::npos;
    };
    if (has("Game")) return Games;
    if (has("Development") || has("IDE")) return Developer;
    if (has("Chat") || has("InstantMessaging") || has("IRCClient") || has("VideoConference") || has("Telephony"))
        return Social;
    if (has("Graphics") || has("Photography") || has("2DGraphics") || has("3DGraphics") || has("VectorGraphics") ||
        has("RasterGraphics") || has("AudioVideoEditing") || has("Sequencer") || has("Midi") || has("Mixer"))
        return Creativity;
    if (has("AudioVideo") || has("Audio") || has("Video") || has("Player") || has("TV")) return Entertainment;
    if (has("Office") || has("WebBrowser") || has("Email") || has("Calendar") || has("ContactManagement") ||
        has("Finance") || has("Education") || has("Science") || has("Network"))
        return Productivity;
    if (has("Utility") || has("System") || has("Settings") || has("FileManager") || has("TerminalEmulator") ||
        has("Accessibility") || has("Monitor") || has("Archiving") || has("Core"))
        return Utilities;
    std::string n = lower(name);
    if (n.find("game") != std::string::npos) return Games;
    return Other;
}

// --------------------------------------------------------------- scanning
static std::vector<App> gApps;
static bool gScanned = false;
static time_t gScanTime = 0;

static time_t newestAppDir() {
    time_t t = 0;
    for (const auto& d : dataDirs()) {
        struct stat st {};
        if (stat((d + "/applications").c_str(), &st) == 0) t = std::max(t, st.st_mtime);
    }
    return t;
}

void rescan() {
    gScanned = true;
    gScanTime = newestAppDir();
    IconResolver res;
    std::vector<App> out;

    // Velocity OS's own apps first (they are separate processes started by the shell)
    // (the Thai names are po/th/common.po's, here too so Spotlight finds them in either language)
    // thaiName is the name only (shown: Activity Monitor, Launchpad); thaiSearch more words to find it by
    struct Own { const char* appId; const char* name; const char* theme; const char* search; const char* thaiName;
                 const char* thaiSearch = ""; };
    for (const Own& o : {Own{"files", "Files", "Files", "files finder file manager folders", "ตัวจัดการไฟล์",
                             "ไฟล์ โฟลเดอร์"},
                         Own{"terminal", "Terminal", "Terminal", "terminal shell console command line", "เทอร์มินัล"},
                         Own{"settings", "System Settings", "Settings", "system settings preferences control",
                             "การตั้งค่าระบบ"},
                         Own{"activity", "Activity Monitor", "Activity Monitor",
                             "activity monitor task manager processes cpu memory system monitor top kill",
                             "ตัวตรวจสอบกิจกรรม"},
                         Own{"preview", "Preview", "Preview", "preview image viewer pictures photos png jpeg",
                             "ดูตัวอย่าง", "รูปภาพ"},
                         Own{"calculator", "Calculator", "Calculator", "calculator calc math arithmetic",
                             "เครื่องคิดเลข"},
                         Own{"camera", "Camera", "Camera", "camera webcam photo booth selfie video", "กล้อง",
                             "ถ่ายรูป"},
                         Own{"diskutil", "Disk Utility", "Disk Utility",
                             "disk utility partition format erase mount drive ntfs lvm zfs gparted", "ยูทิลิตี้ดิสก์",
                             "ดิสก์ พาร์ทิชัน ฟอร์แมต ไดรฟ์"},
                         Own{"nearby", "Nearby", "Nearby", "nearby send share files transfer wireless network",
                             "ส่งใกล้ตัว",
                             "ส่งไฟล์ แชร์"},
                         Own{"mission-control", "Mission Control", "", "mission control windows expose overview spaces",
                             nullptr},
                         // the live medium's installer (os/archiso, os/debian), only there
                         Own{"installer", "Install Velocity OS", "Installer", "install installer setup disk arch",
                             "ติดตั้ง Velocity OS",
                             "ติดตั้ง"}}) {
        if (std::string(o.appId) == "installer" && !std::filesystem::exists("/run/archiso/bootmnt") &&
            !std::filesystem::exists("/run/velocity/live") &&   // (the Debian edition's USB stick)
            !getenv("VELOCITY_FAKE_INSTALL"))
            continue;
        App a;
        a.id = std::string("sphere:") + o.appId;
        a.name = o.name;
        a.themeFile = o.theme;
        a.search = lower(std::string(o.name) + " " + o.search + " sphere");
        if (o.thaiName) {
            a.nameIn[(int)i18n::Lang::Th] = o.thaiName;
            a.search += std::string(" ") + o.thaiName;
            if (*o.thaiSearch) a.search += std::string(" ") + o.thaiSearch;
        }
        a.category = Utilities;
        a.sphere = true;
        a.sphereAppId = o.appId;
        if (std::string(o.appId) != "mission-control") a.exec = std::string("velocity-") + o.appId;
        out.push_back(std::move(a));
    }

    // an entry's names (every language), keywords, category and icon
    auto fromEntry = [&](GAppInfo* info, const std::string& sid) {
        App a;
        a.id = sid;
        a.name = g_app_info_get_display_name(info) ? g_app_info_get_display_name(info) : g_app_info_get_name(info);
        if (a.name.empty()) return a;
        const char* desc = g_app_info_get_description(info);
        a.comment = desc ? desc : "";
        std::string cats;
        if (G_IS_DESKTOP_APP_INFO(info)) {
            GDesktopAppInfo* di = G_DESKTOP_APP_INFO(info);
            if (const char* g = g_desktop_app_info_get_generic_name(di)) a.generic = g;
            if (const char* c = g_desktop_app_info_get_categories(di)) cats = c;
            if (const char* const* kw = g_desktop_app_info_get_keywords(di))
                for (int i = 0; kw[i]; i++) a.search += std::string(" ") + kw[i];
            // every language's names, whatever this process's locale (GLib picks one by $LANG):
            // the untranslated Name= for English, Name[th] for Thai, Name[zh_CN] for Chinese...
            auto key = [di](const char* k) {
                char* v = g_desktop_app_info_get_string(di, k);
                std::string s = v ? v : "";
                g_free(v);
                return s;
            };
            if (std::string n = key("Name"); !n.empty()) a.name = n;
            if (std::string g = key("GenericName"); !g.empty()) a.generic = g;
            if (std::string c = key("Comment"); !c.empty()) a.comment = c;
            static const std::vector<const char*> locs[i18n::kLangCount] = {
                {}, {"th_TH", "th"}, {"vi_VN", "vi"}, {"zh_CN", "zh_Hans", "zh"}, {"ja_JP", "ja"}};
            for (int l = 1; l < i18n::kLangCount; l++) {
                for (const char* loc : locs[l]) {
                    std::string sfx = std::string("[") + loc + "]";
                    if (a.nameIn[l].empty()) a.nameIn[l] = key(("Name" + sfx).c_str());
                    if (a.genericIn[l].empty()) a.genericIn[l] = key(("GenericName" + sfx).c_str());
                    if (a.commentIn[l].empty()) a.commentIn[l] = key(("Comment" + sfx).c_str());
                    if (char* kw = g_desktop_app_info_get_string(di, ("Keywords" + sfx).c_str())) {
                        a.search += std::string(" ") + kw;
                        g_free(kw);
                    }
                }
                a.search += " " + a.nameIn[l] + " " + a.genericIn[l];
            }
        }
        const char* exe = g_app_info_get_executable(info);
        if (exe) a.exec = fs::path(exe).filename().string();
        a.search = lower(a.name + " " + a.generic + " " + a.search + " " +
                         (exe ? fs::path(exe).filename().string() : "") +
                         " " + sid);
        a.category = categoryFrom(cats, a.name);
        a.iconPath = iconFor(info, res);
        a.themeFile = themeFileFor(sid, a.name);
        return a;
    };
    // our own entries (org.velocityos.<id>.desktop) not listed above: every app added since, from its entry
    // (NoDisplay ones, the Velocity menu's and file types' helpers, are left out as for any other app)
    auto addOwn = [&](GAppInfo* info, const std::string& appId) {
        for (const App& o : out)
            if (o.sphere && o.sphereAppId == appId) return;
        if (!sphere::findApp(appId)) return;   // not a program of ours (velocity-<id>)
        App a = fromEntry(info, "org.velocityos." + appId + ".desktop");
        if (a.name.empty()) return;
        a.id = "sphere:" + appId;
        a.sphere = true;
        a.sphereAppId = appId;
        a.exec = "velocity-" + appId;
        a.search += " sphere velocity";
        if (const char* f = sphere::findApp(appId)->iconFile; f && *f) a.themeFile = f;
        // the system's tools (Media Device Manager, Hosts) with the other utilities, not in Entertainment
        if (G_IS_DESKTOP_APP_INFO(info))
            if (const char* c = g_desktop_app_info_get_categories(G_DESKTOP_APP_INFO(info)))
                if (strstr(c, "System;") || strstr(c, "Settings;")) a.category = Utilities;
        out.push_back(std::move(a));
    };
    auto ownId = [](const std::string& sid) {
        const std::string pre = "org.velocityos.", suf = ".desktop";
        if (sid.rfind(pre, 0) != 0 || sid.size() <= pre.size() + suf.size() ||
            sid.compare(sid.size() - suf.size(), suf.size(), suf) != 0)
            return std::string();
        return sid.substr(pre.size(), sid.size() - pre.size() - suf.size());
    };

    GList* list = g_app_info_get_all();
    std::set<std::string> seenNames;
    for (GList* l = list; l; l = l->next) {
        GAppInfo* info = G_APP_INFO(l->data);
        if (!g_app_info_should_show(info)) continue;
        const char* id = g_app_info_get_id(info);
        if (!id) continue;
        std::string sid = id;
        if (std::string own = ownId(sid); !own.empty()) {
            addOwn(info, own);
            continue;
        }
        static const std::set<std::string> kHiddenDuplicates = {
            "org.gnome.Nautilus.desktop", "org.gnome.Console.desktop", "org.gnome.Settings.desktop",
            "org.gnome.Calculator.desktop", "org.gnome.SystemMonitor.desktop", "gnome-system-monitor-kde.desktop",
            "org.gnome.TextEditor.desktop", "org.gnome.Loupe.desktop", "org.gnome.Papers.desktop",
            "org.gnome.Showtime.desktop", "org.gnome.Decibels.desktop", "org.gnome.Software.desktop",
            "org.gnome.Tour.desktop", "org.gnome.tweaks.desktop", "org.gnome.baobab.desktop",
            "mobi.phosh.MobileSettings.desktop", "mobi.phosh.MobileSettings.nobuiltins.desktop",
            "kvantummanager.desktop", "org.freedesktop.IBus.Setup.desktop", "org.freedesktop.MalcontentControl.desktop",
            "system-config-printer.desktop", "vkcube.desktop", "vkcubepp.desktop", "com.mattjakeman.ExtensionManager.desktop"
        };
        if (kHiddenDuplicates.count(sid)) continue;
        App a = fromEntry(info, sid);
        if (a.name.empty()) continue;
        out.push_back(std::move(a));
    }
    // run from the build tree (nothing installed): the entries in session/applications beside it
    {
        std::error_code ec;
        fs::path self = fs::read_symlink("/proc/self/exe", ec);
        fs::path dir = ec ? fs::path() : self.parent_path().parent_path() / "session" / "applications";
        if (!dir.empty() && fs::is_directory(dir, ec)) {
            std::vector<fs::path> files;
            for (const auto& e : fs::directory_iterator(dir, ec))
                if (e.path().extension() == ".in") files.push_back(e.path());
            std::sort(files.begin(), files.end());
            for (const fs::path& f : files) {
                std::string own = ownId(f.stem().string());   // org.velocityos.<id>.desktop(.in)
                if (own.empty()) continue;
                std::string installed = "org.velocityos." + own + ".desktop";
                if (GDesktopAppInfo* di = g_desktop_app_info_new(installed.c_str())) {   // installed: done above
                    g_object_unref(di);
                    continue;
                }
                // @PREFIX@/bin: the programs beside this one; @PREFIX@/share/velocityos: the tree's data/
                std::ifstream in(f);
                std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                for (auto [from, to] : {std::pair<std::string, std::string>{"@PREFIX@/bin", self.parent_path().string()},
                                        {"@PREFIX@/share/velocityos", (dir.parent_path().parent_path() / "data").string()}})
                    for (size_t at; (at = text.find(from)) != std::string::npos;) text.replace(at, from.size(), to);
                GKeyFile* kf = g_key_file_new();
                if (g_key_file_load_from_data(kf, text.data(), text.size(), G_KEY_FILE_NONE, nullptr))
                    if (GDesktopAppInfo* di = g_desktop_app_info_new_from_keyfile(kf)) {
                        if (g_app_info_should_show(G_APP_INFO(di))) addOwn(G_APP_INFO(di), own);
                        g_object_unref(di);
                    }
                g_key_file_free(kf);
            }
        }
    }
    g_list_free_full(list, g_object_unref);

    // alphabetical, ours mixed in (ties: ours first)
    std::sort(out.begin(), out.end(), [](const App& x, const App& y) {
        gchar* a = g_utf8_casefold(x.name.c_str(), -1);
        gchar* b = g_utf8_casefold(y.name.c_str(), -1);
        int r = g_utf8_collate(a, b);
        g_free(a);
        g_free(b);
        return r < 0 || (r == 0 && x.sphere && !y.sphere);
    });
    gApps = std::move(out);
}

const std::vector<App>& all() {
    if (!gScanned) rescan();
    return gApps;
}

bool changedOnDisk() { return gScanned && newestAppDir() > gScanTime; }

bool launch(const App& a, const std::string& token, std::string* error) {
    // Velocity OS's own apps start from their entries (session/applications: org.velocityos.<id>.desktop)
    std::string entry = a.sphere ? "org.velocityos." + a.sphereAppId + ".desktop" : a.id;
    GDesktopAppInfo* info = g_desktop_app_info_new(entry.c_str());
    if (!info && a.sphere) {
        // not installed (run from the build tree): the program beside this one; Mission Control is the shell's
        bool ok = a.sphereAppId == "mission-control" ? sphere::launch("shell", {"--send", "mission-control"})
                                                     : sphere::launch(a.sphereAppId, {}, token);
        if (!ok && error) *error = tr("Couldn't start the application.");
        if (ok) noteLaunched(a.id);
        return ok;
    }
    if (!info) {
        if (error) *error = tr("The application is no longer installed.");
        return false;
    }
    GAppLaunchContext* ctx = g_app_launch_context_new();
    if (!token.empty()) {
        g_app_launch_context_setenv(ctx, "XDG_ACTIVATION_TOKEN", token.c_str());
        g_app_launch_context_setenv(ctx, "DESKTOP_STARTUP_ID", token.c_str());
    }
    GError* err = nullptr;
    gboolean ok = g_app_info_launch(G_APP_INFO(info), nullptr, ctx, &err);
    if (!ok && error) *error = err ? std::string(err->message) : tr("Couldn't start the application.");
    if (err) g_error_free(err);
    g_object_unref(ctx);
    g_object_unref(info);
    if (ok) noteLaunched(a.id);
    return ok;
}

std::string findIcon(const std::string& name) {
    static IconResolver* res = new IconResolver();
    return res->find(name);
}

// ---------------------------------------------------------- the app chooser
std::string contentTypeOf(const std::string& path) {
    std::string out = "application/octet-stream";
    GFile* f = g_file_new_for_path(path.c_str());
    if (GFileInfo* i = g_file_query_info(f, G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, G_FILE_QUERY_INFO_NONE, nullptr,
                                         nullptr)) {
        if (const char* ct = g_file_info_get_content_type(i)) out = ct;
        g_object_unref(i);
    }
    g_object_unref(f);
    return out;
}

namespace {

// The mimeapps.list files in the order the XDG MIME Applications spec reads them (desktop-specific ones
// first in each directory), then the older defaults.list.
std::vector<std::string> mimeappsFiles() {
    std::vector<std::string> desktops;
    if (const char* d = getenv("XDG_CURRENT_DESKTOP")) {
        std::string s = d;
        for (size_t a = 0; a <= s.size();) {
            size_t b = s.find(':', a);
            if (b == std::string::npos) b = s.size();
            if (b > a) desktops.push_back(lower(s.substr(a, b - a)));
            a = b + 1;
        }
    }
    auto split = [](const char* v, const char* def) {
        std::vector<std::string> out;
        std::string s = v && *v ? v : def;
        for (size_t a = 0; a <= s.size();) {
            size_t b = s.find(':', a);
            if (b == std::string::npos) b = s.size();
            if (b > a) out.push_back(s.substr(a, b - a));
            a = b + 1;
        }
        return out;
    };
    std::string home = sysinfo::homeDir();
    const char* ch = getenv("XDG_CONFIG_HOME");
    const char* dh = getenv("XDG_DATA_HOME");
    std::vector<std::string> dirs{ch && *ch ? ch : home + "/.config"};
    for (auto& d : split(getenv("XDG_CONFIG_DIRS"), "/etc/xdg")) dirs.push_back(d);
    dirs.push_back((dh && *dh ? std::string(dh) : home + "/.local/share") + "/applications");
    for (auto& d : split(getenv("XDG_DATA_DIRS"), "/usr/local/share:/usr/share")) dirs.push_back(d + "/applications");
    std::vector<std::string> files;
    for (auto& d : dirs) {
        for (auto& de : desktops) files.push_back(d + "/" + de + "-mimeapps.list");
        files.push_back(d + "/mimeapps.list");
    }
    for (auto& d : dirs)
        if (d.size() > 13 && d.compare(d.size() - 13, 13, "/applications") == 0) files.push_back(d + "/defaults.list");
    return files;
}

// every [Default Applications] line of those files: type -> the desktop ids it names
std::vector<std::pair<std::string, std::vector<std::string>>> defaultLines() {
    std::vector<std::pair<std::string, std::vector<std::string>>> out;
    for (auto& path : mimeappsFiles()) {
        std::ifstream in(path);
        std::string line;
        bool inDefaults = false;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            if (line[0] == '[') {
                inDefaults = line == "[Default Applications]";
                continue;
            }
            size_t eq = line.find('=');
            if (!inDefaults || eq == std::string::npos) continue;
            std::vector<std::string> ids;
            std::string v = line.substr(eq + 1);
            for (size_t a = 0; a < v.size();) {
                size_t b = v.find(';', a);
                if (b == std::string::npos) b = v.size();
                if (b > a) ids.push_back(v.substr(a, b - a));
                a = b + 1;
            }
            out.push_back({line.substr(0, eq), ids});
        }
    }
    return out;
}

bool installed(const std::string& id) {
    GDesktopAppInfo* a = g_desktop_app_info_new(id.c_str());
    if (!a) return false;
    g_object_unref(a);
    return true;
}

} // namespace

bool defaultChosen(const std::string& type) {
    for (auto& [key, ids] : defaultLines()) {
        // every type is a kind of application/octet-stream, where only the chooser is named: not a choice
        if (key == "application/octet-stream" && type != key) continue;
        if (key != type && !g_content_type_is_a(type.c_str(), key.c_str())) continue;
        for (auto& id : ids)
            if (id != kChooserId && installed(id)) return true;
    }
    return false;
}

bool shouldAsk(const std::string& path) {
    std::string type = contentTypeOf(path);
    if (type == "inode/directory" || g_str_has_prefix(type.c_str(), "inode/")) return false;
    int apps = 0;
    GList* all = g_app_info_get_all_for_type(type.c_str());
    for (GList* l = all; l; l = l->next) {
        GAppInfo* a = G_APP_INFO(l->data);
        const char* id = g_app_info_get_id(a);
        if (id && strcmp(id, kChooserId) != 0 && g_app_info_should_show(a)) apps++;
    }
    g_list_free_full(all, g_object_unref);
    if (apps == 0) return true;                   // nothing opens it: choose one
    return apps > 1 && !defaultChosen(type);      // several, and none chosen
}

bool chooseApp(const std::vector<std::string>& paths, const std::string& token, bool always) {
    std::vector<std::string> args;
    if (always) args.push_back("--always");
    args.push_back("--");
    for (auto& p : paths) args.push_back(p);
    return sphere::launch("openwith", args, token);
}

std::string openFile(const std::string& path, const std::string& token) {
    if (shouldAsk(path) && chooseApp({path}, token, true)) return "";
    std::string type = contentTypeOf(path);
    GAppInfo* app = g_app_info_get_default_for_type(type.c_str(), FALSE);
    if (!app) return tr("There is no application set to open this kind of document.");
    GAppLaunchContext* ctx = g_app_launch_context_new();
    if (!token.empty()) {
        g_app_launch_context_setenv(ctx, "XDG_ACTIVATION_TOKEN", token.c_str());
        g_app_launch_context_setenv(ctx, "DESKTOP_STARTUP_ID", token.c_str());
    }
    GFile* f = g_file_new_for_path(path.c_str());
    GList* list = g_list_append(nullptr, f);
    GError* e = nullptr;
    bool ok = g_app_info_launch(app, list, ctx, &e);
    std::string err = ok ? "" : e ? e->message : tr("The application couldn't be opened.");
    if (e) g_error_free(e);
    g_list_free(list);
    g_object_unref(f);
    g_object_unref(ctx);
    g_object_unref(app);
    return err;
}

bool openUri(const std::string& uri, const std::string& token) {
    if (g_str_has_prefix(uri.c_str(), "file://") || (!uri.empty() && uri[0] == '/')) {
        std::string path = uri;
        if (uri[0] != '/') {
            gchar* p = g_filename_from_uri(uri.c_str(), nullptr, nullptr);
            path = p ? p : "";
            g_free(p);
        }
        struct stat st;
        if (!path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && shouldAsk(path))
            return chooseApp({path}, token, true);
    }
    GAppLaunchContext* ctx = g_app_launch_context_new();
    if (!token.empty()) {
        g_app_launch_context_setenv(ctx, "XDG_ACTIVATION_TOKEN", token.c_str());
        g_app_launch_context_setenv(ctx, "DESKTOP_STARTUP_ID", token.c_str());
    }
    std::string u = uri;
    if (!u.empty() && u[0] == '/') {   // a path: as a file:// URI
        gchar* fu = g_filename_to_uri(u.c_str(), nullptr, nullptr);
        u = fu ? fu : u;
        g_free(fu);
    }
    gboolean ok = g_app_info_launch_default_for_uri(u.c_str(), ctx, nullptr);
    g_object_unref(ctx);
    return ok;
}

// ----------------------------------------------------------------- recent
static std::string recentPath() {
    const char* xc = getenv("XDG_CONFIG_HOME");
    // next to settings.conf
    std::string dir = (xc && *xc ? std::string(xc) : sysinfo::homeDir() + "/.config") + "/velocityos";
    return dir + "/recent-apps";
}

std::vector<std::string> recent() {
    std::vector<std::string> out;
    std::ifstream in(recentPath());
    std::string line;
    while (std::getline(in, line))
        if (!line.empty()) out.push_back(line);
    return out;
}

void noteLaunched(const std::string& id) {
    auto r = recent();
    r.erase(std::remove(r.begin(), r.end(), id), r.end());
    r.insert(r.begin(), id);
    if (r.size() > 12) r.resize(12);
    std::error_code ec;
    fs::create_directories(fs::path(recentPath()).parent_path(), ec);
    std::ofstream out(recentPath());
    for (auto& s : r) out << s << "\n";
}

} // namespace sphere::apps
