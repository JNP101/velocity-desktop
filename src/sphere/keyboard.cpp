#include "sphere/keyboard.h"
#include "sphere/i18n.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>

#include <fcntl.h>
#include <langinfo.h>
#include <locale.h>
#include <monetary.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace sphere::kbd {

namespace {

std::string readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// ------------------------------------------------------------ gettext .mo (iso-codes' translations)
// msgid -> msgstr of one catalogue, read once
class Mo {
public:
    explicit Mo(const std::string& path) {
        std::string d = readFile(path);
        if (d.size() < 28) return;
        auto u32 = [&](size_t off) -> uint32_t {
            if (off + 4 > d.size()) return 0;
            uint32_t v;
            memcpy(&v, d.data() + off, 4);
            return swap_ ? __builtin_bswap32(v) : v;
        };
        uint32_t magic;
        memcpy(&magic, d.data(), 4);
        if (magic == 0x950412de) swap_ = false;
        else if (magic == 0xde120495) swap_ = true;
        else return;
        uint32_t n = u32(8), orig = u32(12), trans = u32(16);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t ol = u32(orig + i * 8), oo = u32(orig + i * 8 + 4);
            uint32_t tl = u32(trans + i * 8), to = u32(trans + i * 8 + 4);
            if (oo + ol > d.size() || to + tl > d.size() || !ol) continue;
            std::string id = d.substr(oo, ol), str = d.substr(to, tl);
            size_t z = str.find('\0');   // plural forms: the first
            if (z != std::string::npos) str.resize(z);
            if (!str.empty()) map_[id] = str;
        }
    }
    std::string get(const std::string& id) const {
        auto it = map_.find(id);
        return it == map_.end() ? id : it->second;
    }

private:
    bool swap_ = false;
    std::map<std::string, std::string> map_;
};

const Mo& isoMo(const char* domain) {
    static std::map<std::string, Mo> cache;
    auto it = cache.find(domain);
    if (it == cache.end())
        it = cache.emplace(domain, Mo("/usr/share/locale/th/LC_MESSAGES/" + std::string(domain) + ".mo")).first;
    return it->second;
}

// ------------------------------------------------------------ iso-codes JSON (one key per line)
// the objects of a list, as key -> value
std::vector<std::map<std::string, std::string>> isoJson(const std::string& file) {
    std::vector<std::map<std::string, std::string>> out;
    std::string text = readFile("/usr/share/iso-codes/json/" + file);
    std::map<std::string, std::string> cur;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        size_t a = line.find('"');
        if (line.find('}') != std::string::npos && (a == std::string::npos || line.find('}') < a)) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
            continue;
        }
        if (a == std::string::npos) continue;
        size_t b = line.find('"', a + 1);
        size_t c = line.find('"', b + 1);
        size_t e = c == std::string::npos ? std::string::npos : line.rfind('"');
        if (b == std::string::npos || c == std::string::npos || e <= c) continue;
        std::string v = line.substr(c + 1, e - c - 1);
        // \" and \\ only
        std::string un;
        for (size_t i = 0; i < v.size(); i++) {
            if (v[i] == '\\' && i + 1 < v.size()) un += v[++i];
            else un += v[i];
        }
        cur[line.substr(a + 1, b - a - 1)] = un;
        if (line.find('}') != std::string::npos) {
            out.push_back(cur);
            cur.clear();
        }
    }
    return out;
}

struct Names {
    std::map<std::string, std::string> lang;      // 639-1 and 639-3 code -> English name
    std::map<std::string, std::string> country;   // alpha-2 -> English name (the common one: "Iran")
    std::map<std::string, std::string> official;  // alpha-2 -> its "name" ("Iran, Islamic Republic of")
};
const Names& names() {
    static const Names n = [] {
        Names r;
        for (auto& o : isoJson("iso_639-3.json")) {
            std::string nm = o["name"];
            if (o.count("alpha_3")) r.lang[o["alpha_3"]] = nm;
            if (o.count("alpha_2")) r.lang[o["alpha_2"]] = nm;
        }
        for (auto& o : isoJson("iso_3166-1.json"))
            if (o.count("alpha_2")) {
                r.country[o["alpha_2"]] = o.count("common_name") ? o["common_name"] : o["name"];
                r.official[o["alpha_2"]] = o["name"];
            }
        return r;
    }();
    return n;
}

// ------------------------------------------------------------ evdev.xml (GMarkup)
struct XmlState {
    std::vector<Layout> out;
    std::vector<std::string> path;   // element names
    std::string text;
    Layout layout;                   // the <layout> being read
    Layout variant;                  // its <variant> being read
    bool inVariant = false;
};

