#include "sphere/firewall.h"

#include <gio/gio.h>
#include <glib.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <unistd.h>

namespace fs = std::filesystem;

namespace sphere::fw {

namespace {

State gState;

const char* fakeDir() {
    const char* d = getenv("VELOCITY_FAKE_FIREWALL");
    return d && *d ? d : nullptr;
}
std::string fakeFile() { return std::string(fakeDir()) + "/firewall"; }

// the helpers: installed next to the programs (libexec/velocityos), else this checkout's session/
std::string helper(const char* name) {
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec).parent_path();
    for (fs::path p : {exe / ".." / "libexec" / "velocityos" / name, exe / ".." / "session" / name})
        if (fs::exists(p, ec)) return fs::weakly_canonical(p, ec).string();
    return "";
}

bool parsePort(const std::string& s, Rule& r) {   // "8080", "8080/tcp", "8000:8100/udp"
    std::string p = s, proto;
    if (auto sl = p.find('/'); sl != std::string::npos) {
        proto = p.substr(sl + 1);
        p = p.substr(0, sl);
        if (proto != "tcp" && proto != "udp") return false;
    }
    int a = 0, b = 0;
    char extra;
    if (sscanf(p.c_str(), "%d:%d%c", &a, &b, &extra) == 2) {
    } else if (sscanf(p.c_str(), "%d%c", &a, &extra) == 1) {
        b = 0;
    } else {
        return false;
    }
    if (a < 1 || a > 65535 || b < 0 || b > 65535 || p.find_first_not_of("0123456789:") != std::string::npos)
        return false;
    r.port = a;
    r.portTo = b;
    r.proto = proto;
    return true;
}

// "allow 22/tcp<TAB>SSH", "allow from 10.0.0.0/8 to any port 22 proto tcp<TAB>"
Rule parseRule(const std::string& line) {
    Rule r;
    std::string body = line, comment;
    if (auto t = body.find('\t'); t != std::string::npos) {
        comment = body.substr(t + 1);
        body = body.substr(0, t);
    }
    std::istringstream in(body);
    std::string w;
    while (in >> w) r.words.push_back(w);
    if (!r.words.empty()) {
        r.action = r.words.front();
        r.words.erase(r.words.begin());
    }
    r.comment = comment;
    // "allow 22/tcp" and "allow 8080"; "allow to any port 22 proto tcp" (any source) counts too
    if (r.words.size() == 1) {
        parsePort(r.words[0], r);
    } else {
        std::string port, proto, from = "any";
        bool other = false;
        for (size_t i = 0; i < r.words.size(); i++) {
            const std::string& k = r.words[i];
            std::string v = i + 1 < r.words.size() ? r.words[i + 1] : "";
            if (k == "port") { port = v; i++; }
            else if (k == "proto") { proto = v; i++; }
            else if (k == "from") { from = v; i++; }
            else if (k == "to") { if (v != "any") other = true; i++; }
            else if (k == "in") {}
            else other = true;
        }
        if (!other && from == "any" && !port.empty()) parsePort(port + (proto.empty() ? "" : "/" + proto), r);
    }
    return r;
}

void readFiles(State& s) {   // what anyone can read: is it on, and the default for incoming
    s.installed = fs::exists("/usr/sbin/ufw") || fs::exists("/sbin/ufw") || fs::exists("/usr/bin/ufw");
    std::ifstream c("/etc/ufw/ufw.conf");
    std::string l;
    s.enabled = false;
    while (std::getline(c, l))
        if (l.rfind("ENABLED=", 0) == 0) s.enabled = l.find("yes") != std::string::npos;
    std::ifstream d("/etc/default/ufw");
    s.incoming = "deny";
    while (std::getline(d, l))
        if (l.rfind("DEFAULT_INPUT_POLICY=", 0) == 0)
            s.incoming = l.find("ACCEPT") != std::string::npos ? "allow" : l.find("REJECT") != std::string::npos
                ? "reject" : "deny";
}

void parseStatus(const std::string& out, State& s) {
    std::istringstream in(out);
    std::string l;
    s.rules.clear();
    while (std::getline(in, l)) {
        if (l.rfind("installed ", 0) == 0) s.installed = l.substr(10) == "yes";
        else if (l.rfind("enabled ", 0) == 0) s.enabled = l.substr(8) == "yes";
        else if (l.rfind("incoming ", 0) == 0) s.incoming = l.substr(9);
        else if (l.rfind("rule ", 0) == 0) s.rules.push_back(parseRule(l.substr(5)));
    }
    s.rulesKnown = true;
}

std::string readAll(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// ---- the fake: DIR/firewall in the status helper's format, changed in place
void fakeChange(std::function<void(State&)> change, Done done) {
    struct Job { std::function<void(State&)> change; Done done; };
    g_timeout_add(350, [](gpointer p) -> gboolean {
        std::unique_ptr<Job> j(static_cast<Job*>(p));
        State s;
        parseStatus(readAll(fakeFile()), s);
        j->change(s);
        std::ofstream o(fakeFile());
        o << "installed yes\nenabled " << (s.enabled ? "yes" : "no") << "\nincoming " << s.incoming << "\n";
        for (auto& r : s.rules) {
            o << "rule " << r.action;
            for (auto& w : r.words) o << " " << w;
            o << "\t" << r.comment << "\n";
        }
        o.close();
        gState = s;
        gState.read = true;
        if (j->done) j->done(true, "");
        return G_SOURCE_REMOVE;
    }, new Job{std::move(change), std::move(done)});
}

// pkexec HELPER ARGS...: done with stdout, or the error (stderr's last line, or why it didn't start)
void run(std::vector<std::string> argv,
         std::function<void(bool, const std::string& out, const std::string& err)> done) {
    std::vector<const char*> a;
    for (auto& s : argv) a.push_back(s.c_str());
    a.push_back(nullptr);
    GError* e = nullptr;
    GSubprocess* p = g_subprocess_newv(a.data(),
                                       GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                        G_SUBPROCESS_FLAGS_STDERR_PIPE), &e);
    if (!p) {
        std::string m = e ? e->message : "pkexec";
        if (e) g_error_free(e);
        done(false, "", m);
        return;
    }
    using Cb = std::function<void(bool, const std::string&, const std::string&)>;
    g_subprocess_communicate_utf8_async(p, nullptr, nullptr, [](GObject* src, GAsyncResult* res, gpointer d) {
        std::unique_ptr<Cb> cb(static_cast<Cb*>(d));
        GSubprocess* p = G_SUBPROCESS(src);
        gchar *out = nullptr, *err = nullptr;
        g_subprocess_communicate_utf8_finish(p, res, &out, &err, nullptr);
        bool ok = g_subprocess_get_if_exited(p) && g_subprocess_get_exit_status(p) == 0;
        int code = g_subprocess_get_if_exited(p) ? g_subprocess_get_exit_status(p) : -1;
        std::string o = out ? out : "", m = err ? err : "";
        g_free(out);
        g_free(err);
        g_object_unref(p);
        while (!m.empty() && (m.back() == '\n' || m.back() == ' ')) m.pop_back();
        if (auto nl = m.rfind('\n'); nl != std::string::npos) m = m.substr(nl + 1);
        if (!ok && m.empty()) m = code == 126 || code == 127 ? "Not authorized" : "The firewall couldn't be changed";
        (*cb)(ok, o, m);
    }, new Cb(std::move(done)));
}

void change(std::vector<std::string> args, std::function<void(State&)> fakeFn, Done done) {
    if (fake()) {
        fakeChange(std::move(fakeFn), std::move(done));
        return;
    }
    std::string h = helper("velocity-firewall");
    if (h.empty()) {
        if (done) done(false, "velocity-firewall isn't installed");
        return;
    }
    args.insert(args.begin(), {"pkexec", h});
    run(args, [done](bool ok, const std::string&, const std::string& err) {
        refresh([done, ok, err] { if (done) done(ok, err); });
    });
}

bool coversPort(const Rule& r, int port, const std::string& proto) {
    if (!r.simple()) return false;
    if (!r.proto.empty() && r.proto != proto) return false;
    return r.portTo ? port >= r.port && port <= r.portTo : port == r.port;
}

} // namespace

