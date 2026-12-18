#include "fontlist.h"

#include "raster.h"
#include "sphere/i18n.h"
#include "sphere/sysinfo.h"

#include <fontconfig/fontconfig.h>
#include <gio/gio.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace fontsapp {

const Face& Family::regular() const {
    // upright, normal width, weight nearest Regular (80 in fontconfig)
    size_t best = 0;
    auto score = [](const Face& f) { return std::abs(f.weight - 80) + (f.slant ? 1000 : 0) + std::abs(f.width - 100) * 4; };
    for (size_t i = 1; i < faces.size(); i++)
        if (score(faces[i]) < score(faces[best])) best = i;
    return faces[best];
}

std::string userDir() {
    const char* dh = getenv("XDG_DATA_HOME");
    return (dh && *dh ? std::string(dh) : sysinfo::homeDir() + "/.local/share") + "/fonts";
}

bool isMine(const std::string& file) {
    std::string home = sysinfo::homeDir();
    for (const std::string& d : {userDir() + "/", home + "/.fonts/"})
        if (file.rfind(d, 0) == 0) return true;
    return false;
}

std::vector<Family> scan() {
    std::vector<Family> out;
    FcPattern* pat = FcPatternCreate();
    FcObjectSet* os = FcObjectSetBuild(FC_FAMILY, FC_STYLE, FC_FILE, FC_INDEX, FC_WEIGHT, FC_SLANT, FC_WIDTH,
                                       FC_SPACING, FC_LANG, FC_COLOR, nullptr);
    FcFontSet* fsx = FcFontList(nullptr, pat, os);
    std::map<std::string, size_t> at;
    for (int i = 0; fsx && i < fsx->nfont; i++) {
        FcPattern* p = fsx->fonts[i];
        FcChar8 *fam = nullptr, *style = nullptr, *file = nullptr;
        if (FcPatternGetString(p, FC_FAMILY, 0, &fam) != FcResultMatch || !fam) continue;
        if (FcPatternGetString(p, FC_FILE, 0, &file) != FcResultMatch || !file) continue;
        if (access((const char*)file, R_OK) != 0) continue;
        FcPatternGetString(p, FC_STYLE, 0, &style);
        Face f;
        f.file = (const char*)file;
        f.style = style ? (const char*)style : "Regular";
        int v = 0;
        double d = 0;
        if (FcPatternGetInteger(p, FC_INDEX, 0, &v) == FcResultMatch) f.index = v;
        if (FcPatternGetInteger(p, FC_WEIGHT, 0, &v) == FcResultMatch) f.weight = v;
        else if (FcPatternGetDouble(p, FC_WEIGHT, 0, &d) == FcResultMatch) f.weight = (int)d;   // (variable: a range)
        if (FcPatternGetInteger(p, FC_SLANT, 0, &v) == FcResultMatch) f.slant = v;
        if (FcPatternGetInteger(p, FC_WIDTH, 0, &v) == FcResultMatch) f.width = v;
        std::string name = (const char*)fam;
        auto it = at.find(name);
        if (it == at.end()) {
            it = at.emplace(name, out.size()).first;
            Family fm;
            fm.name = name;
            fm.mine = true;
            out.push_back(fm);
        }
        Family& fm = out[it->second];
        // a variable font is listed once for its whole range and again per named instance: keep the instances
        // when there are some (the same file with the same style name once)
        bool dup = std::any_of(fm.faces.begin(), fm.faces.end(),
                               [&](const Face& o) { return o.file == f.file && o.style == f.style; });
        if (dup) continue;
        fm.faces.push_back(f);
        fm.mine = fm.mine && isMine(f.file);
        int sp = 0;
        if (FcPatternGetInteger(p, FC_SPACING, 0, &sp) == FcResultMatch && sp >= FC_MONO) fm.mono = true;
        FcLangSet* ls = nullptr;
        if (FcPatternGetLangSet(p, FC_LANG, 0, &ls) == FcResultMatch && ls) {
            if (FcLangSetHasLang(ls, (const FcChar8*)"th") == FcLangEqual) fm.thai = true;
            for (const char* l : {"zh-cn", "zh-tw", "ja", "ko"})
                if (FcLangSetHasLang(ls, (const FcChar8*)l) == FcLangEqual) fm.cjk = true;
        }
        FcBool color = FcFalse;
        if (FcPatternGetBool(p, FC_COLOR, 0, &color) == FcResultMatch && color) fm.emoji = true;
    }
    if (fsx) FcFontSetDestroy(fsx);
    FcObjectSetDestroy(os);
    FcPatternDestroy(pat);
    // a family installed in more than one format (OpenType and Type 1, the URW fonts): each style once, from
    // the best file (OpenType / TrueType, then WOFF, then the rest)
    auto rank = [](const std::string& file) {
        std::string e = fs::path(file).extension().string();
        for (auto& c : e) c = (char)tolower((unsigned char)c);
        return e == ".otf" || e == ".ttf" || e == ".ttc" || e == ".otc" ? 0 : e == ".woff" || e == ".woff2" ? 1 : 2;
    };
    for (auto& fm : out) {
        std::stable_sort(fm.faces.begin(), fm.faces.end(),
                         [&](const Face& a, const Face& b) { return rank(a.file) < rank(b.file); });
        std::vector<Face> kept;
        for (auto& f : fm.faces) {
            bool same = std::any_of(kept.begin(), kept.end(), [&](const Face& k) {
                // (the same style from a file of another format: its weight may be rounded differently)
                return k.style == f.style && k.slant == f.slant && k.width == f.width &&
                       (k.weight == f.weight || rank(k.file) != rank(f.file));
            });
            if (!same) kept.push_back(f);
        }
        fm.faces = std::move(kept);
    }
    for (auto& fm : out)
        std::sort(fm.faces.begin(), fm.faces.end(), [](const Face& a, const Face& b) {
            if (a.width != b.width) return a.width < b.width;
            if (a.weight != b.weight) return a.weight < b.weight;
            if (a.slant != b.slant) return a.slant < b.slant;
            return a.style < b.style;
        });
    // by name, as people read it: case and a leading dot aside
    auto key = [](const std::string& s) {
        std::string k = s;
        if (!k.empty() && k[0] == '.') k.erase(0, 1);
        for (auto& c : k) c = (char)tolower((unsigned char)c);
        return k;
    };
    std::sort(out.begin(), out.end(), [&](const Family& a, const Family& b) { return key(a.name) < key(b.name); });
    return out;
}