void xmlStart(GMarkupParseContext*, const gchar* el, const gchar**, const gchar**, gpointer d, GError**) {
    auto* s = static_cast<XmlState*>(d);
    s->path.push_back(el);
    s->text.clear();
    if (!strcmp(el, "layout")) s->layout = Layout{};
    else if (!strcmp(el, "variant")) {
        s->variant = Layout{};
        s->inVariant = true;
    }
}
void xmlText(GMarkupParseContext*, const gchar* t, gsize n, gpointer d, GError**) {
    static_cast<XmlState*>(d)->text.append(t, n);
}
void xmlEnd(GMarkupParseContext*, const gchar* el, gpointer d, GError**) {
    auto* s = static_cast<XmlState*>(d);
    bool inLayoutList = std::find(s->path.begin(), s->path.end(), "layoutList") != s->path.end();
    if (inLayoutList) {
        Layout& L = s->inVariant ? s->variant : s->layout;
        std::string t = s->text;
        if (!strcmp(el, "name") && s->path.size() >= 2 && s->path[s->path.size() - 2] == "configItem") L.id = t;
        else if (!strcmp(el, "description")) L.name = t;
        else if (!strcmp(el, "shortDescription")) L.shortName = t;
        else if (!strcmp(el, "iso639Id")) L.languages.push_back(t);
        else if (!strcmp(el, "iso3166Id")) L.countries.push_back(t);
        else if (!strcmp(el, "variant")) {
            Layout v = s->variant;
            v.id = s->layout.id + "+" + v.id;
            if (v.shortName.empty()) v.shortName = s->layout.shortName;
            if (v.languages.empty()) v.languages = s->layout.languages;
            if (v.countries.empty()) v.countries = s->layout.countries;
            s->out.push_back(v);
            s->inVariant = false;
        } else if (!strcmp(el, "configItem") && !s->inVariant && s->path.size() >= 2 &&
                   s->path[s->path.size() - 2] == "layout") {
            if (s->layout.shortName.empty()) s->layout.shortName = s->layout.id;
            s->out.push_back(s->layout);   // the layout itself, before its variants
        }
    }
    s->text.clear();
    if (!s->path.empty()) s->path.pop_back();
}

// GSettings, only when the schema is installed
GSettings* settingsFor(const char* schema) {
    static std::map<std::string, GSettings*> cache;
    auto it = cache.find(schema);
    if (it != cache.end()) return it->second;
    GSettings* g = nullptr;
    if (GSettingsSchemaSource* src = g_settings_schema_source_get_default())
        if (GSettingsSchema* sc = g_settings_schema_source_lookup(src, schema, TRUE)) {
            g_settings_schema_unref(sc);
            g = g_settings_new(schema);
        }
    cache[schema] = g;
    return g;
}
constexpr const char* kInput = "org.gnome.desktop.input-sources";

std::vector<std::string> xkbOptions() {
    std::vector<std::string> out;
    GSettings* g = settingsFor(kInput);
    if (!g) return out;
    gchar** v = g_settings_get_strv(g, "xkb-options");
    for (gchar** p = v; p && *p; p++) out.push_back(*p);
    g_strfreev(v);
    return out;
}

} // namespace

// ================================================================= layouts
const std::vector<Layout>& layouts() {
    static const std::vector<Layout> all = [] {
        XmlState st;
        for (const char* f : {"/usr/share/X11/xkb/rules/evdev.xml", "/usr/share/xkeyboard-config-2/rules/evdev.xml",
                              "/usr/share/X11/xkb/rules/base.xml"}) {
            std::string xml = readFile(f);
            if (xml.empty()) continue;
            GMarkupParser p{xmlStart, xmlEnd, xmlText, nullptr, nullptr};
            GMarkupParseContext* ctx = g_markup_parse_context_new(&p, (GMarkupParseFlags)0, &st, nullptr);
            g_markup_parse_context_parse(ctx, xml.data(), (gssize)xml.size(), nullptr);
            g_markup_parse_context_free(ctx);
            if (!st.out.empty()) break;
        }
        return st.out;
    }();
    return all;
}

const Layout* findLayout(const std::string& id) {
    for (auto& l : layouts())
        if (l.id == id) return &l;
    return nullptr;
}

std::string layoutName(const std::string& id) {
    if (const Layout* l = findLayout(id)) return l->name;
    return id;
}

