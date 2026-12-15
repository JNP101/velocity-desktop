#include "common.h"
#include "network.h"
#include "ops.h"
#include "sphere/appindex.h"
#include "sphere/docicons.h"
#include "sphere/sysinfo.h"

#include <xkbcommon/xkbcommon-keysyms.h>

#include <cmath>
#include <filesystem>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace finder {

using namespace sphere;

FileEntry entryFor(const std::string& path) {
    FileEntry e;
    e.path = path;
    e.name = files::baseName(path);
    struct stat st;
    if (stat(path.c_str(), &st) == 0) {
        e.dir = S_ISDIR(st.st_mode);
        e.size = e.dir ? 0 : (uintmax_t)st.st_size;
        e.mtime = st.st_mtime;
    }
    e.type = files::contentType(path, e.dir);
    readLink(e);
    sniffProgram(e);
    return e;
}

void readLink(FileEntry& e) {
    struct stat ls;
    if (lstat(e.path.c_str(), &ls) != 0 || !S_ISLNK(ls.st_mode)) return;
    e.link = true;
    std::string t(4096, '\0');
    ssize_t n = readlink(e.path.c_str(), t.data(), t.size() - 1);
    e.target = n > 0 ? t.substr(0, n) : "";
    struct stat st;
    if (stat(e.path.c_str(), &st) != 0) {   // nothing there now
        e.broken = true;
        e.dir = false;
        e.size = 0;
        e.mtime = ls.st_mtime;
        e.type = "inode/symlink";
        return;
    }
    // "notes" -> "notes.md": the kind its original's name says
    if (!e.dir && files::baseName(e.path).find('.') == std::string::npos) {
        std::string orig = originalOf(e.path);
        if (!orig.empty()) e.type = files::contentType(orig, false);
    }
}

std::string originalOf(const std::string& path) {
    std::error_code ec;
    auto p = std::filesystem::canonical(path, ec);
    return ec ? "" : p.string();
}

std::string kindOf(const FileEntry& e) {
    if (e.app >= 0) return tr("Application");
    if (e.link) return tr("Alias");
    return files::kindName(e.type);
}

namespace {

// an ELF executable: at a fixed address, or position-independent with an interpreter (not a library)
bool elfProgram(const std::string& path, const std::string& name) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    unsigned char h[64];
    ssize_t n = pread(fd, h, sizeof h, 0);
    bool result = false;
    if (n >= 52 && !memcmp(h, "\x7f" "ELF", 4) && (h[4] == 1 || h[4] == 2) && (h[5] == 1 || h[5] == 2)) {
        bool b64 = h[4] == 2, le = h[5] == 1;
        auto u16 = [&](const unsigned char* p) { return le ? p[0] | p[1] << 8 : p[0] << 8 | p[1]; };
        auto u32 = [&](const unsigned char* p) {
            return le ? (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24
                      : (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
        };
        auto u64 = [&](const unsigned char* p) {
            return le ? (uint64_t)u32(p + 4) << 32 | u32(p) : (uint64_t)u32(p) << 32 | u32(p + 4);
        };
        int type = u16(h + 16);
        if (type == 2) {   // ET_EXEC
            result = true;
        } else if (type == 3 && (!b64 || n >= 64)) {   // ET_DYN: a PIE program has an interpreter, a library doesn't
            uint64_t phoff = b64 ? u64(h + 32) : u32(h + 28);
            int phentsize = u16(h + (b64 ? 54 : 42)), phnum = u16(h + (b64 ? 56 : 44));
            bool interp = false;
            for (int i = 0; i < phnum && i < 64 && phentsize >= 4 && !interp; i++) {
                unsigned char ph[4];
                if (pread(fd, ph, 4, (off_t)(phoff + (uint64_t)i * phentsize)) != 4) break;
                interp = u32(ph) == 3;   // PT_INTERP
            }
            // (static-pie programs have no interpreter: anything not named like a library counts)
            result = interp || name.find(".so") == std::string::npos;
        }
    }
    close(fd);
    return result;
}

} // namespace

void sniffProgram(FileEntry& e) {
    if (e.dir || e.size < 52) return;
    const std::string& t = e.type;
    // only files whose name says nothing (or says "program"): documents never get read here
    bool unknown = t == "application/octet-stream" || t == "application/x-executable" ||
        t == "application/x-pie-executable" ||
                   t == "application/x-sharedlib" || t == "application/x-appimage" || t == "application/vnd.appimage" ||
                   (t == "text/plain" && e.name.find('.') == std::string::npos);
    if (!unknown || !elfProgram(e.path, e.name)) return;
    e.program = true;
    e.exec = access(e.path.c_str(), X_OK) == 0;
    if (t != "application/vnd.appimage" && t != "application/x-appimage") e.type = "application/x-executable";
}

std::string dateOf(long long t) {
    if (t <= 0) return "--";
    time_t tt = (time_t)t, nowt = time(nullptr);
    tm a{}, b{};
    localtime_r(&tt, &a);
    localtime_r(&nowt, &b);
    std::string hm = i18n::strftime("%H:%M", a);
    long days = (long)(b.tm_year - a.tm_year) * 366 + (b.tm_yday - a.tm_yday);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) return trf("Today at %1", hm);
    if (days == 1) return trf("Yesterday at %1", hm);
    return i18n::strftime(tr("%b %-d, %Y at %H:%M"), a);
}

