// velocity-packages: Package Installer. Opening a .deb (from Files, a browser's download, the Dock's
// Downloads stack) shows what it is (its name, icon, version, description and size, read with dpkg-deb
// as the user), whether it is installed already, and what else apt would install with it; Install
// (Upgrade, Reinstall, Downgrade, Remove) runs apt-get through pkexec, so polkit asks for an
// administrator's password, with apt's progress (Status-Fd) in a bar.
//
// apt-get installs the file with its dependencies from the archive (apt-get install /path/x.deb). The
// command writes into a file read back here, not a pipe: closing the window halfway leaves apt / dpkg
// running to the end. Testing: VELOCITY_FAKE_APT=1 (installs as if), =fail, =installed, =older, =unmet;
// nothing then runs as root or changes the system.
#include "sphere/app.h"

#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace sphere;
using namespace text;
namespace fs = std::filesystem;

namespace {

constexpr int kW = 600, kH = 480;
constexpr float kTop = 44, kPad = 24, kFootH = 64, kHeadH = 96;
const Color kGreen = Color::rgb(40, 180, 80), kOrange = Color::rgb(230, 130, 0), kRed = Color::rgb(255, 59, 48);
const Color kRedHot = Color::rgb(255, 90, 80);

const char* fake() {
    const char* f = getenv("VELOCITY_FAKE_APT");
    return f && *f ? f : nullptr;
}
bool fakeIs(const char* v) { return fake() && !strcmp(fake(), v); }

std::string quote(const std::string& v) {
    std::string q = "'";
    for (char c : v) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return q + "'";
}

// what a command prints (stdout), run as the user
std::string capture(const std::string& cmd, int* status = nullptr) {
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int st = pclose(p);
    if (status) *status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return out;
}

bool have(const char* exe) {
    for (const char* d : {"/usr/bin/", "/bin/", "/usr/sbin/", "/sbin/"})
        if (access((std::string(d) + exe).c_str(), X_OK) == 0) return true;
    return false;
}

std::string trim(std::string s) {
    while (!s.empty() && strchr(" \n\t\r", s.back())) s.pop_back();
    size_t i = s.find_first_not_of(" \t");
    return i == std::string::npos ? "" : s.substr(i);
}

// the control file's fields ("Package", "Description"...); continuation lines joined with '\n'
std::map<std::string, std::string> parseControl(const std::string& text) {
    std::map<std::string, std::string> f;
    std::string key;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
        if (l.empty()) continue;
        if ((l[0] == ' ' || l[0] == '\t') && !key.empty()) {
            std::string v = l.substr(1);
            f[key] += "\n" + (trim(v) == "." ? std::string() : v);
            continue;
        }
        size_t c = l.find(':');
        if (c == std::string::npos) continue;
        key = l.substr(0, c);
        f[key] = trim(l.substr(c + 1));
    }
    return f;
}

std::string bytesText(double b) {
    char s[64];
    if (b < 1000) snprintf(s, sizeof s, "%.0f B", b);
    else if (b < 1e6) snprintf(s, sizeof s, "%.0f KB", b / 1e3);
    else if (b < 1e9) snprintf(s, sizeof s, "%.1f MB", b / 1e6);
    else snprintf(s, sizeof s, "%.2f GB", b / 1e9);
    return s;
}

// A command run in the background (sh -c), its stdout and stderr in an unlinked file read back line by line
struct Job {
    pid_t pid = -1;
    int fd = -1;
    std::string buf;
    bool running() const { return pid > 0; }
    bool start(const std::string& cmd) {
        const char* rt = getenv("XDG_RUNTIME_DIR");
        std::string path = std::string(rt && *rt ? rt : "/tmp") + "/velocity-packages-" + std::to_string(getpid()) +
            ".log";
        int w = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (w < 0) return false;
        int r = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        unlink(path.c_str());
        if (r < 0) {
            close(w);
            return false;
        }
        pid_t p = fork();
        if (p < 0) {
            close(w);
            close(r);
            return false;
        }
        if (p == 0) {
            setsid();   // the window closing doesn't stop it
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) dup2(devnull, 0);
            dup2(w, 1);
            dup2(w, 2);
            execl("/bin/sh", "sh", "-c", cmd.c_str(), (char*)nullptr);
            _exit(127);
        }
        close(w);
        pid = p;
        fd = r;
        buf.clear();
        return true;
    }
    // the lines written since last time; true (with the exit code) once it has ended
    bool poll(std::vector<std::string>& lines, int& code) {
        if (fd < 0) return false;
        char tmp[8192];
        ssize_t n;
        while ((n = read(fd, tmp, sizeof tmp)) > 0) buf.append(tmp, n);
        for (size_t nl; (nl = buf.find_first_of("\n\r")) != std::string::npos;) {
            std::string l = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!l.empty()) lines.push_back(l);
        }
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) != pid) return false;
        while ((n = read(fd, tmp, sizeof tmp)) > 0) buf.append(tmp, n);
        if (!trim(buf).empty()) lines.push_back(trim(buf));
        buf.clear();
        close(fd);
        fd = -1;
        pid = -1;
        code = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
        return true;
    }
};

// What the .deb is
struct Info {
    std::string pkg, version, arch, summary, longDesc, maintainer, section, homepage, depends;
    double size = 0;            // Installed-Size, bytes
    std::string name;           // its .desktop file's Name, else the package's
    std::string icon;           // its icon, taken out of the package
    std::vector<std::string> desktops;   // what it puts in /usr/share/applications
};

enum class State {
    Empty,       // no file given
    Bad,         // not a package / can't be installed here (error_)
    Checking,    // asking apt what else it needs
    Ready,
    Running,     // installing or removing
    Done,
    Failed,
};
enum class Op { Install, Reinstall, Upgrade, Downgrade, Remove };