std::string languageName(const std::string& code) {
    auto& n = names().lang;
    auto it = n.find(code);
    if (it == n.end()) return code;
    std::string nm = i18n::thai() ? isoMo("iso_639-3").get(it->second) : it->second;
    // "Modern Greek (1453-)": not the years
    if (size_t o = nm.rfind(" ("); o != std::string::npos && nm.back() == ')' &&
        nm.find_first_of("0123456789", o) != std::string::npos)
        nm.resize(o);
    return nm;
}

std::string countryName(const std::string& code) {
    auto& n = names().country;
    auto it = n.find(code);
    if (it == n.end()) return code;
    if (!i18n::thai()) return it->second;
    // the translation of the common name, else of the official one
    std::string t = isoMo("iso_3166-1").get(it->second);
    if (t == it->second)
        if (auto o = names().official.find(code); o != names().official.end()) t = isoMo("iso_3166-1").get(o->second);
    return t;
}

std::vector<Language> layoutLanguages() {
    std::set<std::string> codes;
    for (auto& l : layouts())
        for (auto& c : l.languages) codes.insert(c);
    std::vector<Language> out;
    for (auto& c : codes)
        if (std::string n = languageName(c); n != c) out.push_back({c, n});   // not the codes iso-codes doesn't name
    // in Thai: the names iso-codes translates first (Thai script), then the ones it leaves in English
    auto latin = [](const std::string& s) { return !s.empty() && (unsigned char)s[0] < 0x80; };
    std::sort(out.begin(), out.end(), [&](const Language& a, const Language& b) {
        bool la = i18n::thai() && latin(a.name), lb = i18n::thai() && latin(b.name);
        return la != lb ? lb : a.name < b.name;
    });
    return out;
}

std::vector<const Layout*> layoutsFor(const std::string& lang) {
    std::vector<const Layout*> out;
    for (auto& l : layouts())
        if (std::find(l.languages.begin(), l.languages.end(), lang) != l.languages.end()) out.push_back(&l);
    return out;
}

std::vector<Source> sources() {
    std::vector<Source> out;
    GSettings* g = settingsFor(kInput);
    if (!g) return out;
    GVariant* v = g_settings_get_value(g, "sources");
    GVariantIter it;
    g_variant_iter_init(&it, v);
    const char *a, *b;
    while (g_variant_iter_next(&it, "(&s&s)", &a, &b)) out.push_back({a, b});
    g_variant_unref(v);
    if (out.empty()) out.push_back({"xkb", "us"});   // none set: what velocityos-session and xkb use
    return out;
}

void setSources(const std::vector<Source>& s) {
    GSettings* g = settingsFor(kInput);
    if (!g) return;
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(ss)"));
    for (auto& [t, id] : s) g_variant_builder_add(&b, "(ss)", t.c_str(), id.c_str());
    g_settings_set_value(g, "sources", g_variant_builder_end(&b));
    g_settings_sync();
}

const std::vector<SwitchChoice>& switchChoices() {
    static const std::vector<SwitchChoice> c = {
        {"", N_("Super+Space")},                     // grp:win_space_toggle, the default
        {"grp:alt_shift_toggle", N_("Alt+Shift")},
        {"grp:ctrl_shift_toggle", N_("Ctrl+Shift")},
        {"grp:ctrl_space_toggle", N_("Ctrl+Space")},
        {"grp:alt_space_toggle", N_("Alt+Space")},
        {"grp:caps_toggle", N_("Caps Lock")},
        {"grp:toggle", N_("Right Alt")},
        {"grp:menu_toggle", N_("Menu key")},
    };
    return c;
}

std::string switchOption() {
    for (auto& o : xkbOptions())
        if (o.rfind("grp:", 0) == 0) return o == "grp:win_space_toggle" ? "" : o;
    return "";
}

void setSwitchOption(const std::string& grp) {
    GSettings* g = settingsFor(kInput);
    if (!g) return;
    std::vector<std::string> opts;
    for (auto& o : xkbOptions())
        if (o.rfind("grp:", 0) != 0) opts.push_back(o);
    if (!grp.empty()) opts.push_back(grp);
    std::vector<const char*> v;
    for (auto& o : opts) v.push_back(o.c_str());
    v.push_back(nullptr);
    g_settings_set_strv(g, "xkb-options", v.data());
    g_settings_sync();
}

