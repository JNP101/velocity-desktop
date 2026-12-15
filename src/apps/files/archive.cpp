// Archives: expanding (.zip, .tar and its compressed kinds, .7z, .rar, .cpio, a lone .gz / .xz / .zst...)
// and compressing to .zip, with libarchive - opened at run time (libarchive.so.13: pacman's own, so it
// is on every Velocity OS system), so building Files needs no headers for it. Both run as transfers:
// the progress row with Pause / Stop, the new item selected when done, Undo.
//
// Expanding goes into a hidden folder next to the archive first; at the end one item at its top is
// moved out as it is, several go together in a folder named after the archive (named "x 2" when "x"
// is taken). Stopped or failed: nothing is left behind. Entries reaching outside (absolute paths,
// "..", through a link) are refused.
#include "apps/files/ops.h"
#include "sphere/i18n.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <langinfo.h>
#include <locale.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <random>
#include <thread>

namespace fs = std::filesystem;

namespace files {
namespace {

// ---- libarchive's C API, the part used here (archive.h / archive_entry.h, stable since 3.0)
struct archive;
struct archive_entry;
constexpr int kEOF = 1, kOK = 0, kWarn = -20;
constexpr int kExtractPerm = 0x0002, kExtractTime = 0x0004, kSecureSymlinks = 0x0100, kSecureNoDotDot = 0x0200;
constexpr int kFormatMask = 0xff0000, kFormatRaw = 0x90000;

struct Lib {
    bool ok = false;
    archive* (*read_new)();
    int (*read_support_filter_all)(archive*);
    int (*read_support_format_all)(archive*);
    int (*read_support_format_raw)(archive*);
    int (*read_open_filename)(archive*, const char*, size_t);
    int (*read_next_header)(archive*, archive_entry**);
    int (*read_data_block)(archive*, const void**, size_t*, int64_t*);
    int (*read_free)(archive*);
    int (*format)(archive*);
    int64_t (*filter_bytes)(archive*, int);
    const char* (*error_string)(archive*);
    archive* (*write_disk_new)();
    int (*write_disk_set_options)(archive*, int);
    archive* (*write_new)();
    int (*write_set_format_zip)(archive*);
    int (*write_set_format_option)(archive*, const char*, const char*, const char*);
    int (*write_open_filename)(archive*, const char*);
    int (*write_header)(archive*, archive_entry*);
    ssize_t (*write_data)(archive*, const void*, size_t);
    ssize_t (*write_data_block)(archive*, const void*, size_t, int64_t);
    int (*write_finish_entry)(archive*);
    int (*write_close)(archive*);
    int (*write_free)(archive*);
    archive_entry* (*entry_new)();
    void (*entry_free)(archive_entry*);
    const char* (*entry_pathname)(archive_entry*);
    void (*entry_set_pathname)(archive_entry*, const char*);
    const char* (*entry_hardlink)(archive_entry*);
    void (*entry_set_hardlink)(archive_entry*, const char*);
    void (*entry_set_symlink)(archive_entry*, const char*);
    void (*entry_copy_stat)(archive_entry*, const struct stat*);
    int (*entry_is_encrypted)(archive_entry*);
};

const Lib& lib() {
    static Lib L = [] {
        Lib l;
        void* h = nullptr;
        for (const char* n : {"libarchive.so.13", "libarchive.so"})
            if ((h = dlopen(n, RTLD_NOW | RTLD_LOCAL))) break;
        if (!h) return l;
        bool all = true;
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(h, name));
            all = all && fn;
        };
        get(l.read_new, "archive_read_new");
        get(l.read_support_filter_all, "archive_read_support_filter_all");
        get(l.read_support_format_all, "archive_read_support_format_all");
        get(l.read_support_format_raw, "archive_read_support_format_raw");
        get(l.read_open_filename, "archive_read_open_filename");
        get(l.read_next_header, "archive_read_next_header");
        get(l.read_data_block, "archive_read_data_block");
        get(l.read_free, "archive_read_free");
        get(l.format, "archive_format");
        get(l.filter_bytes, "archive_filter_bytes");
        get(l.error_string, "archive_error_string");
        get(l.write_disk_new, "archive_write_disk_new");
        get(l.write_disk_set_options, "archive_write_disk_set_options");
        get(l.write_new, "archive_write_new");
        get(l.write_set_format_zip, "archive_write_set_format_zip");
        get(l.write_set_format_option, "archive_write_set_format_option");
        get(l.write_open_filename, "archive_write_open_filename");
        get(l.write_header, "archive_write_header");
        get(l.write_data, "archive_write_data");
        get(l.write_data_block, "archive_write_data_block");
        get(l.write_finish_entry, "archive_write_finish_entry");
        get(l.write_close, "archive_write_close");
        get(l.write_free, "archive_write_free");
        get(l.entry_new, "archive_entry_new");
        get(l.entry_free, "archive_entry_free");
        get(l.entry_pathname, "archive_entry_pathname");
        get(l.entry_set_pathname, "archive_entry_set_pathname");
        get(l.entry_hardlink, "archive_entry_hardlink");
        get(l.entry_set_hardlink, "archive_entry_set_hardlink");
        get(l.entry_set_symlink, "archive_entry_set_symlink");
        get(l.entry_copy_stat, "archive_entry_copy_stat");
        get(l.entry_is_encrypted, "archive_entry_is_encrypted");
        l.ok = all;
        if (!all) fprintf(stderr, "[files] libarchive is too old: archives can't be opened\n");
        return l;
    }();
    return L;
}