std::string longDate(long long t) {
    if (t <= 0) return "--";
    time_t tt = (time_t)t;
    tm a{};
    localtime_r(&tt, &a);
    return i18n::strftime(tr("%A, %B %-d, %Y at %H:%M"), a);
}

std::string humanBytes(uintmax_t b) {
    if (b == 0) return tr("Zero bytes");
    if (b < 1000) return trn("%1 byte", "%1 bytes", (long long)b);
    char buf[32];
    double v = (double)b;
    const char* units[] = {"bytes", "KB", "MB", "GB", "TB"};
    int u = 0;
    while (v >= 1000 && u < 4) { v /= 1000; u++; }
    snprintf(buf, sizeof buf, "%.1f %s", v, units[u]);
    return buf;
}

std::string placeName(const std::string& path) {
    static const std::string home = sysinfo::homeDir();
    if (path == kAppsPlace) return tr("Applications");
    if (path == kNetPlace) return tr("Network");
    if (path == kComputerPlace) return tr("This Computer");
    if (path.rfind(kNetPlace, 0) == 0) return net::hostOf(path.substr(kNetPlace.size()));   // a server's shares
    if (path.size() > 1 && path != home)   // a share's top folder: its name ("media on nas")
        for (auto& m : net::mountedShares())
            if (m.path == path) return m.name;
    if (path == files::trashFiles()) return tr("Trash");
    if (path == "/") return "Velocity HD";   // the system disk's name
    if (files::parentOf(path) == home) {
        // the folders on disk keep their English names; the sidebar and titles say them in the user's language
        static const char* const known[] = {N_("Desktop"), N_("Documents"), N_("Downloads"), N_("Music"),
                                            N_("Pictures"), N_("Videos")};
        std::string n = files::baseName(path);
        for (const char* k : known)
            if (n == k) return tr(k);
    }
    std::string n = files::baseName(path);
    return n.empty() ? path : n;
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string utf8(uint32_t c) {
    std::string s;
    if (c < 0x80) s += (char)c;
    else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) {
        s += (char)(0xE0 | (c >> 12));
        s += (char)(0x80 | ((c >> 6) & 0x3F));
        s += (char)(0x80 | (c & 0x3F));
    }
    else {
        s += (char)(0xF0 | (c >> 18));
        s += (char)(0x80 | ((c >> 12) & 0x3F));
        s += (char)(0x80 | ((c >> 6) & 0x3F));
        s += (char)(0x80 | (c & 0x3F));
    }
    return s;
}

std::string tilde(const std::string& p) {
    static const std::string home = sysinfo::homeDir();
    return p.rfind(home, 0) == 0 ? "~" + p.substr(home.size()) : p;
}

