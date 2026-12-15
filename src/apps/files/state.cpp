#include "state.h"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace files::state {

namespace {

std::string dir() {
    const char* s = getenv("XDG_STATE_HOME");
    std::string base = s && *s ? s : std::string(getenv("HOME") ? getenv("HOME") : "/tmp") + "/.local/state";
    return base + "/velocityos/files";
}

std::string mine() { return dir() + "/w-" + std::to_string(getpid()); }

// "key value" lines; lists repeat their key
std::string encode(const Window& w) {
    std::ostringstream o;
    auto line = [&](const char* k, const std::string& v) {
        if (v.find('\n') == std::string::npos) o << k << ' ' << v << '\n';
    };
    line("path", w.path);
    line("view", std::to_string(w.view));
    line("sort", std::to_string(w.sort));
    line("desc", w.desc ? "1" : "0");
    line("hidden", w.hidden ? "1" : "0");
    line("sidebar", w.sidebar ? "1" : "0");
    line("size", std::to_string(w.w) + " " + std::to_string(w.h));
    line("scroll", std::to_string((int)w.scroll));
    for (auto& b : w.back) line("back", b);
    for (auto& f : w.fwd) line("fwd", f);
    for (auto& s : w.selected) line("sel", s);
    return o.str();
}

bool decode(const std::string& file, Window& w) {
    std::ifstream in(file);
    if (!in) return false;
    w = {};
    std::string line;
    while (std::getline(in, line)) {
        size_t sp = line.find(' ');
        if (sp == std::string::npos) continue;
        std::string k = line.substr(0, sp), v = line.substr(sp + 1);
        if (k == "path") w.path = v;
        else if (k == "view") w.view = std::clamp(atoi(v.c_str()), 0, 3);
        else if (k == "sort") w.sort = std::clamp(atoi(v.c_str()), 0, 3);
        else if (k == "desc") w.desc = v == "1";
        else if (k == "hidden") w.hidden = v == "1";
        else if (k == "sidebar") w.sidebar = v == "1";
        else if (k == "size") sscanf(v.c_str(), "%d %d", &w.w, &w.h);
        else if (k == "scroll") w.scroll = (float)atoi(v.c_str());
        else if (k == "back") w.back.push_back(v);
        else if (k == "fwd") w.fwd.push_back(v);
        else if (k == "sel") w.selected.push_back(v);
    }
    w.w = std::clamp(w.w, 420, 4000);
    w.h = std::clamp(w.h, 260, 3000);
    return !w.path.empty();
}

void put(const std::string& file, const Window& w) {
    std::error_code ec;
    fs::create_directories(dir(), ec);
    std::string tmp = file + ".part";
    {
        std::ofstream o(tmp);
        o << encode(w);
    }
    rename(tmp.c_str(), file.c_str());
}

// a Files window's process (its pid not reused by something else)
bool alive(pid_t pid) {
    if (pid <= 0 || kill(pid, 0) != 0) return false;
    std::error_code ec;
    return fs::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec).filename() == "velocity-files";
}

std::vector<std::pair<pid_t, std::string>> windowFiles() {
    std::vector<std::pair<pid_t, std::string>> out;
    std::error_code ec;
    for (auto it = fs::directory_iterator(dir(), ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::string n = it->path().filename().string();
        if (n.rfind("w-", 0) == 0 && n.find('.') == std::string::npos)
            out.push_back({(pid_t)atoi(n.c_str() + 2), it->path().string()});
    }
    return out;
}

} // namespace

void write(const Window& w) {
    static std::string last;
    std::string e = encode(w);
    if (e == last) return;
    last = e;
    put(mine(), w);
}

void forget() {
    unlink(mine().c_str());
    unlink((mine() + ".part").c_str());
}

void keepAsLast(const Window& w) { put(dir() + "/last", w); }

bool readLast(Window& w) { return decode(dir() + "/last", w); }

bool othersRunning() {
    for (auto& [pid, file] : windowFiles())
        if (pid != getpid() && alive(pid)) return true;
    return false;
}

std::vector<std::string> restorable() {
    std::vector<std::pair<fs::file_time_type, std::string>> left;
    for (auto& [pid, file] : windowFiles()) {
        if (pid == getpid() || alive(pid)) continue;
        std::error_code ec;
        left.push_back({fs::last_write_time(file, ec), file});
    }
    std::sort(left.begin(), left.end());
    std::vector<std::string> ids;
    int n = 0;
    for (auto& [t, file] : left) {
        std::string id = "r-" + std::to_string(getpid()) + "-" + std::to_string(n++);
        if (rename(file.c_str(), (dir() + "/" + id).c_str()) == 0) ids.push_back(id);
    }
    return ids;
}

bool take(const std::string& id, Window& w) {
    if (id.find('/') != std::string::npos || id.rfind("r-", 0) != 0) return false;
    std::string file = dir() + "/" + id;
    bool ok = decode(file, w);
    unlink(file.c_str());
    return ok;
}

void quitOthers() {
    for (auto& [pid, file] : windowFiles())
        if (pid != getpid() && alive(pid)) kill(pid, SIGTERM);
}

void discard() {
    for (auto& [pid, file] : windowFiles())
        if (pid != getpid() && !alive(pid)) unlink(file.c_str());
}

} // namespace files::state
