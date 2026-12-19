// System Settings: Velocity OS's System slots (sysimage.h).
#include "sysimage.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace sysimage {

namespace {

Status gS;
pid_t gPid = -1;
int gFd = -1;
std::string gBuf;
bool gFakeRunning = false;
std::function<void()> gThen;   // after it went well (restartIntoRecovery)

bool fake() { return getenv("VELOCITY_FAKE_SYSTEM") != nullptr; }

std::string quote(const std::string& s) {
    std::string o = "'";
    for (char c : s) o += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return o + "'";
}

bool start(const std::string& cmd) {
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return false;
    }
    if (pid == 0) {
        setsid();
        dup2(p[1], 1);
        dup2(p[1], 2);
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        setenv("LC_ALL", "C", 1);
        execl("/bin/sh", "sh", "-c", cmd.c_str(), (char*)nullptr);
        _exit(127);
    }
    close(p[1]);
    fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
    gPid = pid;
    gFd = p[0];
    gBuf.clear();
    return true;
}

void line(const std::string& l) {
    if (l.rfind("STEP ", 0) == 0) {
        std::istringstream in(l.substr(5));
        int pc = 0;
        in >> pc;
        std::string rest;
        std::getline(in, rest);
        if (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        gS.progress = pc;
        gS.stage = rest;
    } else if (l.rfind("PROGRESS ", 0) == 0) {
        gS.progress = atoi(l.c_str() + 9);
    } else if (l.rfind("ERROR ", 0) == 0) {
        gS.error = l.substr(6);
    } else if (l.rfind("velocity-system: ", 0) == 0 && gS.error.empty()) {
        gS.error = l.substr(17);
    }
}

} // namespace

bool present() { return fake() || access("/run/velocity/slot", F_OK) == 0; }
const Status& status() { return gS; }

void refresh() {
    bool busy = gS.busy, done = gS.done;
    int progress = gS.progress;
    std::string stage = gS.stage, error = gS.error, op = gS.op;
    gS = Status{};
    gS.op = op;
    gS.busy = busy;
    gS.done = done;
    gS.progress = progress;
    gS.stage = stage;
    gS.error = error;
    std::string out;
    if (fake()) {
        out = "slot=a\nrunning=0.1.0 (2026.12.14.r20)\ndefault=a\nnext=" + std::string(done ? "b" : "") +
              "\nother=" + (done ? "0.1.1 (2026.12.20.r24)" : "0.1.0 (2026.12.13.r18)") +
              "\ndata_size=486000000000\ndata_free=401000000000\nencrypted=1\nrecovery=1\n";
    } else if (FILE* p = popen("/usr/sbin/velocity-system status --machine 2>/dev/null", "r")) {
        char buf[512];
        while (fgets(buf, sizeof buf, p)) out += buf;
        pclose(p);
    }
    std::istringstream in(out);
    std::string l;
    while (std::getline(in, l)) {
        auto eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (k == "slot") gS.slot = v, gS.read = true;
        else if (k == "running") gS.running = v;
        else if (k == "other") gS.other = v;
        else if (k == "next") gS.next = v;
        else if (k == "data_size") gS.dataSize = atoll(v.c_str());
        else if (k == "data_free") gS.dataFree = atoll(v.c_str());
        else if (k == "encrypted") gS.encrypted = v == "1";
        else if (k == "recovery") gS.recovery = v == "1";
    }
}

static void begin(const std::string& cmd, const char* stage, const char* op) {
    if (gS.busy) return;
    gS.op = op;
    gS.busy = true;
    gS.done = false;
    gS.error.clear();
    gS.progress = -1;
    gS.stage = stage;
    if (fake()) {
        gFakeRunning = true;
        start(gS.op == "update" ? "for p in 10 30 50 70 86 92; do echo \"PROGRESS $p\"; sleep 0.4; done; echo DONE"
                                : "sleep 0.5; echo DONE");
        return;
    }
    if (!start(cmd)) {
        gS.busy = false;
        gS.error = "Couldn't start velocity-system.";
    }
}

void update(const std::string& file) {
    begin("pkexec /usr/sbin/velocity-system --machine update " + quote(file), "Waiting for authentication…", "update");
}

void switchOther() {
    begin("pkexec /usr/sbin/velocity-system --machine switch", "Waiting for authentication…", "switch");
}

void restartIntoRecovery(std::function<void()> then) {
    if (gS.busy) return;
    gThen = std::move(then);
    begin("pkexec /usr/sbin/velocity-system --machine recovery", "Waiting for authentication…", "recovery");
}

bool poll() {
    if (gPid <= 0) return false;
    bool changed = false;
    char buf[4096];
    ssize_t n;
    while ((n = read(gFd, buf, sizeof buf)) > 0) {
        changed = true;
        gBuf.append(buf, (size_t)n);
        size_t nl;
        while ((nl = gBuf.find('\n')) != std::string::npos) {
            line(gBuf.substr(0, nl));
            gBuf.erase(0, nl + 1);
        }
    }
    int st = 0;
    if (waitpid(gPid, &st, WNOHANG) != gPid) return changed;
    if (!gBuf.empty()) line(gBuf);
    close(gFd);
    gFd = -1;
    gPid = -1;
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    gS.busy = false;
    if (code == 126 || code == 127) gS.error = gS.error.empty() ? "Not authorized" : gS.error;
    else if (code != 0 && gS.error.empty()) gS.error = "The change couldn't be made.";
    gS.done = code == 0 && gS.error.empty();
    gS.progress = -1;
    gS.stage.clear();
    gFakeRunning = false;
    auto then = std::move(gThen);
    gThen = nullptr;
    // (done: the next restart starts a new System; not after Recovery was asked for)
    if (gS.op == "recovery") {
        bool ok = gS.done;
        gS.done = false;
        refresh();
        if (ok && then) then();
        return true;
    }
    refresh();
    return true;
}

} // namespace sysimage