bool isText(const FileEntry& e) {
    if (e.dir || e.app >= 0 || e.size > 4 * 1024 * 1024) return false;
    const std::string& t = e.type;
    if (t.rfind("text/", 0) == 0) return true;
    for (const char* k : {"application/json", "application/xml", "application/javascript", "application/x-shellscript",
                          "application/x-desktop", "application/toml", "application/x-yaml", "application/sql",
                          "application/x-perl", "application/x-ruby", "application/x-php", "application/x-python"})
        if (t == k) return true;
    return false;
}

// ---------------------------------------------------------------- FilesApp
FilesApp::FilesApp(int w, int h) : App(*findApp("files"), w, h) {}

void FilesApp::drawIcon(const FileEntry& e, const Rect& f, bool big, bool thumbs) {
    auto& R = r();
    Rect box = big ? f : f.inset(-1.5f);
    if (e.link && e.broken) {   // the original can't be found: the alias page, faded
        float o = R.opacity();
        R.setOpacity(o * 0.55f);
        if (gfx::Texture t = themeIcon("alias file")) R.image(box, t.id, 0);
        else symbol(f.inset(big ? f.w * 0.18f : 1), "text.document", fg(0.8f), 106);
        R.setOpacity(o);
        return;
    }
    drawIconOf(e, f, big, thumbs);
    if (e.link)   // the arrow in the corner (the emblem is drawn on the whole icon's square)
        if (gfx::Texture t = themeIcon("emblem alias")) R.image(box, t.id, 0);
}

