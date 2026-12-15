// Nearby: see nearby.h.
#include "sphere/nearby.h"

#include "sphere/nearbyphone.h"

#include "sphere/i18n.h"
#include "sphere/settings.h"
#include "sphere/sysinfo.h"

#include <glib.h>
#include <wayland-client.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <thread>

namespace fs = std::filesystem;

namespace sphere::nearby {

double monoNow() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

// ================================================================ who I am
static std::string configDir() {
    const char* xc = getenv("XDG_CONFIG_HOME");
    return (xc && *xc ? std::string(xc) : sysinfo::homeDir() + "/.config") + "/velocityos";
}

static std::string machineInfo(const std::string& key) {   // /etc/machine-info (hostnamectl's)
    std::ifstream in("/etc/machine-info");
    for (std::string l; std::getline(in, l);) {
        if (l.rfind(key + "=", 0) != 0) continue;
        std::string v = l.substr(key.size() + 1);
        if (v.size() >= 2 && (v[0] == '"' || v[0] == '\'') && v.back() == v[0]) v = v.substr(1, v.size() - 2);
        return v;
    }
    return "";
}

static std::string clean(std::string s) {   // one line, not too long
    for (char& c : s)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    if (s.size() > 80) {   // (not inside a character)
        size_t n = 80;
        while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
        s.resize(n);
    }
    return s;
}

const Me& me() {
    static const Me m = [] {
        Me m;
        if (const char* e = getenv("VELOCITY_NEARBY_ID"); e && *e) m.id = e;
        else {
            std::string f = configDir() + "/nearby-id";
            std::ifstream in(f);
            std::getline(in, m.id);
            if (m.id.size() < 8) {
                std::random_device rd;
                char buf[17];
                snprintf(buf, sizeof buf, "%08x%08x", rd(), rd());
                m.id = buf;
                std::error_code ec;
                fs::create_directories(configDir(), ec);
                std::ofstream(f) << m.id << "\n";
            }
        }
        if (const char* e = getenv("VELOCITY_NEARBY_NAME"); e && *e) m.name = e;
        else if (passwd* pw = getpwuid(getuid())) {
            std::string gecos = pw->pw_gecos ? pw->pw_gecos : "";
            gecos = gecos.substr(0, gecos.find(','));
            m.name = gecos.empty() ? pw->pw_name : gecos;
        }
        m.device = machineInfo("PRETTY_HOSTNAME");
        if (const char* e = getenv("VELOCITY_NEARBY_DEVICE"); e && *e) m.device = e;
        if (m.device.empty()) {
            char h[256] = {};
            gethostname(h, sizeof h - 1);
            m.device = h;
        }
        std::string chassis = machineInfo("CHASSIS");
        // the firmware's: 8, 9, 10, 14 portable / laptop / notebook / sub notebook, 31 convertible, 32 detachable
        if (chassis.empty()) {
            std::ifstream in("/sys/class/dmi/id/chassis_type");
            int t = 0;
            in >> t;
            chassis = (t == 8 || t == 9 || t == 10 || t == 14 || t == 31 || t == 32) ? "laptop" : "desktop";
        }
        m.kind = chassis == "laptop" || chassis == "convertible" || chassis == "tablet" ? "laptop" : "desktop";
        m.name = clean(m.name);
        m.device = clean(m.device);
        return m;
    }();
    return m;
}

bool visible() {
    Settings s;
    s.load();
    return !s.flag("nearby.off");
}

void setVisible(bool on) {
    Settings s;
    s.load();
    s.setFlag("nearby.off", !on);
    s.save();
}

// ================================================================ the beacon
Beacon::~Beacon() {
    if (fd_ >= 0) close(fd_);
}

// every IPv4 interface that is up and does multicast (not the loopback; tests: VELOCITY_NEARBY_LOOPBACK=1,
// the loopback alone, so several "computers" on one machine find each other whatever the firewall says)
static std::vector<in_addr> interfaces() {
    std::vector<in_addr> out;
    if (getenv("VELOCITY_NEARBY_LOOPBACK")) {
        in_addr lo;
        lo.s_addr = htonl(INADDR_LOOPBACK);
        return {lo};
    }
    ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) != 0) return out;
    for (ifaddrs* i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_MULTICAST) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        out.push_back(((sockaddr_in*)i->ifa_addr)->sin_addr);
    }
    freeifaddrs(ifs);
    return out;
}

