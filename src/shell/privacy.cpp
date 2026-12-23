// velocity-shell: who uses the microphone and the camera (see privacy.h)
#include "privacy.h"

#include "sphere/appindex.h"
#include "sphere/i18n.h"

#include <pulse/pulseaudio.h>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

namespace shell {

namespace {

std::string readFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}
std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}
// "/usr/bin/firefox" -> "firefox", "org.mozilla.firefox.desktop" -> "org.mozilla.firefox"
std::string baseName(const std::string& s) {
    std::string b = s.substr(s.rfind('/') == std::string::npos ? 0 : s.rfind('/') + 1);
    if (b.size() > 8 && b.compare(b.size() - 8, 8, ".desktop") == 0) b.resize(b.size() - 8);
    return lower(b);
}
std::string comm(int pid) { return trimmed(readFile("/proc/" + std::to_string(pid) + "/comm")); }
int parentOf(int pid) {
    std::string st = readFile("/proc/" + std::to_string(pid) + "/stat");
    size_t p = st.rfind(')');   // the command may hold spaces and parentheses
    if (p == std::string::npos) return 0;
    int ppid = 0;
    char state = 0;
    if (sscanf(st.c_str() + p + 1, " %c %d", &state, &ppid) != 2) return 0;
    return ppid;
}

// the names a process goes by: its command, executable, argv[0], the desktop file it came from
std::set<std::string> keysOf(int pid) {
    std::set<std::string> k;
    std::string base = "/proc/" + std::to_string(pid);
    if (std::string c = comm(pid); !c.empty()) k.insert(lower(c));
    char buf[4096];
    ssize_t n = readlink((base + "/exe").c_str(), buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        std::string exe = buf;
        if (size_t d = exe.find(" (deleted)"); d != std::string::npos) exe.resize(d);
        k.insert(baseName(exe));
    }
    std::string cmd = readFile(base + "/cmdline");
    if (!cmd.empty()) k.insert(baseName(cmd.c_str()));
    std::string env = readFile(base + "/environ");
    for (size_t i = 0; i < env.size();) {
        const char* e = env.c_str() + i;
        size_t len = strlen(e);
        for (const char* var : {"GIO_LAUNCHED_DESKTOP_FILE=", "BAMF_DESKTOP_FILE_HINT=", "SNAP_NAME=", "FLATPAK_ID="})
            if (!strncmp(e, var, strlen(var))) k.insert(baseName(e + strlen(var)));
        i += len + 1;
    }
    k.erase("");
    return k;
}

// the process and its parents, up to the session (systemd, the shell, the compositor)
std::vector<std::set<std::string>> chainOf(int pid) {
    std::vector<std::set<std::string>> v;
    for (int i = 0; i < 8 && pid > 1; i++) {
        std::string c = comm(pid);
        if (c.empty() || c == "systemd" || c == "velocity-shell" || c.rfind("velocity-compos", 0) == 0 ||
            c == "dbus-daemon" || c == "dbus-broker" || c == "gnome-session-b" || c == "sddm-helper" || c == "gdm-session-wor")
            break;
        v.push_back(keysOf(pid));
        pid = parentOf(pid);
    }
    return v;
}

bool soundServer(const std::string& c) {
    return c == "pipewire" || c == "wireplumber" || c == "pipewire-pulse" || c == "pulseaudio";
}

// ------------------------------------------------------------------------------ the microphone

struct Pulse {
    pa_mainloop* loop = nullptr;
    pa_context* ctx = nullptr;
    float retryAt = 0;