void FilesApp::drawIconOf(const FileEntry& e, const Rect& f, bool big, bool thumbs) {
    auto& R = r();
    float sc = R.scale();
    auto contain = [&](const gfx::Texture& t, const Rect& box) {
        float k = std::min(box.w / t.w, box.h / t.h);
        return Rect{box.cx() - t.w * k / 2, box.cy() - t.h * k / 2, t.w * k, t.h * k};
    };
    if (e.app >= 0) {
        const auto& all = apps::all();
        if (e.app < (int)all.size()) {
            const auto& a = all[e.app];
            if (!a.themeFile.empty())
                if (gfx::Texture t = themeIcon(a.themeFile)) {
                    R.image(f.inset(-f.w * 0.06f), t.id, 0);
                    return;
                }
            if (!a.iconPath.empty()) {
                int px = (int)std::ceil(f.w * sc);
                if (gfx::Texture t = R.loadImage(a.iconPath, px, px, true)) {
                    R.image(contain(t, f.inset(f.w * 0.06f)), t.id, 0);
                    return;
                }
            }
        }
        symbol(f.inset(f.w * 0.15f), "app", Color::white(0.7f), 115);
        return;
    }
    if (!e.icon.empty()) {   // This Computer: disks, the Network
        if (gfx::Texture t = themeIcon(e.icon)) R.image(big ? f : f.inset(-1.5f), t.id, 0);
        else symbol(f.inset(big ? f.w * 0.1f : 0.5f), e.icon == "network" ? "network" : "internaldrive", fg(0.7f), 116);
        return;
    }
    if (e.dir) {
        static const std::string home = sysinfo::homeDir();
        std::string file = "folder default";
        if (e.path == home) file = "folder home";
        else if (files::parentOf(e.path) == home) {
            static const std::pair<const char*, const char*> special[] = {
                {"Desktop", "folder desktop"}, {"Documents", "folder docs"}, {"Downloads", "folder downloads"},
                {"Music", "folder music"}, {"Pictures", "folder pictures"}, {"Videos", "folder videos"},
                {"Games", "folder games"},
                {"Public", "folder public"}};
            for (auto& [n, fl] : special)
                if (e.name == n) file = fl;
        }
        if (file == "folder default" && !e.path.empty() && access(e.path.c_str(), R_OK | X_OK) != 0)
            file = "folder locked";
        if (gfx::Texture t = themeIcon(file)) R.image(big ? f : f.inset(-1.5f), t.id, 0);
        else symbol(f.inset(big ? f.w * 0.1f : 0), "folder.fill", Color::rgb(100, 178, 255), 105);
        return;
    }
    if (e.type == "x-sphere/server") {   // a computer on the network
        if (gfx::Texture t = themeIcon("computer")) R.image(big ? f : f.inset(-1.5f), t.id, 0);
        else symbol(f.inset(big ? f.w * 0.1f : 0.5f), "display", fg(0.7f), 112);
        return;
    }
    if (e.type == "x-sphere/share") {   // a server's shared folder: the shared folder (a globe on it)
        if (gfx::Texture t = themeIcon("folder public")) {
            R.image(big ? f : f.inset(-1.5f), t.id, 0);
            return;
        }
        if (gfx::Texture t = themeIcon("folder default")) R.image(big ? f : f.inset(-1.5f), t.id, 0);
        else symbol(f.inset(big ? f.w * 0.1f : 0), "folder.fill", Color::rgb(100, 178, 255), 105);
        Rect b{f.cx() - f.w * 0.17f, f.y + f.h * 0.46f, f.w * 0.34f, f.w * 0.34f};
        symbol(b, "network", Color::white(0.9f), 0);
        return;
    }
    if (e.exec) {   // a program that may run: the icon set's executable, else a little black terminal
        if (gfx::Texture t = themeIcon("executable")) R.image(big ? f : f.inset(-1.5f), t.id, 0);
        else drawExecIcon(f, big);
        return;
    }
    // pictures show themselves
    if (thumbs && e.type.rfind("image/", 0) == 0 && e.type != "image/svg+xml") {
        int px = big ? (f.w * sc > 200 ? 512 : 256) : 64;
        if (gfx::Texture t = R.loadImageAsync(e.path, px, px, true)) {
            Rect box = contain(t, big ? f.inset(f.w * 0.06f) : f);
            if (big) R.shadow(box.offset(0, 1), 2, 4, Color::black(0.35f));
            R.image(box, t.id, big ? 2 : 1);
            if (big) R.rectBorder(box, 2, Color::black(0), 1.f, Color::white(0.25f));
            return;
        }
    }
    // archives: the icon set's zipped document
    static const char* const archives[] = {"application/zip", "application/x-tar", "application/gzip",
        "application/x-gzip", "application/x-compressed-tar", "application/x-bzip2",
        "application/x-bzip-compressed-tar",
        "application/x-xz", "application/x-xz-compressed-tar", "application/zstd", "application/x-zstd-compressed-tar",
        "application/x-7z-compressed", "application/vnd.rar", "application/x-rar", "application/x-rar-compressed",
        "application/x-lzma", "application/x-lz4", "application/x-archive", "application/x-cpio"};
    for (const char* a : archives)
        if (e.type == a) {
            if (gfx::Texture t = themeIcon("archive")) {
                R.image(big ? f : f.inset(-1.5f), t.id, 0);
                return;
            }
            break;
        }
    // the icon set's documents: text, code, PDF, music, films, office files...
    if (const char* doc = docIcon(e.type))
        if (gfx::Texture t = themeIcon(doc)) {
            R.image(big ? f : f.inset(-1.5f), t.id, 0);
            return;
        }
    std::string icon = files::iconFile(e.type);
    if (!icon.empty()) {
        int px = (int)std::ceil(f.w * sc);
        if (gfx::Texture t = R.loadImage(icon, px, px, true)) {
            R.image(contain(t, f), t.id, 0);
            return;
        }
    }
    if (gfx::Texture t = themeIcon("file")) R.image(big ? f : f.inset(-1.5f), t.id, 0);   // the icon set's blank page
    else symbol(f.inset(big ? f.w * 0.18f : 1), "text.document", fg(0.8f), 106);
}

