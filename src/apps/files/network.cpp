#include "network.h"

#include "sphere/i18n.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>


namespace finder::net {

static std::string lowerStr(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string toUri(const std::string& typedIn, std::string* err) {
    std::string t = typedIn;
    while (!t.empty() && isspace((unsigned char)t.back())) t.pop_back();
    size_t a = 0;
    while (a < t.size() && isspace((unsigned char)t[a])) a++;
    t = t.substr(a);
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        return std::string();
    };
    if (t.empty()) return fail(tr("Enter a server address, such as smb://nas.local/share."));
    // \\server\share (Windows)
    if (t.rfind("\\\\", 0) == 0) {
        std::string s = t.substr(2);
        std::replace(s.begin(), s.end(), '\\', '/');
        t = "smb://" + s;
    }
    size_t sep = t.find("://");
    std::string scheme = sep == std::string::npos ? "" : lowerStr(t.substr(0, sep));
    std::string rest = sep == std::string::npos ? t : t.substr(sep + 3);
    if (scheme.empty()) scheme = "smb";   // a bare name is a file server
    else if (scheme == "cifs") scheme = "smb";
    else if (scheme == "ssh") scheme = "sftp";
    else if (scheme == "http") scheme = "dav";
    else if (scheme == "https" || scheme == "webdavs") scheme = "davs";
    else if (scheme == "webdav") scheme = "dav";
    static const char* known[] = {"smb", "nfs", "afp", "sftp", "ftp", "ftps", "ftpis", "dav", "davs"};
    if (std::find_if(std::begin(known), std::end(known), [&](const char* k) { return scheme == k; }) == std::end(known))
        return fail(trf("“%1” isn't a kind of server Files can connect to. Use SMB, NFS, AFP, SFTP, FTP or WebDAV.",
                        scheme + "://"));
    while (rest.rfind("/", 0) == 0) rest.erase(0, 1);
    if (rest.empty()) return fail(tr("Enter a server address, such as smb://nas.local/share."));
    for (char c : rest)
        if (c == ' ' && scheme != "smb" && scheme != "dav" && scheme != "davs")
            return fail(tr("A server address has no spaces."));
    // spaces in SMB share names: escaped, as GIO expects
    std::string out = scheme + "://";
    for (char c : rest) out += c == ' ' ? std::string("%20") : std::string(1, c);
    return out;
}

std::string kindOf(const std::string& uri) {
    std::string s = lowerStr(uri.substr(0, uri.find("://")));
    if (s == "smb") return "SMB";
    if (s == "nfs") return "NFS";
    if (s == "afp") return "AFP";
    if (s == "sftp" || s == "ssh") return "SFTP";
    if (s == "ftp" || s == "ftps" || s == "ftpis") return "FTP";
    if (s == "dav" || s == "davs") return "WebDAV";
    return "";
}

std::string hostOf(const std::string& uri) {
    size_t a = uri.find("://");
    if (a == std::string::npos) return uri;
    std::string r = uri.substr(a + 3);
    if (size_t at = r.find('@'); at != std::string::npos && at < r.find('/')) r = r.substr(at + 1);
    return r.substr(0, r.find('/'));
}

bool isServerOnly(const std::string& uri) {
    if (lowerStr(uri.substr(0, 6)) != "smb://") return false;
    std::string r = uri.substr(6);
    while (!r.empty() && r.back() == '/') r.pop_back();
    return !r.empty() && r.find('/') == std::string::npos;
}

// ------------------------------------------------------------------ recent servers
static std::string serversFile() {
    const char* x = getenv("XDG_CONFIG_HOME");
    std::string dir = x && *x ? x : sysinfo::homeDir() + "/.config";
    return dir + "/velocityos/servers";
}

std::vector<std::string> recentServers() {
    std::vector<std::string> out;
    std::ifstream f(serversFile());
    std::string l;
    while (std::getline(f, l))
        if (!l.empty() && std::find(out.begin(), out.end(), l) == out.end()) out.push_back(l);
    return out;
}

static void saveServers(const std::vector<std::string>& v) {
    std::string p = serversFile();
    g_mkdir_with_parents(p.substr(0, p.rfind('/')).c_str(), 0700);
    std::ofstream f(p, std::ios::trunc);
    for (size_t i = 0; i < v.size() && i < 10; i++) f << v[i] << "\n";
}

void rememberServer(const std::string& uri) {
    auto v = recentServers();
    v.erase(std::remove(v.begin(), v.end(), uri), v.end());
    v.insert(v.begin(), uri);
    saveServers(v);
}

void forgetServer(const std::string& uri) {
    auto v = recentServers();
    v.erase(std::remove(v.begin(), v.end(), uri), v.end());
    saveServers(v);
}

// ------------------------------------------------------------------ test mode
// VELOCITY_FAKE_NET=DIR (headless tests): two computers, a NAS with three shares that asks for a login once,
// shares "mounted" as folders under DIR. Nothing touches GVFS or the network.
static const char* fakeDir() { return getenv("VELOCITY_FAKE_NET"); }
static std::vector<Mounted> gFakeMounted;
static bool gFakeLoggedIn = false;

static void fakeLogin(const Handlers& h, const std::string& host, std::function<void(bool)> then) {
    if (gFakeLoggedIn || !h.login) {
        then(true);
        return;
    }
    Login l;
    l.message = "Password required for share on " + host;
    l.anonymous = true;
    l.canSave = true;
    h.login(l, [then](const LoginAnswer& a) {
        gFakeLoggedIn = a.ok;
        then(a.ok);
    });
}

// ------------------------------------------------------------------ mounting
// The GMountOperation's questions, answered by the window: kept alive until GIO is done with it
struct MountJob {
    Handlers h;
    // mounted (GIO's word), else why ("" = cancelled); the local folder if there is one
    std::function<void(bool, const std::string& err, const std::string& path)> done;
    GMountOperation* op = nullptr;
    GFile* file = nullptr;
    bool asked = false;   // a login sheet was shown: "cancelled" then means the user cancelled
    ~MountJob() {
        if (op) g_object_unref(op);
        if (file) g_object_unref(file);
    }
};

static void askPassword(GMountOperation* op, const char* message, const char* user, const char* domain,
                        GAskPasswordFlags flags, gpointer data) {
    auto* job = static_cast<MountJob*>(data);
    if (!job->h.login) {
        g_mount_operation_reply(op, G_MOUNT_OPERATION_UNHANDLED);
        return;
    }
    job->asked = true;
    Login l;
    l.message = message ? message : "";
    l.user = user ? user : "";
    l.domain = domain ? domain : "";
    l.askUser = flags & G_ASK_PASSWORD_NEED_USERNAME;
    l.askDomain = flags & G_ASK_PASSWORD_NEED_DOMAIN;
    l.askPassword = flags & G_ASK_PASSWORD_NEED_PASSWORD;
    l.anonymous = flags & G_ASK_PASSWORD_ANONYMOUS_SUPPORTED;
    l.canSave = flags & G_ASK_PASSWORD_SAVING_SUPPORTED;
    g_object_ref(op);
    job->h.login(l, [op](const LoginAnswer& a) {
        if (!a.ok) {
            g_mount_operation_reply(op, G_MOUNT_OPERATION_ABORTED);
        } else {
            g_mount_operation_set_anonymous(op, a.anonymous);
            if (!a.anonymous) {
                g_mount_operation_set_username(op, a.user.c_str());
                g_mount_operation_set_password(op, a.password.c_str());
                if (!a.domain.empty()) g_mount_operation_set_domain(op, a.domain.c_str());
            }
            g_mount_operation_set_password_save(op, a.save ? G_PASSWORD_SAVE_PERMANENTLY : G_PASSWORD_SAVE_NEVER);
            g_mount_operation_reply(op, G_MOUNT_OPERATION_HANDLED);
        }
        g_object_unref(op);
    });
}

static void askQuestion(GMountOperation* op, const char* message, const char** choices, gpointer data) {
    auto* job = static_cast<MountJob*>(data);
    std::vector<std::string> cs;
    for (int i = 0; choices && choices[i]; i++) cs.push_back(choices[i]);
    if (!job->h.question || cs.empty()) {
        g_mount_operation_reply(op, G_MOUNT_OPERATION_UNHANDLED);
        return;
    }
    job->asked = true;
    g_object_ref(op);
    job->h.question(message ? message : "", cs, [op](int i) {
        if (i < 0) g_mount_operation_reply(op, G_MOUNT_OPERATION_ABORTED);
        else {
            g_mount_operation_set_choice(op, i);
            g_mount_operation_reply(op, G_MOUNT_OPERATION_HANDLED);
        }
        g_object_unref(op);
    });
}

static std::string localPath(GFile* f) {
    gchar* p = g_file_get_path(f);
    std::string out = p ? p : "";
    g_free(p);
    return out;
}

// GIO's messages are for people already ("Failed to mount Windows share: Permission denied"); a few say it better
static std::string mountError(GError* e) {
    if (!e) return tr("The server couldn't be reached.");
    std::string m = e->message;
    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_HOST_NOT_FOUND) || m.find("not found") != std::string::npos ||
        m.find("Name or service not known") != std::string::npos)
        return tr("The server wasn't found. Check its name, and that this computer is on the same network.");
    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED) || m.find("ermission denied") != std::string::npos)
        return tr("The name or password isn't right, or this user isn't allowed on that share.");
    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)) return tr("The server didn't answer.");
    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
        return tr("This kind of server isn't supported here: install GVFS's backends (gvfs-backends, gvfs-smb, gvfs-nfs...).");
    return m;
}