    ~Pulse() { close(); }
    void close() {
        if (ctx) {
            pa_context_disconnect(ctx);
            pa_context_unref(ctx);
            ctx = nullptr;
        }
        if (loop) {
            pa_mainloop_free(loop);
            loop = nullptr;
        }
    }
    bool ready(float now) {
        if (ctx && pa_context_get_state(ctx) == PA_CONTEXT_READY) return true;
        close();
        if (now < retryAt) return false;
        retryAt = now + 10;   // no sound server: asked again in a while
        loop = pa_mainloop_new();
        pa_proplist* pl = pa_proplist_new();
        pa_proplist_sets(pl, PA_PROP_APPLICATION_NAME, "Velocity OS");
        pa_proplist_sets(pl, PA_PROP_APPLICATION_ID, "org.velocityos.shell.privacy");
        ctx = pa_context_new_with_proplist(pa_mainloop_get_api(loop), "Velocity OS", pl);
        pa_proplist_free(pl);
        if (!ctx || pa_context_connect(ctx, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
            close();
            return false;
        }
        for (int i = 0; i < 2000; i++) {
            pa_context_state_t st = pa_context_get_state(ctx);
            if (st == PA_CONTEXT_READY) return true;
            if (!PA_CONTEXT_IS_GOOD(st)) break;
            pa_mainloop_iterate(loop, 1, nullptr);
        }
        close();
        return false;
    }
    bool wait(pa_operation* op) {
        if (!op) return false;
        while (pa_operation_get_state(op) == PA_OPERATION_RUNNING) {
            if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx))) {
                pa_operation_cancel(op);
                pa_operation_unref(op);
                return false;
            }
            pa_mainloop_iterate(loop, 1, nullptr);
        }
        pa_operation_unref(op);
        return true;
    }
};

struct Source {
    std::string desc;
    bool monitor = false;
};
struct Output {
    uint32_t source = PA_INVALID_INDEX;
    bool corked = false;
    int pid = 0;
    std::string app, media, binary;
};

std::vector<MediaWatch::Raw> micUsers(Pulse& pa, float now) {
    std::vector<MediaWatch::Raw> out;
    std::set<int> seen;
    if (pa.ready(now)) {
        std::map<uint32_t, Source> sources;
        std::vector<Output> outs;
        pa.wait(pa_context_get_source_info_list(pa.ctx, [](pa_context*, const pa_source_info* i, int eol, void* ud) {
            if (eol > 0 || !i) return;
            Source s;
            // "Digital Microphone", not "Meteor Lake-P HD Audio Controller Digital Microphone"
            const char* prof = pa_proplist_gets(i->proplist, "device.profile.description");
            s.desc = prof && *prof ? prof : i->description ? i->description : i->name ? i->name : "";
            s.monitor = i->monitor_of_sink != PA_INVALID_INDEX;
            (*(std::map<uint32_t, Source>*)ud)[i->index] = s;
        }, &sources));
        pa.wait(pa_context_get_source_output_info_list(pa.ctx, [](pa_context*, const pa_source_output_info* i, int eol,
                                                                  void* ud) {
            if (eol > 0 || !i) return;
            Output o;
            o.source = i->source;
            o.corked = i->corked;
            auto get = [&](const char* k) {
                const char* v = pa_proplist_gets(i->proplist, k);
                return std::string(v ? v : "");
            };
            o.pid = atoi(get(PA_PROP_APPLICATION_PROCESS_ID).c_str());
            o.app = get(PA_PROP_APPLICATION_NAME);
            o.media = get(PA_PROP_MEDIA_NAME);
            o.binary = get(PA_PROP_APPLICATION_PROCESS_BINARY);
            ((std::vector<Output>*)ud)->push_back(o);
        }, &outs));
        for (const auto& o : outs) {
            auto s = sources.find(o.source);
            if (o.corked || s == sources.end() || s->second.monitor) continue;   // paused, or recording what plays
            if (o.media == "Peak detect" || o.pid == getpid()) continue;          // a level meter (Volume Control)
            MediaWatch::Raw r;
            r.pid = o.pid;
            // what the ALSA plug-in calls everyone: no name at all ("ALSA plug-in [arecord]")
            r.given = o.app.rfind("ALSA plug-in", 0) == 0 ? "" : o.app;
            if (r.given.empty() && o.pid <= 0) r.given = o.binary;
            r.device = s->second.desc;
            if (o.pid > 0) {
                if (!seen.insert(o.pid).second) continue;
                r.chain = chainOf(o.pid);
            }
            out.push_back(r);
        }
    }
    // programs recording from the hardware themselves (not through the sound server)
    DIR* d = opendir("/proc/asound");
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (strncmp(e->d_name, "card", 4) || !isdigit((unsigned char)e->d_name[4])) continue;
        std::string card = std::string("/proc/asound/") + e->d_name;
        std::string cardName = trimmed(readFile(card + "/id"));
        DIR* c = opendir(card.c_str());
        if (!c) continue;
        while (dirent* p = readdir(c)) {
            std::string pcm = p->d_name;
            if (pcm.rfind("pcm", 0) != 0 || pcm.back() != 'c') continue;
            DIR* s = opendir((card + "/" + pcm).c_str());
            if (!s) continue;
            while (dirent* sub = readdir(s)) {
                if (strncmp(sub->d_name, "sub", 3)) continue;
                std::string st = readFile(card + "/" + pcm + "/" + sub->d_name + "/status");
                if (st.find("state: RUNNING") == std::string::npos) continue;
                size_t o = st.find("owner_pid");
                int pid = o == std::string::npos ? 0 : atoi(st.c_str() + st.find(':', o) + 1);
                if (pid <= 0 || soundServer(comm(pid)) || !seen.insert(pid).second) continue;
                std::string name = trimmed(readFile(card + "/" + pcm + "/info"));
                size_t n = name.find("\nname: ");
                MediaWatch::Raw r;
                r.pid = pid;
                r.device = n == std::string::npos ? cardName : name.substr(n + 7, name.find('\n', n + 7) - n - 7);
                r.chain = chainOf(pid);
                out.push_back(r);
            }
            closedir(s);
        }
        closedir(c);
    }
    closedir(d);
    return out;
}