bool Beacon::open() {
    fd_ = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd_ < 0) return false;
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(kPort);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd_, (sockaddr*)&a, sizeof a) != 0) {
        close(fd_);
        fd_ = -1;
        return false;
    }
    unsigned char ttl = 1, loop = 1;   // this network only; our own computer hears it too
    setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
    ip_mreq mr{};
    inet_pton(AF_INET, kGroup, &mr.imr_multiaddr);
    auto ifs = interfaces();
    for (auto& i : ifs) {
        mr.imr_interface = i;
        setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr);
    }
    if (ifs.empty()) {   // no network: the default (packets then go nowhere, but nothing breaks)
        mr.imr_interface.s_addr = htonl(INADDR_ANY);
        setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr);
    }
    return true;
}

void Beacon::send(const Msg& m) {
    if (fd_ < 0) return;
    Msg full{"VNEARBY1"};
    full.insert(full.end(), m.begin(), m.end());
    std::string s = ipcEncode(full);
    s.pop_back();   // (no newline in a packet)
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(kPort);
    inet_pton(AF_INET, kGroup, &to.sin_addr);
    auto ifs = interfaces();
    if (ifs.empty()) {
        sendto(fd_, s.data(), s.size(), 0, (sockaddr*)&to, sizeof to);
        return;
    }
    for (auto& i : ifs) {   // out of each network this computer is on
        setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_IF, &i, sizeof i);
        sendto(fd_, s.data(), s.size(), 0, (sockaddr*)&to, sizeof to);
    }
}

void Beacon::here(int tcpPort) {
    const Me& m = me();
    send({"here", m.id, m.name, m.device, m.kind, std::to_string(tcpPort)});
}
void Beacon::who() { send({"who", me().id}); }
void Beacon::bye() { send({"bye", me().id}); }