static std::shared_ptr<MountJob> newJob(const std::string& uri, const Handlers& h) {
    auto job = std::make_shared<MountJob>();
    job->h = h;
    job->file = g_file_new_for_uri(uri.c_str());
    job->op = g_mount_operation_new();
    g_signal_connect(job->op, "ask-password", G_CALLBACK(askPassword), job.get());
    g_signal_connect(job->op, "ask-question", G_CALLBACK(askQuestion), job.get());
    return job;
}

static void mountRaw(const std::string& uri, const Handlers& h,
                     std::function<void(bool, const std::string&, const std::string&)> done) {
    auto job = newJob(uri, h);
    job->done = std::move(done);
    auto* hold = new std::shared_ptr<MountJob>(job);
    g_file_mount_enclosing_volume(job->file, G_MOUNT_MOUNT_NONE, job->op, nullptr,
                                  [](GObject* src, GAsyncResult* res, gpointer d) {
        auto* hold = static_cast<std::shared_ptr<MountJob>*>(d);
        auto job = *hold;
        delete hold;
        GError* e = nullptr;
        bool ok = g_file_mount_enclosing_volume_finish(G_FILE(src), res, &e);
        if (!ok && g_error_matches(e, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED)) ok = true;
        if (!ok) {
            bool cancelled = g_error_matches(e, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED) ||
                             g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED);
            std::string m = cancelled ? "" : mountError(e);
            if (e) g_error_free(e);
            if (job->done) job->done(false, m, "");
            return;
        }
        if (job->done) job->done(true, "", localPath(job->file));
    }, hold);
}

