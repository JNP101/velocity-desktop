#include "ops.h"
#include "sphere/appindex.h"
#include "sphere/i18n.h"

#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <thread>
#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace files {

static std::string takeError(GError* e, const std::string& fallback) {
    std::string s = e && e->message ? e->message : fallback;
    if (e) g_error_free(e);
    return s;
}

// ------------------------------------------------------------------ names
std::string baseName(const std::string& path) {
    if (path == "/") return "/";
    size_t p = path.find_last_of('/');
    return p == std::string::npos ? path : path.substr(p + 1);
}

std::string parentOf(const std::string& path) {
    size_t p = path.find_last_of('/');
    if (p == std::string::npos) return ".";
    return p == 0 ? "/" : path.substr(0, p);
}

std::string join(const std::string& dir, const std::string& name) { return (dir == "/" ? "" : dir) + "/" + name; }

static bool exists(const std::string& p) {
    std::error_code ec;
    return fs::symlink_status(p, ec).type() != fs::file_type::not_found && !ec;
}

std::string freeName(const std::string& dir, const std::string& name, bool copy) {
    // the extension stays at the end ("photo copy.jpg"); folders and dot-files have none
    std::string stem = name, ext;
    size_t dot = name.find_last_of('.');
    bool isDir = fs::is_directory(join(dir, name));
    if (!isDir && dot != std::string::npos && dot > 0 && name.size() - dot <= 8) {
        stem = name.substr(0, dot);
        ext = name.substr(dot);
    }
    if (copy) {
        // the new name is in the user's language ("x copy", Thai "x สำเนา")
        const std::string word = " " + tr("copy");
        // copying a copy: "x copy" -> "x copy 2", not "x copy copy"
        size_t c = stem.rfind(word);
        if (c != std::string::npos) {
            std::string tail = stem.substr(c + word.size());
            bool num = tail.empty() || (tail[0] == ' ' && tail.find_first_not_of("0123456789", 1) == std::string::npos);
            if (num) stem = stem.substr(0, c);
        }
        std::string n = stem + word + ext;
        for (int i = 2; exists(join(dir, n)); i++) n = stem + word + " " + std::to_string(i) + ext;
        return n;
    }
    std::string n = name;
    for (int i = 2; exists(join(dir, n)); i++) n = stem + " " + std::to_string(i) + ext;
    return n;
}

std::string checkName(const std::string& name) {
    if (name.empty()) return tr("A name can't be empty.");
    if (name == "." || name == "..") return trf("The name “%1” is reserved by the system.", name);
    if (name.find('/') != std::string::npos) return tr("A name can't contain “/”.");
    if (name.size() > 255) return tr("The name is too long.");
    return "";
}

// ------------------------------------------------------------------ simple operations
std::string makeFolder(const std::string& dir, std::string* made) {
    // a new folder's name is in the user's language; it is only a name on disk after that
    std::string n = freeName(dir, tr("untitled folder"), false);
    std::error_code ec;
    if (!fs::create_directory(join(dir, n), ec)) return ec ? ec.message() : tr("The folder couldn't be created.");
    if (made) *made = join(dir, n);
    return "";
}

std::string renameTo(const std::string& path, const std::string& newName, std::string* newPath) {
    if (std::string bad = checkName(newName); !bad.empty()) return bad;
    std::string to = join(parentOf(path), newName);
    if (newPath) *newPath = to;
    if (to == path) return "";
    // only the case changes: rename() is fine; anything else must not overwrite
    bool sameFile = false;
    std::error_code ec;
    if (exists(to)) sameFile = fs::equivalent(path, to, ec);
    if (exists(to) && !sameFile) return trf("The name “%1” is already taken. Please choose a different name.", newName);
    if (rename(path.c_str(), to.c_str()) != 0) return strerror(errno);
    return "";
}

std::string trashFiles() { return std::string(g_get_user_data_dir()) + "/Trash/files"; }
// a trashed item's note: <trash>/files/x -> <trash>/info/x.trashinfo (the home Trash, or a disk's .Trash-UID)
static std::string trashInfo(const std::string& trashed) {
    return parentOf(parentOf(trashed)) + "/info/" + baseName(trashed) + ".trashinfo";
}