class Packages : public App {
public:
    Packages() : App(*findApp("packages"), kW, kH) { setMinSize(480, 420); }
    ~Packages() override { dropTmp(); }

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return kTop; }

    void started(const std::vector<std::string>& args) override {
        sysArch_ = trim(capture("dpkg --print-architecture 2>/dev/null"));
        for (auto& a : args)
            if (!a.empty() && a[0] != '-') {
                load(a);
                break;
            }
        updateTitle();
    }
    void languageChanged() override { updateTitle(); }
    void tick() override;
    void build(ui::Node& root, bool focused) override;
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    void scroll(const std::string&, float dy) override {
        scroll_ = std::clamp(scroll_ + dy * 2.5f, 0.f, scrollMax_);
        redraw();
    }
    // a .deb dropped on the window
    platform::DropAnswer dragOver(const platform::DragOffer& o) override {
        if (running()) return {};
        for (auto& m : o.mimes)
            if (m == "text/uri-list") return {platform::DndCopy, platform::DndCopy, "text/uri-list"};
        return {};
    }
    void drop(float, float, uint32_t, const std::string&, const std::string& data) override {
        std::istringstream in(data);
        for (std::string l; std::getline(in, l);) {
            l = trim(l);
            if (l.rfind("file://", 0) != 0) continue;
            if (gchar* p = g_filename_from_uri(l.c_str(), nullptr, nullptr)) {
                std::string path = p;
                g_free(p);
                load(path);
                updateTitle();
                redraw();
                return;
            }
        }
    }

private:
    std::string path_, sysArch_;
    Info in_;
    std::string installedVer_;  // "" not installed
    int cmpVer_ = 0;            // this file's version against the installed one (<0 older, >0 newer)
    std::vector<std::string> extra_, removes_;   // apt would also install / remove these
    State state_ = State::Empty;
    Op op_ = Op::Install;
    Job job_;
    enum class JobKind { None, Extract, Simulate, Run } jobKind_ = JobKind::None;
    std::vector<std::string> log_;
    std::string error_, stage_;
    float progress_ = -1;
    bool showLog_ = false, confirmRemove_ = false;
    std::string tmp_;
    float scroll_ = 0, scrollMax_ = 0;
    Presence sheet_;
    Rect bodyPainted_;

    bool running() const { return state_ == State::Running; }
    void updateTitle() { setTitle(in_.name.empty() ? tr("Package Installer") : in_.name); }
    void dropTmp() {
        std::error_code ec;
        if (!tmp_.empty()) fs::remove_all(tmp_, ec);
    }
    void load(const std::string& path);
    void readInstalled();
    void startExtract();
    void extracted();
    void startSimulate();
    void simulated(const std::vector<std::string>& lines, int code);
    void runOp(Op op);
    void runLine(const std::string& l);
    void finished(int code);
    void openInstalled();
    std::string installedDesktop() const;
    std::string opLabel(Op op) const;
    Op mainOp() const;
    std::vector<std::string> wrap(const std::string& s, Font f, float size, float maxW);
    void drawPkgIcon(const Rect& f);
    void buildConfirm(ui::Node& root);
    std::vector<std::string> jobLines_;
};

// ------------------------------------------------------------------ reading the package

void Packages::load(const std::string& path) {
    if (running()) return;
    std::error_code ec;
    std::string abs = fs::absolute(path, ec).string();
    path_ = ec ? path : abs;
    in_ = {};
    installedVer_.clear();
    extra_.clear();
    removes_.clear();
    log_.clear();
    error_.clear();
    stage_.clear();
    progress_ = -1;
    showLog_ = confirmRemove_ = false;
    scroll_ = 0;
    if (!have("dpkg-deb") || !have("apt-get")) {
        state_ = State::Bad;
        error_ = tr("This computer can't install .deb packages: it doesn't use apt and dpkg.");
        in_.name = fs::path(path_).filename().string();
        return;
    }
    int st = 0;
    std::string control = capture("LC_ALL=C dpkg-deb -f " + quote(path_) + " 2>/dev/null", &st);
    auto f = parseControl(control);
    if (st != 0 || f["Package"].empty()) {
        state_ = State::Bad;
        error_ = tr("This file isn't a package that can be installed, or it is damaged.");
        in_.name = fs::path(path_).filename().string();
        return;
    }
    in_.pkg = f["Package"];
    in_.version = f["Version"];
    in_.arch = f["Architecture"];
    in_.maintainer = f["Maintainer"];
    in_.section = f["Section"];
    in_.homepage = f["Homepage"];
    in_.depends = f["Depends"];
    in_.size = atof(f["Installed-Size"].c_str()) * 1024;
    std::string d = f["Description"];
    size_t nl = d.find('\n');
    in_.summary = trim(d.substr(0, nl));
    // the long description: lines of a paragraph run on (one starting with a space is kept as it is)
    if (nl != std::string::npos) {
        std::istringstream ls(d.substr(nl + 1));
        std::string out;
        bool verbatim = false;
        for (std::string l; std::getline(ls, l);) {
            if (trim(l).empty()) {
                out += "\n\n";
                verbatim = false;
                continue;
            }
            bool v = l[0] == ' ';
            if (!out.empty() && out.back() != '\n') out += v || verbatim ? "\n" : " ";
            out += v ? l : trim(l);
            verbatim = v;
        }
        in_.longDesc = out;
    }
    in_.name = in_.pkg;
    readInstalled();
    if (!in_.arch.empty() && in_.arch != "all" && !sysArch_.empty() && in_.arch != sysArch_) {
        state_ = State::Bad;
        error_ = trf("This package is made for %1 computers, and this one is %2.", in_.arch, sysArch_);
    } else {
        state_ = State::Checking;
    }
    // the app first (its name and icon), then what else it needs: nothing can be installed before the
    // window shows what it is
    startExtract();
}