std::vector<Beacon::Heard> Beacon::read() {
    std::vector<Heard> out;
    if (fd_ < 0) return out;
    char buf[2048];
    for (;;) {
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(fd_, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
        if (n <= 0) break;
        Msg m = ipcDecode(std::string(buf, (size_t)n));
        if (m.size() < 3 || m[0] != "VNEARBY1") continue;
        Heard h;
        h.peer.id = m[2];
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        h.peer.addr = ip;
        h.peer.seen = monoNow();
        if (m[1] == "here" && m.size() >= 7) {
            if (h.peer.id == me().id) continue;
            h.kind = Heard::Here;
            h.peer.name = m[3];
            h.peer.device = m[4];
            h.peer.kind = m[5];
            h.peer.port = atoi(m[6].c_str());
            if (h.peer.port <= 0 || h.peer.port > 65535) continue;
        } else if (m[1] == "who") {
            h.kind = Heard::Who;
        } else if (m[1] == "bye") {
            if (h.peer.id == me().id) continue;
            h.kind = Heard::Bye;
        } else {
            continue;
        }
        out.push_back(h);
    }
    return out;
}

// ================================================================ items
std::vector<Item> collect(const std::vector<std::string>& paths) {
    std::vector<Item> out;
    for (const std::string& p : paths) {
        std::error_code ec;
        fs::path base = fs::path(p).lexically_normal();
        if (base.has_filename() == false) base = base.parent_path();
        auto st = fs::symlink_status(base, ec);
        if (ec || fs::is_symlink(st)) {   // a link: what it points at, under the link's name
            st = fs::status(base, ec);
            if (ec) continue;
        }
        std::string top = base.filename().string();
        if (top.empty() || top == "." || top == "..") continue;
        if (fs::is_regular_file(st)) {
            out.push_back({top, base.string(), (uint64_t)fs::file_size(base, ec), false});
        } else if (fs::is_directory(st)) {
            out.push_back({top, base.string(), 0, true});
            fs::recursive_directory_iterator it(base, fs::directory_options::skip_permission_denied, ec), end;
            for (; !ec && it != end; it.increment(ec)) {
                auto s = it->symlink_status(ec);
                if (ec || fs::is_symlink(s)) continue;
                std::string rel = top + "/" + fs::relative(it->path(), base, ec).generic_string();
                if (fs::is_directory(s)) out.push_back({rel, it->path().string(), 0, true});
                else if (fs::is_regular_file(s))
                    out.push_back({rel, it->path().string(), (uint64_t)it->file_size(ec), false});
            }
        }
    }
    return out;
}

uint64_t totalSize(const std::vector<Item>& items) {
    uint64_t t = 0;
    for (auto& i : items) t += i.size;
    return t;
}

std::string describe(const std::vector<Item>& items) {
    std::vector<const Item*> tops;
    for (auto& i : items)
        if (i.rel.find('/') == std::string::npos) tops.push_back(&i);
    if (tops.size() == 1) return tops[0]->rel;
    return trn("%1 item", "%1 items", (long long)tops.size());
}

void Transfer::poke() {
    if (wake >= 0) (void)!write(wake, "x", 1);
}

// ================================================================ sockets
static bool writeAll(int fd, const void* p, size_t n) {
    const char* c = (const char*)p;
    while (n) {
        ssize_t w = ::send(fd, c, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        c += w;
        n -= (size_t)w;
    }
    return true;
}
bool writeFile(int fd, const char* c, size_t n) {
    while (n) {
        ssize_t w = ::write(fd, c, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        c += w;
        n -= (size_t)w;
    }
    return true;
}
static bool writeMsg(int fd, const Msg& m) {
    std::string s = ipcEncode(m);
    return writeAll(fd, s.data(), s.size());
}

// lines, read a byte at a time up to the newline (only the few header lines go this way); timeoutMs < 0: wait
static bool readLine(int fd, std::string& line, int timeoutMs, const std::atomic<bool>* cancel = nullptr) {
    line.clear();
    for (;;) {
        pollfd pf{fd, POLLIN, 0};
        int waited = 0;
        for (;;) {
            int r = poll(&pf, 1, 250);
            if (r > 0) break;
            if (r < 0 && errno != EINTR) return false;
            if (cancel && cancel->load()) return false;
            waited += 250;
            if (timeoutMs >= 0 && waited >= timeoutMs) return false;
        }
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        if (c == '\n') return true;
        line += c;
        if (line.size() > 65536) return false;
    }
}

int connectTo(const Peer& p, const std::atomic<bool>& cancel) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(p.port);
    if (inet_pton(AF_INET, p.addr.c_str(), &a.sin_addr) != 1) { close(fd); return -1; }
    if (connect(fd, (sockaddr*)&a, sizeof a) != 0 && errno != EINPROGRESS) { close(fd); return -1; }
    pollfd pf{fd, POLLOUT, 0};
    for (int waited = 0; waited < 8000; waited += 250) {
        int r = poll(&pf, 1, 250);
        if (cancel) { close(fd); return -1; }
        if (r > 0) {
            int err = 0;
            socklen_t l = sizeof err;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l);
            if (err) { close(fd); return -1; }
            int flags = fcntl(fd, F_GETFL);
            fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
            return fd;
        }
    }
    close(fd);
    return -1;
}

// ================================================================ sending
std::shared_ptr<Transfer> send(const Peer& peer, std::vector<Item> items, int wake) {
    auto t = std::make_shared<Transfer>();
    t->items = std::move(items);
    t->total = totalSize(t->items);
    t->wake = wake;
    std::thread([t, peer] {
        auto fail = [&](const std::string& why) {
            std::lock_guard<std::mutex> g(t->m);
            t->error = why;
            t->state = t->cancel ? State::Cancelled : State::Failed;
            t->poke();
        };
        int fd = connectTo(peer, t->cancel);
        if (fd < 0) return fail(tr("The other computer can't be reached."));
        const Me& m = me();
        bool ok = writeMsg(fd, {"OFFER", "1", m.id, m.name, m.device, std::to_string(t->items.size()),
                                std::to_string(t->total)});
        for (auto& i : t->items) ok = ok && writeMsg(fd, {"ITEM", i.rel, std::to_string(i.size), i.dir ? "d" : "f"});
        ok = ok && writeMsg(fd, {"END"});
        if (!ok) { close(fd); return fail(tr("The other computer can't be reached.")); }
        t->state = State::Waiting;
        t->poke();
        std::string line;
        if (!readLine(fd, line, -1, &t->cancel)) {   // (the other side asks its person: no time limit but theirs)
            close(fd);
            return fail(tr("The other computer stopped answering."));
        }
        Msg ans = ipcDecode(line);
        if (ans.empty() || ans[0] != "ACCEPT") {
            close(fd);
            t->state = State::Declined;
            t->poke();
            return;
        }
        t->state = State::Moving;
        t->poke();
        std::vector<char> buf(256 * 1024);
        double lastPoke = 0;
        for (auto& i : t->items) {
            if (i.dir) continue;
            int in = ::open(i.path.c_str(), O_RDONLY | O_CLOEXEC);
            uint64_t left = i.size;
            while (left) {
                if (t->cancel) { if (in >= 0) close(in); close(fd); return fail(""); }
                size_t want = (size_t)std::min<uint64_t>(left, buf.size());
                ssize_t n = in >= 0 ? ::read(in, buf.data(), want) : 0;
                if (n <= 0) {   // gone or shorter than it was: zeros, so the other side's count still holds
                    memset(buf.data(), 0, want);
                    n = (ssize_t)want;
                }
                if (!writeAll(fd, buf.data(), (size_t)n)) {
                    if (in >= 0) close(in);
                    close(fd);
                    return fail(tr("The other computer stopped the transfer."));
                }
                left -= (uint64_t)n;
                t->done += (uint64_t)n;
                if (monoNow() - lastPoke > 0.1) { lastPoke = monoNow(); t->poke(); }
            }
            if (in >= 0) close(in);
        }
        if (!readLine(fd, line, 60000, &t->cancel) || ipcDecode(line).empty() || ipcDecode(line)[0] != "DONE") {
            close(fd);
            Msg f = ipcDecode(line);
            return fail(f.size() >= 2 && f[0] == "FAIL" ? f[1] : tr("The other computer couldn't save the files."));
        }
        close(fd);
        t->state = State::Done;
        t->poke();
    }).detach();
    return t;
}

// ================================================================ receiving
bool readOffer(int fd, Offer& o) {
    std::string line;
    if (!readLine(fd, line, 5000)) return false;
    Msg m = ipcDecode(line);
    if (m.size() < 7 || m[0] != "OFFER" || m[1] != "1") return false;
    o.fromId = m[2];
    o.fromName = clean(m[3]);
    o.fromDevice = clean(m[4]);
    long long count = atoll(m[5].c_str());
    if (count <= 0 || count > 200000) return false;
    for (long long k = 0; k < count; k++) {
        if (!readLine(fd, line, 5000)) return false;
        Msg it = ipcDecode(line);
        if (it.size() < 4 || it[0] != "ITEM") return false;
        Item i;
        i.rel = it[1];
        i.size = strtoull(it[2].c_str(), nullptr, 10);
        i.dir = it[3] == "d";
        if (!safeRel(i.rel)) return false;
        o.total += i.size;
        o.items.push_back(i);
    }
    if (!readLine(fd, line, 5000) || ipcDecode(line).empty() || ipcDecode(line)[0] != "END") return false;
    return true;
}

bool safeRel(const std::string& rel) {
    if (rel.empty() || rel[0] == '/' || rel.find('\0') != std::string::npos) return false;
    size_t pos = 0;
    while (pos <= rel.size()) {
        size_t e = rel.find('/', pos);
        if (e == std::string::npos) e = rel.size();
        std::string part = rel.substr(pos, e - pos);
        if (part.empty() || part == "." || part == "..") return false;
        pos = e + 1;
    }
    return true;
}

std::string cleanName(std::string s) { return clean(std::move(s)); }

void decline(int fd) {
    writeMsg(fd, {"DECLINE"});
    close(fd);
}

std::string downloadsDir() {
    const char* d = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    std::string dir = d && *d ? d : sysinfo::homeDir() + "/Downloads";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

// "name.ext" -> "name 2.ext" ... while it is there
std::string freeName(const std::string& dir, const std::string& name) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(dir + "/" + name, ec))) return name;
    std::string stem = name, ext;
    size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) { stem = name.substr(0, dot); ext = name.substr(dot); }
    for (int k = 2;; k++) {
        std::string n = stem + " " + std::to_string(k) + ext;
        if (!fs::exists(fs::symlink_status(dir + "/" + n, ec))) return n;
    }
}