// the Trash folders an item on this disk may go to: the home one, or the disk's own (.Trash-UID, .Trash/UID)
static std::vector<std::string> trashesFor(const std::string& path) {
    std::vector<std::string> out = {std::string(g_get_user_data_dir()) + "/Trash"};
    struct stat st, home;
    if (lstat(path.c_str(), &st) != 0 || stat(g_get_user_data_dir(), &home) != 0 || st.st_dev == home.st_dev)
        return out;
    std::string top = path;   // the disk's top folder: up while still on the same disk
    for (std::string up = parentOf(top); up != top; up = parentOf(top)) {
        struct stat su;
        if (stat(up.c_str(), &su) != 0 || su.st_dev != st.st_dev) break;
        top = up;
        if (top == "/") break;
    }
    std::string uid = std::to_string(getuid());
    out.push_back(join(top, ".Trash-" + uid));
    out.push_back(join(top, ".Trash/" + uid));
    return out;
}

static std::set<std::string> infoNames(const std::string& trash) {
    std::set<std::string> s;
    std::error_code ec;
    for (auto it = fs::directory_iterator(trash + "/info", ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        s.insert(it->path().filename().string());
    return s;
}

bool inTrash(const std::string& path) {
    std::string t = trashFiles();
    return path == t || path.rfind(t + "/", 0) == 0;
}

std::string trash(const std::vector<std::string>& paths, std::vector<std::pair<std::string, std::string>>* where) {
    for (auto& p : paths) {
        // where it lands: the note GLib writes for it (a new one in that Trash's info/, naming this path)
        std::vector<std::string> trashes = where ? trashesFor(p) : std::vector<std::string>{};
        std::vector<std::set<std::string>> before;
        for (auto& t : trashes) before.push_back(infoNames(t));
        GFile* f = g_file_new_for_path(p.c_str());
        GError* e = nullptr;
        bool ok = g_file_trash(f, nullptr, &e);
        g_object_unref(f);
        if (!ok) return trf("“%1” can't be moved to the Trash: %2", baseName(p), takeError(e, tr("unknown error")));
        if (!where) continue;
        std::string at;
        for (size_t k = 0; k < trashes.size() && at.empty(); k++)
            for (auto& n : infoNames(trashes[k]))
                if (!before[k].count(n) && n.size() > 10 && n.compare(n.size() - 10, 10, ".trashinfo") == 0) {
                    std::string item = trashes[k] + "/files/" + n.substr(0, n.size() - 10);
                    if (trashOrigin(item) == p) {
                        at = item;
                        break;
                    }
                }
        where->push_back({p, at});
    }
    return "";
}

std::string trashOrigin(const std::string& trashed) {
    std::ifstream in(trashInfo(trashed));
    std::string line;
    while (std::getline(in, line))
        if (line.rfind("Path=", 0) == 0) {
            gchar* u = g_uri_unescape_string(line.c_str() + 5, nullptr);
            std::string r = u ? u : "";
            g_free(u);
            // a disk's own Trash names it from the disk's top folder (<top>/.Trash-UID/files/x,
            // <top>/.Trash/UID/files/x)
            if (!r.empty() && r[0] != '/') {
                std::string trash = parentOf(parentOf(trashed));
                std::string top = parentOf(trash);
                if (baseName(top) == ".Trash") top = parentOf(top);
                r = join(top, r);
            }
            return r;
        }
    return "";
}

std::string putBack(const std::string& trashed) {
    std::string to = trashOrigin(trashed);
    if (to.empty()) return trf("Velocity OS doesn't know where “%1” came from.", baseName(trashed));
    if (exists(to)) return trf("An item named “%1” already exists in “%2”.", baseName(to), baseName(parentOf(to)));
    std::error_code ec;
    fs::create_directories(parentOf(to), ec);
    if (rename(trashed.c_str(), to.c_str()) != 0) {
        if (errno != EXDEV) return strerror(errno);
        fs::copy(trashed, to, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
        if (ec) return ec.message();
        fs::remove_all(trashed, ec);
    }
    unlink(trashInfo(trashed).c_str());
    return "";
}

std::string moveTo(const std::string& from, const std::string& to) {
    if (exists(to)) return trf("An item named “%1” already exists in “%2”.", baseName(to), baseName(parentOf(to)));
    if (rename(from.c_str(), to.c_str()) == 0) return "";
    if (errno != EXDEV) return strerror(errno);
    std::error_code ec;
    fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
    if (ec) {
        std::string why = ec.message();
        fs::remove_all(to, ec);
        return why;
    }
    fs::remove_all(from, ec);
    return "";
}

std::string emptyTrash() {
    std::string err;
    for (const char* sub : {"/Trash/files", "/Trash/info", "/Trash/expunged"}) {
        std::string d = std::string(g_get_user_data_dir()) + sub;
        std::error_code ec;
        for (auto it = fs::directory_iterator(d, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::error_code e2;
            fs::remove_all(it->path(), e2);
            if (e2 && err.empty()) err = it->path().filename().string() + ": " + e2.message();
        }
    }
    return err;
}

size_t trashCount() {
    std::error_code ec;
    size_t n = 0;
    for (auto it = fs::directory_iterator(trashFiles(), ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        n++;
    return n;
}

// ------------------------------------------------------------------ opening
std::string contentType(const std::string& path, bool dir) {
    if (dir) return "inode/directory";
    gboolean uncertain = FALSE;
    gchar* ct = g_content_type_guess(path.c_str(), nullptr, 0, &uncertain);
    std::string r = ct ? ct : "application/octet-stream";
    g_free(ct);
    return r;
}

std::string kindName(const std::string& ct) {
    if (ct == "inode/directory") return tr("Folder");
    if (ct == "x-sphere/server") return tr("Server");
    if (ct == "x-sphere/share") return tr("Shared Folder");
    if (ct == "x-sphere/disk") return tr("Local Disk");
    if (ct == "x-sphere/removable") return tr("Removable Disk");
    if (ct == "x-sphere/netdrive") return tr("Network Drive");
    if (ct == "x-sphere/network") return tr("Network");
    // shared-mime-info's descriptions ("PNG image"), in GLib's language (the process locale)
    static std::map<std::string, std::string> cache;
    if (auto it = cache.find(ct); it != cache.end()) return it->second.empty() ? tr("Document") : it->second;
    gchar* d = g_content_type_get_description(ct.c_str());
    std::string r = d ? d : "";
    g_free(d);
    if (!r.empty()) r[0] = (char)toupper((unsigned char)r[0]);
    cache[ct] = r;
    return r.empty() ? tr("Document") : r;
}

static GAppLaunchContext* launchContext(const std::string& token) {
    GAppLaunchContext* ctx = g_app_launch_context_new();
    if (!token.empty()) {
        g_app_launch_context_setenv(ctx, "XDG_ACTIVATION_TOKEN", token.c_str());
        g_app_launch_context_setenv(ctx, "DESKTOP_STARTUP_ID", token.c_str());
    }
    return ctx;
}

static std::string launchWith(GAppInfo* app, const std::string& path, const std::string& token) {
    GList* list = nullptr;
    GFile* f = nullptr;
    if (!path.empty()) {
        f = g_file_new_for_path(path.c_str());
        list = g_list_append(nullptr, f);
    }
    GAppLaunchContext* ctx = launchContext(token);
    GError* e = nullptr;
    bool ok = g_app_info_launch(app, list, ctx, &e);
    g_object_unref(ctx);
    g_list_free(list);
    if (f) g_object_unref(f);
    return ok ? "" : takeError(e, tr("The application couldn't be opened."));
}

std::string open(const std::string& path, const std::string& token) {
    if (path.size() > 8 && path.compare(path.size() - 8, 8, ".desktop") == 0) {   // an application
        if (GDesktopAppInfo* a = g_desktop_app_info_new_from_filename(path.c_str())) {
            std::string err = launchWith(G_APP_INFO(a), "", token);
            g_object_unref(a);
            return err;
        }
    }
    std::string ct = contentType(path, false);
    GAppInfo* app = g_app_info_get_default_for_type(ct.c_str(), FALSE);
    if (!app) return trf("There is no application set to open the document “%1”.", baseName(path));
    std::string err = launchWith(app, path, token);
    g_object_unref(app);
    return err;
}

std::vector<Opener> openers(const std::string& path) {
    std::vector<Opener> out;
    std::string ct = contentType(path, false);
    std::string def;
    if (GAppInfo* d = g_app_info_get_default_for_type(ct.c_str(), FALSE)) {
        if (const char* id = g_app_info_get_id(d)) {
            def = id;
            out.push_back({id, g_app_info_get_name(d), true});
        }
        g_object_unref(d);
    }
    GList* all = g_app_info_get_all_for_type(ct.c_str());
    for (GList* l = all; l; l = l->next) {
        GAppInfo* a = G_APP_INFO(l->data);
        const char* id = g_app_info_get_id(a);
        if (id && def != id && g_app_info_should_show(a)) out.push_back({id, g_app_info_get_name(a), false});
    }
    g_list_free_full(all, g_object_unref);
    if (out.size() > 12) out.resize(12);
    return out;
}

std::string openWith(const std::string& path, const std::string& appId, const std::string& token) {
    GDesktopAppInfo* a = g_desktop_app_info_new(appId.c_str());
    if (!a) return tr("The application isn't installed any more.");
    std::string err = launchWith(G_APP_INFO(a), path, token);
    g_object_unref(a);
    return err;
}

std::string iconFile(const std::string& ct) {
    static std::map<std::string, std::string> cache;
    if (auto it = cache.find(ct); it != cache.end()) return it->second;
    std::string found;
    if (GIcon* ic = g_content_type_get_icon(ct.c_str())) {
        if (G_IS_THEMED_ICON(ic))
            for (const gchar* const* n = g_themed_icon_get_names(G_THEMED_ICON(ic)); n && *n && found.empty(); n++)
                found = sphere::apps::findIcon(*n);
        g_object_unref(ic);
    }
    return cache[ct] = found;
}

// ------------------------------------------------------------------ copy / move
void Transfer::setPaused(bool p) {
    paused = p;
    cv.notify_all();
}

void Transfer::cancel() {
    cancelled = true;
    std::lock_guard<std::mutex> l(m);
    if (asking) reply = ReplyStop;
    cv.notify_all();
}

void Transfer::answer(int r, bool all) {
    std::lock_guard<std::mutex> l(m);
    reply = r;
    asking = false;   // (not asked again before the copy goes on)
    if (all) replyAll = r;
    cv.notify_all();
}

// bytes to copy for src (a whole folder: everything in it; links as links)
long long sizeOf(const std::string& src, const std::atomic<bool>& cancelled) {
    struct stat st;
    if (lstat(src.c_str(), &st) != 0) return 0;
    if (S_ISREG(st.st_mode)) return st.st_size;
    if (!S_ISDIR(st.st_mode)) return 0;
    long long n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(src, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator() && !cancelled; it.increment(ec)) {
        struct stat s2;
        if (lstat(it->path().c_str(), &s2) == 0 && S_ISREG(s2.st_mode)) n += s2.st_size;
    }
    return n;
}

bool sameDevice(const std::string& a, const std::string& b) {
    struct stat sa, sb;
    return lstat(a.c_str(), &sa) == 0 && stat(b.c_str(), &sb) == 0 && sa.st_dev == sb.st_dev;
}

// waits while paused; false once cancelled
bool keepGoing(Transfer& t) {
    if (t.paused && !t.cancelled) {
        std::unique_lock<std::mutex> l(t.m);
        t.cv.wait(l, [&] { return !t.paused || t.cancelled; });
    }
    return !t.cancelled;
}

namespace {

void keepTimes(const std::string& to, const struct stat& st) {
    struct timespec ts[2] = {st.st_atim, st.st_mtim};
    utimensat(AT_FDCWD, to.c_str(), ts, AT_SYMLINK_NOFOLLOW);
}

// One file's bytes, a chunk at a time (pausing and stopping between chunks)
std::string copyFile(Transfer& t, const std::string& src, const std::string& to, const struct stat& st) {
    int in = ::open(src.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return strerror(errno);
    int out = ::open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                     st.st_mode & 07777 ? st.st_mode & 07777 : 0644);
    if (out < 0) {
        int e = errno;
        ::close(in);
        return strerror(e);
    }
    std::string err;
    std::vector<char> buf;
    bool kernel = true;   // copy_file_range (no trip through here; a reflink where the disk can) until it says no
    // tests: VELOCITY_FAKE_SLOW_COPY=1 copies at about 8 MB/s (to see the progress, Pause, Stop)
    static const bool slow = getenv("VELOCITY_FAKE_SLOW_COPY") != nullptr;
    if (slow) {
        kernel = false;
        buf.resize(256 << 10);
    }
    while (keepGoing(t)) {
        if (slow) usleep(30000);
        ssize_t n = -1;
        if (kernel) {
            n = copy_file_range(in, nullptr, out, nullptr, 4 << 20, 0);
            if (n < 0 && (errno == EXDEV || errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP ||
                          errno == EPERM)) {
                kernel = false;
                continue;
            }
        } else {
            if (buf.empty()) buf.resize(1 << 20);
            n = read(in, buf.data(), buf.size());
            for (ssize_t w = 0; n > 0 && w < n;) {
                ssize_t k = write(out, buf.data() + w, (size_t)(n - w));
                if (k < 0) {
                    if (errno == EINTR) continue;
                    n = -1;
                    break;
                }
                w += k;
            }
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            err = strerror(errno);
            break;
        }
        if (n == 0) break;
        t.bytes += n;
    }
    fchmod(out, st.st_mode & 07777);
    ::close(in);
    if (::close(out) != 0 && err.empty()) err = strerror(errno);
    if (err.empty()) keepTimes(to, st);
    return err;
}

// src to `to` (a folder with all it holds); "" or the error. Stopped: "" and t.cancelled
std::string copyTree(Transfer& t, const std::string& src, const std::string& to) {
    struct stat st;
    if (lstat(src.c_str(), &st) != 0) return strerror(errno);
    if (S_ISLNK(st.st_mode)) {
        std::string target(4096, '\0');
        ssize_t n = readlink(src.c_str(), target.data(), target.size());
        if (n < 0) return strerror(errno);
        target.resize((size_t)n);
        if (symlink(target.c_str(), to.c_str()) != 0) return strerror(errno);
        return "";
    }
    if (S_ISREG(st.st_mode)) return copyFile(t, src, to, st);
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(to.c_str(), 0700) != 0) return strerror(errno);
        std::vector<std::string> names;
        std::error_code ec;
        for (auto it = fs::directory_iterator(src, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
            names.push_back(it->path().filename().string());
        if (ec) return ec.message();
        std::string err;
        for (auto& n : names) {
            if (!keepGoing(t)) return "";
            std::string e = copyTree(t, join(src, n), join(to, n));
            if (t.cancelled) return "";
            if (!e.empty() && err.empty()) err = trf("“%1”: %2", n, e);   // the rest still goes
        }
        chmod(to.c_str(), st.st_mode & 07777);
        keepTimes(to, st);
        return err;
    }
    std::error_code ec;   // a pipe, a device...
    fs::copy(src, to, fs::copy_options::copy_symlinks, ec);
    return ec ? ec.message() : "";
}

// The worker: each item in turn, asking about names already taken
void runTransfer(std::shared_ptr<Transfer> t, std::vector<std::string> paths) {
    auto fail = [&](const std::string& e) {
        std::lock_guard<std::mutex> l(t->m);
        if (t->error.empty()) t->error = e;
    };
    // what there is to copy (renames on one disk cost nothing): for the bar and the time left
    long long total = 0;
    std::vector<long long> sizes(paths.size(), 0);
    for (size_t k = 0; k < paths.size(); k++) {
        if (t->cancelled) break;
        if (!t->move || !sameDevice(paths[k], t->dest)) total += sizes[k] = sizeOf(paths[k], t->cancelled);
    }
    t->total = total;
    t->preparing = false;
    for (size_t k = 0; k < paths.size() && keepGoing(*t); k++) {
        const std::string& src = paths[k];
        std::string name = baseName(src), from = parentOf(src), dir = t->dest;
        {
            std::lock_guard<std::mutex> l(t->m);
            t->current = name;
        }
        if (t->move && from == dir) {   // already there
            t->finished++;
            continue;
        }
        if (dir == src || dir.rfind(src + "/", 0) == 0) {
            fail(t->move ? trf("“%1” can't be moved into itself.", name)
                 : trf("“%1” can't be copied into itself.", name));
            t->finished++;
            continue;
        }
        std::string to = join(dir, name);
        if (!t->move && from == dir) to = join(dir, freeName(dir, name, true));   // Duplicate: "x copy"
        else if (exists(to)) {
            // taken: ask (or the answer given for all of them)
            int r = t->replyAll;
            if (r == ReplyNone) {
                Clash c;
                c.name = name;
                struct stat a, b;
                if (lstat(src.c_str(), &a) == 0) {
                    c.srcDir = S_ISDIR(a.st_mode);
                    c.srcSize = a.st_size;
                    c.srcTime = a.st_mtime;
                }
                if (lstat(to.c_str(), &b) == 0) {
                    c.dstDir = S_ISDIR(b.st_mode);
                    c.dstSize = b.st_size;
                    c.dstTime = b.st_mtime;
                }
                std::unique_lock<std::mutex> l(t->m);
                t->clash = c;
                t->reply = ReplyNone;
                t->clashesLeft = (int)(paths.size() - k - 1);
                t->asking = true;
                t->cv.wait(l, [&] { return t->reply != ReplyNone || t->cancelled; });
                t->asking = false;
                r = t->cancelled ? ReplyStop : t->reply;
            }
            if (r == ReplyStop) {
                t->cancelled = true;
                break;
            }
            if (r == ReplySkip) {
                t->bytes += t->move && sameDevice(src, dir) ? 0 : sizeOf(src, t->cancelled);
                t->finished++;
                continue;
            }
            if (r == ReplyKeepBoth) to = join(dir, freeName(dir, name, false));
            else {   // Replace: what was there goes to the Trash (Undo brings it back)
                std::vector<std::pair<std::string, std::string>> where;
                if (std::string e = trash({to}, &where); !e.empty()) {
                    fail(trf("“%1” couldn't be replaced: %2", name, e));
                    t->finished++;
                    continue;
                }
                std::lock_guard<std::mutex> l(t->m);
                for (auto& w : where) t->replaced.push_back(w);
            }
        }
        std::string err;
        if (t->move && rename(src.c_str(), to.c_str()) == 0) {
            // moved on the same disk
        } else if (t->move && errno != EXDEV) {
            err = strerror(errno);
        } else {
            {   // the copy in the folder it goes to shows how far it has got
                std::lock_guard<std::mutex> l(t->m);
                t->currentTo = to;
                t->itemStart = t->bytes.load();
                t->itemTotal = sizes[k];
            }
            err = copyTree(*t, src, to);
            {
                std::lock_guard<std::mutex> l(t->m);
                t->currentTo.clear();
            }
            if (t->cancelled) {   // stopped partway: no half copy is left behind
                std::error_code ec;
                fs::remove_all(to, ec);
                break;
            }
            if (t->move && err.empty()) {
                std::error_code ec;
                fs::remove_all(src, ec);
                if (ec) err = ec.message();
            }
        }
        // dragged out of the Trash: it no longer needs its "where from" note
        if (err.empty() && t->move && from == trashFiles()) unlink(trashInfo(src).c_str());
        if (!err.empty())
            fail(t->move ? trf("“%1” couldn't be moved: %2", name, err)
                 : trf("“%1” couldn't be copied: %2", name, err));
        if (exists(to) && (err.empty() || !t->move)) {
            std::lock_guard<std::mutex> l(t->m);
            t->created.push_back(to);
            t->items.push_back({src, to});
        }
        t->finished++;
    }
    t->done = true;
}

} // namespace

std::shared_ptr<Transfer> transfer(const std::vector<std::string>& paths, const std::string& dir, bool move) {
    auto t = std::make_shared<Transfer>();
    t->move = move;
    t->count = (int)paths.size();
    t->dest = dir;
    std::thread(runTransfer, t, paths).detach();
    return t;
}

// ------------------------------------------------------------------ clipboard
static std::string clipPath() {
    const char* r = getenv("XDG_RUNTIME_DIR");
    return std::string(r && *r ? r : "/tmp") + "/velocity-files-clipboard";
}

void clipSet(const std::vector<std::string>& paths, bool cut) {
    std::string tmp = clipPath() + ".part";
    {
        std::ofstream o(tmp);
        o << (cut ? "cut" : "copy") << "\n";
        for (auto& p : paths) o << p << "\n";
    }
    rename(tmp.c_str(), clipPath().c_str());
}

bool clipGet(std::vector<std::string>& paths, bool& cut) {
    std::ifstream in(clipPath());
    std::string line;
    if (!std::getline(in, line)) return false;
    cut = line == "cut";
    paths.clear();
    while (std::getline(in, line))
        if (!line.empty() && exists(line)) paths.push_back(line);
    return !paths.empty();
}

void clipClear() { unlink(clipPath().c_str()); }

long long clipStamp() {
    struct stat st;
    if (stat(clipPath().c_str(), &st) != 0) return 0;
    return (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec + st.st_ino;   // (a new file each time)
}

int clipWatch() {
    std::string dir = clipPath();
    dir.resize(dir.rfind('/'));
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd >= 0 && inotify_add_watch(fd, dir.c_str(), IN_MOVED_TO | IN_DELETE) < 0) {
        close(fd);
        fd = -1;
    }
    return fd;
}

} // namespace files
