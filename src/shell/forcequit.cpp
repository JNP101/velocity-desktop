// Force Quit Applications: the shell's half. The window is velocity-forcequit (src/apps/forcequit); it asks
// the shell for the open apps ("apps") and tells it which to force to quit ("force-quit <key>...").
//   Velocity OS's own apps: the shell knows each one's process (hello <appId> <name> <pid>): SIGKILL.
//   Other apps' windows (wlr-foreign-toplevel) carry no process id. Flatpaks: the sandbox whose
//   instance names the app. Others: this user's processes whose program is the app's (its desktop
//   entry's executable, its app id). None found: the windows are asked to close.
#include "shell/shell.h"
#include "sphere/appindex.h"

#include <dirent.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>

namespace shell {

using namespace sphere;

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
std::string baseName(const std::string& p) {
    size_t s = p.rfind('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}
std::string readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Flatpak: /run/user/<uid>/.flatpak/<instance>/info names the app ([Application] name=...), and
// bwrapinfo.json holds the sandbox's first process ("child-pid"): killing it ends the sandbox
std::vector<int> flatpakPids(const std::string& appId) {
    std::vector<int> out;
    std::string dir = "/run/user/" + std::to_string(getuid()) + "/.flatpak";
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        std::string inst = dir + "/" + e->d_name;
        std::string info = readFile(inst + "/info");
        if (info.find("\nname=" + appId + "\n") == std::string::npos &&
            info.rfind("[Application]\nname=" + appId + "\n", 0) != 0)
            continue;
        std::string bw = readFile(inst + "/bwrapinfo.json");
        size_t k = bw.find("\"child-pid\"");
        if (k == std::string::npos) continue;
        k = bw.find(':', k);
        if (k == std::string::npos) continue;
        int pid = atoi(bw.c_str() + k + 1);
        if (pid > 1) out.push_back(pid);
    }
    closedir(d);
    return out;
}

// this user's processes running one of `names` (the program's file name; comm is cut at 15 bytes)
std::vector<int> processesNamed(const std::set<std::string>& names) {
    std::vector<int> out;
    if (names.empty()) return out;
    const uid_t me = getuid();
    const int self = getpid();
    DIR* d = opendir("/proc");
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        int pid = atoi(e->d_name);
        if (pid <= 1 || pid == self) continue;
        std::string p = std::string("/proc/") + e->d_name;
        std::string status = readFile(p + "/status");
        size_t u = status.find("\nUid:");
        if (u == std::string::npos || (uid_t)atol(status.c_str() + u + 5) != me) continue;
        std::string cmd = readFile(p + "/cmdline");
        std::string argv0 = lower(baseName(cmd.substr(0, cmd.find('\0'))));
        char buf[4096];
        ssize_t n = readlink((p + "/exe").c_str(), buf, sizeof buf - 1);
        std::string exe = n > 0 ? lower(baseName(std::string(buf, (size_t)n))) : "";
        if (exe.size() > 10 && exe.substr(exe.size() - 10) == " (deleted)") exe.resize(exe.size() - 10);
        std::string comm = readFile(p + "/comm");
        while (!comm.empty() && comm.back() == '\n') comm.pop_back();
        comm = lower(comm);
        // never the desktop itself
        for (const std::string& s : {argv0, exe, comm})
            if (s.rfind("velocity", 0) == 0 || s == "xwayland") goto next;
        for (const std::string& want : names)
            if (argv0 == want || exe == want || (comm == want.substr(0, 15) && !comm.empty())) {
                out.push_back(pid);
                break;
            }
    next:;
    }
    closedir(d);
    return out;
}

// the program names an app id's windows are likely to come from
std::set<std::string> programNames(const std::string& appId, const std::string& desktopId) {
    std::set<std::string> names;
    std::string id = lower(appId);
    if (id.size() > 8 && id.substr(id.size() - 8) == ".desktop") id.resize(id.size() - 8);
    names.insert(id);
    if (id.find('.') == std::string::npos) {   // brave-browser -> brave, google-chrome -> google? no: 4+ letters
        size_t dash = id.find('-');
        if (dash != std::string::npos && dash >= 4) names.insert(id.substr(0, dash));
    } else {   // org.gnome.Nautilus -> nautilus
        names.insert(id.substr(id.rfind('.') + 1));
    }
    for (auto& a : apps::all())
        if (!desktopId.empty() && a.id == desktopId && !a.exec.empty()) names.insert(lower(a.exec));
    // launchers, not the app: they'd match every app started through them
    for (const char* generic : {"flatpak", "env", "sh", "bash", "python", "python3", "java", "snap", "browser", "app",
                                "gapplication", "dbus-send", "gio", "electron", "wine"})
        names.erase(generic);
    return names;
}

} // namespace