// ------------------------------------------------------------------------------ the camera

// the apps whose video streams PipeWire runs now (pw-dump's JSON, read just enough)
std::vector<MediaWatch::Raw> pipewireVideo() {
    std::vector<MediaWatch::Raw> out;
    FILE* f = popen("pw-dump 2>/dev/null", "r");
    if (!f) return out;
    std::string js;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) js.append(buf, n);
    pclose(f);
    auto field = [](const std::string& obj, const std::string& key) -> std::string {
        size_t p = obj.find("\"" + key + "\":");
        if (p == std::string::npos) return "";
        p = obj.find_first_not_of(" ", p + key.size() + 3);
        if (p == std::string::npos) return "";
        if (obj[p] == '"') {
            size_t e = obj.find('"', p + 1);
            return e == std::string::npos ? "" : obj.substr(p + 1, e - p - 1);
        }
        size_t e = obj.find_first_of(",\n}", p);
        return obj.substr(p, e - p);
    };
    // the objects: "  {" at the start of a line
    for (size_t p = js.find("\n  {"); p != std::string::npos;) {
        size_t q = js.find("\n  {", p + 4);
        std::string obj = js.substr(p, q == std::string::npos ? std::string::npos : q - p);
        p = q;
        if (field(obj, "media.class") != "Stream/Input/Video" || field(obj, "state") != "running") continue;
        MediaWatch::Raw r;
        r.pid = atoi(field(obj, "application.process.id").c_str());
        r.given = field(obj, "application.name");
        if (r.given.empty()) r.given = field(obj, "node.name");
        if (r.pid > 0) r.chain = chainOf(r.pid);
        out.push_back(r);
    }
    return out;
}

// pid -> the /dev/video* it holds open (our own user's processes: the others' can't be read anyway)
std::map<int, std::string> videoHolders() {
    std::map<int, std::string> m;
    uid_t me = getuid();
    DIR* d = opendir("/proc");
    if (!d) return m;
    while (dirent* e = readdir(d)) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        std::string base = std::string("/proc/") + e->d_name;
        struct stat st;
        if (stat(base.c_str(), &st) != 0 || st.st_uid != me) continue;
        DIR* fd = opendir((base + "/fd").c_str());
        if (!fd) continue;
        while (dirent* f = readdir(fd)) {
            if (f->d_name[0] == '.') continue;
            char buf[256];
            ssize_t n = readlink((base + "/fd/" + f->d_name).c_str(), buf, sizeof buf - 1);
            if (n <= 0) continue;
            buf[n] = 0;
            if (!strncmp(buf, "/dev/video", 10)) {
                m[atoi(e->d_name)] = buf;
                break;
            }
        }
        closedir(fd);
    }
    closedir(d);
    return m;
}

std::string videoName(const std::string& dev) {
    std::string node = dev.substr(dev.rfind('/') + 1);
    std::string name = trimmed(readFile("/sys/class/video4linux/" + node + "/name"));
    // "Integrated Camera: Integrated C" (the kernel cuts it): the part before the colon
    if (size_t c = name.find(": "); c != std::string::npos) name.resize(c);
    return name;
}

} // namespace

MediaWatch::MediaWatch() { thread_ = std::thread([this] { loop(); }); }

