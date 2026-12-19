// velocity-nearby: Nearby, files sent straight to computers close by (sphere/nearby.h).
//   velocity-nearby [FILE...]   the window: the computers around on a radar; click one (or drop files on it)
//                               to send them. "Choose Files…" when none were given.
//   velocity-nearby --serve     the service the session starts: announces this computer while it is visible
//                               and opens the window below for every offer
//   velocity-nearby --incoming [--phone]   (the service's, the connection as fd 3; --phone: the phone
//                               protocol's, sphere/nearbyphone.h) "<name> would like to share…": Decline /
//                               Accept, then the files come into Downloads
#include "sphere/app.h"
#include "sphere/docicons.h"
#include "sphere/firewall.h"
#include "sphere/motion.h"
#include "sphere/nearby.h"
#include "sphere/nearbyphone.h"
#include "sphere/appindex.h"

#include <gio/gio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

using namespace sphere;
using namespace text;
namespace nb = sphere::nearby;

namespace {

constexpr float kPi = 3.14159265f;

Color mix(Color a, Color b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

// an arc of the circle round f, from a0 to a1 (radians, 0 = right, clockwise)
void arc(gfx::Renderer& R, const Rect& f, float a0, float a1, float w, Color c) {
    float rr = f.w / 2 - w / 2;
    int n = std::max(4, (int)((a1 - a0) * rr / 3));
    for (int i = 0; i < n; i++) {
        float t0 = a0 + (a1 - a0) * i / n, t1 = a0 + (a1 - a0) * (i + 1) / n;
        R.line(f.cx() + std::cos(t0) * rr, f.cy() + std::sin(t0) * rr, f.cx() + std::cos(t1) * rr,
               f.cy() + std::sin(t1) * rr, w, c);
    }
}

std::string bytesText(uint64_t b) {
    if (b < 1000) return trn("%1 byte", "%1 bytes", (long long)b);
    const char* units[] = {"KB", "MB", "GB", "TB"};
    double v = (double)b / 1000;
    int u = 0;
    while (v >= 1000 && u < 3) { v /= 1000; u++; }
    char buf[32];
    snprintf(buf, sizeof buf, v < 10 ? "%.1f %s" : "%.0f %s", v, units[u]);
    return buf;
}

// words to lines of at most maxW; a word wider than a line (Thai has no spaces) goes by characters
std::vector<std::string> wrap(TextSystem& ts, Font f, float size, const std::string& s, float maxW) {
    std::vector<std::string> lines;
    std::string cur;
    auto push = [&](const std::string& piece) {
        std::string trial = cur.empty() ? piece : cur + " " + piece;
        if (ts.measure(f, size, trial) <= maxW) { cur = trial; return; }
        if (!cur.empty()) { lines.push_back(cur); cur.clear(); }
        if (ts.measure(f, size, piece) <= maxW) { cur = piece; return; }
        for (size_t i = 0; i < piece.size();) {   // by characters (UTF-8)
            size_t n = 1;
            unsigned char c = (unsigned char)piece[i];
            if (c >= 0xF0) n = 4; else if (c >= 0xE0) n = 3; else if (c >= 0xC0) n = 2;
            std::string ch = piece.substr(i, n);
            if (!cur.empty() && ts.measure(f, size, cur + ch) > maxW) { lines.push_back(cur); cur.clear(); }
            cur += ch;
            i += n;
        }
    };
    std::istringstream in(s);
    for (std::string w; in >> w;) push(w);
    if (!cur.empty()) lines.push_back(cur);
    return lines;
}

// a person's colour, the same everywhere for the same id
Color personColor(const std::string& id) {
    static const Color pal[] = {Color::rgb(255, 149, 0), Color::rgb(52, 199, 89), Color::rgb(0, 122, 255),
                                Color::rgb(175, 82, 222),
                                Color::rgb(255, 45, 85), Color::rgb(90, 200, 250), Color::rgb(255, 204, 0),
                                    Color::rgb(88, 86, 214)};
    unsigned h = 2166136261u;
    for (char c : id) h = (h ^ (unsigned char)c) * 16777619u;
    return pal[h % 8];
}

std::string initials(const std::string& name) {
    std::string out;
    std::istringstream in(name);
    for (std::string w; in >> w && out.size() < 8;) {
        size_t n = 1;
        unsigned char c = (unsigned char)w[0];
        if (c >= 0xF0) n = 4; else if (c >= 0xE0) n = 3; else if (c >= 0xC0) n = 2;
        std::string ch = w.substr(0, n);
        if (n == 1) ch[0] = (char)toupper((unsigned char)ch[0]);
        out += ch;
        if (out.size() >= 2 && n == 1) break;
        if (n > 1) break;   // (one Thai letter is enough)
    }
    return out.empty() ? "?" : out;
}

// a circle with the person's initials (their colour, a soft light from the top)
void avatar(gfx::Renderer& R, TextSystem& ts, const Rect& f, const std::string& id, const std::string& name) {
    Color c = personColor(id);
    R.shadow(f, f.w / 2, 10, Color::black(0.18f));
    R.rectGradient(f, f.w / 2, mix(c, Color::white(), 0.18f), mix(c, Color::black(), 0.12f));
    std::string ini = initials(name);
    float sz = f.w * 0.36f;
    float tw = ts.measure(Semibold, sz, ini);
    ts.draw(R, Semibold, sz, f.cx() - tw / 2, f.cy() - sz * 0.62f, ini, Color::white());
}

std::vector<std::string> urisToPaths(const std::string& data) {
    std::vector<std::string> out;
    std::istringstream in(data);
    for (std::string l; std::getline(in, l);) {
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (l.rfind("file://", 0) != 0) continue;
        if (gchar* p = g_filename_from_uri(l.c_str(), nullptr, nullptr)) {
            out.push_back(p);
            g_free(p);
        }
    }
    return out;
}

// the icon file (data/appicons) for what is sent: a folder, else its kind
std::string iconFor(const nb::Item& i) {
    if (i.dir) return "folder default";
    gboolean uncertain = false;
    gchar* ct = g_content_type_guess(i.rel.c_str(), nullptr, 0, &uncertain);
    std::string t = ct ? ct : "";
    g_free(ct);
    return fileIcon(t);
}

// ================================================================ the window
class Nearby : public App {
public:
    explicit Nearby(bool incoming) : App(*findApp("nearby"), incoming ? 400 : 560, incoming ? 164 : 580),
        incoming_(incoming) {
        setMinSize(incoming ? 400 : 440, incoming ? 164 : 480);
    }
    // the offer read before the window opened (--incoming)
    void takeOffer(std::unique_ptr<nb::Incoming> in) { offer_ = in->offer; in_ = std::move(in); }

protected:
    bool toolbarWindow() const override { return false; }
    float titleBarH() const override { return incoming_ ? 0 : 52; }
    void trafficLights(ui::Node& root, bool focused) override {
        if (!incoming_) App::trafficLights(root, focused);   // the question has its buttons and nothing else
    }

    void started(const std::vector<std::string>& args) override;
    void languageChanged() override { setTitle(tr("Nearby")); }
    void tick() override;
    void build(ui::Node& root, bool focused) override {
        if (incoming_) buildIncoming(root, focused);
        else buildSend(root, focused);
    }
    void click(const std::string& hit, bool dbl) override;
    bool key(const platform::InputEvent& e) override;
    platform::DropAnswer dragOver(const platform::DragOffer& o) override {
        if (incoming_) return {};
        for (auto& m : o.mimes)
            if (m == "text/uri-list") {
                std::string h = hitAt(o.x, o.y);
                dropOn_ = h.rfind("peer:", 0) == 0 ? h.substr(5) : "";
                redraw();
                return {platform::DndCopy, platform::DndCopy, "text/uri-list"};
            }
        return {};
    }
    void dragLeave() override { dropOn_.clear(); redraw(); }
    void drop(float x, float y, uint32_t, const std::string&, const std::string& data) override {
        auto paths = urisToPaths(data);
        std::string h = hitAt(x, y);
        dropOn_.clear();
        if (paths.empty()) return;
        auto items = nb::collect(paths);
        if (items.empty()) return;
        if (h.rfind("peer:", 0) == 0) sendTo(h.substr(5), items);   // on someone: to them, now
        else { items_ = items; redraw(); }                          // anywhere else: what the next click sends
    }
    void closing(Closing) override {
        for (auto& [id, t] : sends_) t->cancel = true;
        if (incoming_ && in_ && !recv_ && !answered_) in_->decline();
        if (recv_) recv_->cancel = true;
    }

private:
    bool incoming_;
    int wake_[2] = {-1, -1};

    // ---- sending
    nb::Beacon beacon_;
    struct Shown { nb::Peer p; bool alive = true; };
    std::map<std::string, Shown> peers_;   // by id, in the order they were first heard (order_)
    std::vector<std::string> order_;
    std::map<std::string, std::shared_ptr<nb::Transfer>> sends_;
    std::vector<nb::Item> items_;
    std::string pendingPeer_;   // Choose Files… for this one, then send
    std::string dropOn_;        // a drag is over this one
    float lastWho_ = -10, t0_ = 0;
    bool choosing_ = false, visible_ = true;
    std::mutex chosenM_;
    std::vector<std::string> chosen_;
    bool chosenReady_ = false;
    bool canChoose_ = false;
    std::unique_ptr<nb::phone::Finder> finder_;   // phones and other computers (the phone protocol)
    void phoneEvents();
    bool hidden(const Shown& s) const;   // a Nearby computer's phone-protocol self: shown once
    // the firewall keeps Nearby's ports closed: others can't find this computer or send to it
    bool fwClosed_ = false, fwBusy_ = false;
    float fwAt_ = -100;
    void checkFirewall();
    void openFirewall();

    void sendTo(const std::string& id, const std::vector<nb::Item>& items);
    void chooseFiles();
    void buildSend(ui::Node& root, bool focused);
    void buildPeer(ui::Node& root, const Shown& s, const Rect& f, float alpha);
    std::string statusOf(const std::string& id, Color& c) const;

    // ---- taking in
    std::unique_ptr<nb::Incoming> in_;
    bool answered_ = false;
    nb::Offer offer_;
    std::shared_ptr<nb::Transfer> recv_;
    float askedAt_ = 0;
    bool senderGone_ = false, told_ = false;
    void acceptOffer();
    bool single() const {   // one file or folder (not several)
        return std::count_if(offer_.items.begin(), offer_.items.end(),
                             [](const nb::Item& i) { return i.rel.find('/') == std::string::npos; }) == 1;
    }
    void buildIncoming(ui::Node& root, bool focused);
    void button(ui::Node& row, const std::string& label, const std::string& hit, bool primary, float w);
};

void Nearby::started(const std::vector<std::string>& args) {
    setTitle(tr("Nearby"));
    t0_ = now();
    if (pipe2(wake_, O_CLOEXEC | O_NONBLOCK) == 0)
        watchFd(wake_[0], [this] {
            char b[64];
            while (::read(wake_[0], b, sizeof b) > 0) {}
            if (finder_) phoneEvents();
            if (in_ && !answered_ && !senderGone_ && in_->gone()) senderGone_ = true;
            redraw();
        });
    if (incoming_) {
        askedAt_ = now();
        in_->setWake(wake_[1]);
        // the sender may give up while this is asked: its end closes
        if (in_->fd() >= 0)
            watchFd(in_->fd(), [this] {
                if (in_->gone()) {
                    unwatchFd(in_->fd());
                    senderGone_ = true;
                    redraw();
                }
            });
        return;
    }
    gchar* z = g_find_program_in_path("zenity");
    canChoose_ = z != nullptr;
    g_free(z);
    visible_ = nb::visible();
    if (!args.empty()) items_ = nb::collect(args);
    if (beacon_.open())
        watchFd(beacon_.fd(), [this] {
            for (auto& h : beacon_.read()) {
                if (h.kind == nb::Beacon::Heard::Here) {
                    auto it = peers_.find(h.peer.id);
                    if (it == peers_.end()) {
                        order_.push_back(h.peer.id);
                        peers_[h.peer.id] = {h.peer, true};
                    } else {
                        it->second.p = h.peer;
                        it->second.alive = true;
                    }
                    redraw();
                } else if (h.kind == nb::Beacon::Heard::Bye) {
                    if (auto it = peers_.find(h.peer.id); it != peers_.end()) it->second.alive = false;
                    redraw();
                }
            }
        });
    beacon_.who();
    lastWho_ = now();
    finder_ = std::make_unique<nb::phone::Finder>(wake_[1]);
}

void Nearby::phoneEvents() {
    for (auto& e : finder_->take()) {
        auto it = peers_.find(e.peer.id);
        if (e.gone) {
            if (it != peers_.end()) it->second.alive = false;
            continue;
        }
        if (it == peers_.end()) {
            order_.push_back(e.peer.id);
            peers_[e.peer.id] = {e.peer, true};
        } else {
            it->second.p = e.peer;
            it->second.alive = true;
        }
    }
}

bool Nearby::hidden(const Shown& s) const {
    if (!s.p.phone) return false;
    for (auto& [id, o] : peers_)
        if (!o.p.phone && o.alive && nb::phone::endpointId(id) == s.p.endpoint) return true;
    return false;
}

void Nearby::tick() {
    if (incoming_) {
        // nobody answered for two minutes: no
        if (!recv_ && !answered_ && !senderGone_ && now() - askedAt_ > 120) {
            in_->decline();
            answered_ = true;
            quit();
        }
        // tests: VELOCITY_NEARBY_AUTOACCEPT=1 says yes after 2 s (the question can be pictured first), =decline no
        static const std::string autoAnswer = getenv("VELOCITY_NEARBY_AUTOACCEPT")
            ? getenv("VELOCITY_NEARBY_AUTOACCEPT") : "";
        if (!autoAnswer.empty() && !recv_ && !answered_ && !senderGone_ && now() - askedAt_ > 2) {
            if (autoAnswer == "decline") { click("decline", false); return; }
            acceptOffer();
        }
        if (recv_ && recv_->state == nb::State::Done && !told_ && !offer_.link.empty()) {   // a link: opened
            told_ = true;
            std::string link;
            { std::lock_guard<std::mutex> g(recv_->m); link = recv_->link; }
            if (link.rfind("http://", 0) == 0 || link.rfind("https://", 0) == 0) {
                withToken([this, link](std::string token) { apps::openUri(link, token); quit(); });
            } else {
                copyText(link);   // (anything else: to paste)
            }
        }
        if (recv_ && recv_->state == nb::State::Done && !told_) {
            told_ = true;
            notify(trf("From %1", offer_.fromName), single() ? trf("“%1” is in Downloads.", nb::describe(offer_.items))
                                                               : trf("%1 are in Downloads.",
                                                                     nb::describe(offer_.items)));
        }
        return;
    }
    if (now() - fwAt_ >= 10) checkFirewall();
    if (now() - lastWho_ >= 2) {
        beacon_.who();
        lastWho_ = now();
        visible_ = nb::visible();
    }
    double t = nb::monoNow();
    for (auto& [id, s] : peers_)   // (the phone protocol's go when mDNS says so)
        if (!s.p.phone && s.alive && t - s.p.seen > nb::kPeerLife && !sends_.count(id)) { s.alive = false; redraw(); }
    {
        std::lock_guard<std::mutex> g(chosenM_);
        if (chosenReady_) {
            chosenReady_ = false;
            choosing_ = false;
            if (!chosen_.empty()) {
                items_ = nb::collect(chosen_);
                if (!pendingPeer_.empty() && !items_.empty()) sendTo(pendingPeer_, items_);
            }
            pendingPeer_.clear();
            redraw();
        }
    }
}

void Nearby::checkFirewall() {
    fwAt_ = now();
    if (fw::fake() == false && !fw::policyInstalled()) {   // the rules can't be read without a password: on / off alone
        fw::refreshQuick();
        const fw::State& s = fw::state();
        bool closed = s.installed && s.enabled && s.incoming != "allow";
        if (closed != fwClosed_) { fwClosed_ = closed; redraw(); }
        return;
    }
    fw::refresh([this] {
        const fw::State& s = fw::state();
        bool closed = s.installed && s.enabled &&
                      (!fw::allows(nb::kPort, "udp") || !fw::allows(nb::kTcpPort, "tcp") ||
                       !fw::allows(nb::phone::kPort, "tcp"));
        if (closed != fwClosed_) { fwClosed_ = closed; redraw(); }
    });
}

// the three ports, through the firewall helper (an administrator's password); mDNS (5353) ufw lets in already
void Nearby::openFirewall() {
    if (fwBusy_) return;
    fwBusy_ = true;
    fw::add("allow", std::to_string(nb::kPort) + "/udp", "Nearby", [this](bool ok, const std::string&) {
        if (!ok) { fwBusy_ = false; redraw(); return; }
        fw::add("allow", std::to_string(nb::kTcpPort) + "/tcp", "Nearby", [this](bool, const std::string&) {
            fw::add("allow", std::to_string(nb::phone::kPort) + "/tcp", "Nearby", [this](bool, const std::string&) {
                fwBusy_ = false;
                fwAt_ = -100;   // look again
                redraw();
            });
        });
    });
    redraw();
}

void Nearby::sendTo(const std::string& id, const std::vector<nb::Item>& items) {
    auto it = peers_.find(id);
    if (it == peers_.end()) return;
    if (auto old = sends_.find(id); old != sends_.end()) old->second->cancel = true;
    sends_[id] = it->second.p.phone ? nb::phone::send(it->second.p, items, wake_[1])
        : nb::send(it->second.p, items, wake_[1]);
    redraw();
}

void Nearby::chooseFiles() {
    if (choosing_ || !canChoose_) return;
    choosing_ = true;
    std::string title = tr("Choose Files to Send");
    std::thread([this, title] {
        std::string cmd = "zenity --file-selection --multiple --separator='\n' --title='";
        for (char c : title) cmd += c == '\'' ? std::string("'\\''") : std::string(1, c);
        cmd += "' 2>/dev/null";
        std::vector<std::string> got;
        if (FILE* p = popen(cmd.c_str(), "r")) {
            char buf[4096];
            std::string all;
            while (size_t n = fread(buf, 1, sizeof buf, p)) all.append(buf, n);
            pclose(p);
            std::istringstream in(all);
            for (std::string l; std::getline(in, l);)
                if (!l.empty()) got.push_back(l);
        }
        std::lock_guard<std::mutex> g(chosenM_);
        chosen_ = got;
        chosenReady_ = true;
        if (wake_[1] >= 0) (void)!write(wake_[1], "x", 1);
    }).detach();
}

std::string Nearby::statusOf(const std::string& id, Color& c) const {
    c = fg(0.5f);
    auto it = sends_.find(id);
    if (it == sends_.end()) return "";
    const nb::Transfer& t = *it->second;
    switch (t.state.load()) {
    case nb::State::Connecting:
    case nb::State::Waiting: {
        std::lock_guard<std::mutex> g(const_cast<nb::Transfer&>(t).m);
        return t.code.empty() ? tr("Waiting…") : trf("Waiting… Code %1", t.code);
    }
    case nb::State::Moving: return trf("Sending… %1%", (int)std::lround(t.fraction() * 100));
    case nb::State::Done: c = Color::rgb(52, 199, 89); return tr("Sent");
    case nb::State::Declined: c = Color::rgb(255, 149, 0); return tr("Declined");
    case nb::State::Failed: c = Color::rgb(255, 69, 58); return tr("Couldn't send");
    case nb::State::Cancelled: return "";
    }
    return "";
}

void Nearby::buildPeer(ui::Node& root, const Shown& s, const Rect& f, float alpha) {
    auto& L = layout();
    auto& R = r();
    const std::string id = s.p.id;
    const float av = 68;
    ui::Node& n = L.box().absolute(f.x, f.y).size(f.w, f.h).hit("peer:" + id).key("peer:" + id).fade(alpha);
    bool hot = hover() == "peer:" + id || dropOn_ == id;
    Color sc;
    std::string status = statusOf(id, sc);
    std::shared_ptr<nb::Transfer> t;
    if (auto it = sends_.find(id); it != sends_.end()) t = it->second;
    nb::Peer p = s.p;
    n.onPaint([this, &R, p, hot, status, sc, t, av](const Rect& f) {
        Rect a{f.cx() - av / 2, f.y + 4, av, av};
        if (hot) R.rect(a.inset(-6), (av + 12) / 2, kAccent.alpha(0.22f));
        avatar(R, ts(), a, p.id, p.name);
        // the computer it is on, small, at its foot
        Rect badge{a.x + a.w - 24, a.y + a.h - 24, 26, 26};
        R.rect(badge, 13, isDark() ? Color::rgb(44, 44, 46) : Color::white());
        symbol(badge.inset(5), p.kind == "phone" || p.kind == "tablet" ? "smartphone" : p.kind == "laptop" ? "display"
               : "desktopcomputer",
               fg(0.75f), 0);
        if (t && (t->state == nb::State::Moving || t->state == nb::State::Waiting ||
                  t->state == nb::State::Connecting)) {
            float frac = t->state == nb::State::Moving ? t->fraction() : -1;
            if (frac >= 0) progressRing(R, a.inset(-5), frac, kAccent, fg(0.10f), 3.5f);
            else {   // waiting for their answer: a short arc going round
                float k = motion::reduceMotion() ? 0.f : std::fmod(now() * 0.9f, 1.f) * 2 * kPi;
                arc(R, a.inset(-5), k - kPi / 2, k - kPi / 2 + 1.1f, 3.5f, kAccent);
            }
        }
        float y = a.bottom() + 8;
        std::string name = ts().ellipsize(Medium, 12.5f, p.name, f.w);
        float tw = ts().measure(Medium, 12.5f, name);
        ts().draw(R, Medium, 12.5f, f.cx() - tw / 2, y, name, fg(0.88f));
        std::string sub = status.empty() ? ts().ellipsize(Regular, 11, p.device, f.w) : status;
        Font sf = status.empty() ? Regular : Medium;
        tw = ts().measure(sf, 11, sub);
        ts().draw(R, sf, 11, f.cx() - tw / 2, y + 17, sub, status.empty() ? fg(0.5f) : sc);
    });
    root.add(n);
    if (t && (t->state == nb::State::Waiting || t->state == nb::State::Connecting)) animate();
}

void Nearby::buildSend(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const bool see = seeThrough();
    root.onPaint([&R, see](const Rect& f) {
        Color bg = isDark() ? Color::rgb(30, 30, 32) : Color::rgb(244, 244, 246);
        if (see) { R.erase(f, kWinR); R.rect(f, kWinR, bg.alpha(0.86f)); }
        else R.rect(f, kWinR, bg);
    });
    // the title bar
    ui::Node& bar = L.box().absolute(0, 0).size(W.w, 52).hit("title");
    bar.onPaint([this, focused](const Rect& f) {
        std::string t = tr("Nearby");
        float x = titleX();
        ts().draw(r(), Semibold, 14, f.x + x, f.y + 17, ts().ellipsize(Semibold, 14, t, f.w - x - 16),
                  fg(focused ? 0.88f : 0.45f));
    });
    root.add(bar);

    // what is sent: its icon, its name and size; or a way to choose it
    const float stripY = 58, stripH = 56;
    Rect strip{24, stripY, W.w - 48, stripH};
    ui::Node& sn = L.box().absolute(strip.x, strip.y).size(strip.w, strip.h);
    std::vector<nb::Item> items = items_;
    bool choosing = choosing_, can = canChoose_;
    sn.onPaint([this, &R, items, choosing, can](const Rect& f) {
        R.rect(f, 14, fg(0.06f));
        if (items.empty()) {
            std::string t = choosing ? tr("Choosing files…") : can
                ? tr("Drop files here, or on someone, to send them.") : tr("Drop files on someone to send them.");
            symbol({f.x + 16, f.cy() - 12, 24, 24}, "square.and.arrow.up.fill", fg(0.45f), 0);
            ts().draw(R, Regular, 13, f.x + 52, f.cy() - 9, ts().ellipsize(Regular, 13, t, f.w - (can ? 190 : 70)),
                      fg(0.65f));
            return;
        }
        const nb::Item* first = nullptr;
        for (auto& i : items)
            if (i.rel.find('/') == std::string::npos) { first = &i; break; }
        if (first)
            if (gfx::Texture tx = themeIcon(iconFor(*first))) R.image({f.x + 10, f.cy() - 20, 40, 40}, tx.id, 0);
        std::string what = nb::describe(items);
        ts().draw(R, Medium, 13, f.x + 58, f.y + 11, ts().ellipsize(Medium, 13, what, f.w - 200), fg(0.9f));
        ts().draw(R, Regular, 11.5f, f.x + 58, f.y + 30, bytesText(nb::totalSize(items)), fg(0.5f));
    });
    root.add(sn);
    if (canChoose_) {   // Choose Files… (or Clear, when some are chosen)
        std::string lbl = items_.empty() ? tr("Choose Files…") : tr("Clear");
        float bw = ts().measure(Medium, 12.5f, lbl) + 28;
        ui::Node& b = L.box().absolute(strip.x + strip.w - bw - 12, strip.y + (stripH - 28) / 2).size(bw, 28)
                          .hit(items_.empty() ? "choose" : "clear");
        bool hot = hover() == "choose" || hover() == "clear";
        b.onPaint([this, &R, lbl, hot](const Rect& f) {
            R.rect(f, 8, fg(hot ? 0.16f : 0.10f));
            float tw = ts().measure(Medium, 12.5f, lbl);
            ts().draw(R, Medium, 12.5f, f.cx() - tw / 2, f.cy() - 8, lbl, fg(0.85f));
        });
        root.add(b);
    } else if (!items_.empty()) {
        ui::Node& b = L.box().absolute(strip.x + strip.w - 40, strip.y + (stripH - 28) / 2).size(28, 28).hit("clear");
        b.onPaint([this](const Rect& f) {
            symbol(f.inset(5), "xmark.circle.fill", fg(hover() == "clear" ? 0.6f : 0.35f), 0);
        });
        root.add(b);
    }

    // the radar
    const float bottomH = 74;
    const float top = stripY + stripH + 8, bot = W.h - bottomH;
    const float cx = W.w / 2, cy = (top + bot) / 2;
    const float maxR = std::max(60.f, std::min(W.w / 2 - 20, (bot - top) / 2));
    const float t = now() - t0_;
    const bool still = motion::reduceMotion();
    ui::Node& radar = L.box().absolute(0, top).size(W.w, bot - top);
    bool anyone = false;
    for (auto& [id, s] : peers_) anyone = anyone || (s.alive && !hidden(s));
    radar.onPaint([&R, cx0 = cx, cy0 = cy - top, maxR, t, still](const Rect& f) {
        const float cx = f.x + cx0, cy = f.y + cy0;   // (painted rects are the surface's)
        R.pushClip(f);
        for (int i = 1; i <= 3; i++) {
            float rr = maxR * i / 3.f;
            R.rectBorder({cx - rr, cy - rr, rr * 2, rr * 2}, rr, Color::black(0), 1, fg(0.07f));
        }
        if (!still)
            for (int k = 0; k < 2; k++) {   // waves going out from the middle
                float ph = std::fmod(t / 2.6f + k * 0.5f, 1.f);
                float rr = 30 + ph * (maxR - 30);
                float a = (1 - ph) * 0.35f;
                R.rectBorder({cx - rr, cy - rr, rr * 2, rr * 2}, rr, kAccent.alpha(a * 0.12f), 2, kAccent.alpha(a));
            }
        R.popClip();
        // this computer in the middle
        Rect me{cx - 26, cy - 26, 52, 52};
        R.shadow(me, 26, 12, kAccent.alpha(0.35f));
        R.rectGradient(me, 26, mix(kAccent, Color::white(), 0.2f), kAccent);
    });
    root.add(radar);
    {
        ui::Node& mid = L.box().absolute(cx - 26, cy - 26).size(52, 52);
        mid.onPaint([this](const Rect& f) { symbol(f.inset(13), "dot.radiowaves.left.and.right", Color::white(), 0); });
        root.add(mid);
    }
    if (!still) animate();

    // the people around: on a ring round the middle (a second, wider one past eight)
    std::vector<std::string> keep;
    std::vector<const Shown*> shown;
    for (auto& id : order_) {
        auto it = peers_.find(id);
        if (it == peers_.end()) continue;
        Presence p = presence("peer:" + id, it->second.alive && !hidden(it->second), 0.8f);
        if (!p.visible) { peers_.erase(it); sends_.erase(id); continue; }
        keep.push_back(id);
        shown.push_back(&it->second);
    }
    order_ = keep;
    const float cellW = 120, cellH = 118;
    for (size_t i = 0; i < shown.size(); i++) {
        size_t ringN = shown.size() <= 8 ? shown.size() : (i < 6 ? 6 : shown.size() - 6);
        size_t k = shown.size() <= 8 ? i : (i < 6 ? i : i - 6);
        float rr = shown.size() <= 8 ? maxR * 0.62f : (i < 6 ? maxR * 0.5f : maxR * 0.92f);
        float ang = -kPi / 2 + (ringN ? 2 * kPi * k / ringN : 0) + (i >= 6 && shown.size() > 8 ? kPi / ringN : 0);
        float px = cx + std::cos(ang) * rr, py = cy + std::sin(ang) * rr;
        Presence p = presence("peer:" + shown[i]->p.id, shown[i]->alive, 0.8f);
        buildPeer(root, *shown[i], {px - cellW / 2, py - 42, cellW, cellH}, p.alpha);
    }
    if (!anyone) {
        std::string msg = tr("Looking for computers nearby…");
        std::string sub = tr("They show up here when they are on this network with Nearby on.");
        ui::Node& m = L.box().absolute(24, cy + 44).size(W.w - 48, 44);
        m.onPaint([this, msg, sub](const Rect& f) {
            float tw = ts().measure(Medium, 13, msg);
            ts().draw(r(), Medium, 13, f.cx() - tw / 2, f.y, msg, fg(0.7f));
            std::string s = ts().ellipsize(Regular, 11.5f, sub, f.w);
            tw = ts().measure(Regular, 11.5f, s);
            ts().draw(r(), Regular, 11.5f, f.cx() - tw / 2, f.y + 20, s, fg(0.45f));
        });
        root.add(m);
    }

    // at the foot: who can find this computer
    const float fy = W.h - bottomH + 12;
    {
        std::string lbl = tr("Allow me to be discovered by:");
        std::string a = tr("No One"), b = tr("Everyone");
        float segW = std::max(ts().measure(Medium, 12, a), ts().measure(Medium, 12, b)) + 30;
        float lw = ts().measure(Regular, 12.5f, lbl);
        float total = lw + 12 + segW * 2;
        float x0 = W.w / 2 - total / 2;
        ui::Node& l = L.box().absolute(x0, fy).size(lw, 28);
        l.onPaint([this, lbl](const Rect& f) { ts().draw(r(), Regular, 12.5f, f.x, f.cy() - 9, lbl, fg(0.7f)); });
        root.add(l);
        Rect seg{x0 + lw + 12, fy, segW * 2, 28};
        ui::Node& sg = L.box().absolute(seg.x, seg.y).size(seg.w, seg.h);
        bool vis = visible_;
        sg.onPaint([&R, vis, segW](const Rect& f) {
            R.rect(f, 8, fg(0.08f));
            Rect on{f.x + (vis ? segW : 0) + 2, f.y + 2, segW - 4, f.h - 4};
            R.shadow(on, 6, 4, Color::black(0.12f));
            R.rect(on, 6, isDark() ? Color::rgb(92, 92, 96) : Color::white());
        });
        root.add(sg);
        for (int i = 0; i < 2; i++) {
            std::string txt = i ? b : a;
            ui::Node& o = L.box().absolute(seg.x + i * segW, seg.y).size(segW, seg.h).hit(i ? "vis:on" : "vis:off");
            bool sel = (i == 1) == vis;
            o.onPaint([this, txt, sel](const Rect& f) {
                float tw = ts().measure(Medium, 12, txt);
                ts().draw(r(), Medium, 12, f.cx() - tw / 2, f.cy() - 8, txt, fg(sel ? 0.9f : 0.55f));
            });
            root.add(o);
        }
        if (fwClosed_) {   // instead of the line under it: why nobody may find this computer
            std::string msg = tr("The firewall keeps others from finding this computer.");
            std::string lbl = fwBusy_ ? tr("Allowing…") : tr("Allow Nearby…");
            float bw = ts().measure(Medium, 11.5f, lbl) + 20;
            float mw = std::min(ts().measure(Regular, 11, msg) * 1.08f + 8, W.w - 50 - bw);
            float x = W.w / 2 - (mw + 10 + bw) / 2;
            ui::Node& m = L.box().absolute(x, fy + 34).size(mw, 22);
            m.onPaint([this, msg](const Rect& f) {
                ts().draw(r(), Regular, 11, f.x, f.cy() - 8, ts().ellipsize(Regular, 11, msg, f.w),
                          Color::rgb(255, 159, 10));
            });
            root.add(m);
            ui::Node& b = L.box().absolute(x + mw + 10, fy + 34).size(bw, 22).hit("firewall");
            bool hot = hover() == "firewall";
            b.onPaint([this, &R, lbl, hot](const Rect& f) {
                R.rect(f, 6, fg(hot ? 0.18f : 0.11f));
                float tw = ts().measure(Medium, 11.5f, lbl);
                ts().draw(R, Medium, 11.5f, f.cx() - tw / 2, f.cy() - 8, lbl, fg(0.85f));
            });
            root.add(b);
            return;
        }
        std::string who = visible_ ? trf("Others see this computer as “%1” (%2).", nb::me().name, nb::me().device)
                                   : tr("Others can't see this computer. You can still send to them.");
        ui::Node& w = L.box().absolute(20, fy + 36).size(W.w - 40, 18);
        w.onPaint([this, who](const Rect& f) {
            std::string s = ts().ellipsize(Regular, 11, who, f.w);
            float tw = ts().measure(Regular, 11, s);
            ts().draw(r(), Regular, 11, f.cx() - tw / 2, f.y, s, fg(0.45f));
        });
        root.add(w);
    }
}

void Nearby::button(ui::Node& row, const std::string& label, const std::string& hit, bool primary, float w) {
    auto& L = layout();
    auto& R = r();
    bool hot = hover() == hit;
    ui::Node& b = L.box().size(w, 30).center().hit(hit);
    b.onPaint([&R, primary, hot](const Rect& f) {
        R.rect(f, 9, primary ? (hot ? accentHot() : kAccent) : fg(hot ? 0.2f : 0.12f));
    });
    b.add(L.label(label, Medium, 13, primary ? Color::white() : kInk));
    row.add(b);
}

void Nearby::buildIncoming(ui::Node& root, bool) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const bool see = seeThrough();
    root.onPaint([&R, see](const Rect& f) {
        if (see) { R.erase(f, kWinR); popoverGlass(R, f, kWinR); }
        else R.rect(f, kWinR, isDark() ? Color::rgb(36, 36, 38) : Color::rgb(246, 246, 246));
    });
    root.add(L.box().absolute(0, 0).size(W.w, 26).hit("title"));   // (moves the window)

    nb::State st = recv_ ? recv_->state.load() : nb::State::Waiting;
    // who and what: their circle, with what they send beside it
    const nb::Item* first = nullptr;
    for (auto& i : offer_.items)
        if (i.rel.find('/') == std::string::npos) { first = &i; break; }
    nb::Offer o = offer_;
    std::string ic = first ? iconFor(*first) : "file";
    ui::Node& head = L.box().absolute(20, 22).size(64, 64);
    head.onPaint([this, &R, o, ic](const Rect& f) {
        avatar(R, ts(), f, o.fromId, o.fromName);
        if (gfx::Texture tx = themeIcon(ic)) R.image({f.x + f.w - 26, f.y + f.h - 30, 34, 34}, tx.id, 0);
    });
    root.add(head);

    std::string title, sub;
    const std::string what = nb::describe(offer_.items);
    bool one = single();
    if (senderGone_ && !recv_) {
        title = trf("%1 stopped sharing.", offer_.fromName);
        sub = tr("Nothing was saved.");
    } else if (st == nb::State::Waiting && !offer_.link.empty()) {
        title = trf("%1 would like to share a link.", offer_.fromName);
        sub = offer_.link;
    } else if (st == nb::State::Waiting) {
        title = one ? trf("%1 would like to share “%2”.", offer_.fromName, what)
            : trf("%1 would like to share %2.", offer_.fromName, what);
        sub = trf("From %1 · %2", offer_.fromDevice, bytesText(offer_.total));
    } else if (st == nb::State::Moving) {
        title = trf("Receiving from %1…", offer_.fromName);
        sub = trf("%1 of %2", bytesText(recv_->done.load()), bytesText(offer_.total));
    } else if (st == nb::State::Done && !offer_.link.empty()) {
        title = trf("The link from %1 was opened.", offer_.fromName);
        std::lock_guard<std::mutex> g(recv_->m);
        sub = recv_->link;
        if (sub.rfind("http://", 0) != 0 && sub.rfind("https://", 0) != 0)
            title = trf("The text from %1 was copied.", offer_.fromName);
    } else if (st == nb::State::Done) {
        title = one ? trf("“%1” from %2 is in Downloads.", what, offer_.fromName)
            : trf("%1 from %2 are in Downloads.", what, offer_.fromName);
        sub = trf("From %1 · %2", offer_.fromDevice, bytesText(offer_.total));
    } else {
        std::string why;
        { std::lock_guard<std::mutex> g(recv_->m); why = recv_->error; }
        title = st == nb::State::Cancelled ? tr("The transfer was cancelled.") : tr("The files couldn't be received.");
        sub = st == nb::State::Cancelled ? tr("Nothing was saved.") : why;
    }
    if (!offer_.code.empty() && (st == nb::State::Waiting || st == nb::State::Moving) && !(senderGone_ && !recv_))
        sub += "  ·  " + trf("Code %1", offer_.code);   // (the same on their screen)
    const float tx = 100, tw = W.w - tx - 20;
    auto lines = wrap(ts(), Semibold, 13.5f, title, tw);
    if (lines.size() > 2) {   // two lines at most: the last one cut short
        lines.resize(2);
        lines[1] = ts().ellipsize(Semibold, 13.5f, lines[1] + "…", tw);
    }
    ui::Node& text = L.box().absolute(tx, 24).size(tw, 100);
    text.onPaint([this, lines, sub, tw](const Rect& f) {
        float y = f.y;
        for (auto& l : lines) { ts().draw(r(), Semibold, 13.5f, f.x, y, l, fg(0.92f)); y += 19; }
        ts().draw(r(), Regular, 12, f.x, y + 4, ts().ellipsize(Regular, 12, sub, tw), fg(0.6f));
    });
    root.add(text);

    if (st == nb::State::Moving) {
        float frac = recv_->fraction();
        ui::Node& bar = L.box().absolute(tx, 24 + lines.size() * 19 + 30).size(tw, 6);
        bar.onPaint([&R, frac](const Rect& f) {
            R.rect(f, 3, fg(0.12f));
            R.rect({f.x, f.y, std::max(6.f, f.w * frac), f.h}, 3, kAccent);
        });
        root.add(bar);
    }

    ui::Node& row = L.box().absolute(20, W.h - 46).size(W.w - 40, 30).row().gap(10).justify(YGJustifyFlexEnd);
    if (senderGone_ && !recv_) button(row, tr("Done"), "done", true, 110);
    else if (st == nb::State::Waiting) {
        button(row, tr("Decline"), "decline", false, 110);
        button(row, tr("Accept"), "accept", true, 110);
    } else if (st == nb::State::Moving) {
        button(row, tr("Cancel"), "cancel", false, 110);
    } else if (st == nb::State::Done && offer_.link.empty()) {
        button(row, tr("Show in Files"), "show", false, 130);
        button(row, tr("Done"), "done", true, 110);
    } else {
        button(row, tr("Done"), "done", true, 110);
    }
    root.add(row);
}

void Nearby::acceptOffer() {
    if (!in_ || answered_ || recv_) return;
    if (in_->fd() >= 0) unwatchFd(in_->fd());
    answered_ = true;
    recv_ = in_->accept(nb::downloadsDir(), wake_[1]);
    if (!recv_) senderGone_ = true;
    redraw();
}

void Nearby::click(const std::string& hit, bool) {
    if (incoming_) {
        if (hit == "accept") acceptOffer();
        else if (hit == "decline") {
            if (in_ && !answered_) {
                if (in_->fd() >= 0) unwatchFd(in_->fd());
                in_->decline();
            }
            answered_ = true;
            quit();
        } else if (hit == "cancel" && recv_) recv_->cancel = true;
        else if (hit == "show") {
            openApp("files", nb::downloadsDir());
            quit();
        } else if (hit == "done") quit();
        redraw();
        return;
    }
    if (hit == "choose") chooseFiles();
    else if (hit == "firewall") openFirewall();
    else if (hit == "clear") items_.clear();
    else if (hit == "vis:on" || hit == "vis:off") {
        visible_ = hit == "vis:on";
        nb::setVisible(visible_);
        saveSettings();   // (the shell and System Settings read it again)
    } else if (hit.rfind("peer:", 0) == 0) {
        std::string id = hit.substr(5);
        auto it = sends_.find(id);
        nb::State st = it != sends_.end() ? it->second->state.load() : nb::State::Cancelled;
        if (st == nb::State::Connecting || st == nb::State::Waiting || st == nb::State::Moving) {   // again: stop it
            it->second->cancel = true;
            sends_.erase(it);
        } else if (!items_.empty()) {
            sendTo(id, items_);
        } else if (canChoose_) {
            pendingPeer_ = id;
            chooseFiles();
        }
    }
    redraw();
}

bool Nearby::key(const platform::InputEvent& e) {
    if (!incoming_) {
        if (e.keysym == XKB_KEY_Escape) { quit(); return true; }
        return false;
    }
    nb::State st = recv_ ? recv_->state.load() : nb::State::Waiting;
    if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
        if (st == nb::State::Waiting && !senderGone_) acceptOffer();
        else if (st != nb::State::Moving) quit();
        return true;
    }
    if (e.keysym == XKB_KEY_Escape) {
        if (st == nb::State::Moving) recv_->cancel = true;
        else click(st == nb::State::Waiting && !senderGone_ ? "decline" : "done", false);
        return true;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--serve")) {
            std::error_code ec;
            auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
            return nb::serve(ec ? argv[0] : self.string());
        }
    bool incoming = false, phone = false;
    std::vector<char*> rest;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--incoming")) incoming = true;
        else if (!strcmp(argv[i], "--phone")) phone = true;
        else rest.push_back(argv[i]);
    }
    Nearby app(incoming);
    if (incoming) {
        if (fcntl(3, F_GETFD) < 0) return 1;
        fcntl(3, F_SETFD, FD_CLOEXEC);
        auto in = phone ? nb::phone::incoming(3) : nb::incoming(3);
        if (!in) {
            fprintf(stderr, "[nearby] no offer on fd 3\n");
            return 1;
        }
        app.takeOffer(std::move(in));
    }
    return app.run((int)rest.size(), rest.data());
}