void Shell::openAbout() {
    menuOpen_ = -1;
    dockMenuFor_.clear();
    if (!clientsOf("about").empty()) activateApp("about");
    else startApp("about");
    redrawAll();
}

void Shell::openForceQuit() {
    menuOpen_ = -1;
    dockMenuFor_.clear();
    if (!clientsOf("forcequit").empty()) activateApp("forcequit");
    else startApp("forcequit");
    redrawAll();
}

sphere::Msg Shell::forceQuitList() {
    struct E { std::string key, name, icon; int proc; };
    std::vector<E> list;
    std::set<int> seenPids;
    for (auto& c : clients_) {
        if (c.appId.empty() || c.appId == "forcequit" || c.pid <= 0 || !seenPids.insert(c.pid).second) continue;
        const AppDesc* d = findApp(c.appId);
        list.push_back({"sphere:" + std::to_string(c.pid), d ? tr(d->name) : c.name.empty() ? c.appId : tr(c.name),
                        d ? d->iconFile : "", d ? d->procIcon : 8});
    }
    std::set<std::string> seenApps;
    for (auto& t : dpy_.toplevels()) {
        if (isSphereToplevel(t) || t.appId.empty() || !seenApps.insert(t.appId).second) continue;
        AppMenus::Info inf = appMenus_.info(t.appId);
        list.push_back({"wl:" + t.appId, inf.name.empty() ? t.appId : inf.name, inf.icon, -1});
    }
    std::stable_sort(list.begin(), list.end(), [](const E& a, const E& b) { return lower(a.name) < lower(b.name); });
    sphere::Msg m{"apps"};
    for (auto& e : list) {
        m.push_back(e.key);
        m.push_back(e.name);
        m.push_back(e.icon);
        m.push_back(std::to_string(e.proc));
    }
    return m;
}

void Shell::forceQuit(const std::string& key) {
    if (key.rfind("sphere:", 0) == 0) {
        int pid = atoi(key.c_str() + 7);
        for (auto& c : clients_)
            if (c.pid == pid && pid > 1 && pid != getpid()) {
                std::string app = c.appId;
                fprintf(stderr, "[shell] force quit: %s (%d)\n", app.c_str(), pid);
                kill(pid, SIGKILL);
                if (app == "files") startApp("files");   // Files is relaunched
                return;
            }
        return;
    }
    if (key.rfind("wl:", 0) != 0) return;
    std::string appId = key.substr(3);
    std::vector<int> pids = flatpakPids(appId);
    if (pids.empty()) pids = processesNamed(programNames(appId, appMenus_.info(appId).desktopId));
    fprintf(stderr, "[shell] force quit: %s (%zu processes)\n", appId.c_str(), pids.size());
    if (pids.empty()) {   // its program wasn't found: ask its windows to close
        for (auto& t : dpy_.toplevels())
            if (t.appId == appId) dpy_.toplevelClose(t.id);
        return;
    }
    for (int pid : pids) kill(pid, SIGKILL);
}

} // namespace shell