void Packages::readInstalled() {
    if (fake()) {
        if (fakeIs("installed")) installedVer_ = in_.version;
        else if (fakeIs("older")) installedVer_ = "0.1-1";
    } else {
        int st = 0;
        std::string s = capture("dpkg-query -W -f='${db:Status-Abbrev}\\t${Version}' " + quote(in_.pkg) +
                                " 2>/dev/null", &st);
        if (st == 0 && s.rfind("ii", 0) == 0) {
            size_t t = s.find('\t');
            installedVer_ = t == std::string::npos ? "" : trim(s.substr(t + 1));
        }
    }
    cmpVer_ = 0;
    if (!installedVer_.empty() && installedVer_ != in_.version) {
        int st = 0;
        capture("dpkg --compare-versions " + quote(in_.version) + " gt " + quote(installedVer_), &st);
        cmpVer_ = st == 0 ? 1 : -1;
    }
}

// the icon and the name: its .desktop files and icons taken out, in one pass over the archive (a big
// package takes seconds to read through)
void Packages::startExtract() {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    dropTmp();
    tmp_ = std::string(rt && *rt ? rt : "/tmp") + "/velocity-packages-" + std::to_string(getpid());
    std::error_code ec;
    fs::create_directories(tmp_, ec);
    std::string cmd = "dpkg-deb --fsys-tarfile " + quote(path_) + " | tar -x --wildcards --no-same-owner -C " +
        quote(tmp_) + " --";
    for (const char* m : {"./usr/share/applications/*.desktop", "./usr/share/icons/hicolor/*/apps/*", "./usr/share/pixmaps/*",
                          "./opt/*icon*.png", "./opt/*icon*.svg", "./opt/*logo*.png", "./opt/*logo*.svg"})
        cmd += " " + quote(m);
    jobKind_ = JobKind::Extract;
    jobLines_.clear();
    if (!job_.start(cmd + " 2>/dev/null; true")) extracted();   // (tar: "not found" for the patterns it hasn't)
}

void Packages::extracted() {
    // what it puts in /usr/share/applications
    std::error_code dec;
    for (auto& e : fs::directory_iterator(tmp_ + "/usr/share/applications", dec))
        if (e.path().extension() == ".desktop")
            in_.desktops.push_back("/usr/share/applications/" + e.path().filename().string());
    std::sort(in_.desktops.begin(), in_.desktops.end());
    // the first .desktop file that shows an app: its Name (in the language, if it has one) and Icon
    std::string iconName;
    std::string lang = i18n::code();
    for (auto& d : in_.desktops) {
        GKeyFile* kf = g_key_file_new();
        // (all languages)
        if (g_key_file_load_from_file(kf, (tmp_ + d).c_str(), G_KEY_FILE_KEEP_TRANSLATIONS, nullptr)) {
            gboolean hidden = g_key_file_get_boolean(kf, "Desktop Entry", "NoDisplay", nullptr);
            gchar* name = g_key_file_get_locale_string(kf, "Desktop Entry", "Name",
                                                       lang.empty() ? nullptr : lang.c_str(), nullptr);
            gchar* icon = g_key_file_get_string(kf, "Desktop Entry", "Icon", nullptr);
            if (name && (!hidden || iconName.empty())) {
                in_.name = name;
                if (icon) iconName = icon;
            }
            g_free(name);
            g_free(icon);
            if (!hidden && !iconName.empty()) {
                g_key_file_free(kf);
                break;
            }
        }
        g_key_file_free(kf);
    }
    // the icon of that name, the biggest (an absolute Icon= path: that file); else the biggest there is
    std::string best;
    int bestBig = -1;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(tmp_, ec); !ec &&
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file()) continue;
        std::string p = it->path().string(), rel = p.substr(tmp_.size());
        if (rel.find("/applications/") != std::string::npos) continue;
        std::string stem = it->path().stem().string();
        int big = 10;
        size_t h = rel.find("/hicolor/");
        if (h != std::string::npos) {
            std::string dim = rel.substr(h + 9, rel.find('/', h + 9) - h - 9);
            big = dim == "scalable" ? 1000 : atoi(dim.c_str());
        } else if (rel.rfind("/usr/share/pixmaps/", 0) == 0) {
            big = 48;
        } else {   // somewhere in /opt: its size if the name says it
            for (const char* sz : {"512", "256", "128"})
                if (rel.find(sz) != std::string::npos) {
                    big = atoi(sz) - 1;
                    break;
                }
        }
        bool named = !iconName.empty() && (stem == iconName || rel == iconName);
        int score = (named ? 100000 : 0) + big;
        if (score > bestBig) {
            bestBig = score;
            best = p;
        }
    }
    if (!best.empty()) in_.icon = best;
    updateTitle();
    if (state_ == State::Checking) startSimulate();
    redraw();
}

// apt-get as the user, simulating: what it would also install or remove, or why it can't
void Packages::startSimulate() {
    jobKind_ = JobKind::Simulate;
    jobLines_.clear();
    if (fake()) {
        if (fakeIs("unmet"))
            job_.start("sleep 0.6; echo 'The following packages have unmet dependencies:'; "
                       "echo ' " + in_.pkg + " : Depends: libfoo3 (>= 3.2) but it is not installable'; "
                       "echo 'E: Unable to correct problems, you have held broken packages.'; exit 100");
        else
            job_.start("sleep 0.6; echo 'Inst libnotify4 (0.8.3-1 Debian:stable [amd64])'; "
                       "echo 'Inst libsecret-1-0 (0.21.4-1 Debian:stable [amd64])'; "
                       "echo 'Inst " + in_.pkg + " (" + in_.version + " local-deb [" + in_.arch + "])'");
        return;
    }
    std::string flags = cmpVer_ < 0 ? " --allow-downgrades" : "";
    job_.start("LC_ALL=C apt-get install -s -q" + flags + " -o Debug::NoLocking=1 " + quote(path_) + " 2>&1");
}