std::shared_ptr<Transfer> accept(int fd, const Offer& o, const std::string& dir, int wake) {
    auto t = std::make_shared<Transfer>();
    t->items = o.items;
    t->total = o.total;
    t->wake = wake;
    t->state = State::Moving;
    std::thread([t, fd, dir] {
        std::map<std::string, std::string> tops;   // its top-level name -> the one here
        auto local = [&](const std::string& rel) {
            size_t s = rel.find('/');
            std::string top = rel.substr(0, s);
            auto it = tops.find(top);
            if (it == tops.end()) {
                it = tops.emplace(top, freeName(dir, top)).first;
                std::lock_guard<std::mutex> g(t->m);
                t->saved.push_back(dir + "/" + it->second);
            }
            return dir + "/" + it->second + (s == std::string::npos ? "" : rel.substr(s));
        };
        auto undo = [&] {   // nothing half-made stays
            std::error_code ec;
            std::lock_guard<std::mutex> g(t->m);
            for (auto& p : t->saved) fs::remove_all(p, ec);
            t->saved.clear();
        };
        auto fail = [&](const std::string& why, bool tell) {
            if (tell) writeMsg(fd, {"FAIL", why});
            close(fd);
            undo();
            std::lock_guard<std::mutex> g(t->m);
            t->error = why;
            t->state = t->cancel ? State::Cancelled : State::Failed;
            t->poke();
        };
        if (!writeMsg(fd, {"ACCEPT"})) return fail(tr("The other computer stopped the transfer."), false);
        std::vector<char> buf(256 * 1024);
        double lastPoke = 0;
        for (auto& i : t->items) {
            std::string path = local(i.rel);
            std::error_code ec;
            if (i.dir) {
                fs::create_directories(path, ec);
                if (ec) return fail(tr("The files couldn't be saved in Downloads."), true);
                continue;
            }
            fs::create_directories(fs::path(path).parent_path(), ec);
            int out = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (out < 0) return fail(tr("The files couldn't be saved in Downloads."), true);
            uint64_t left = i.size;
            while (left) {
                if (t->cancel) { close(out); return fail(tr("Cancelled"), false); }
                pollfd pf{fd, POLLIN, 0};
                int r = poll(&pf, 1, 250);
                if (r == 0) continue;
                if (r < 0 && errno == EINTR) continue;
                ssize_t n = recv(fd, buf.data(), (size_t)std::min<uint64_t>(left, buf.size()), 0);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { close(out); return fail(tr("The other computer stopped the transfer."), false); }
                if (!writeFile(out, buf.data(), (size_t)n)) {   // (a full disk)
                    close(out);
                    return fail(tr("The files couldn't be saved in Downloads."), true);
                }
                left -= (uint64_t)n;
                t->done += (uint64_t)n;
                if (monoNow() - lastPoke > 0.1) { lastPoke = monoNow(); t->poke(); }
            }
            if (close(out) != 0) return fail(tr("The files couldn't be saved in Downloads."), true);
        }
        writeMsg(fd, {"DONE"});
        close(fd);
        t->state = State::Done;
        t->poke();
    }).detach();
    return t;
}

