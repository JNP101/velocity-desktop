#include "sphere/fonts.h"
#include "sphere/system.h"
#include "text/text.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fontconfig/fontconfig.h>
#include <fstream>
#include <set>
#include <sstream>
#include <strings.h>

namespace sphere::fonts {

namespace fs = std::filesystem;
constexpr const char* IFACE = "org.gnome.desktop.interface";

Prefs load(const Settings& s) {
    Prefs p;
    p.ui = s.str("font.ui");
    p.thai = s.str("font.thai");
    p.cjk = s.str("font.cjk");
    p.mono = s.str("font.mono");
    p.size = std::clamp((int)s.num("font.size"), 6, 32);
    p.others = s.flag("font.others");
    return p;
}

void save(Settings& s, const Prefs& p) {
    s.setStr("font.ui", p.ui);
    s.setStr("font.thai", p.thai);
    s.setStr("font.cjk", p.cjk);
    s.setStr("font.mono", p.mono);
    s.set("font.size", (float)p.size);
    s.setFlag("font.others", p.others);
}

std::vector<std::string> families(const std::string& lang, bool mono) {
    FcPattern* pat = FcPatternCreate();
    if (!lang.empty()) {
        FcLangSet* ls = FcLangSetCreate();
        FcLangSetAdd(ls, (const FcChar8*)lang.c_str());
        FcPatternAddLangSet(pat, FC_LANG, ls);
        FcLangSetDestroy(ls);
    }
    if (mono) FcPatternAddInteger(pat, FC_SPACING, FC_MONO);
    FcObjectSet* os = FcObjectSetBuild(FC_FAMILY, nullptr);
    FcFontSet* set = FcFontList(nullptr, pat, os);
    std::set<std::string> names;
    for (int i = 0; set && i < set->nfont; i++) {
        FcChar8* fam = nullptr;
        // the first name: the font's own (English) one
        if (FcPatternGetString(set->fonts[i], FC_FAMILY, 0, &fam) != FcResultMatch || !fam) continue;
        std::string n = (const char*)fam;
        if (n.empty() || n[0] == '.' || n.find(',') != std::string::npos) continue;   // hidden, or unusable in a list
        names.insert(n);
    }
    if (set) FcFontSetDestroy(set);
    FcObjectSetDestroy(os);
    FcPatternDestroy(pat);
    std::vector<std::string> out(names.begin(), names.end());
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return strcasecmp(a.c_str(), b.c_str()) < 0;
    });
    return out;
}

bool useHere(const Prefs& p) { return text::setFontChoice({p.ui, p.thai, p.cjk, p.mono}); }

static std::string configHome() {
    const char* c = getenv("XDG_CONFIG_HOME");
    return c && *c ? c : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.config";
}

static std::string xml(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else o += c;
    }
    return o;
}

// fontconfig: prefer lists for the generic families, per-language picks
static void writeFontconfig(const Prefs& p, bool any) {
    std::error_code ec;
    fs::path f = fs::path(configHome()) / "fontconfig" / "conf.d" / "50-velocityos-fonts.conf";
    if (!any) {
        fs::remove(f, ec);
        return;
    }
    fs::create_directories(f.parent_path(), ec);
    std::ostringstream o;
    o << "<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\">\n"
         "<!-- System Settings > Appearance > Advanced > Fonts writes this file; changes here are replaced -->\n"
         "<fontconfig>\n";
    if (!text::appFontsDir().empty()) o << "  <dir>" << xml(text::appFontsDir()) << "</dir>\n";
    auto prefer = [&](const char* generic, std::vector<std::string> fams) {
        fams.erase(std::remove(fams.begin(), fams.end(), std::string()), fams.end());
        if (fams.empty()) return;
        o << "  <alias binding=\"strong\">\n    <family>" << generic << "</family>\n    <prefer>\n";
        for (auto& x : fams) o << "      <family>" << xml(x) << "</family>\n";
        o << "    </prefer>\n  </alias>\n";
    };
    // the generic sans: the Latin font first (Velocity OS's Inter, then the usual ones, when none is
    // chosen: never a Thai or CJK font's own Latin letters), then Thai, then CJK for what it lacks
    if (!p.ui.empty() || !p.thai.empty() || !p.cjk.empty()) {
        std::vector<std::string> sans;
        if (!p.ui.empty()) sans.push_back(p.ui);
        else sans = {"Inter", "Inter Variable", "Noto Sans", "DejaVu Sans"};
        sans.push_back(p.thai);
        sans.push_back(p.cjk);
        for (const char* g : {"sans-serif", "sans", "Sans Serif", "system-ui"}) prefer(g, sans);
    }
    prefer("monospace", {p.mono});
    // text marked as Thai / Chinese / Japanese / Korean: its own font first, for any family asked for
    auto byLang = [&](const char* lang, const std::string& fam) {
        if (fam.empty()) return;
        o << "  <match target=\"pattern\">\n    <test name=\"lang\" compare=\"contains\"><string>" << lang
          << "</string></test>\n    <test name=\"family\" qual=\"any\"><string>sans-serif</string></test>\n"
             "    <edit name=\"family\" mode=\"prepend_first\" binding=\"strong\"><string>"
          << xml(fam) << "</string></edit>\n  </match>\n";
    };
    byLang("th", p.thai);
    for (const char* l : {"zh", "ja", "ko"}) byLang(l, p.cjk);
    o << "</fontconfig>\n";
    std::string tmp = f.string() + ".part";
    {
        std::ofstream out(tmp);
        out << o.str();
    }
    fs::rename(tmp, f, ec);
}