void Packages::simulated(const std::vector<std::string>& lines, int code) {
    extra_.clear();
    removes_.clear();
    std::vector<std::string> problems;
    std::string err;
    bool unmet = false;
    for (auto& l : lines) {
        if (l.rfind("Inst ", 0) == 0) {
            std::string n = l.substr(5, l.find(' ', 5) - 5);
            if (n != in_.pkg && n.rfind(in_.pkg + ":", 0) != 0) extra_.push_back(n);
        } else if (l.rfind("Remv ", 0) == 0) {
            removes_.push_back(l.substr(5, l.find(' ', 5) - 5));
        } else if (l.find("unmet dependencies") != std::string::npos) {
            unmet = true;
        } else if (unmet && l.size() > 1 && l[0] == ' ') {
            problems.push_back(trim(l));
        } else if (l.rfind("E: ", 0) == 0 && err.empty()) {
            err = l.substr(3);
        }
    }
    if (code != 0 && (unmet || !err.empty())) {
        state_ = State::Bad;
        error_ = unmet ? tr("Some of the software this package needs can't be installed.") : err;
        log_ = problems.empty() ? lines : problems;
    } else {
        state_ = State::Ready;   // (a simulation that failed for another reason: apt will say so)
    }
}

// ------------------------------------------------------------------ installing

std::string Packages::opLabel(Op op) const {
    switch (op) {
    case Op::Install: return tr("Install");
    case Op::Reinstall: return tr("Reinstall");
    case Op::Upgrade: return tr("Upgrade");
    case Op::Downgrade: return tr("Downgrade");
    case Op::Remove: return tr("Remove");
    }
    return "";
}

Op Packages::mainOp() const {
    if (installedVer_.empty()) return Op::Install;
    if (cmpVer_ > 0) return Op::Upgrade;
    if (cmpVer_ < 0) return Op::Downgrade;
    return Op::Reinstall;
}

void Packages::runOp(Op op) {
    if (running() || job_.running()) return;
    op_ = op;
    log_.clear();
    error_.clear();
    progress_ = 0;
    stage_ = tr("Waiting for permission…");
    state_ = State::Running;
    showLog_ = false;
    std::string cmd;
    if (fake()) {
        if (fakeIs("fail"))
            cmd = "sleep 1; echo 'E: Could not get lock /var/lib/dpkg/lock-frontend. It is held by process 1234 (unattended-upgr)'; exit 100";
        else if (op == Op::Remove)
            cmd = "sleep 0.5; echo 'pmstatus:" + in_.pkg + ":30:Removing " + in_.pkg + "'; sleep 0.6; echo 'pmstatus:" +
                in_.pkg +
                  ":90:Removed " + in_.pkg + "'; sleep 0.4";
        else
            cmd = "sleep 0.5; for i in 20 60 100; do echo \"dlstatus:1:$i.0:Downloading libnotify4\"; sleep 0.3; done;"
                  "for s in 'Preparing " + in_.pkg + "' 'Unpacking " + in_.pkg + "' 'Configuring " + in_.pkg +
                      "' 'Installed " +
                  in_.pkg + "'; do n=$((${n:-0}+25)); echo \"pmstatus:" + in_.pkg +
                      ":$n.0:$s\"; sleep ${VELOCITY_FAKE_APT_STEP:-0.5}; done";
    } else {
        // no questions (config files: keep the local version); Status-Fd for the progress
        cmd = "pkexec env DEBIAN_FRONTEND=noninteractive LC_ALL=C apt-get -y -q -o APT::Status-Fd=1 "
              "-o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold ";
        if (op == Op::Remove) cmd += "remove " + quote(in_.pkg);
        else {
            cmd += "install ";
            if (op == Op::Reinstall) cmd += "--reinstall ";
            if (op == Op::Downgrade) cmd += "--allow-downgrades ";
            cmd += quote(path_);
        }
    }
    jobKind_ = JobKind::Run;
    if (!job_.start(cmd + " 2>&1")) {
        state_ = State::Failed;
        error_ = tr("The installer couldn't be started.");
    }
    redraw();
}

