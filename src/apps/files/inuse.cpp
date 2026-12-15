// Which programs are using files (inuse.h): every process's open files (/proc/<pid>/fd), mapped files
// (/proc/<pid>/maps: a picture viewer's, a running AppImage's), program (exe) and working folder (cwd);
// and LibreOffice's lock files, as it closes a document it has open.
#include "inuse.h"
#include "ops.h"
#include "sphere/appindex.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace files {

namespace {

std::string readLink(const std::string& p) {
    char buf[PATH_MAX];
    ssize_t n = readlink(p.c_str(), buf, sizeof buf - 1);
    if (n <= 0) return {};
    std::string s(buf, (size_t)n);
    if (s.size() > 10 && s.compare(s.size() - 10, 10, " (deleted)") == 0) return {};   // gone already: not ours
    return s;
}

std::string readSmall(const std::string& p) {
    std::ifstream in(p, std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), {});
    return s;
}

// the path as the kernel shows it (no links along the way). A link asked about is itself, not what it points at.
std::string real(const std::string& p) {
    std::string dir = parentOf(p), name = baseName(p);
    char* r = realpath(dir.c_str(), nullptr);
    if (!r) return p;
    std::string out = join(r, name);
    free(r);
    return out;
}

// p is `target`, or in it
bool under(const std::string& p, const std::string& target) {
    return p.size() >= target.size() && p.compare(0, target.size(), target) == 0 &&
           (p.size() == target.size() || p[target.size()] == '/' || target == "/");
}

struct Proc {
    std::string comm, exe, arg0, arg1;
    pid_t ppid = 0;
};

Proc procOf(pid_t pid) {
    Proc p;
    std::string base = "/proc/" + std::to_string(pid);
    p.comm = readSmall(base + "/comm");
    while (!p.comm.empty() && (p.comm.back() == '\n' || p.comm.back() == ' ')) p.comm.pop_back();
    p.exe = baseName(readLink(base + "/exe"));
    std::string cmd = readSmall(base + "/cmdline");
    size_t z = cmd.find('\0');
    p.arg0 = baseName(cmd.substr(0, z));
    if (z != std::string::npos && z + 1 < cmd.size())
        p.arg1 = baseName(cmd.substr(z + 1, cmd.find('\0', z + 1) - z - 1));
    std::string stat = readSmall(base + "/stat");   // pid (comm) state ppid ...: after the last ')'
    if (size_t rp = stat.rfind(')'); rp != std::string::npos) {
        int ppid = 0;
        char state;
        if (sscanf(stat.c_str() + rp + 1, " %c %d", &state, &ppid) == 2) p.ppid = ppid;
    }
    return p;
}

// the app (its name in the user's language) that this process is, or ""
std::string appOf(const Proc& p) {
    // programs that run under another name than their desktop entry's
    static const std::map<std::string, std::string> also = {
        {"soffice.bin", "libreoffice"}, {"soffice", "libreoffice"}, {"oosplash", "libreoffice"},
        {"firefox-bin", "firefox"}, {"chrome", "google-chrome"}, {"code", "code"}, {"electron", "code"},
    };
    std::vector<std::string> names = {p.exe, p.arg0, p.comm};
    if (p.arg0.rfind("python", 0) == 0 || p.arg0 == "sh" || p.arg0 == "bash" || p.arg0 == "node" || p.arg0 == "gjs" ||
        p.arg0 == "perl")
        names.push_back(p.arg1);   // a script: its own name
    for (size_t i = 0, n = names.size(); i < n; i++)
        if (auto it = also.find(names[i]); it != also.end()) names.push_back(it->second);
    for (auto& name : names) {
        if (name.empty()) continue;
        for (auto& a : sphere::apps::all())
            if (!a.exec.empty() && a.exec == name) return a.displayName();
    }
    return {};
}

// what to call a process: its app; else the app it runs in ("Terminal (less)"); else its own name
std::string programName(pid_t pid, std::map<pid_t, std::string>& cache) {
    if (auto it = cache.find(pid); it != cache.end()) return it->second;
    Proc p = procOf(pid);
    std::string own = p.comm.empty() ? p.exe : p.comm;
    std::string name = appOf(p);
    if (name.empty()) {
        pid_t up = p.ppid;
        for (int depth = 0; depth < 8 && up > 1 && up != getpid(); depth++) {
            Proc q = procOf(up);
            if (std::string app = appOf(q); !app.empty()) {
                name = app + " (" + own + ")";
                break;
            }
            up = q.ppid;
        }
    }
    if (name.empty()) name = own.empty() ? "?" : own;
    return cache[pid] = name;
}

} // namespace