void mount(const std::string& uri, const Handlers& h, std::function<void(bool, const std::string&)> done) {
    if (const char* dir = fakeDir()) {
        fakeLogin(h, hostOf(uri), [uri, done, dir = std::string(dir)](bool ok) {
            if (!ok) return done(false, "");
            std::string share = uri.substr(uri.rfind('/') + 1);
            std::string path = dir + "/" + share;
            g_mkdir_with_parents(path.c_str(), 0700);
            if (std::none_of(gFakeMounted.begin(), gFakeMounted.end(), [&](const Mounted& m) {
                return m.path == path;
            }))
                gFakeMounted.push_back({share + " on " + hostOf(uri), path, uri});
            done(true, path);
        });
        return;
    }
    mountRaw(uri, h, [done](bool ok, const std::string& err, const std::string& path) {
        if (!ok) done(false, err);
        else if (path.empty())
            done(false,
                 tr("The share is connected, but it can't be opened as a folder: GVFS's FUSE helper (gvfsd-fuse) "
                           "isn't running."));
        else done(true, path);
    });
}

// ------------------------------------------------------------------ browsing
struct BrowseJob {
    std::string uri;
    Handlers h;
    std::function<void(bool, const std::string&, std::vector<Item>)> done;
    bool mountedOnce = false;
};

static void enumerate(std::shared_ptr<BrowseJob> job);

static void listed(GObject* src, GAsyncResult* res, gpointer d) {
    auto* hold = static_cast<std::shared_ptr<BrowseJob>*>(d);
    auto job = *hold;
    delete hold;
    GError* e = nullptr;
    GFileEnumerator* en = g_file_enumerate_children_finish(G_FILE(src), res, &e);
    if (!en) {
        if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_NOT_MOUNTED) && !job->mountedOnce) {
            g_error_free(e);
            job->mountedOnce = true;
            mountRaw(job->uri, job->h, [job](bool ok, const std::string& err, const std::string&) {
                if (ok) enumerate(job);
                else job->done(false, err, {});   // "" = the login was cancelled
            });
            return;
        }
        bool cancelled = g_error_matches(e, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED);
        std::string m = cancelled ? "" : mountError(e);
        if (e) g_error_free(e);
        job->done(false, m, {});
        return;
    }
    std::vector<Item> items;
    while (GFileInfo* fi = g_file_enumerator_next_file(en, nullptr, nullptr)) {
        Item it;
        const char* dn = g_file_info_get_display_name(fi);
        it.name = dn ? dn : g_file_info_get_name(fi);
        const char* target = g_file_info_get_attribute_string(fi, G_FILE_ATTRIBUTE_STANDARD_TARGET_URI);
        if (target) it.uri = target;
        else {
            GFile* child = g_file_enumerator_get_child(en, fi);
            gchar* u = g_file_get_uri(child);
            it.uri = u ? u : "";
            g_free(u);
            g_object_unref(child);
        }
        it.server = isServerOnly(it.uri) || job->uri == "network:///";
        // printers and the like a file browser can't open
        if (!it.uri.empty() && it.name.find('$') == std::string::npos) items.push_back(it);
        g_object_unref(fi);
    }
    g_object_unref(en);
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        return lowerStr(a.name) < lowerStr(b.name);
    });
    job->done(true, "", items);
}