// A black terminal window with a bright green "exec" in its corner (sized for the box: a 16 px list
// icon keeps the window and a green line, the word comes from 28 px up)
void FilesApp::drawExecIcon(const Rect& f, bool big) {
    auto& R = r();
    float s = std::min(f.w, f.h);
    Rect b{f.cx() - s * 0.42f, f.cy() - s * 0.42f, s * 0.84f, s * 0.84f};
    float rad = b.w * 0.16f;
    if (big) R.shadow(b.offset(0, s * 0.015f), rad, s * 0.05f, Color::black(0.45f));
    R.rectGradient(b, rad, Color::rgb(58, 58, 62), Color::rgb(18, 18, 20));
    R.rect(b.inset(b.w * 0.035f), rad * 0.85f, Color::rgb(12, 12, 14));
    R.rectBorder(b, rad, Color::black(0), std::max(0.5f, b.w * 0.012f), Color::white(0.28f));
    const Color green = Color::rgb(60, 228, 80);
    float pad = b.w * 0.12f;
    if (b.w >= 28) {
        float size = b.w * 0.2f;
        ts().draw(R, text::MonoBold, size, b.x + pad, b.y + pad * 0.8f, "exec", green);
    } else {
        R.rect({b.x + pad, b.y + pad, b.w * 0.42f, std::max(1.f, b.w * 0.09f)}, 0.5f, green);
    }
}

namespace {

uint32_t decode(const std::string& s, size_t i, size_t* next) {
    unsigned char c = (unsigned char)s[i];
    int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    if (i + n > s.size()) n = 1;
    uint32_t cp = n == 1 ? c : n == 2 ? (c & 0x1F) : n == 3 ? (c & 0x0F) : (c & 0x07);
    for (int k = 1; k < n; k++) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3F);
    *next = i + n;
    return cp;
}

bool isThai(uint32_t c) { return c >= 0x0E00 && c <= 0x0E7F; }

// may a line end between a and b?
bool canBreak(uint32_t a, uint32_t b) {
    if (!isThai(a) && !isThai(b)) return false;   // other scripts break at spaces
    // vowels, tone marks and ๆ belong to the letter before them
    if (b == 0x0E30 || b == 0x0E31 || (b >= 0x0E32 && b <= 0x0E3A) || (b >= 0x0E45 && b <= 0x0E4E)) return false;
    if (a >= 0x0E40 && a <= 0x0E44) return false;   // เ แ โ ใ ไ come before their letter
    if (a == 0x201C || a == '(' || a == '"') return false;   // opening quotes stay with what they open
    if (b == 0x201D || b == ')' || b == '"' || b == '.' || b == ',' || b == ':' || b == ';' || b == '?' || b == '!' ||
        b == 0x2026)
        return false;
    return true;
}

} // namespace

std::vector<std::string> FilesApp::wrapText(text::Font f, float size, const std::string& s, float maxW) {
    std::vector<std::string> lines;
    for (size_t p = 0; p <= s.size();) {
        size_t nl = s.find('\n', p);
        std::string rest = s.substr(p, nl == std::string::npos ? std::string::npos : nl - p);
        if (rest.empty()) lines.push_back("");
        while (!rest.empty()) {
            if (ts().measure(f, size, rest) <= maxW) {
                lines.push_back(rest);
                break;
            }
            // the longest start that fits, and the last places in it where a line may end
            size_t fit = 0, atSpace = 0, atSlash = 0, atLetter = 0;
            uint32_t prev = 0;
            for (size_t i = 0; i < rest.size();) {
                size_t j;
                uint32_t c = decode(rest, i, &j);
                if (i > 0 && c == ' ') atSpace = i;
                else if (i > 0 && prev == '/') atSlash = i;
                else if (i > 0 && canBreak(prev, c)) atLetter = i;
                if (ts().measure(f, size, std::string_view(rest).substr(0, j)) > maxW) break;
                fit = j;
                prev = c;
                i = j;
            }
            size_t cut = fit, word = std::max(atSpace, atSlash);
            if (word && (word * 2 > fit || !atLetter)) cut = word;   // a word boundary, unless it is too early
            else if (atLetter) cut = atLetter;
            if (cut == 0) decode(rest, 0, &cut);   // not even one letter fits: one anyway
            std::string line = rest.substr(0, cut);
            while (!line.empty() && line.back() == ' ') line.pop_back();
            lines.push_back(line);
            rest = rest.substr(cut);
            while (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        }
        if (nl == std::string::npos) break;
        p = nl + 1;
    }
    return lines;
}

} // namespace finder
