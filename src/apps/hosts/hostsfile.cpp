// Hosts: reading, checking and saving /etc/hosts (see hostsfile.h)
#include "hostsfile.h"

#include <arpa/inet.h>
#include <gio/gio.h>
#include <glib.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

namespace fs = std::filesystem;

namespace hostsfile {

namespace {

const char* fakeDir() {
    const char* d = getenv("VELOCITY_FAKE_HOSTS");
    return d && *d ? d : nullptr;
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> w;
    std::istringstream in(s);
    std::string x;
    while (in >> x) w.push_back(x);
    return w;
}

// an entry's text (without a leading "#"): the address, the names and the comment; false if it isn't one
bool parseEntry(const std::string& s, Line& l) {
    size_t hash = s.find('#');
    std::string body = s.substr(0, hash);
    auto w = words(body);
    if (w.size() < 2 || !checkAddress(w[0]).empty()) return false;
    std::string names;
    for (size_t i = 1; i < w.size(); i++) {
        if (!validName(w[i])) return false;
        names += (names.empty() ? "" : " ") + w[i];
    }
    l.addr = w[0];
    l.names = names;
    l.comment = hash == std::string::npos ? "" : trim(s.substr(hash + 1));
    return true;
}

// the helper: installed next to the programs (libexec/velocityos), else this checkout's session/
std::string helper() {
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec).parent_path();
    for (fs::path p : {exe / ".." / "libexec" / "velocityos" / "velocity-hosts-save",
                       exe / ".." / "session" / "velocity-hosts-save"})
        if (fs::exists(p, ec)) return fs::weakly_canonical(p, ec).string();
    return "";
}

} // namespace

bool fake() { return fakeDir() != nullptr; }
std::string path() { return fake() ? std::string(fakeDir()) + "/etc/hosts" : "/etc/hosts"; }

std::string sha256(const std::string& data) {
    gchar* h = g_compute_checksum_for_string(G_CHECKSUM_SHA256, data.data(), data.size());
    std::string s = h;
    g_free(h);
    return s;
}

File read() {
    std::ifstream in(path(), std::ios::binary);
    if (!in) {
        File f;
        f.sha = "none";
        f.readable = !fs::exists(path());
        return f;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    File f = parse(ss.str());
    f.sha = sha256(ss.str());
    return f;
}

File parse(const std::string& text) {
    File f;
    std::istringstream in(text);
    std::string raw;
    while (std::getline(in, raw)) {
        Line l;
        l.raw = raw;
        std::string t = trim(raw);
        if (!t.empty() && t[0] == '#') {
            // "#" and an entry: one that is off
            std::string rest = t.substr(t.find_first_not_of('#'));
            if (parseEntry(rest, l)) {
                l.entry = true;
                l.on = false;
            }
        } else if (!t.empty() && parseEntry(t, l)) {
            l.entry = true;
        }
        f.lines.push_back(l);
    }
    return f;
}

std::string text(const File& f) {
    std::string out;
    for (const auto& l : f.lines) {
        if (!l.changed) {
            out += l.raw + "\n";
            continue;
        }
        std::string s = (l.on ? "" : "# ") + l.addr + "\t" + l.names;
        if (!l.comment.empty()) s += "\t# " + l.comment;
        out += s + "\n";
    }
    return out;
}

std::string checkAddress(const std::string& a) {
    if (a.empty()) return "Type an address";
    std::string ip = a;
    if (size_t pc = ip.find('%'); pc != std::string::npos) {   // fe80::1%eth0: the interface
        std::string zone = ip.substr(pc + 1);
        if (zone.empty() || zone.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                                   "0123456789_.-") != std::string::npos)
            return "Not an IP address";
        ip = ip.substr(0, pc);
        if (ip.find(':') == std::string::npos) return "Not an IP address";
    }
    unsigned char buf[16];
    if (inet_pton(AF_INET, ip.c_str(), buf) == 1 || inet_pton(AF_INET6, ip.c_str(), buf) == 1) return "";
    return "Not an IP address";
}

bool validName(const std::string& n) {
    if (n.empty() || n.size() > 253) return false;
    if (!isalnum((unsigned char)n[0]) && n[0] != '_') return false;
    for (char c : n)
        if (!isalnum((unsigned char)c) && c != '.' && c != '-' && c != '_') return false;
    return n.find("..") == std::string::npos;
}

std::string checkNames(const std::string& names) {
    auto w = words(names);
    if (w.empty()) return "Type a host name";
    for (const auto& n : w)
        if (!validName(n)) return "A host name is letters, digits, dots and hyphens";
    return "";
}

std::string tidyNames(const std::string& s) {
    std::string t = s;
    std::replace(t.begin(), t.end(), ',', ' ');
    std::string out;
    for (const auto& w : words(t)) out += (out.empty() ? "" : " ") + w;
    return out;
}

bool isSystem(const Line& l) {
    if (!l.entry) return false;
    for (const auto& n : words(l.names))
        if (n == "localhost" || n.rfind("localhost.", 0) == 0 || n.rfind("ip6-", 0) == 0) return true;
    if (l.addr == "::1" || l.addr == "127.0.0.1" || l.addr.rfind("127.0.1.", 0) == 0) return true;
    return l.addr.rfind("ff02::", 0) == 0 || l.addr == "fe00::0";
}

using Cb = std::function<void(bool, const std::string&)>;

void save(const File& f, Cb done) {
    std::string h = helper();
    if (h.empty()) {
        done(false, "velocity-hosts-save isn't installed");
        return;
    }
    std::vector<std::string> argv;
    if (!fake()) argv.push_back("pkexec");
    argv.push_back(h);
    argv.push_back("write");
    std::string body = text(f);
    argv.push_back(f.sha);
    argv.push_back(sha256(body));   // the helper writes it only when all of it came
    GSubprocessLauncher* l = g_subprocess_launcher_new(GSubprocessFlags(
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE));
    if (fake()) g_subprocess_launcher_setenv(l, "VELOCITY_HOSTS_ROOT", fakeDir(), TRUE);
    std::vector<const char*> a;
    for (auto& s : argv) a.push_back(s.c_str());
    a.push_back(nullptr);
    GError* e = nullptr;
    GSubprocess* p = g_subprocess_launcher_spawnv(l, a.data(), &e);
    g_object_unref(l);
    if (!p) {
        std::string m = e ? e->message : "couldn't start";
        if (e) g_error_free(e);
        done(false, m);
        return;
    }
    g_subprocess_communicate_utf8_async(p, body.c_str(), nullptr, [](GObject* src, GAsyncResult* res, gpointer d) {
        std::unique_ptr<Cb> cb(static_cast<Cb*>(d));
        GSubprocess* p = G_SUBPROCESS(src);
        gchar *out = nullptr, *err = nullptr;
        g_subprocess_communicate_utf8_finish(p, res, &out, &err, nullptr);
        bool exited = g_subprocess_get_if_exited(p);
        int code = exited ? g_subprocess_get_exit_status(p) : -1;
        std::string m = trim(err ? err : "");
        g_free(out);
        g_free(err);
        g_object_unref(p);
        if (auto nl = m.rfind('\n'); nl != std::string::npos && code != 0) m = m.substr(nl + 1);
        if (m.rfind("velocity-hosts-save: ", 0) == 0) m = m.substr(21);
        else if (code == 126 || code == 127) m = "Not authorized";
        (*cb)(exited && code == 0, m);
    }, new Cb(std::move(done)));
}

} // namespace hostsfile