// names in archives are UTF-8 (and Files' are): this thread converts as UTF-8 whatever the locale
void utf8Here() {
    static locale_t loc = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0);
    if (loc) uselocale(loc);
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// what is left of an archive's name without its kind: "photos.tar.gz" -> "photos"
std::string stemOf(const std::string& name) {
    std::string l = lower(name);
    static const char* const multi[] =
        {".tar.gz", ".tar.xz", ".tar.zst", ".tar.bz2", ".tar.lz4", ".tar.lzma", ".tar.lz", ".tar.z"};
    for (const char* m : multi) {
        size_t n = strlen(m);
        if (l.size() > n && l.compare(l.size() - n, n, m) == 0) return name.substr(0, name.size() - n);
    }
    size_t dot = name.find_last_of('.');
    return dot != std::string::npos && dot > 0 ? name.substr(0, dot) : name;
}

std::string tempName(const char* what) {
    std::random_device rd;
    char b[48];
    snprintf(b, sizeof b, ".velocity-%s-%08x", what, (unsigned)rd());
    return b;
}

void fail(Transfer& t, const std::string& e) {
    std::lock_guard<std::mutex> l(t.m);
    if (t.error.empty()) t.error = e;
}

// a path inside the archive that stays inside: no "/" at the start, no ".." part ("" when it reaches out)
std::string inside(const char* p) {
    if (!p) return "";
    std::string s = p;
    while (!s.empty() && s[0] == '/') s.erase(0, 1);
    while (s.rfind("./", 0) == 0) s.erase(0, 2);
    for (size_t i = 0; i <= s.size();) {
        size_t j = s.find('/', i);
        if (j == std::string::npos) j = s.size();
        if (s.compare(i, j - i, "..") == 0) return "";
        i = j + 1;
    }
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

void runExpand(std::shared_ptr<Transfer> t, std::string archivePath) {
    utf8Here();
    const Lib& L = lib();
    const std::string name = baseName(archivePath), dir = t->dest;
    {
        std::lock_guard<std::mutex> l(t->m);
        t->current = name;
    }
    struct stat st;
    t->total = stat(archivePath.c_str(), &st) == 0 ? (long long)st.st_size : 0;
    t->preparing = false;
    auto finish = [&] { t->finished = 1; t->done = true; };
    if (!L.ok) {
        fail(*t, tr("Archives can't be opened: libarchive isn't installed."));
        return finish();
    }
    std::string tmp = join(dir, tempName("expand"));
    if (mkdir(tmp.c_str(), 0700) != 0) {
        fail(*t, trf("“%1” couldn't be expanded: %2", name, strerror(errno)));
        return finish();
    }
    archive* a = L.read_new();
    L.read_support_filter_all(a);
    L.read_support_format_all(a);
    L.read_support_format_raw(a);   // a lone compressed file (.gz, .xz, .zst...): its one file (bids last)
    archive* w = L.write_disk_new();
    L.write_disk_set_options(w, kExtractPerm | kExtractTime | kSecureSymlinks | kSecureNoDotDot);
    std::string err;
    if (L.read_open_filename(a, archivePath.c_str(), 1 << 16) != kOK) {
        err = L.error_string(a) ? L.error_string(a) : tr("It isn't an archive Files can open.");
    } else {
        archive_entry* e;
        int r;
        while ((r = L.read_next_header(a, &e)) == kOK || r == kWarn) {
            if (!keepGoing(*t)) break;
            std::string rel;
            if ((L.format(a) & kFormatMask) == kFormatRaw) {
                rel = stemOf(name);
                if (rel.empty() || rel == name) rel = name + " " + tr("expanded");
            } else {
                rel = inside(L.entry_pathname(e));
            }
            if (rel.empty()) continue;   // the top itself, or reaching outside: left out
            if (L.entry_is_encrypted(e) > 0) {
                err = tr("The archive is protected by a password.");
                break;
            }
            std::string full = tmp + "/" + rel;
            L.entry_set_pathname(e, full.c_str());
            if (const char* hl = L.entry_hardlink(e)) {
                std::string h = inside(hl);
                if (h.empty()) continue;
                h = tmp + "/" + h;
                L.entry_set_hardlink(e, h.c_str());
            }
            if (L.write_header(w, e) < kWarn) {
                err = trf("“%1”: %2", rel, L.error_string(w) ? L.error_string(w) : "?");
                break;
            }
            const void* buf;
            size_t size;
            int64_t off;
            int d;
            while ((d = L.read_data_block(a, &buf, &size, &off)) == kOK || d == kWarn) {
                if (L.write_data_block(w, buf, size, off) < kWarn) {
                    err = trf("“%1”: %2", rel, L.error_string(w) ? L.error_string(w) : "?");
                    break;
                }
                t->bytes = std::min<long long>(L.filter_bytes(a, -1), t->total);
                if (!keepGoing(*t)) break;
            }
            if (err.empty() && d < kWarn) err = L.error_string(a) ? L.error_string(a) : tr("The archive is damaged.");
            L.write_finish_entry(w);
            if (!err.empty() || t->cancelled) break;
        }
        if (err.empty() && !t->cancelled && r < kWarn)
            err = L.error_string(a) ? L.error_string(a) : tr("The archive is damaged.");
    }
    L.read_free(a);
    L.write_free(w);   // (sets the folders' times and modes as it closes)

    std::error_code ec;
    if (t->cancelled || !err.empty()) {   // nothing half done is left
        fs::remove_all(tmp, ec);
        if (!err.empty()) fail(*t, trf("“%1” couldn't be expanded: %2", name, err));
        return finish();
    }
    std::vector<std::string> top;
    for (auto it = fs::directory_iterator(tmp, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        top.push_back(it->path().filename().string());
    std::string to;
    if (top.empty()) {
        fs::remove_all(tmp, ec);
        fail(*t, trf("“%1” is empty.", name));
        return finish();
    }
    if (top.size() == 1) {   // one item: as it is, next to the archive
        to = join(dir, freeName(dir, top[0], false));
        if (rename(join(tmp, top[0]).c_str(), to.c_str()) != 0) err = strerror(errno);
        fs::remove_all(tmp, ec);
    } else {                 // several: together, in a folder named after the archive
        to = join(dir, freeName(dir, stemOf(name), false));
        if (rename(tmp.c_str(), to.c_str()) != 0) {
            err = strerror(errno);
            fs::remove_all(tmp, ec);
        } else {
            mode_t um = umask(0);
            umask(um);
            chmod(to.c_str(), 0777 & ~um);
        }
    }
    if (!err.empty()) fail(*t, trf("“%1” couldn't be expanded: %2", name, err));
    else {
        std::lock_guard<std::mutex> l(t->m);
        t->created.push_back(to);
        t->items.push_back({archivePath, to});
    }
    t->bytes = t->total.load();
    finish();
}

// one item (all a folder holds, links as links) into the zip as `rel`; "" or the error
std::string addTo(const Lib& L, archive* z, Transfer& t, const std::string& path, const std::string& rel) {
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) return trf("“%1”: %2", rel, strerror(errno));
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) return "";   // a pipe, a device: left out
    archive_entry* e = L.entry_new();
    L.entry_copy_stat(e, &st);
    std::string name = S_ISDIR(st.st_mode) ? rel + "/" : rel;
    L.entry_set_pathname(e, name.c_str());
    if (S_ISLNK(st.st_mode)) {
        std::string target(4096, '\0');
        ssize_t n = readlink(path.c_str(), target.data(), target.size() - 1);
        target.resize(n > 0 ? (size_t)n : 0);
        L.entry_set_symlink(e, target.c_str());
    }
    std::string err;
    if (L.write_header(z, e) < kWarn) err = trf("“%1”: %2", rel, L.error_string(z) ? L.error_string(z) : "?");
    L.entry_free(e);
    if (!err.empty()) return err;
    if (S_ISREG(st.st_mode)) {
        int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return trf("“%1”: %2", rel, strerror(errno));
        std::vector<char> buf(256 << 10);
        // tests: VELOCITY_FAKE_SLOW_COPY=1 goes slowly here too (to see the progress)
        static const bool slow = getenv("VELOCITY_FAKE_SLOW_COPY") != nullptr;
        ssize_t n;
        while (keepGoing(t) && (n = ::read(fd, buf.data(), buf.size())) > 0) {
            if (slow) usleep(30000);
            if (L.write_data(z, buf.data(), (size_t)n) < 0) {
                err = trf("“%1”: %2", rel, L.error_string(z) ? L.error_string(z) : "?");
                break;
            }
            t.bytes += n;
        }
        ::close(fd);
        return err;
    }
    if (S_ISDIR(st.st_mode)) {
        std::vector<std::string> names;
        std::error_code ec;
        for (auto it = fs::directory_iterator(path, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
            names.push_back(it->path().filename().string());
        std::sort(names.begin(), names.end());
        for (auto& n : names) {
            if (!keepGoing(t)) return "";
            if (std::string e2 = addTo(L, z, t, join(path, n), rel + "/" + n); !e2.empty()) return e2;
        }
    }
    return "";
}

void runCompress(std::shared_ptr<Transfer> t, std::vector<std::string> paths) {
    utf8Here();
    const Lib& L = lib();
    const std::string dir = t->dest;
    long long total = 0;
    for (auto& p : paths) total += sizeOf(p, t->cancelled);
    t->total = total;
    {
        std::lock_guard<std::mutex> l(t->m);
        t->current = paths.size() == 1 ? baseName(paths[0]) : "";
    }
    t->preparing = false;
    auto finish = [&] { t->finished = t->count; t->done = true; };
    if (!L.ok) {
        fail(*t, tr("Archives can't be made: libarchive isn't installed."));
        return finish();
    }
    std::string tmp = join(dir, tempName("compress") + ".zip");
    archive* z = L.write_new();
    L.write_set_format_zip(z);
    L.write_set_format_option(z, "zip", "hdrcharset", "UTF-8");   // names as UTF-8, flagged so
    std::string err;
    if (L.write_open_filename(z, tmp.c_str()) != kOK) err = L.error_string(z) ? L.error_string(z) : strerror(errno);
    for (size_t k = 0; err.empty() && k < paths.size() && keepGoing(*t); k++) {
        err = addTo(L, z, *t, paths[k], baseName(paths[k]));
        if (err.empty()) t->finished = (int)k + 1;
    }
    if (L.write_close(z) != kOK && err.empty()) err = L.error_string(z) ? L.error_string(z) : "?";
    L.write_free(z);
    if (t->cancelled || !err.empty()) {
        unlink(tmp.c_str());
        if (!err.empty()) fail(*t, err);
        return finish();
    }
    std::string name = (paths.size() == 1 ? baseName(paths[0]) : tr("Archive")) + ".zip";
    std::string to = join(dir, freeName(dir, name, false));
    if (rename(tmp.c_str(), to.c_str()) != 0) {
        fail(*t, strerror(errno));
        unlink(tmp.c_str());
    } else {
        chmod(to.c_str(), 0644);
        std::lock_guard<std::mutex> l(t->m);
        t->created.push_back(to);
        t->items.push_back({paths[0], to});
    }
    finish();
}

} // namespace

bool isArchive(const std::string& name) {
    std::string l = lower(name);
    static const char* const ends[] = {".zip", ".tar", ".tgz", ".tbz", ".tbz2", ".txz", ".tzst", ".tlz", ".taz",
                                       ".tar.gz", ".tar.xz", ".tar.zst", ".tar.bz2", ".tar.lz4", ".tar.lzma", ".tar.lz",
                                       ".gz", ".xz", ".zst", ".bz2", ".lz4", ".lzma", ".lz", ".z",
                                       ".7z", ".rar", ".cpio", ".cab", ".lha", ".lzh", ".xar", ".ar"};
    for (const char* e : ends) {
        size_t n = strlen(e);
        if (l.size() > n && l.compare(l.size() - n, n, e) == 0) return true;
    }
    return false;
}

bool archivesAvailable() { return lib().ok; }

std::shared_ptr<Transfer> expand(const std::string& archivePath, const std::string& dir) {
    auto t = std::make_shared<Transfer>();
    t->count = 1;
    t->dest = dir;
    t->kind = "expand";
    std::thread(runExpand, t, archivePath).detach();
    return t;
}

std::shared_ptr<Transfer> compress(const std::vector<std::string>& paths, const std::string& dir) {
    auto t = std::make_shared<Transfer>();
    t->count = (int)paths.size();
    t->dest = dir;
    t->kind = "compress";
    std::thread(runCompress, t, paths).detach();
    return t;
}

} // namespace files