namespace {
class OwnIncoming : public Incoming {
public:
    explicit OwnIncoming(int fd) : fd_(fd) {}
    ~OwnIncoming() override { if (fd_ >= 0) close(fd_); }
    int fd() const override { return fd_; }
    bool gone() override {
        if (fd_ < 0) return gone_;
        char c;
        ssize_t n = recv(fd_, &c, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) gone_ = true;
        return gone_;
    }
    void decline() override {
        if (fd_ >= 0) nearby::decline(fd_);
        fd_ = -1;
    }
    std::shared_ptr<Transfer> accept(const std::string& dir, int wake) override {
        if (fd_ < 0) return nullptr;
        auto t = nearby::accept(fd_, offer, dir, wake);
        fd_ = -1;   // (the transfer's now)
        return t;
    }
private:
    int fd_;
    bool gone_ = false;
};
} // namespace

std::unique_ptr<Incoming> incoming(int fd) {
    auto in = std::make_unique<OwnIncoming>(fd);
    if (!readOffer(fd, in->offer)) return nullptr;
    return in;
}

// ================================================================ the service
int serve(const std::string& self) {
    // one per display (tests run their own on another one)
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    std::string lockPath = std::string(rt ? rt : "/tmp") + "/velocity-nearby-" + (wd ? wd : "wayland-0") + ".lock";
    int lock = ::open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "[nearby] already running\n");
        return 0;
    }
    signal(SIGCHLD, SIG_IGN);   // the windows it starts: no zombies
    signal(SIGPIPE, SIG_IGN);

    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(kTcpPort);   // the one the firewall is told about; if it is taken, any (announced)
    if (srv >= 0) {
        int one = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(srv, (sockaddr*)&a, sizeof a) != 0) a.sin_port = 0;
        else a.sin_port = htons(kTcpPort);
    }
    socklen_t al = sizeof a;
    if (srv < 0 || (a.sin_port == 0 && bind(srv, (sockaddr*)&a, sizeof a) != 0) || listen(srv, 8) != 0 ||
        getsockname(srv, (sockaddr*)&a, &al) != 0) {
        fprintf(stderr, "[nearby] can't listen: %s\n", strerror(errno));
        return 1;
    }
    int port = ntohs(a.sin_port);
    // the phone protocol's: IPv6 as well (phones may come that way), 47013 unless it is taken
    int psrv = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int pport = 0;
    if (psrv >= 0) {
        int one = 1, zero = 0;
        setsockopt(psrv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(psrv, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
        sockaddr_in6 a6{};
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_any;
        a6.sin6_port = htons(phone::kPort);
        if (bind(psrv, (sockaddr*)&a6, sizeof a6) != 0) {
            a6.sin6_port = 0;
            if (bind(psrv, (sockaddr*)&a6, sizeof a6) != 0) { close(psrv); psrv = -1; }
        }
        socklen_t l6 = sizeof a6;
        if (psrv >= 0 && (listen(psrv, 8) != 0 || getsockname(psrv, (sockaddr*)&a6, &l6) != 0)) {
            close(psrv);
            psrv = -1;
        }
        if (psrv >= 0) pport = ntohs(a6.sin6_port);
    }
    phone::Publisher pub;
    Beacon b;
    if (!b.open()) fprintf(stderr, "[nearby] no multicast (port %d in use?): only reachable, not found\n", kPort);
    fprintf(stderr, "[nearby] %s (%s), port %d, phones %d (%s)\n", me().name.c_str(), me().device.c_str(), port, pport,
            phone::endpointId(me().id).c_str());

    // it lives as long as the session: the display going away (logging out) ends it, and it says bye
    wl_display* dpy = getenv("WAYLAND_DISPLAY") ? wl_display_connect(nullptr) : nullptr;
    bool vis = visible();
    double lastHere = -100, lastCheck = 0;
    for (;;) {
        double t = monoNow();
        if (t - lastCheck >= 2) {   // the setting (System Settings, the Nearby window change it)
            bool v = visible();
            if (vis && !v) b.bye();
            if (!vis && v) lastHere = -100;
            vis = v;
            lastCheck = t;
            if (psrv >= 0) pub.set(vis, pport);
        }
        if (vis && t - lastHere >= 2) {
            b.here(port);
            lastHere = t;
        }
        pollfd pf[4] = {{b.fd(), POLLIN, 0}, {srv, POLLIN, 0}, {dpy ? wl_display_get_fd(dpy) : -1, POLLIN, 0},
                        {psrv, POLLIN, 0}};
        int n = poll(pf, 4, 500);
        if (n <= 0) continue;
        if (dpy && (pf[2].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_dispatch(dpy) < 0) {
            if (vis) b.bye();
            pub.set(false, 0);
            fprintf(stderr, "[nearby] the session ended\n");
            return 0;
        }
        if (pf[0].revents & POLLIN)
            for (auto& h : b.read())
                if (h.kind == Beacon::Heard::Who && vis) {
                    b.here(port);
                    lastHere = monoNow();
                }
        for (int k : {1, 3}) {
            if (!(pf[k].revents & POLLIN)) continue;
            int c = accept4(pf[k].fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (c < 0) continue;
            if (!visible()) { close(c); continue; }
            int flags = fcntl(c, F_GETFL);
            fcntl(c, F_SETFL, flags & ~O_NONBLOCK);
            pid_t pid = fork();
            if (pid == 0) {   // the window that asks: the connection as fd 3
                dup2(c, 3);   // (dup2 clears close-on-exec on 3)
                if (c != 3) close(c);
                if (k == 3) execl(self.c_str(), self.c_str(), "--incoming", "--phone", (char*)nullptr);
                else execl(self.c_str(), self.c_str(), "--incoming", (char*)nullptr);
                _exit(127);
            }
            close(c);
        }
    }
}

} // namespace sphere::nearby