std::vector<Use> whoUses(const std::vector<std::string>& paths, const std::vector<pid_t>& except) {
    std::vector<std::pair<std::string, std::string>> targets;   // {as the kernel shows it, as asked}
    for (auto& p : paths)
        if (!p.empty() && p[0] == '/') targets.push_back({real(p), p});
    std::vector<Use> out;
    if (targets.empty()) return out;
    std::set<std::tuple<pid_t, int, std::string>> seen;
    std::map<pid_t, std::string> names;
    const uid_t me = getuid();
    auto found = [&](pid_t pid, Use::How how, const std::string& used) {
        for (auto& [t, asked] : targets) {
            if (!under(used, t)) continue;
            if (!seen.insert({pid, (int)how, used}).second) return;
            Use u;
            u.how = how;
            u.pid = pid;
            u.program = programName(pid, names);
            u.item = asked;
            u.file = asked + used.substr(t.size());   // the way the user sees it (their links kept)
            out.push_back(u);
            return;
        }
    };

    bool office = false;   // LibreOffice running (a lock file left by one that crashed means nothing)
    DIR* proc = opendir("/proc");
    if (proc) {
        while (dirent* d = readdir(proc)) {
            char* end;
            long pid = strtol(d->d_name, &end, 10);
            if (*end || pid <= 0) continue;
            if (pid == getpid() || std::find(except.begin(), except.end(), (pid_t)pid) != except.end()) continue;
            std::string base = "/proc/" + std::string(d->d_name);
            struct stat st;
            if (stat(base.c_str(), &st) != 0 || st.st_uid != me) continue;   // others' can't be read
            // its program, and the folder it works in
            std::string exe = readLink(base + "/exe");
            if (!exe.empty()) found((pid_t)pid, Use::Running, exe);
            office |= baseName(exe) == "soffice.bin";
            if (std::string cwd = readLink(base + "/cwd"); !cwd.empty()) found((pid_t)pid, Use::WorkingIn, cwd);
            // its open files
            if (DIR* fds = opendir((base + "/fd").c_str())) {
                while (dirent* f = readdir(fds)) {
                    if (f->d_name[0] == '.') continue;
                    std::string l = readLink(base + "/fd/" + f->d_name);
                    if (!l.empty() && l[0] == '/') found((pid_t)pid, Use::Open, l);
                }
                closedir(fds);
            }
            // files mapped into it (the libraries a program uses are left out: they are not the user's)
            std::ifstream maps(base + "/maps");
            std::string line, last;
            while (std::getline(maps, line)) {
                size_t slash = line.find('/');
                if (slash == std::string::npos) continue;
                std::string f = line.substr(slash);
                if (f == last) continue;   // (a file maps in several pieces)
                last = f;
                if (f.rfind("/usr/", 0) == 0 || f.rfind("/lib", 0) == 0 || f.rfind("/opt/", 0) == 0) continue;
                if (f.size() > 10 && f.compare(f.size() - 10, 10, " (deleted)") == 0) continue;
                found((pid_t)pid, Use::Open, f);
            }
        }
        closedir(proc);
    }

    // LibreOffice: a document open there has ".~lock.<name>#" beside it (it doesn't keep the file itself open)
    for (auto& [t, asked] : targets) {
        if (!office) break;
        std::string lock = join(parentOf(asked), ".~lock." + baseName(asked) + "#");
        struct stat st;
        if (stat(lock.c_str(), &st) != 0) continue;
        bool counted = false;
        for (auto& u : out) counted |= u.file == asked && u.program.find("LibreOffice") != std::string::npos;
        if (counted) continue;
        Use u;
        u.how = Use::Locked;
        u.program = "LibreOffice";
        for (auto& a : sphere::apps::all())   // its name as installed, in the user's language
            if (a.exec == "libreoffice") {
                u.program = a.displayName();
                break;
            }
        u.item = asked;
        u.file = asked;
        out.push_back(u);
    }
    return out;
}

} // namespace files