// apt's Status-Fd lines: dlstatus:N:PERCENT:TEXT, pmstatus:PKG:PERCENT:TEXT (PKG may be "name:arch")
void Packages::runLine(const std::string& l) {
    if (l.rfind("dlstatus:", 0) == 0 || l.rfind("pmstatus:", 0) == 0) {
        bool dl = l[0] == 'd';
        size_t b = l.find(':', l.find(':') + 1);
        if (b == std::string::npos) return;
        size_t c = l.find(':', b + 1);
        while (!dl && c != std::string::npos &&
               l.substr(b + 1, c - b - 1).find_first_not_of("0123456789.") != std::string::npos) {
            b = c;
            c = l.find(':', b + 1);
        }
        if (c == std::string::npos) return;
        float pct = (float)atof(l.substr(b + 1, c - b - 1).c_str()) / 100.f;
        std::string text = l.substr(c + 1);
        progress_ = std::max(progress_, dl ? 0.3f * pct : 0.3f + 0.7f * pct);
        if (dl) {
            stage_ = tr("Downloading what it needs…");
            return;
        }
        static const std::pair<const char*, const char*> verbs[] = {
            {"Preparing to configure ", N_("Preparing to configure %1")},
            {"Preparing to remove ", N_("Preparing to remove %1")},
            {"Preparing ", N_("Preparing %1")}, {"Unpacking ", N_("Unpacking %1")},
            {"Configuring ", N_("Configuring %1")},
            {"Installing ", N_("Installing %1")}, {"Installed ", N_("Installed %1")}, {"Removing ", N_("Removing %1")},
            {"Removed ", N_("Removed %1")}, {"Running ", N_("Running %1")}};
        for (auto& [en, pattern] : verbs)
            if (text.rfind(en, 0) == 0) {
                stage_ = trf(pattern, text.substr(strlen(en)));
                return;
            }
        stage_ = text;
        return;
    }
    log_.push_back(l);
    if (log_.size() > 400) log_.erase(log_.begin());
    if (progress_ <= 0 && stage_ == tr("Waiting for permission…") && l.rfind("Reading package lists", 0) == 0) {
        stage_ = tr("Preparing…");
        progress_ = 0.02f;
    }
}

void Packages::finished(int code) {
    if (code == 0) {
        state_ = State::Done;
        progress_ = 1;
        readInstalled();
        if (!focused())
            notify(op_ == Op::Remove ? trf("“%1” was removed", in_.name) : trf("“%1” is installed", in_.name), "");
        return;
    }
    if (code == 126) {   // the password was cancelled: as it was
        state_ = State::Ready;
        progress_ = -1;
        return;
    }
    state_ = State::Failed;
    if (code == 127) error_ = tr("You aren't allowed to install software, or pkexec isn't available.");
    else {
        for (auto it = log_.rbegin(); it != log_.rend() && error_.empty(); ++it)
            if (it->rfind("E: ", 0) == 0) error_ = it->substr(3);
        if (error_.empty()) error_ = trf("apt stopped with an error (exit status %1).", code);
    }
}

void Packages::tick() {
    if (!job_.running()) return;
    std::vector<std::string> lines;
    int code = 0;
    bool done = job_.poll(lines, code);
    JobKind k = jobKind_;
    if (k == JobKind::Run)
        for (auto& l : lines) runLine(l);
    else
        jobLines_.insert(jobLines_.end(), lines.begin(), lines.end());
    if (done) {
        jobKind_ = JobKind::None;
        std::vector<std::string> all = std::move(jobLines_);
        jobLines_.clear();
        switch (k) {
        case JobKind::Simulate: simulated(all, code); break;
        case JobKind::Extract: extracted(); break;
        case JobKind::Run: finished(code); break;
        case JobKind::None: break;
        }
    }
    redraw();
    animate();
}

// the app the package put in /usr/share/applications ("" if none)
std::string Packages::installedDesktop() const {
    for (auto& d : in_.desktops)
        if (access(d.c_str(), R_OK) == 0) {
            GKeyFile* kf = g_key_file_new();
            bool shown = g_key_file_load_from_file(kf, d.c_str(), G_KEY_FILE_NONE, nullptr) &&
                         !g_key_file_get_boolean(kf, "Desktop Entry", "NoDisplay", nullptr);
            g_key_file_free(kf);
            if (shown) return d;
        }
    return "";
}

void Packages::openInstalled() {
    std::string d = installedDesktop();
    if (d.empty()) return;
    withToken([this, d](std::string token) {
        GDesktopAppInfo* info = g_desktop_app_info_new_from_filename(d.c_str());
        if (!info) return;
        GAppLaunchContext* ctx = g_app_launch_context_new();
        if (!token.empty()) g_app_launch_context_setenv(ctx, "XDG_ACTIVATION_TOKEN", token.c_str());
        g_app_info_launch(G_APP_INFO(info), nullptr, ctx, nullptr);
        g_object_unref(ctx);
        g_object_unref(info);
        quit();
    });
}

// ------------------------------------------------------------------ the window

std::vector<std::string> Packages::wrap(const std::string& s, Font f, float size, float maxW) {
    std::vector<std::string> out;
    std::istringstream paras(s);
    for (std::string para; std::getline(paras, para);) {
        if (trim(para).empty()) {
            out.push_back("");
            continue;
        }
        std::string cur;
        size_t i = 0;
        while (i < para.size()) {
            size_t sp = para.find(' ', i);
            std::string word = para.substr(i, sp == std::string::npos ? std::string::npos : sp - i);
            std::string trial = cur.empty() ? word : cur + " " + word;
            if (ts().measure(f, size, trial) > maxW && !cur.empty()) {
                out.push_back(cur);
                cur = word;
            } else {
                cur = trial;
            }
            while (ts().measure(f, size, cur) > maxW && cur.size() > 1) {   // a word too long for a line
                size_t cut = cur.size() - 1;
                while (cut > 1 && ts().measure(f, size, cur.substr(0, cut)) > maxW) cut--;
                while (cut > 1 && (cur[cut] & 0xC0) == 0x80) cut--;
                out.push_back(cur.substr(0, cut));
                cur = cur.substr(cut);
            }
            if (sp == std::string::npos) break;
            i = sp + 1;
        }
        if (!cur.empty()) out.push_back(cur);
    }
    while (!out.empty() && out.back().empty()) out.pop_back();
    return out;
}