std::string Rule::text() const {
    std::string s;
    for (auto& w : words) s += (s.empty() ? "" : " ") + w;
    return s;
}

bool Rule::removable() const {
    if (simple()) return true;
    for (auto& w : words)
        if (w.empty() || w.size() > 64 || w.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.:/_,-") != std::string::npos)
            return false;
    return !words.empty();
}

const State& state() { return gState; }
bool fake() { return fakeDir() != nullptr; }

bool policyInstalled() {
    if (fake()) return true;
    std::string h = helper("velocity-firewall-status");
    return !h.empty() && readAll("/usr/share/polkit-1/actions/org.velocityos.firewall.policy")
        .find(h) != std::string::npos;
}

void refreshQuick() {
    if (fake()) {
        State s;
        parseStatus(readAll(fakeFile()), s);
        s.read = true;
        gState = s;
        return;
    }
    readFiles(gState);
}

void refresh(std::function<void()> done, bool interactive) {
    if (fake()) {
        State s;
        parseStatus(readAll(fakeFile()), s);
        s.read = true;
        gState = s;
        if (done) done();
        return;
    }
    State s = gState;
    readFiles(s);
    s.read = true;
    std::string h = helper("velocity-firewall-status");
    if (!s.installed || h.empty() || (!interactive && !policyInstalled())) {
        if (!s.installed) { s.rules.clear(); s.rulesKnown = false; }
        gState = s;
        if (done) done();
        return;
    }
    run({"pkexec", h}, [done, s](bool ok, const std::string& out, const std::string& err) mutable {
        if (ok) parseStatus(out, s), s.error.clear();
        else s.error = err;
        gState = s;
        if (done) done();
    });
}

void setEnabled(bool on, Done done) {
    change({on ? "enable" : "disable"}, [on](State& s) { s.enabled = on; }, std::move(done));
}

void setIncoming(const std::string& policy, Done done) {
    change({"default", policy}, [policy](State& s) { s.incoming = policy; }, std::move(done));
}

void add(const std::string& action, const std::string& port, const std::string& name, Done done) {
    Rule r;
    if (!parsePort(port, r)) {
        if (done) done(false, "Not a port: " + port);
        return;
    }
    std::vector<std::string> args{action, port};
    if (!name.empty()) args.push_back(name);
    change(args, [action, port, name](State& s) {
        Rule n = parseRule(action + " " + port + "\t" + name);
        s.rules.erase(std::remove_if(s.rules.begin(), s.rules.end(),
                                     [&](const Rule& o) { return o.text() == n.text(); }), s.rules.end());
        s.rules.push_back(n);
    }, std::move(done));
}

void remove(const Rule& r, Done done) {
    std::vector<std::string> args;
    if (r.words.size() == 1 && r.simple()) args = {"delete", r.action, r.words[0]};
    else {
        args = {"delete-rule", r.action};
        args.insert(args.end(), r.words.begin(), r.words.end());
    }
    std::string key = r.action + " " + r.text();
    change(args, [key](State& s) {
        s.rules.erase(std::remove_if(s.rules.begin(), s.rules.end(),
                                     [&](const Rule& o) { return o.action + " " + o.text() == key; }), s.rules.end());
    }, std::move(done));
}

const Rule* ruleFor(int port, const std::string& proto) {
    for (auto& r : gState.rules)   // ufw: the first rule that matches decides
        if (coversPort(r, port, proto)) return &r;
    return nullptr;
}

bool allows(int port, const std::string& proto) {
    if (!gState.enabled || gState.incoming == "allow") return true;
    const Rule* r = ruleFor(port, proto);
    return r && (r->action == "allow" || r->action == "limit");
}

// ------------------------------------------------------------- listeners
// tests: DIR/listeners, one per line: PORT PROTO ADDR PID COMM EXE [APPID]
static bool fakeListeners(std::vector<Listener>& out, bool tcp, bool udp) {
    if (!fake()) return false;
    std::ifstream f(std::string(fakeDir()) + "/listeners");
    if (!f) return false;
    std::string l;
    while (std::getline(f, l)) {
        std::istringstream in(l);
        Listener x;
        if (!(in >> x.port >> x.proto >> x.addr >> x.pid >> x.comm >> x.exe)) continue;
        in >> x.appId;
        if ((x.proto == "tcp" && !tcp) || (x.proto == "udp" && !udp)) continue;
        x.loopback = x.addr.rfind("127.", 0) == 0 || x.addr == "::1";
        x.uid = x.pid >= 0 ? getuid() : 0;
        x.inode = (uint64_t)x.port * 2 + (x.proto == "udp");
        x.cmdline = x.exe;
        out.push_back(x);
    }
    return true;
}

std::vector<Listener> listeners(bool tcp, bool udp) {
    std::vector<Listener> out;
    if (fakeListeners(out, tcp, udp)) return out;
    auto read = [&](const char* file, const char* proto, bool v6) {
        std::ifstream f(file);
        std::string l;
        std::getline(f, l);   // the header
        while (std::getline(f, l)) {
            char local[64] = {}, remote[64] = {};
            unsigned st = 0, uid = 0;
            unsigned long long inode = 0;
            int sl = 0;
            // sl local rem st tx:rx tr:when retrnsmt uid timeout inode
            if (sscanf(l.c_str(), " %d: %63s %63s %x %*s %*s %*s %u %*d %llu", &sl, local, remote, &st, &uid,
                       &inode) < 6) continue;
            bool isTcp = !strcmp(proto, "tcp");
            if (isTcp ? st != 0x0A : st != 0x07) continue;   // LISTEN; UDP: unconnected (bound)
            if (!isTcp && strncmp(remote, v6 ? "00000000000000000000000000000000" : "00000000", v6 ? 32 : 8) != 0)
                continue;
            char* colon = strchr(local, ':');
            if (!colon) continue;
            *colon = 0;
            int port = (int)strtol(colon + 1, nullptr, 16);
            Listener x;
            x.port = port;
            x.proto = proto;
            x.inode = inode;
            x.uid = uid;
            if (!v6) {
                uint32_t a = (uint32_t)strtoul(local, nullptr, 16);   // in the kernel's byte order (little-endian)
                unsigned o1 = a & 0xff, o2 = (a >> 8) & 0xff, o3 = (a >> 16) & 0xff, o4 = a >> 24;
                x.addr = std::to_string(o1) + "." + std::to_string(o2) + "." + std::to_string(o3) + "." +
                    std::to_string(o4);
                x.loopback = o1 == 127;
            } else {
                std::string h = local;
                bool any = h == "00000000000000000000000000000000";
                x.addr = any ? "::" : h;
                x.loopback = h == "00000000000000000000000001000000" ||
                             (h.substr(0, 24) == "0000000000000000FFFF0000" && h.substr(30, 2) == "7F");
                if (h.substr(0, 24) == "0000000000000000FFFF0000") {   // ::ffff:a.b.c.d
                    uint32_t a = (uint32_t)strtoul(h.substr(24).c_str(), nullptr, 16);
                    x.addr = std::to_string(a & 0xff) + "." + std::to_string((a >> 8) & 0xff) + "." +
                             std::to_string((a >> 16) & 0xff) + "." + std::to_string(a >> 24);
                }
            }
            // one per port and protocol (v4 and v6 sockets alike); one reachable from outside wins
            // over the same port on loopback only
            auto it = std::find_if(out.begin(), out.end(), [&](const Listener& o) {
                return o.port == port && o.proto == proto;
            });
            if (it != out.end()) {
                if (it->loopback && !x.loopback) *it = x;
                continue;
            }
            out.push_back(x);
        }
    };
    if (tcp) { read("/proc/net/tcp", "tcp", false); read("/proc/net/tcp6", "tcp", true); }
    if (udp) { read("/proc/net/udp", "udp", false); read("/proc/net/udp6", "udp", true); }
    std::sort(out.begin(), out.end(), [](const Listener& a, const Listener& b) {
        return a.port != b.port ? a.port < b.port : a.proto < b.proto;
    });
    return out;
}

static std::string firstLine(const std::string& path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

// "app-gnome-org.example.App-1234.scope", "app-flatpak-org.example.App-5678.scope",
// "app-org.example.App@1a2b.service": the desktop entry's id
static std::string scopeAppId(int pid) {
    std::ifstream f("/proc/" + std::to_string(pid) + "/cgroup");
    std::string l, unit;
    while (std::getline(f, l)) {
        auto s = l.rfind('/');
        std::string last = s == std::string::npos ? l : l.substr(s + 1);
        if (last.rfind("app-", 0) == 0) unit = last;
    }
    if (unit.empty()) return "";
    std::string u = unit.substr(4);
    for (const char* suf : {".scope", ".service"})
        if (u.size() > strlen(suf) && u.compare(u.size() - strlen(suf), strlen(suf), suf) == 0)
            u.resize(u.size() - strlen(suf));
    if (auto at = u.find('@'); at != std::string::npos) u.resize(at);
    if (u.rfind("flatpak-", 0) == 0) u = u.substr(8);
    // the launcher's prefix
    else if (auto dash = u.find('-'); dash != std::string::npos && u.find('.') > dash) u = u.substr(dash + 1);
    if (auto dash = u.rfind('-'); dash != std::string::npos &&
        u.find_first_not_of("0123456789", dash + 1) == std::string::npos) u.resize(dash);
    return u;
}

void owners(std::vector<Listener>& ls) {
    if (fake() && fs::exists(std::string(fakeDir()) + "/listeners")) return;   // made up with their owners
    std::map<uint64_t, Listener*> want;
    for (auto& l : ls)
        if (l.pid < 0 && l.inode) want[l.inode] = &l;
    if (want.empty()) return;
    DIR* proc = opendir("/proc");
    if (!proc) return;
    while (dirent* e = readdir(proc)) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        std::string fdDir = std::string("/proc/") + e->d_name + "/fd";
        DIR* fds = opendir(fdDir.c_str());   // only this user's processes can be looked into
        if (!fds) continue;
        while (dirent* d = readdir(fds)) {
            char buf[64];
            ssize_t n = readlink((fdDir + "/" + d->d_name).c_str(), buf, sizeof buf - 1);
            if (n <= 8) continue;
            buf[n] = 0;
            unsigned long long ino = 0;
            if (sscanf(buf, "socket:[%llu]", &ino) != 1) continue;
            auto it = want.find(ino);
            if (it == want.end() || it->second->pid >= 0) continue;
            Listener& l = *it->second;
            l.pid = atoi(e->d_name);
            std::string base = std::string("/proc/") + e->d_name;
            char exe[512];
            ssize_t m = readlink((base + "/exe").c_str(), exe, sizeof exe - 1);
            l.exe = m > 0 ? std::string(exe, (size_t)m) : "";
            l.comm = firstLine(base + "/comm");
            std::string cmd;
            {
                std::ifstream c(base + "/cmdline", std::ios::binary);
                std::stringstream ss;
                ss << c.rdbuf();
                cmd = ss.str();
            }
            for (char& c : cmd)
                if (c == 0) c = ' ';
            while (!cmd.empty() && cmd.back() == ' ') cmd.pop_back();
            l.cmdline = cmd.size() > 200 ? cmd.substr(0, 199) + "…" : cmd;
            l.appId = scopeAppId(l.pid);
        }
        closedir(fds);
    }
    closedir(proc);
}

std::string serviceName(int port, const std::string& proto) {
    static std::map<std::string, std::string> names = [] {
        std::map<std::string, std::string> m;
        std::ifstream f("/etc/services");
        std::string l;
        while (std::getline(f, l)) {
            if (l.empty() || l[0] == '#') continue;
            std::istringstream in(l);
            std::string name, pp;
            if (in >> name >> pp) m.emplace(pp, name);
        }
        return m;
    }();
    auto it = names.find(std::to_string(port) + "/" + proto);
    return it == names.end() ? "" : it->second;
}

} // namespace sphere::fw