static void enumerate(std::shared_ptr<BrowseJob> job) {
    GFile* f = g_file_new_for_uri(job->uri.c_str());
    auto* hold = new std::shared_ptr<BrowseJob>(job);
    g_file_enumerate_children_async(f, "standard::name,standard::display-name,standard::target-uri,standard::type",
                                    G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, nullptr, listed, hold);
    g_object_unref(f);
}

void browse(const std::string& uri, const Handlers& h,
            std::function<void(bool, const std::string&, std::vector<Item>)> done) {
    if (fakeDir()) {
        if (uri == "network:///")
            return done(true, "", {{"NAS", "smb://nas.local/", true}, {"Office-PC", "smb://office-pc/", true}});
        std::string host = hostOf(uri);
        if (host != "nas.local") return done(false, "The server wasn't found.", {});
        fakeLogin(h, host, [done](bool ok) {
            if (!ok) return done(false, "", {});
            done(true, "", {{"backup", "smb://nas.local/backup"}, {"home", "smb://nas.local/home"},
                            {"media", "smb://nas.local/media"}});
        });
        return;
    }
    auto job = std::make_shared<BrowseJob>();
    job->uri = uri;
    job->h = h;
    job->done = std::move(done);
    enumerate(job);
}

// ------------------------------------------------------------------ mounted shares
static bool networkScheme(const std::string& s) {
    return s == "smb" || s == "nfs" || s == "afp" || s == "sftp" || s == "ftp" || s == "ftps" || s == "ftpis" ||
           s == "dav" || s == "davs";
}

std::vector<Mounted> mountedShares() {
    if (fakeDir()) return gFakeMounted;
    std::vector<Mounted> out;
    static GVolumeMonitor* vm = g_volume_monitor_get();
    GList* mounts = g_volume_monitor_get_mounts(vm);
    for (GList* l = mounts; l; l = l->next) {
        GMount* m = G_MOUNT(l->data);
        GFile* root = g_mount_get_root(m);
        gchar* scheme = g_file_get_uri_scheme(root);
        gchar* uri = g_file_get_uri(root);
        std::string path = localPath(root);
        if (scheme && networkScheme(scheme) && !path.empty()) {
            gchar* name = g_mount_get_name(m);
            out.push_back({name ? name : hostOf(uri ? uri : ""), path, uri ? uri : ""});
            g_free(name);
        }
        g_free(scheme);
        g_free(uri);
        g_object_unref(root);
    }
    g_list_free_full(mounts, g_object_unref);
    return out;
}

bool isNetworkPath(const std::string& path) {
    for (auto& m : mountedShares())
        if (path == m.path || path.rfind(m.path + "/", 0) == 0) return true;
    return false;
}

void unmount(const std::string& path, std::function<void(bool, const std::string&)> done) {
    if (fakeDir()) {
        gFakeMounted.erase(std::remove_if(gFakeMounted.begin(), gFakeMounted.end(), [&](const Mounted& m) {
            return m.path == path;
        }),
                           gFakeMounted.end());
        if (done) done(true, "");
        return;
    }
    GFile* f = g_file_new_for_path(path.c_str());
    GMount* m = g_file_find_enclosing_mount(f, nullptr, nullptr);
    g_object_unref(f);
    if (!m) {
        if (done) done(false, tr("It isn't connected."));
        return;
    }
    auto* cb = new std::function<void(bool, const std::string&)>(std::move(done));
    g_mount_unmount_with_operation(m, G_MOUNT_UNMOUNT_NONE, nullptr, nullptr,
                                   [](GObject* src, GAsyncResult* res, gpointer d) {
        auto* cb = static_cast<std::function<void(bool, const std::string&)>*>(d);
        GError* e = nullptr;
        bool ok = g_mount_unmount_with_operation_finish(G_MOUNT(src), res, &e);
        std::string m = e ? e->message : "";
        if (e) g_error_free(e);
        if (*cb) (*cb)(ok, m);
        delete cb;
    }, cb);
    g_object_unref(m);
}

}   // namespace finder::net