MediaWatch::~MediaWatch() {
    {
        std::lock_guard<std::mutex> g(m_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void MediaWatch::loop() {
    Pulse pa;
    std::map<int, std::string> before;   // the camera's holders at the last look
    auto t0 = std::chrono::steady_clock::now();
    std::vector<Raw> lastMic, lastCam;
    auto key = [](const std::vector<Raw>& v) {
        std::string k;
        for (const auto& r : v) k += std::to_string(r.pid) + "/" + r.given + "/" + r.device + ";";
        return k;
    };
    for (;;) {
        float now = std::chrono::duration<float>(std::chrono::steady_clock::now() - t0).count();
        std::vector<Raw> mic = micUsers(pa, now), cam;
        std::map<int, std::string> holders = videoHolders();
        bool viaPipewire = false;
        for (const auto& [pid, dev] : holders) {
            if (!before.count(pid)) continue;   // seen twice: not just a look at what the camera can do
            if (soundServer(comm(pid))) {
                viaPipewire = true;
                continue;
            }
            Raw r;
            r.pid = pid;
            r.device = videoName(dev);
            r.chain = chainOf(pid);
            cam.push_back(r);
        }
        if (viaPipewire) {
            std::string dev;
            for (const auto& [pid, d] : holders)
                if (soundServer(comm(pid))) dev = videoName(d);
            for (auto r : pipewireVideo()) {
                r.device = dev;
                cam.push_back(r);
            }
        }
        before = holders;
        {
            std::unique_lock<std::mutex> g(m_);
            if (key(mic) != key(lastMic) || key(cam) != key(lastCam)) {
                rawMic_ = mic;
                rawCam_ = cam;
                lastMic = mic;
                lastCam = cam;
                fresh_ = true;
            }
            if (cv_.wait_for(g, std::chrono::milliseconds(1000), [this] { return stop_; })) return;
        }
    }
}

// a process's app: its desktop entry by the names it and its parents go by, else what its stream says
std::vector<MediaWatch::Use> MediaWatch::name(const std::vector<Raw>& raw) {
    const auto& all = sphere::apps::all();
    auto match = [&](const std::set<std::string>& keys) -> const sphere::apps::App* {
        for (const auto& a : all) {
            std::string id = baseName(a.id);
            std::string tail = id.substr(id.rfind('.') == std::string::npos ? 0 : id.rfind('.') + 1);
            std::string exe = baseName(a.exec);
            for (const auto& k : keys)
                if ((!exe.empty() && k == exe) || k == id || (tail.size() >= 4 && k == tail) ||
                    (a.sphere && k == "velocity-" + lower(a.sphereAppId)))
                    return &a;
        }
        return nullptr;
    };
    std::vector<Use> out;
    for (const auto& r : raw) {
        Use u;
        u.pid = r.pid;
        u.device = r.device;
        if (!r.chain.empty())
            if (const auto* a = match(r.chain[0])) u.app = a->displayName();
        if (u.app.empty()) u.app = r.given;
        for (size_t i = 1; u.app.empty() && i < r.chain.size(); i++)
            if (const auto* a = match(r.chain[i])) u.app = a->displayName();
        if (u.app.empty() && r.pid > 0) u.app = comm(r.pid);
        if (u.app.empty()) u.app = tr("An app");
        // one line per app (a browser's tabs, two streams)
        auto same = std::find_if(out.begin(), out.end(), [&](const Use& x) { return x.app == u.app; });
        if (same == out.end()) out.push_back(u);
        else if (!u.device.empty() && same->device.find(u.device) == std::string::npos)
            same->device = same->device.empty() ? u.device : same->device + ", " + u.device;
    }
    return out;
}

bool MediaWatch::changed() {
    if (!fresh_.exchange(false)) return false;
    std::vector<Raw> mic, cam;
    {
        std::lock_guard<std::mutex> g(m_);
        mic = rawMic_;
        cam = rawCam_;
    }
    auto m = name(mic), c = name(cam);
    auto same = [](const std::vector<Use>& a, const std::vector<Use>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); i++)
            if (a[i].app != b[i].app || a[i].device != b[i].device) return false;
        return true;
    };
    bool diff = !same(m, mic_) || !same(c, cam_);
    mic_ = m;
    cam_ = c;
    return diff;
}

} // namespace shell