void reload() { FcInitReinitialize(); }

static bool sameBytes(const std::string& a, const std::string& b) {
    std::error_code ec;
    if (fs::file_size(a, ec) != fs::file_size(b, ec) || ec) return false;
    std::ifstream x(a, std::ios::binary), y(b, std::ios::binary);
    char p[65536], q[65536];
    while (x && y) {
        x.read(p, sizeof p);
        y.read(q, sizeof q);
        if (x.gcount() != y.gcount() || memcmp(p, q, (size_t)x.gcount()) != 0) return false;
    }
    return true;
}

std::string install(const std::string& file, std::string* installedAs, bool* already) {
    if (already) *already = false;
    if (facesIn(file).empty()) return tr("It isn't a font file Velocity OS can read.");
    std::string dir = userDir();
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return ec.message();
    std::string name = fs::path(file).filename().string();
    std::string to = dir + "/" + name;
    if (fs::exists(to, ec)) {
        if (sameBytes(file, to)) {
            if (already) *already = true;
            if (installedAs) *installedAs = to;
            return "";
        }
        // another font of the same file name: this one beside it
        std::string stem = fs::path(name).stem().string(), ext = fs::path(name).extension().string();
        for (int n = 2; fs::exists(to, ec); n++) to = dir + "/" + stem + " " + std::to_string(n) + ext;
    }
    fs::copy_file(file, to, fs::copy_options::none, ec);
    if (ec) return ec.message();
    fs::permissions(to, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read,
                    ec);
    if (installedAs) *installedAs = to;
    return "";
}

std::string remove(const Family& f) {
    if (!f.mine) return tr("Fonts that came with the system can't be removed here.");
    std::vector<std::string> files;
    for (auto& fc : f.faces)
        if (std::find(files.begin(), files.end(), fc.file) == files.end()) files.push_back(fc.file);
    for (auto& path : files) {
        GFile* g = g_file_new_for_path(path.c_str());
        GError* e = nullptr;
        bool ok = g_file_trash(g, nullptr, &e);
        g_object_unref(g);
        forget(path);
        if (!ok) {
            std::string m = e ? e->message : tr("The file couldn't be moved to the Trash.");
            if (e) g_error_free(e);
            return m;
        }
    }
    return "";
}

void refreshCache() {
    std::string dir = userDir();
    pid_t pid = fork();
    if (pid == 0) {
        execlp("fc-cache", "fc-cache", "-f", dir.c_str(), (char*)nullptr);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, nullptr, 0);
}

} // namespace fontsapp