void Packages::drawPkgIcon(const Rect& f) {
    auto& R = r();
    if (!in_.icon.empty()) {
        int px = (int)std::ceil(f.w * R.scale());
        if (gfx::Texture t = R.loadImage(in_.icon, px, px, true)) {
            float k = std::min(f.w / t.w, f.h / t.h);
            R.image({f.cx() - t.w * k / 2, f.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 0);
            if (gfx::Texture b = themeIcon("file package")) {   // the box in the corner: it comes as a package
                Rect s{f.right() - f.w * 0.42f, f.bottom() - f.h * 0.42f, f.w * 0.46f, f.h * 0.46f};
                R.image(s, b.id, 0);
            }
            return;
        }
    }
    if (gfx::Texture t = themeIcon("file package")) R.image(f.inset(-f.w * 0.04f), t.id, 0);
    else symbol(f.inset(f.w * 0.12f), "shippingbox", fg(0.6f), 14);
}

void Packages::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const bool see = seeThrough();
    root.onPaint([&R, see](const Rect& f) {
        Color bg = isDark() ? Color::rgb(36, 36, 38) : Color::rgb(246, 246, 246);
        if (see) {
            R.erase(f, kWinR);
            R.rect(f, kWinR, bg.alpha(0.86f));
        } else {
            R.rect(f, kWinR, bg);
        }
    });
    ui::Node& bar = L.box().absolute(0, 0).size(W.w, kTop).hit("title");
    std::string title = tr("Package Installer");
    bar.onPaint([this, title, focused](const Rect& f) {
        float x = titleX();
        ts().draw(r(), Semibold, 13, f.x + x, f.y + 14, ts().ellipsize(Semibold, 13, title, f.w - x - 16), fg(focused ? 0.85f : 0.45f));
    });
    root.add(bar);

    if (state_ == State::Empty) {
        std::string a = tr("Open a .deb package to install it.");
        std::string b = tr("Double-click one in Files, or drag it onto this window.");
        ui::Node& n = L.box().absolute(0, kTop).size(W.w, W.h - kTop);
        n.onPaint([this, a, b](const Rect& f) {
            Rect ic{f.cx() - 40, f.cy() - 90, 80, 80};
            drawPkgIcon(ic);
            float w1 = ts().measure(Semibold, 15, a), w2 = ts().measure(Regular, 12.5f, b);
            ts().draw(r(), Semibold, 15, f.cx() - w1 / 2, f.cy() + 4, a, kInk);
            ts().draw(r(), Regular, 12.5f, f.cx() - w2 / 2, f.cy() + 28, b, fg(0.6f));
        });
        root.add(n);
        return;
    }

    // ---- the head: icon, name, version, where it stands
    const float textX = kPad + 72 + 18, textW = W.w - textX - kPad;
    std::string ver = in_.version.empty() ? "" : trf("Version %1", in_.version);
    if (!in_.arch.empty()) ver += (ver.empty() ? "" : " · ") + in_.arch;
    if (in_.size > 0) ver += " · " + bytesText(in_.size);
    std::string status;
    Color statusC = fg(0.6f);
    if (state_ == State::Done) {
        status = op_ == Op::Remove ? tr("Removed") : tr("Installed");
        statusC = kGreen;
    } else if (!in_.pkg.empty() && installedVer_.empty()) {
        status = tr("Not installed");
    } else if (!installedVer_.empty() && cmpVer_ == 0) {
        status = tr("This version is installed");
        statusC = kGreen;
    } else if (cmpVer_ > 0) {
        status = trf("Version %1 is installed: this one is newer", installedVer_);
        statusC = kOrange;
    } else if (cmpVer_ < 0) {
        status = trf("A newer version (%1) is installed", installedVer_);
        statusC = kOrange;
    }
    ui::Node& head = L.box().absolute(0, kTop).size(W.w, kHeadH);
    head.onPaint([this, &R, textX0 = textX, textW, ver, status, statusC](const Rect& f) {
        drawPkgIcon({f.x + kPad, f.y + 4, 72, 72});
        auto& T = ts();
        const float textX = f.x + textX0;
        T.draw(r(), Bold, 19, textX, f.y + 6, T.ellipsize(Bold, 19, in_.name, textW), kInk);
        float y = f.y + 34;
        if (!in_.summary.empty()) {
            T.draw(r(), Regular, 13, textX, y, T.ellipsize(Regular, 13, in_.summary, textW), fg(0.8f));
            y += 20;
        }
        if (!ver.empty()) {
            T.draw(r(), Regular, 11.5f, textX, y, T.ellipsize(Regular, 11.5f, ver, textW), fg(0.55f));
            y += 17;
        }
        if (!status.empty()) {
            R.rect({textX, y + 4.5f, 7, 7}, 3.5f, statusC);
            T.draw(r(), Medium, 11.5f, textX + 12, y, T.ellipsize(Medium, 11.5f, status, textW - 12), statusC);
        }
    });
    root.add(head);

    // ---- the body: the description and the details (or apt's own words), scrolling
    const Rect body{kPad, kTop + kHeadH + 6, W.w - 2 * kPad, W.h - kTop - kHeadH - 6 - kFootH};
    struct Line { std::string a, b; Font f; float size; Color c; bool mono = false; };
    std::vector<Line> lines;
    const float bw = body.w - 28, keyW = 120;
    auto para = [&](const std::string& s, Font f, float size, Color c) {
        for (auto& l : wrap(s, f, size, bw)) lines.push_back({l, "", f, size, c});
    };
    auto detail = [&](const std::string& k, const std::string& v) {
        if (v.empty()) return;
        auto w = wrap(v, Regular, 12, bw - keyW);
        for (size_t i = 0; i < w.size(); i++) lines.push_back({i == 0 ? k : "", w[i], Regular, 12, fg(0.85f)});
    };
    bool problem = state_ == State::Bad || state_ == State::Failed;
    if (problem && !error_.empty()) {
        para(error_, Semibold, 12.5f, state_ == State::Failed || in_.pkg.empty() ? kRed : kOrange);
        lines.push_back({"", "", Regular, 6, kInk});
    }
    if ((showLog_ || (state_ == State::Bad && !log_.empty())) && !log_.empty()) {
        for (auto& l : log_)
            for (auto& w : wrap(l, Mono, 11, bw)) lines.push_back({w, "", Mono, 11, fg(0.75f), true});
    } else if (!in_.pkg.empty()) {
        if (!in_.longDesc.empty()) {
            para(in_.longDesc, Regular, 12.5f, fg(0.85f));
            lines.push_back({"", "", Regular, 10, kInk});
        }
        detail(tr("Package:"), in_.pkg);
        detail(tr("Version:"), in_.version);
        if (!installedVer_.empty() && installedVer_ != in_.version) detail(tr("Installed:"), installedVer_);
        detail(tr("Architecture:"), in_.arch);
        if (in_.size > 0) detail(tr("Size:"), bytesText(in_.size));
        detail(tr("Section:"), in_.section);
        detail(tr("Maintainer:"), in_.maintainer);
        detail(tr("Homepage:"), in_.homepage);
        if (!extra_.empty()) {
            std::string list;
            for (auto& e : extra_) list += (list.empty() ? "" : ", ") + e;
            detail(tr("Also installs:"), trn("%1 package", "%1 packages", (long long)extra_.size()) + ": " + list);
        }
        if (!removes_.empty()) {
            std::string list;
            for (auto& e : removes_) list += (list.empty() ? "" : ", ") + e;
            detail(tr("Removes:"), list);
        }
        detail(tr("Needs:"), in_.depends);
    }
    float contentH = 14;
    for (auto& l : lines) contentH += l.size < 11 ? l.size : (l.size + 6.5f);
    scrollMax_ = std::max(0.f, contentH - body.h + 8);
    scroll_ = std::clamp(scroll_, 0.f, scrollMax_);
    ui::Node& box = L.box().absolute(body.x, body.y).size(body.w, body.h).hit("body");
    box.onPaint([this, &R, lines, keyW](const Rect& f) {
        bodyPainted_ = f;
        R.rect(f, 10, isDark() ? Color::rgb(28, 28, 30) : Color::white());
        R.rectBorder(f, 10, Color::black(0), 1, fg(0.10f));
        R.pushClip(f.inset(1));
        float y = f.y + 12 - scroll_;
        for (auto& l : lines) {
            float h = l.size < 11 ? l.size : l.size + 6.5f;
            if (y + h > f.y && y < f.bottom()) {
                if (!l.b.empty() || (l.a.size() && l.a.back() == ':' && l.f == Regular && !l.mono && l.size == 12)) {
                    ts().draw(R, Regular, 12, f.x + 14, y, l.a, fg(0.5f));
                    ts().draw(R, Regular, 12, f.x + 14 + keyW, y, l.b, l.c);
                } else {
                    ts().draw(R, l.f, l.size, f.x + 14, y, l.a, l.c);
                }
            }
            y += h;
        }
        R.popClip();
        if (scrollMax_ > 0) {   // where it is in the text
            float th = std::max(24.f, f.h * f.h / (f.h + scrollMax_));
            float ty = f.y + 4 + (f.h - 8 - th) * (scroll_ / scrollMax_);
            R.rect({f.right() - 7, ty, 4, th}, 2, fg(0.25f));
        }
    });
    root.add(box);

    // ---- the foot: progress or a note on the left, the buttons on the right
    const float fy = W.h - kFootH + 16;
    struct Btn { std::string hit, label; bool primary = false, danger = false, enabled = true; };
    std::vector<Btn> btns;
    std::string note;
    switch (state_) {
    case State::Checking:
        note = jobKind_ == JobKind::Extract ? tr("Reading the package…") : tr("Checking what it needs…");
        btns = {{"close", tr("Cancel")}, {"run", opLabel(mainOp()), true, false, false}};
        break;
    case State::Ready: {
        if (extra_.empty()) note = "";
        else note = trn("%1 more package will be installed with it.", "%1 more packages will be installed with it.",
                        (long long)extra_.size());
        if (!installedVer_.empty()) btns.push_back({"remove", tr("Remove"), false, true});
        btns.push_back({"close", tr("Cancel")});
        btns.push_back({"run", opLabel(mainOp()), true});
        break;
    }
    case State::Bad:   // (apt's reasons, if it gave any, are in the box already)
        btns.push_back({"close", tr("Close"), true});
        break;
    case State::Running: break;
    case State::Done:
        if (op_ != Op::Remove && !installedDesktop().empty()) btns.push_back({"open", tr("Open")});
        btns.push_back({"close", tr("Done"), true});
        note = op_ == Op::Remove ? trf("“%1” was removed.", in_.name) : trf("“%1” is installed.", in_.name);
        break;
    case State::Failed:
        btns.push_back({"log", showLog_ ? tr("Hide Details") : tr("Details")});
        btns.push_back({"close", tr("Close")});
        btns.push_back({"retry", tr("Try Again"), true});
        break;
    case State::Empty: break;
    }
    float x = W.w - kPad;
    for (int i = (int)btns.size() - 1; i >= 0; i--) {
        const Btn b = btns[i];
        float bw2 = std::max(84.f, ts().measure(Medium, 13, b.label) + 30);
        x -= bw2;
        ui::Node& n = L.box().absolute(x, fy).size(bw2, 30);
        if (b.enabled) n.hit(b.hit);
        bool hot = hover() == b.hit && b.enabled;
        n.onPaint([this, &R, b, hot, focused](const Rect& f) {
            Color bg = !b.enabled ? fg(0.08f)
                     : b.primary && focused ? (hot ? accentHot() : kAccent)
                     : b.danger ? (hot ? kRedHot.alpha(0.2f) : fg(0.10f))
                                : fg(hot ? 0.20f : 0.12f);
            R.rect(f, 8, bg);
            Color ink = !b.enabled ? fg(0.3f) : b.primary && focused ? Color::white() : b.danger ? kRed : kInk;
            float tw = ts().measure(Medium, 13, b.label);
            ts().draw(R, Medium, 13, f.cx() - tw / 2, f.cy() - 8, b.label, ink);
        });
        root.add(n);
        x -= 8;
    }
    const float leftW = x - kPad - 8;
    if (state_ == State::Running) {
        std::string st = stage_;
        float p = progress_;
        ui::Node& pr = L.box().absolute(kPad, fy - 4).size(W.w - 2 * kPad, 38);
        pr.onPaint([this, &R, st, p](const Rect& f) {
            R.rect({f.x, f.y + 6, f.w, 6}, 3, fg(0.12f));
            if (p > 0) R.rect({f.x, f.y + 6, std::max(6.f, f.w * std::min(p, 1.f)), 6}, 3, kAccent);
            ts().draw(R, Regular, 12, f.x, f.y + 18, ts().ellipsize(Regular, 12, st, f.w), fg(0.65f));
        });
        root.add(pr);
    } else if (!note.empty() || state_ == State::Checking) {
        bool spin = state_ == State::Checking;
        ui::Node& nn = L.box().absolute(kPad, fy).size(std::max(40.f, leftW), 30);
        nn.onPaint([this, note, spin, leftW](const Rect& f) {
            float tx = f.x;
            if (spin) {
                spinner({f.x, f.cy() - 8, 16, 16}, fg(0.6f));
                tx += 24;
            }
            auto ls = wrap(note, Regular, 12, leftW - (tx - f.x));
            float y0 = f.cy() - (ls.size() > 1 ? 16 : 8);
            for (size_t i = 0; i < ls.size() && i < 2; i++)
                ts().draw(r(), Regular, 12, tx, y0 + i * 16, ls[i], fg(0.6f));
        });
        root.add(nn);
    }

    if ((sheet_ = presence("remove", confirmRemove_)).visible) buildConfirm(root);
}