// key = value under [Settings] (GTK's settings.ini): replaced, or added; the rest kept
static void iniSet(const fs::path& f, const std::string& section, const std::string& key, const std::string& value) {
    std::error_code ec;
    std::vector<std::string> lines;
    {
        std::ifstream in(f);
        for (std::string l; std::getline(in, l);) lines.push_back(l);
    }
    bool inSec = false, done = false;
    int secEnd = -1;
    for (size_t i = 0; i < lines.size(); i++) {
        const std::string& l = lines[i];
        if (!l.empty() && l[0] == '[') {
            if (inSec && secEnd < 0) secEnd = (int)i;
            inSec = l == "[" + section + "]";
            continue;
        }
        if (!inSec) continue;
        size_t eq = l.find('=');
        std::string k = eq == std::string::npos ? "" : l.substr(0, eq);
        k.erase(k.find_last_not_of(" \t") + 1);
        if (k == key) {
            if (value.empty()) lines.erase(lines.begin() + (long)i);
            else lines[i] = key + "=" + value;
            done = true;
            break;
        }
    }
    if (!done) {
        if (value.empty()) {
            if (!fs::exists(f, ec)) return;
        } else {
            bool has = std::find(lines.begin(), lines.end(), "[" + section + "]") != lines.end();
            if (!has) {
                lines.push_back("[" + section + "]");
                lines.push_back(key + "=" + value);
            } else if (secEnd >= 0) {
                lines.insert(lines.begin() + secEnd, key + "=" + value);
            } else {
                lines.push_back(key + "=" + value);
            }
        }
    }
    fs::create_directories(f.parent_path(), ec);
    std::ofstream out(f);
    for (auto& l : lines) out << l << "\n";
}

// Qt's font string: "Family,points,-1,5,weight,0,0,0,0,0" (Qt 5's 10 fields; Qt 6 reads them too)
static std::string qtFont(const std::string& fam, int size, int weight) {
    return fam + "," + std::to_string(size) + ",-1,5," + std::to_string(weight) + ",0,0,0,0,0";
}

void apply(const Prefs& p) {
    bool any = p.others && (!p.ui.empty() || !p.thai.empty() || !p.cjk.empty() || !p.mono.empty() || p.size != 11);
    writeFontconfig(p, any && (!p.ui.empty() || !p.thai.empty() || !p.cjk.empty() || !p.mono.empty()));
    std::error_code ec;
    fs::path cfg = configHome();
    // GTK: the interface font is "Family Size"; unset: GNOME's default again
    std::string ui = any ? (p.ui.empty() ? "Sans" : p.ui) + " " + std::to_string(p.size) : "";
    std::string mono = any ? (p.mono.empty() ? "Monospace" : p.mono) + " " + std::to_string(p.size) : "";
    if (any) {
        sys::gsSetString(IFACE, "font-name", ui);
        sys::gsSetString(IFACE, "document-font-name", ui);
        sys::gsSetString(IFACE, "monospace-font-name", mono);
    } else {
        sys::gsReset(IFACE, "font-name");
        sys::gsReset(IFACE, "document-font-name");
        sys::gsReset(IFACE, "monospace-font-name");
    }
    for (const char* v : {"gtk-3.0", "gtk-4.0"}) iniSet(cfg / v / "settings.ini", "Settings", "gtk-font-name", ui);
    // Qt: KDE's platform theme and KDE apps read kdeglobals; qt5ct / qt6ct their own file (only if set up)
    std::string qUi = any ? qtFont(p.ui.empty() ? "Sans Serif" : p.ui, p.size, 50) : "";
    std::string qMono = any ? qtFont(p.mono.empty() ? "Monospace" : p.mono, p.size, 50) : "";
    // (left as they are when going back to the defaults: they may be the person's own)
    if (any) {
        iniSet(cfg / "kdeglobals", "General", "font", qUi);
        iniSet(cfg / "kdeglobals", "General", "menuFont", qUi);
        iniSet(cfg / "kdeglobals", "General", "toolBarFont", qUi);
        iniSet(cfg / "kdeglobals", "General", "fixed", qMono);
    }
    for (const char* ct : {"qt5ct/qt5ct.conf", "qt6ct/qt6ct.conf"})
        if (any && fs::exists(cfg / ct, ec)) {
            iniSet(cfg / ct, "Fonts", "general", qUi.empty() ? "" : "\"" + qUi + "\"");
            iniSet(cfg / ct, "Fonts", "fixed", qMono.empty() ? "" : "\"" + qMono + "\"");
        }
}

} // namespace sphere::fonts