bool apply() {
    // the same as velocityos-session at login
    std::string layoutsCsv, variantsCsv;
    int n = 0;
    for (auto& [type, id] : sources()) {
        if (type != "xkb") continue;
        size_t plus = id.find('+');
        std::string l = id.substr(0, plus), v = plus == std::string::npos ? "" : id.substr(plus + 1);
        layoutsCsv += (n ? "," : "") + l;
        variantsCsv += (n ? "," : "") + v;
        n++;
    }
    if (!n) layoutsCsv = "us";
    std::string opts;
    bool grp = false;
    for (auto& o : xkbOptions()) {
        opts += (opts.empty() ? "" : ",") + o;
        grp |= o.rfind("grp:", 0) == 0;
    }
    if (n > 1 && !grp) opts += std::string(opts.empty() ? "" : ",") + "grp:win_space_toggle";
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    if (!rt || !*rt || !wd || !*wd || wd[0] == '/') return false;
    std::string path = std::string(rt) + "/velocity-compositor-" + wd + ".ctl";
    int fd = open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;   // no velocity-compositor (another desktop): its own settings
    std::string cmd = "keymap " + layoutsCsv + "\t" + variantsCsv + "\t" + opts + "\n";
    bool ok = write(fd, cmd.data(), cmd.size()) == (ssize_t)cmd.size();
    close(fd);
    return ok;
}

// ================================================================= regions
namespace {
// "th_TH.UTF-8" / "th_TH.utf8" -> "th_th.utf8": as locale -a and the setting may spell it
std::string normLocale(std::string s) {
    s = lower(s);
    std::string o;
    for (char c : s)
        if (c != '-') o += c;
    return o;
}
std::set<std::string>& installedSet() {
    static std::set<std::string> s;
    static bool read = false;
    if (!read) {
        read = true;
        std::string out = sysinfo::runCommand("/", "locale -a 2>/dev/null");
        std::istringstream in(out);
        std::string l;
        while (std::getline(in, l))
            if (!l.empty()) s.insert(normLocale(l));
    }
    return s;
}
void rereadInstalled() {
    installedSet().clear();
    std::string out = sysinfo::runCommand("/", "locale -a 2>/dev/null");
    std::istringstream in(out);
    std::string l;
    while (std::getline(in, l))
        if (!l.empty()) installedSet().insert(normLocale(l));
}
std::vector<Region>& regionList() {
    static std::vector<Region> r;
    return r;
}
std::string builtLang;   // the interface language the names are in
} // namespace

bool localeInstalled(const std::string& locale) { return installedSet().count(normLocale(locale)) > 0; }

std::string regionName(const std::string& locale) {
    std::string base = locale.substr(0, locale.find('.'));
    std::string mod;
    if (size_t at = base.find('@'); at != std::string::npos) {
        mod = base.substr(at + 1);
        base.resize(at);
    }
    size_t us = base.find('_');
    std::string lang = base.substr(0, us), country = us == std::string::npos ? "" : base.substr(us + 1);
    std::string ln = languageName(lang), cn = country.empty() ? "" : countryName(country);
    std::string n = cn.empty() || cn == ln ? (cn.empty() ? ln : cn) : cn + " (" + ln + ")";
    if (!mod.empty()) n += " · " + mod;
    return n;
}

const std::vector<Region>& regions() {
    std::vector<Region>& r = regionList();
    if (!r.empty() && builtLang == i18n::code()) return r;
    r.clear();
    builtLang = i18n::code();
    std::istringstream in(readFile("/usr/share/i18n/SUPPORTED"));
    std::string line;
    std::set<std::string> seen;
    while (std::getline(in, line)) {
        size_t sp = line.find(' ');
        if (sp == std::string::npos || line.substr(sp + 1) != "UTF-8") continue;
        std::string loc = line.substr(0, sp);
        if (loc.find('_') == std::string::npos || !seen.insert(loc).second) continue;
        Region g;
        g.locale = loc;
        std::string base = loc.substr(0, loc.find_first_of(".@"));
        g.lang = base.substr(0, base.find('_'));
        g.country = base.substr(base.find('_') + 1);
        g.name = regionName(loc);
        g.installed = localeInstalled(loc);
        r.push_back(g);
    }
    auto latin = [](const std::string& s) { return !s.empty() && (unsigned char)s[0] < 0x80; };
    std::sort(r.begin(), r.end(), [&](const Region& a, const Region& b) {
        bool la = i18n::thai() && latin(a.name), lb = i18n::thai() && latin(b.name);
        return la != lb ? lb : a.name < b.name;
    });
    return r;
}

