#include "textfile.h"

#include "sphere/i18n.h"

#include <fcntl.h>
#include <glib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace notepad {

namespace {

constexpr size_t kMaxSize = 64u << 20;   // bigger isn't a file to edit by hand (and is slow to lay out)

std::string baseName(const std::string& p) {
    size_t s = p.find_last_of('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

// from `enc` into UTF-8; false if it isn't that
bool toUtf8(const std::string& in, const char* enc, std::string& out) {
    gsize n = 0;
    GError* e = nullptr;
    gchar* s = g_convert(in.data(), (gssize)in.size(), "UTF-8", enc, nullptr, &n, &e);
    if (!s) {
        if (e) g_error_free(e);
        return false;
    }
    out.assign(s, n);
    g_free(s);
    return true;
}

// a file with no encoding of its own named: which 8-bit one. Thai text (TIS-620 / Windows-874: its letters
// are 0xA1..0xFB) is the usual one here: whole words of those bytes. Western text's accented letters (the same
// bytes) stand alone between plain ones, so it is Windows' Western one then, which has a character for every
// byte.
const char* guess8bit(const std::string& s) {
    size_t high = 0, thai = 0, inRuns = 0;
    auto hi = [&](size_t i) { return i < s.size() && (unsigned char)s[i] >= 0x80; };
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) continue;
        high++;
        if (c >= 0xA1 && c <= 0xFB && !(c >= 0xDB && c <= 0xDE)) thai++;
        if ((i && hi(i - 1)) || hi(i + 1)) inRuns++;
    }
    return high && thai * 10 >= high * 9 && inRuns * 2 >= high ? "TIS-620" : "WINDOWS-1252";
}

} // namespace

const Encoding* encodings(int* count) {
    static const Encoding list[] = {{"UTF-8", N_("Unicode (UTF-8)")},
                                    {"UTF-16LE", N_("Unicode (UTF-16)")},
                                    {"TIS-620", N_("Thai (TIS-620)")},
                                    {"WINDOWS-1252", N_("Western (Windows-1252)")}};
    *count = (int)(sizeof list / sizeof list[0]);
    return list;
}

std::string load(const std::string& path, TextFile& out) {
    using i18n::trf;
    std::string name = baseName(path);
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return trf("“%1” couldn't be opened: %2", name, strerror(errno));
    if (S_ISDIR(st.st_mode)) return trf("“%1” is a folder.", name);
    if ((size_t)st.st_size > kMaxSize) return trf("“%1” is too large to open in Notepad.", name);
    std::ifstream f(path, std::ios::binary);
    if (!f) return trf("“%1” couldn't be opened: %2", name, strerror(errno));
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string raw = ss.str();
    if (raw.size() > kMaxSize) return trf("“%1” is too large to open in Notepad.", name);

    TextFile t;
    std::string text;
    auto starts = [&](const char* b, size_t n) { return raw.size() >= n && memcmp(raw.data(), b, n) == 0; };
    if (starts("\xEF\xBB\xBF", 3)) {
        t.bom = true;
        raw.erase(0, 3);
    }
    if (starts("\xFF\xFE", 2) || starts("\xFE\xFF", 2)) {
        t.encoding = raw[0] == '\xFF' ? "UTF-16LE" : "UTF-16BE";
        t.bom = true;
        if (!toUtf8(raw.substr(2), t.encoding.c_str(), text)) return trf("“%1” isn't a text file.", name);
    } else {
        // a NUL byte: a program, a picture, a document of some other kind
        if (memchr(raw.data(), 0, std::min(raw.size(), (size_t)65536))) return trf("“%1” isn't a text file.", name);
        if (g_utf8_validate(raw.data(), (gssize)raw.size(), nullptr)) {
            text = std::move(raw);
        } else {
            t.encoding = guess8bit(raw);
            if (!toUtf8(raw, t.encoding.c_str(), text)) return trf("“%1” isn't a text file.", name);
        }
    }

    // line ends: Windows' kept for writing back when most lines have them; read as \n alone. Old Macs' lone \r
    // (a file with no \n at all) are line ends too.
    size_t crlf = 0, lf = 0;
    for (size_t i = 0; i < text.size(); i++)
        if (text[i] == '\n') {
            lf++;
            if (i && text[i - 1] == '\r') crlf++;
        }
    t.crlf = crlf && crlf * 2 >= lf;
    std::string clean;
    clean.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') continue;
            if (!lf) {
                clean += '\n';
                continue;
            }
        }
        clean += text[i];
    }
    t.text = std::move(clean);
    out = std::move(t);
    return "";
}

std::string save(const std::string& path, const TextFile& f, bool* unencodable) {
    using i18n::trf;
    if (unencodable) *unencodable = false;
    std::string name = baseName(path);
    std::string body;
    if (f.crlf) {
        body.reserve(f.text.size() + f.text.size() / 30);
        for (char c : f.text) {
            if (c == '\n') body += '\r';
            body += c;
        }
    } else {
        body = f.text;
    }
    std::string bytes;
    if (f.encoding == "UTF-8") {
        if (f.bom) bytes = "\xEF\xBB\xBF";
        bytes += body;
    } else {
        gsize n = 0;
        GError* e = nullptr;
        gchar* s = g_convert(body.data(), (gssize)body.size(), f.encoding.c_str(), "UTF-8", nullptr, &n, &e);
        if (!s) {
            if (e) g_error_free(e);
            if (unencodable) *unencodable = true;
            return trf("Some characters can't be saved as %1.", f.encoding);
        }
        if (f.bom && f.encoding == "UTF-16LE") bytes = "\xFF\xFE";
        if (f.bom && f.encoding == "UTF-16BE") bytes = "\xFE\xFF";
        bytes.append(s, n);
        g_free(s);
    }

    // a symbolic link: its target is the file
    std::string target = path;
    if (char* real = realpath(path.c_str(), nullptr)) {
        target = real;
        free(real);
    }
    struct stat st {};
    bool existed = stat(target.c_str(), &st) == 0;
    mode_t um = umask(0);
    umask(um);
    mode_t mode = existed ? (st.st_mode & 07777) : (0666 & ~um);
    auto writeAll = [&](int fd) {
        size_t off = 0;
        while (off < bytes.size()) {
            ssize_t w = write(fd, bytes.data() + off, bytes.size() - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            off += (size_t)w;
        }
        return fsync(fd) == 0;
    };
    // beside it, then over it: a full disk or a crash leaves the old file as it was
    std::string tmp = target + ".notepad-XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd >= 0) {
        bool ok = writeAll(fd);
        int err = errno;
        fchmod(fd, mode);
        // root editing someone's file: it stays theirs (a failure leaves it root's, which still works)
        if (existed && geteuid() == 0 && fchown(fd, st.st_uid, st.st_gid) != 0) {}
        close(fd);
        if (ok && rename(tmp.c_str(), target.c_str()) == 0) return "";
        if (ok) err = errno;
        unlink(tmp.c_str());
        return trf("“%1” couldn't be saved: %2", name, strerror(err));
    }
    // a folder we may not write in, with a file we may (a shared file in someone else's folder): in place
    int err = errno;
    if (existed && access(target.c_str(), W_OK) == 0) {
        fd = open(target.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
        if (fd >= 0) {
            bool ok = writeAll(fd);
            err = errno;
            close(fd);
            if (ok) return "";
        } else {
            err = errno;
        }
    }
    if (err == EACCES || err == EPERM) return trf("You don't have permission to save “%1”.", name);
    return trf("“%1” couldn't be saved: %2", name, strerror(err));
}

} // namespace notepad