void Packages::buildConfirm(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    std::string title = trf("Remove “%1”?", in_.name);
    std::string msg = tr("The app is taken off this computer. Your own files and settings for it stay.");
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("rm:dismiss").fade(sheet_.alpha)
        .inert(!sheet_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    const float cw = std::min(320.f, W.w - 40);
    ui::Node& card = L.box().column().w(cw).pad(20, 18).gap(6).align(YGAlignCenter).hit("rm:card");
    card.zoom(sheet_.zoom);
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    ui::Node& ic = L.box().size(48, 48).margin(YGEdgeBottom, 4);
    ic.onPaint([this](const Rect& f) { drawPkgIcon(f); });
    card.add(ic);
    for (auto& l : wrap(title, Bold, 13.5f, cw - 40)) card.add(L.label(l, Bold, 13.5f, kInk).h(18));
    for (auto& l : wrap(msg, Regular, 12, cw - 40)) card.add(L.label(l, Regular, 12, fg(0.75f)).h(16));
    ui::Node& row = L.box().row().gap(8).margin(YGEdgeTop, 12).alignSelf(YGAlignStretch);
    for (int i = 0; i < 2; i++) {
        std::string hid = i == 0 ? "rm:cancel" : "rm:ok";
        bool def = i == 1, hot = hover() == hid;
        ui::Node& bn = L.box().h(28).grow(1).center().hit(hid);
        bn.onPaint([&R, def, hot](const Rect& f) {
            R.rect(f, f.h / 2, def ? (hot ? kRedHot : kRed) : fg(hot ? 0.22f : 0.14f));
        });
        bn.add(L.label(i == 0 ? tr("Cancel") : tr("Remove"), Medium, 13, def ? Color::white() : kInk));
        row.add(bn);
    }
    card.add(row);
    dim.add(card);
    root.add(dim);
}

void Packages::click(const std::string& hit, bool) {
    if (confirmRemove_) {
        if (hit == "rm:ok") {
            confirmRemove_ = false;
            runOp(Op::Remove);
        } else if (hit == "rm:cancel" || hit == "rm:dismiss") {
            confirmRemove_ = false;
        }
        redraw();
        return;
    }
    if (hit == "run" && state_ == State::Ready) runOp(mainOp());
    else if (hit == "retry") runOp(op_);
    else if (hit == "remove") confirmRemove_ = true;
    else if (hit == "close") quit();
    else if (hit == "open") openInstalled();
    else if (hit == "log") {
        showLog_ = !showLog_;
        scroll_ = showLog_ ? 1e9f : 0;   // the end, where the error is
    }
    redraw();
}

bool Packages::key(const platform::InputEvent& e) {
    if (confirmRemove_) {
        if (e.keysym == XKB_KEY_Escape) confirmRemove_ = false;
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
            confirmRemove_ = false;
            runOp(Op::Remove);
        } else return false;
        redraw();
        return true;
    }
    switch (e.keysym) {
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        if (state_ == State::Ready) runOp(mainOp());
        else if (state_ == State::Done || state_ == State::Bad) quit();
        return true;
    case XKB_KEY_Escape:
        if (!running()) quit();
        return true;
    case XKB_KEY_Up: scroll("", -12); return true;
    case XKB_KEY_Down: scroll("", 12); return true;
    default: return false;
    }
}

} // namespace

int main(int argc, char** argv) {
    Packages app;
    return app.run(argc, argv);
}