std::string region() {
    GSettings* g = settingsFor("org.gnome.system.locale");
    if (!g) return "";
    gchar* s = g_settings_get_string(g, "region");
    std::string v = s ? s : "";
    g_free(s);
    return v;
}

void setRegion(const std::string& locale) {
    GSettings* g = settingsFor("org.gnome.system.locale");
    if (!g) return;
    g_settings_set_string(g, "region", locale.c_str());
    g_settings_sync();
}

Formats formats(const std::string& locale) {
    Formats f;
    locale_t L = newlocale(LC_ALL_MASK, locale.c_str(), (locale_t)0);
    if (!L) return f;
    f.ok = true;
    time_t t = time(nullptr);
    tm now{};
    localtime_r(&t, &now);
    char buf[256];
    if (strftime_l(buf, sizeof buf, nl_langinfo_l(D_FMT, L), &now, L)) f.date = buf;
    if (strftime_l(buf, sizeof buf, nl_langinfo_l(T_FMT, L), &now, L)) f.time = buf;
    if (strftime_l(buf, sizeof buf, "%A %e %B %Y", &now, L)) {
        f.longDate = buf;
        size_t dbl = f.longDate.find("  ");   // %e pads with a space
        if (dbl != std::string::npos) f.longDate.erase(dbl, 1);
    }
    // 1234567.89 with the locale's separators
    std::string dec = nl_langinfo_l(RADIXCHAR, L), th = nl_langinfo_l(THOUSEP, L);
    std::string digits = "1234567", grouped;
    for (size_t i = 0; i < digits.size(); i++) {
        if (i && (digits.size() - i) % 3 == 0) grouped += th;
        grouped += digits[i];
    }
    f.number = grouped + (dec.empty() ? "." : dec) + "89";
    if (strfmon_l(buf, sizeof buf, L, "%n", 1234.56) > 0) f.currency = buf;
    // LC_MEASUREMENT: 1 metric, 2 US
#ifdef _NL_MEASUREMENT_MEASUREMENT
    f.metric = *nl_langinfo_l(_NL_MEASUREMENT_MEASUREMENT, L) != 2;
#else
    f.metric = true;
#endif
    // the first day: _NL_TIME_FIRST_WEEKDAY counts from the day _NL_TIME_WEEK_1STDAY is (19971130 Sunday)
#ifdef _NL_TIME_FIRST_WEEKDAY
    int first = *nl_langinfo_l(_NL_TIME_FIRST_WEEKDAY, L);
    long day1 = (long)(intptr_t)nl_langinfo_l(_NL_TIME_WEEK_1STDAY, L);
#else
    int first = 1;
    long day1 = 19971130;
#endif
    int base = day1 == 19971201 ? 1 : 0;
    f.firstDay = ((first - 1) + base + 7) % 7;
    freelocale(L);
    return f;
}

void installLocale(const std::string& locale, std::function<void(bool)> done) {
    for (char c : locale)
        if (!isalnum((unsigned char)c) && !strchr("_.@-", c)) {
            if (done) done(false);
            return;
        }
    // Debian / Ubuntu (supported.d): locale-gen NAME. Arch, Debian: the line in /etc/locale.gen, then locale-gen
    static const char* script =
        "L=\"$1\"; line=\"$L UTF-8\"\n"
        "if [ -d /var/lib/locales/supported.d ]; then exec locale-gen \"$L\"; fi\n"
        "f=/etc/locale.gen\n"
        "if grep -q \"^# *$line\" \"$f\" 2>/dev/null; then sed -i \"s|^# *$line|$line|\" \"$f\";\n"
        "elif ! grep -q \"^$line\" \"$f\" 2>/dev/null; then echo \"$line\" >> \"$f\"; fi\n"
        "exec locale-gen\n";
    GError* err = nullptr;
    GSubprocess* p = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &err, "pkexec", "/bin/sh", "-c", script, "sh",
                                      locale.c_str(),
                                      nullptr);
    if (!p) {
        if (err) g_error_free(err);
        if (done) done(false);
        return;
    }
    auto* cb = new std::function<void(bool)>(std::move(done));
    g_subprocess_wait_check_async(p, nullptr, [](GObject* o, GAsyncResult* r, gpointer d) {
        auto* cb = static_cast<std::function<void(bool)>*>(d);
        bool ok = g_subprocess_wait_check_finish(G_SUBPROCESS(o), r, nullptr);
        g_object_unref(o);
        rereadInstalled();
        regionList().clear();
        if (*cb) (*cb)(ok);
        delete cb;
    }, cb);
}

} // namespace sphere::kbd
