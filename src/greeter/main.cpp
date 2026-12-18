// velocity-greeter: Velocity OS's login screen: the wallpaper, the date and a
// large clock at the top, the people who can log in at the bottom (one avatar, or a row of them to
// choose from), a glass password field, and Sleep / Restart / Shut Down. A greetd greeter
// (greetd-ipc(7)): it runs inside `velocity-compositor --greeter` (velocityos-greeter, greetd's
// default_session) and asks greetd to start the Velocity OS session; then it fades the screen to black and
// exits, and the session's shell fades in from black (VELOCITY_LOGIN_INTRO=1), so the hand-over between
// the two compositors happens on a black screen.
//
// Settings: /etc/velocityos/greeter.conf (or $VELOCITY_GREETER_CONF), "key = value" lines:
//   session   = /opt/velocityos/bin/velocityos-session   what to start (default: velocityos-session next to us)
//   wallpaper = /path/picture.jpg                    (default: the desktop's default picture, Resonance Glass)
//   language  = en | th                              (default: the locale)
//   hide-users = name, name                          accounts not to list
//   sleep = systemctl suspend / restart = systemctl --no-wall reboot / shutdown = systemctl --no-wall poweroff
//   (--no-wall: no "The system will power off now!" on the terminals, the login screen's VT among them)
// velocity-greeter --lock: the lock screen. It locks the session (ext-session-lock-v1: velocity-compositor
// covers every screen and gives only this the keyboard and the pointer), shows the same clock with the
// person who is logged in, and unlocks once PAM says the password is theirs (pam.h). The desktop's own
// picture and language. Started by the shell (Lock Screen, logind's Lock, before sleeping) and by the
// compositor when the lock screen went away while locked. A second one, while locked, just ends.
// Tests: VELOCITY_TEST=1 with VELOCITY_LOCK_TEST_PASSWORD=pw checks against that instead of PAM.
// Tests: GREETD_SOCK=<socket of a fake greetd> (tools/headless/fake-greetd.py), VELOCITY_GREETER_USERS=
// "name:Full Name,..." instead of the real accounts, VELOCITY_GREETER_SHOT=out.png: SIGUSR1 saves the
// main display's next frame as out-1.png, out-2.png...
#include "greeter/greetd.h"
#include "greeter/pam.h"
#include "greeter/users.h"
#include "gfx/renderer.h"
#include "platform/wayland.h"
#include "sphere/i18n.h"
#include "sphere/motion.h"
#include "sphere/settings.h"
#include "sphere/sysinfo.h"
#include "sphere/theme.h"
#include "sphere/wallpaper.h"
#include "text/text.h"
#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using i18n::tr;
namespace motion = sphere::motion;
using text::Font;

namespace {

volatile sig_atomic_t gShot = 0;   // SIGUSR1: save the next frame (tests)

constexpr float kFieldW = 240, kFieldH = 34;

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

void wipe(std::string& s) {
    if (!s.empty()) explicit_bzero(s.data(), s.size());
    s.clear();
}

std::string exeDir() {
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec).parent_path().string();
}

struct Config {
    std::string session, wallpaper, language;
    std::string sleep = "systemctl suspend", restart = "systemctl --no-wall reboot",
                shutdown = "systemctl --no-wall poweroff";
    std::set<std::string> hidden;
};

Config loadConfig() {
    Config c;
    c.session = exeDir() + "/velocityos-session";
    c.wallpaper = sphere::defaultWallpaper();
    const char* e = getenv("VELOCITY_GREETER_CONF");
    std::ifstream f(e && *e ? e : "/etc/velocityos/greeter.conf");
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "session" && !v.empty()) c.session = v;
        else if (k == "wallpaper") c.wallpaper = v == "procedural" ? "" : v;
        else if (k == "language") c.language = v;
        else if (k == "sleep") c.sleep = v;
        else if (k == "restart") c.restart = v;
        else if (k == "shutdown") c.shutdown = v;
        else if (k == "hide-users") {
            std::stringstream ss(v);
            std::string n;
            while (std::getline(ss, n, ',')) if (!trim(n).empty()) c.hidden.insert(trim(n));
        }
    }
    return c;
}

std::vector<std::string> splitWords(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream is(s);
    std::string w;
    while (is >> w) out.push_back(w);
    return out;
}

// runs a command and forgets it (power buttons)
void runDetached(const std::string& cmd) {
    if (cmd.empty()) return;
    pid_t p = fork();
    if (p == 0) {
        if (fork() == 0) {
            setsid();
            execl("/bin/sh", "/bin/sh", "-c", cmd.c_str(), (char*)nullptr);
            _exit(127);
        }
        _exit(0);
    }
    if (p > 0) waitpid(p, nullptr, 0);
}

// where the greeter remembers who logged in last (its own home: greetd's greeter account)
std::string lastUserFile() {
    const char* c = getenv("XDG_CACHE_HOME");
    const char* h = getenv("HOME");
    std::string dir = c && *c ? c : h && *h ? std::string(h) + "/.cache" : "";
    return dir.empty() ? "" : dir + "/velocityos-greeter/last-user";
}

// a value that moves to a target on wall-clock time
struct Glide {
    float from = 0, to = 0, t0 = -100, dur = 0.4f;
    float at(float t) const { return motion::lerp(from, to, motion::ease((t - t0) / dur)); }
    bool moving(float t) const { return t - t0 < dur; }
    void go(float target, float t, float d) {
        from = at(t);
        to = target;
        t0 = t;
        dur = d;
    }
};

} // namespace

class Greeter {
public:
    int run(int argc, char** argv);

private:
    struct Screen {
        uint32_t global = 0;   // 0: the main display's (the compositor chooses it)
        platform::Surface* surf = nullptr;
        std::unique_ptr<gfx::Renderer> r;
        bool main = false;
        bool black = false;    // its last frame was all black (leaving)
    };
    enum class Phase { Typing, Asking, Leaving };
    bool lock_ = false;          // --lock: the lock screen (this account only; PAM, not greetd)
    int pamPipe_[2] = {-1, -1};  // the PAM thread's answer: '1' the password is right, '0' it isn't
    std::string pamSaid_;        // what PAM said (written by that thread before it answers)
    bool pamBusy_ = false;

    platform::Display dpy_;
    text::TextSystem ts_;
    sphere::Icons icons_;
    greeter::Greetd gd_;
    int gdFd_ = -1;              // greetd's socket, as the main loop watches it
    Config cfg_;
    std::vector<greeter::User> users_;
    std::vector<std::unique_ptr<Screen>> screens_;
    Screen* main_ = nullptr;

    // who: -1 the list of people, -2 "Other" (a name typed in), else users_[sel_]
    int sel_ = -1, shown_ = 0, focus_ = 0;
    Glide selE_;                 // 0 = the list, 1 = one person and the password field
    std::string text_;           // what is typed (the password, or a name / an answer PAM asked for)
    std::string otherName_;      // "Other": the name typed first
    std::string prompt_;         // PAM's question ("" = Enter Password)
    bool promptVisible_ = false; // PAM asked something that is shown as typed (not a secret)
    std::string message_;        // PAM's info / error, or what went wrong
    Phase phase_ = Phase::Typing;
    bool conv_ = false;          // a greetd session is being set up
    bool waiting_ = false;       // PAM asked a question that is not answered yet
    std::string pending_;        // the password typed before PAM asked for it
    bool havePending_ = false;
    float shakeT0_ = -100, leaveT0_ = -1, typedAt_ = 0;
    std::string hover_;
    float mx_ = -1, my_ = -1;
    std::vector<std::pair<std::string, Rect>> hits_;
    bool animating_ = false;
    int lastMinute_ = -1;
    bool lastCaps_ = false;
    std::chrono::steady_clock::time_point t0_ = std::chrono::steady_clock::now();
    float introAt_ = 0;          // when the first frame was drawn
    // straight out of the boot splash (Plymouth still up): the compositor's picture of the splash fades
    // into this, so no fade from black of its own
    bool fromSplash_ = [] {
        std::ifstream f("/run/plymouth/pid");
        long pid = 0;
        return (f >> pid) && pid > 1 && (kill((pid_t)pid, 0) == 0 || errno == EPERM);
    }();

    float now() const {
        return std::chrono::duration<float>(std::chrono::steady_clock::now() - t0_).count() / motion::slow();
    }
    const greeter::User* who() const { return shown_ >= 0 && shown_ < (int)users_.size() ? &users_[shown_] : nullptr; }
    bool multi() const { return users_.size() > 1; }

    void syncScreens();
    void syncLockScreens();
    Screen* addScreen(const platform::OutputInfo* o);
    void makeMain(Screen* s);
    int runLock();
    void lockAnswer();
    void redrawAll() { for (auto& s : screens_) s->surf->requestRedraw(); }
    void tick();

    void render(Screen& s);
    void drawClock(gfx::Renderer& r, float W, float H, float a, float dy);
    void drawPeople(gfx::Renderer& r, float W, float H, float a, float dy);
    void drawField(gfx::Renderer& r, const Rect& f, float a);
    void drawPower(gfx::Renderer& r, float W, float H, float a);
    void drawStatus(gfx::Renderer& r, float W, float a);
    void avatar(gfx::Renderer& r, float cx, float cy, float d, const greeter::User* u, float a, bool ring);
    gfx::GlassStyle glass(float light = 0) const;
    std::string hitAt(float x, float y) const;

    void input(const platform::InputEvent& e);
    void key(const platform::InputEvent& e);
    void click(const std::string& id);
    void choose(int i);
    void back();

    void submit();
    void replies();
    void failed(const std::string& why);
    void cancel();
    void leave();
};

int Greeter::run(int argc, char** argv) {
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--lock")) lock_ = true;
    cfg_ = loadConfig();
    if (lock_) {   // the desktop's picture and language, not the login screen's
        sphere::Settings st;
        st.load();
        cfg_.wallpaper = sphere::resolveWallpaper(st).path;
        cfg_.language.clear();
    }
    if (i18n::Lang l; !cfg_.language.empty() && i18n::parse(cfg_.language, &l)) i18n::setLang(l);
    if (lock_) {   // the person who is logged in
        greeter::User me;
        for (auto& u : greeter::loadUsers({}))
            if (u.uid == getuid()) me = u;
        if (me.name.empty()) {
            if (passwd* pw = getpwuid(getuid())) {
                me.name = pw->pw_name;
                std::string g = pw->pw_gecos ? pw->pw_gecos : "";
                me.real = g.substr(0, g.find(','));
                if (me.real.empty()) me.real = me.name;
                me.uid = getuid();
            }
        }
        if (me.name.empty()) {
            fprintf(stderr, "[lock] who is logged in? (no account for uid %u)\n", getuid());
            return 1;
        }
        users_ = {me};
    } else if (const char* t = getenv("VELOCITY_GREETER_USERS")) {   // tests: "name:Full Name,..."
        std::stringstream ss(t);
        std::string item;
        while (std::getline(ss, item, ',')) {
            greeter::User u;
            size_t c = item.find(':');
            u.name = item.substr(0, c);
            u.real = c == std::string::npos ? u.name : item.substr(c + 1);
            if (!u.name.empty()) users_.push_back(u);
        }
    } else {
        users_ = greeter::loadUsers(cfg_.hidden);
    }
    // the last one who logged in comes first
    if (std::string f = lock_ ? "" : lastUserFile(); !f.empty()) {
        std::ifstream in(f);
        std::string last;
        if (std::getline(in, last))
            for (size_t i = 0; i < users_.size(); i++)
                if (users_[i].name == trim(last)) focus_ = (int)i;
    }
    if (users_.size() == 1) sel_ = shown_ = 0;
    else if (users_.empty()) sel_ = shown_ = -2;
    else shown_ = focus_;
    selE_.from = selE_.to = sel_ == -1 ? 0.f : 1.f;
    if (lock_) return runLock();
    fprintf(stderr, "[greeter] %zu %s; session: %s\n", users_.size(), users_.size() == 1 ? "person" : "people",
            cfg_.session.c_str());

    const char* sock = getenv("GREETD_SOCK");
    if (sock && gd_.connect(sock)) {
        gdFd_ = gd_.fd();
        dpy_.watch(gdFd_, [this] { replies(); });
    } else {
        fprintf(stderr, "[greeter] no greetd (GREETD_SOCK %s): logging in won't work\n", sock ? sock : "unset");
    }

    if (!dpy_.connect(0)) return 1;
    if (!dpy_.hasLayerShell()) {
        fprintf(stderr, "[greeter] the compositor has no layer-shell (run it in velocity-compositor --greeter)\n");
        return 1;
    }
    if (!ts_.init(1.f)) {
        fprintf(stderr, "[greeter] no usable font found (fontconfig)\n");
        return 1;
    }
    if (!addScreen(nullptr)) return 1;
    dpy_.onOutputsChanged = [this] { syncScreens(); };
    syncScreens();
    (void)argc, (void)argv;
    dpy_.run([this] { tick(); }, 250);
    return 0;
}

Greeter::Screen* Greeter::addScreen(const platform::OutputInfo* o) {
    platform::SurfaceConfig c;
    c.role = lock_ ? platform::Role::Lock : platform::Role::Layer;
    c.layer = platform::Layer::Overlay;
    c.anchor = platform::AnchorAll;
    c.exclusive = -1;
    c.width = c.height = 0;
    c.keyboard = o ? 0 : 1;   // the main display's takes the keyboard
    c.ns = "velocity-greeter";
    c.output = o ? o->output : nullptr;
    auto s = std::make_unique<Screen>();
    s->global = o ? o->global : 0;
    s->main = !o && !lock_;   // (the lock screen picks its main screen once they are all there)
    s->surf = dpy_.create(c);
    if (!s->main) {
        // (the main one is waited for in run(), the others come and go with the screens)
    } else if (!dpy_.waitConfigured(s->surf)) {
        return nullptr;
    }
    s->r = std::make_unique<gfx::Renderer>();
    if (!s->r->init()) {
        dpy_.destroy(s->surf);
        return nullptr;
    }
    s->r->setLite(dpy_.lite());
    if (!cfg_.wallpaper.empty()) s->r->setWallpaperImage(cfg_.wallpaper);
    Screen* p = s.get();
    s->surf->onRender = [this, p] { render(*p); };
    s->surf->onResize = [p](int, int) { p->surf->requestRedraw(); };
    s->surf->onClose = [this, p] {
        if (p->main) dpy_.quit();
    };
    if (s->main) {
        s->surf->onInput = [this](const platform::InputEvent& e) { input(e); };
        main_ = p;
    } else {
        s->surf->setInputRegion({});
    }
    screens_.push_back(std::move(s));
    return p;
}

// a wallpaper (with the same fades) on every other screen
void Greeter::syncScreens() {
    if (lock_) {
        syncLockScreens();
        return;
    }
    if (!main_ || !main_->surf->shownAnywhere()) return;
    const auto& outs = dpy_.outputs();
    for (auto it = screens_.begin(); it != screens_.end();) {
        Screen& s = **it;
        if (s.main) { ++it; continue; }
        auto o = std::find_if(outs.begin(), outs.end(), [&](auto& x) { return x.global == s.global; });
        if (o != outs.end() && o->ready && !main_->surf->isOn(o->output) && !s.surf->closed()) { ++it; continue; }
        dpy_.destroy(s.surf);
        it = screens_.erase(it);
    }
    for (auto& o : outs) {
        if (!o.ready || main_->surf->isOn(o.output)) continue;
        if (std::any_of(screens_.begin(), screens_.end(), [&](auto& s) { return s->global == o.global; })) continue;
        addScreen(&o);
    }
}

void Greeter::tick() {
    // other screens appear once the main one is known to be shown somewhere
    if (main_ && main_->surf->shownAnywhere() && screens_.size() == 1 && dpy_.outputs().size() > 1) syncScreens();
    std::time_t tt = std::time(nullptr);
    std::tm tm{};
    localtime_r(&tt, &tm);
    if (tm.tm_min != lastMinute_) {
        lastMinute_ = tm.tm_min;
        if (main_) main_->surf->requestRedraw();
    }
    float t = now();
    if (gShot && main_) main_->surf->requestRedraw();
    // the caret blinks while there is text; Caps Lock comes and goes (no key event of ours says so)
    bool caps = dpy_.capsLock();
    if (main_ && phase_ == Phase::Typing && sel_ != -1 && (!text_.empty() || caps != lastCaps_))
        main_->surf->requestRedraw();
    lastCaps_ = caps;
    if (t - introAt_ < 1.0f || phase_ == Phase::Leaving) redrawAll();     // fades cover every screen
    if (phase_ == Phase::Leaving && t - leaveT0_ > 0.85f &&
        std::all_of(screens_.begin(), screens_.end(), [](auto& s) { return s->black; })) {
        fprintf(stderr, "[greeter] the session starts\n");
        dpy_.quit();
    }
}

// ---------------------------------------------------------------- drawing

gfx::GlassStyle Greeter::glass(float light) const {
    gfx::GlassStyle g;
    // smoky, so white text reads on a light picture too (the default one is mostly sky blue)
    g.tint = Color::rgb(24, 26, 34);
    g.tintAmount = std::max(0.f, 0.3f - light);
    g.saturation = 1.5f;
    g.frost = 0.7f;
    g.refract = 0.5f;
    g.chroma = 0.15f;
    g.veil = 0.04f;
    g.dark = true;
    return g;
}

void Greeter::render(Screen& s) {
    int sc = std::max(1, s.surf->scale());
    float W = (float)s.surf->width(), H = (float)s.surf->height();
    if (W <= 0 || H <= 0) return;
    gfx::Renderer& r = *s.r;
    r.resize((int)W * sc, (int)H * sc, (float)sc);
    ts_.setScale((float)sc);
    r.setScreen(W, H);
    r.setOrigin(0, 0);
    float t = now();
    if (introAt_ == 0) introAt_ = std::max(t, 1e-3f);
    animating_ = false;

    // fades: in from black at the start (from the boot splash), out to black when the session starts
    float since = t - introAt_;
    float in = motion::outCubic(since / 0.8f);
    float widgets = motion::ease((since - 0.15f) / 0.6f);
    float rise = (1 - widgets) * 14;
    float black = fromSplash_ ? 0 : 1 - in;
    float leaveE = 0;
    if (phase_ == Phase::Leaving) {
        float lt = t - leaveT0_;
        leaveE = motion::easeIn(lt / 0.4f);
        black = std::max(black, motion::easeInOut((lt - 0.3f) / 0.45f));
        widgets *= 1 - leaveE;
    }
    if (since < 1.0f || phase_ == Phase::Leaving) animating_ = true;

    r.beginFrame(false);
    r.drawWallpaper();
    // shade under the clock and the people, so white text reads on any picture
    r.rectGradient({0, 0, W, H * 0.45f}, 0, Color::black(0.26f), Color::black(0));
    r.rectGradient({0, H * 0.55f, W, H * 0.45f}, 0, Color::black(0), Color::black(0.4f));
    if (s.main) {
        hits_.clear();
        if (widgets > 0.001f) {
            if (!r.lite()) r.captureBackdrop();
            drawClock(r, W, H, widgets, rise - leaveE * 18);
            drawPeople(r, W, H, widgets, rise * 0.6f + leaveE * 14);
            if (!lock_) drawPower(r, W, H, widgets);   // (the lock screen: no Restart / Shut Down)
            drawStatus(r, W, widgets);
        }
    }
    if (black > 0.001f) r.rect({0, 0, W, H}, 0, Color::black(std::min(1.f, black)));
    if (s.main && gShot) {   // tests: this frame, as drawn
        static int n = 0;
        std::string out = getenv("VELOCITY_GREETER_SHOT");
        size_t dot = out.rfind('.');
        out = out.substr(0, dot) + "-" + std::to_string(++n) + (dot == std::string::npos ? ".png" : out.substr(dot));
        r.screenshot(out);
        fprintf(stderr, "[greeter] screenshot %s\n", out.c_str());
        gShot = 0;
    }
    r.endFrame();
    s.black = black >= 0.999f;
    if (animating_) s.surf->requestRedraw();
}

void Greeter::drawClock(gfx::Renderer& r, float W, float H, float a, float dy) {
    std::time_t tt = std::time(nullptr);
    std::tm tm{};
    localtime_r(&tt, &tm);
    std::string date = i18n::strftime(tr("%A, %B %-d"), tm);
    char hm[16];
    strftime(hm, sizeof hm, "%H:%M", &tm);
    std::string time = hm[0] == '0' && !i18n::thai() ? hm + 1 : hm;   // 9:41; Thai keeps 09:41

    float ds = std::clamp(H * 0.024f, 16.f, 28.f), ts = std::clamp(H * 0.135f, 64.f, 156.f);
    float y = std::round(H * 0.07f + dy);
    float dw = ts_.measure(Font::Semibold, ds, date);
    ts_.draw(r, Font::Semibold, ds, std::round((W - dw) / 2), y + 1, date, Color::black(0.18f * a));
    ts_.draw(r, Font::Semibold, ds, std::round((W - dw) / 2), y, date, Color::white(0.92f * a));
    y += ts_.lineHeight(Font::Semibold, ds) - ts * 0.12f;
    float tw = ts_.measure(Font::Bold, ts, time);
    float x = std::round((W - tw) / 2);
    ts_.draw(r, Font::Bold, ts, x, y + 2, time, Color::black(0.16f * a));
    ts_.draw(r, Font::Bold, ts, x, y, time, Color{0.97f, 0.97f, 1.f, 0.88f * a});
}

void Greeter::avatar(gfx::Renderer& r, float cx, float cy, float d, const greeter::User* u, float a, bool ring) {
    Rect c{cx - d / 2, cy - d / 2, d, d};
    r.setOpacity(a);
    r.shadow(c.offset(0, 4), d / 2, 18, Color::black(0.32f));
    bool drawn = false;
    if (u && !u->avatar.empty()) {
        int px = (int)std::ceil(d * r.scale());
        if (gfx::Texture tx = r.loadImage(u->avatar, px, px)) {
            r.image(c, tx.id, d / 2);
            drawn = true;
        }
    }
    if (!drawn) {   // the initials on grey (the default picture)
        r.rectGradient(c, d / 2, Color::rgb(168, 170, 178), Color::rgb(118, 120, 128));
        if (u) ts_.drawIn(r, Font::Semibold, d * 0.4f, c, greeter::initials(u->real), Color::white(0.96f), 1);
        else icons_.symbol(r, c.inset(d * 0.24f), "person.fill", Color::white(0.95f), 0);
    }
    r.rim(c, d / 2, 1, Color::white(0.35f), 1, 0.4f);
    if (ring) r.rectBorder(c.inset(-5), d / 2 + 5, Color::black(0), 2.5f, Color::white(0.9f));
    r.setOpacity(1);
}

void Greeter::drawPeople(gfx::Renderer& r, float W, float H, float a, float dy) {
    float t = now();
    float e = std::clamp(selE_.at(t), 0.f, 1.f);
    if (selE_.moving(t)) animating_ = true;
    float D = std::clamp(H * 0.09f, 64.f, 104.f);
    float fieldCy = std::round(H - std::clamp(H * 0.21f, 130.f, 240.f) + dy);
    float nameY = fieldCy - kFieldH / 2 - 14 - 24;
    float selCy = nameY - 12 - D / 2;
    float listCy = selCy + 28;
    int n = (int)users_.size();
    float step = std::min(D + 64, (W - 80) / std::max(1, n));
    auto listX = [&](int i) { return W / 2 + (i - (n - 1) / 2.f) * step; };

    // the row of people (fading out as one of them is chosen)
    if (sel_ != -2 && n > 1) {
        for (int i = 0; i < n; i++) {
            if (i == shown_) continue;
            float k = a * (1 - e);
            if (k <= 0.01f) continue;
            float d = D * (1 - 0.12f * e);
            bool hl = sel_ == -1 && (hover_ == "user:" + std::to_string(i));
            avatar(r, listX(i), listCy, d, &users_[i], k, sel_ == -1 && focus_ == i && !hl);
            ts_.drawIn(r, Font::Medium, 14, {listX(i) - step / 2, listCy + D / 2 + 10, step, 20},
                       ts_.ellipsize(Font::Medium, 14, users_[i].real, step - 8), Color::white(0.92f * k), 1);
            if (sel_ == -1)
                hits_.push_back({"user:" + std::to_string(i), {listX(i) - D / 2, listCy - D / 2, D, D + 34}});
        }
    }
    // the chosen one glides from its place in the row to the middle
    const greeter::User* u = who();
    float cx = n > 1 && sel_ != -2 ? motion::lerp(listX(shown_), W / 2, e) : W / 2;
    float cy = n > 1 && sel_ != -2 ? motion::lerp(listCy, selCy, e) : selCy;
    avatar(r, cx, cy, D, u, a, sel_ == -1 && focus_ == shown_ && hover_ != "user:" + std::to_string(shown_));
    if (sel_ == -1) hits_.push_back({"user:" + std::to_string(shown_), {cx - D / 2, cy - D / 2, D, D + 34}});
    std::string name = u ? u->real : otherName_.empty() ? tr("Other…") : otherName_;
    if (n > 1 && sel_ != -2 && e < 1)
        ts_.drawIn(r, Font::Medium, 14, {cx - step / 2, cy + D / 2 + 10, step, 20},
                   ts_.ellipsize(Font::Medium, 14, name, step - 8),
                   Color::white(0.92f * a * (1 - e)), 1);
    if (e > 0) {
        ts_.drawIn(r, Font::Semibold, 18, {W / 2 - 200, nameY + 1, 400, 24}, name, Color::black(0.2f * a * e), 1);
        ts_.drawIn(r, Font::Semibold, 18, {W / 2 - 200, nameY, 400, 24}, name, Color::white(0.96f * a * e), 1);
        float dx = 0;
        if (float st = t - shakeT0_; st < 0.5f) {   // wrong password: the field shakes its head
            dx = std::sin(st * 45) * 10 * std::max(0.f, 1 - st / 0.5f);
            animating_ = true;
        }
        std::string ph = prompt_.empty() ? (sel_ == -2 && otherName_.empty() ? tr("Name") : tr("Enter Password"))
            : prompt_;
        float fw = std::max(kFieldW, ts_.measure(Font::Regular, 14, ph) + 70);
        Rect f{std::round(W / 2 - fw / 2 + dx), fieldCy - kFieldH / 2 + (1 - e) * 10, fw, kFieldH};
        drawField(r, f, a * e);
        // back to the list
        if (multi() && sel_ >= 0 && phase_ == Phase::Typing) {
            Rect b{f.x - 12 - 30, f.cy() - 15, 30, 30};
            r.setOpacity(a * e);
            r.glass(b, 15, glass(hover_ == "back" ? 0.12f : 0));
            r.rim(b, 15, 1, Color::white(0.35f), 1, 0.3f);
            icons_.symbol(r, b.inset(9), "chevron.left", Color::white(0.92f), 0);
            r.setOpacity(1);
            hits_.push_back({"back", b});
        }
        // what PAM said, or why it didn't work; Caps Lock
        float my = f.bottom() + 12;
        if (!message_.empty()) {
            std::string m = ts_.ellipsize(Font::Medium, 13, message_, std::max(W * 0.6f, 300.f));
            ts_.drawIn(r, Font::Medium, 13, {0, my + 1, W, 18}, m, Color::black(0.3f * a * e), 1);
            ts_.drawIn(r, Font::Medium, 13, {0, my, W, 18}, m, Color::white(0.95f * a * e), 1);
            my += 20;
        }
        if (dpy_.capsLock() && phase_ == Phase::Typing && !promptVisible_ && !(sel_ == -2 && otherName_.empty()))
            ts_.drawIn(r, Font::Medium, 12, {0, my, W, 16}, tr("Caps Lock is on"), Color::white(0.8f * a * e), 1);
    }
}

void Greeter::drawField(gfx::Renderer& r, const Rect& f, float a) {
    float t = now();
    r.setOpacity(a);
    r.shadow(f.offset(0, 6), f.h / 2, 20, Color::black(0.22f));
    r.glass(f, f.h / 2, glass(hover_ == "field" ? 0.04f : 0));
    r.rim(f, f.h / 2, 1, Color::white(0.45f), 1, 0.35f);
    hits_.push_back({"field", f});
    bool naming = sel_ == -2 && otherName_.empty() && !conv_;
    bool visible = naming || promptVisible_;
    Rect in = f.inset(16, 0);
    bool busy = phase_ == Phase::Asking;
    if (text_.empty()) {
        std::string ph = prompt_.empty() ? (naming ? tr("Name") : tr("Enter Password")) : prompt_;
        ts_.drawIn(r, Font::Regular, 14, in, ph, Color::white(busy ? 0.4f : 0.62f), 1);
    } else if (visible) {
        std::string s = text_;
        while (ts_.measure(Font::Regular, 14, s) > in.w - 30 && !s.empty()) {   // the end stays in view
            size_t i = 1;
            while (i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
            s.erase(0, i);
        }
        ts_.drawIn(r, Font::Regular, 14, in, s, Color::white(0.95f), 0);
        in.x += ts_.measure(Font::Regular, 14, s) - 4;
    } else {   // one dot per character
        size_t n = 0;
        for (unsigned char c : text_) n += (c & 0xC0) != 0x80;
        float x = in.x + 4;
        for (size_t i = 0; i < n && x < f.right() - 44; i++, x += 11)
            r.rect({x - 3.5f, f.cy() - 3.5f, 7, 7}, 3.5f, Color::white(busy ? 0.55f : 0.95f));
        in.x = x - 6;
    }
    if (phase_ == Phase::Typing && std::fmod(t - typedAt_, 1.06f) < 0.53f && !text_.empty())   // caret
        r.rect({in.x + 2, f.cy() - 8, 1.5f, 16}, 0.75f, Color::white(0.9f));
    Rect go{f.right() - 4 - 26, f.cy() - 13, 26, 26};
    if (busy) {   // a spinner while PAM checks
        sphere::spinner(r, go.inset(4), Color::white(0.9f), t);
        animating_ = true;
    } else if (!text_.empty() && phase_ == Phase::Typing) {
        r.rect(go, 13, Color::white(hover_ == "go" ? 0.34f : 0.22f));
        icons_.symbol(r, go.inset(8), "chevron.right", Color::white(0.95f), 0);
        hits_.push_back({"go", go});
    }
    r.setOpacity(1);
}

void Greeter::drawPower(gfx::Renderer& r, float W, float H, float a) {
    if (phase_ == Phase::Leaving) return;
    struct B { const char* id; const char* sym; std::string label; };
    B bs[] = {{"power:sleep", "moon.fill", tr("Sleep")}, {"power:restart", "arrow.clockwise", tr("Restart")},
              {"power:shutdown", "power", tr("Shut Down")}};
    float step = 96, y = H - 78;
    for (int i = 0; i < 3; i++) {
        float cx = W / 2 + (i - 1) * step;
        Rect c{cx - 18, y, 36, 36};
        bool hv = hover_ == bs[i].id;
        r.setOpacity(a);
        r.glass(c, 18, glass(hv ? 0.12f : 0));
        r.rim(c, 18, 1, Color::white(0.35f), 1, 0.3f);
        icons_.symbol(r, c.inset(10), bs[i].sym, Color::white(0.92f), 0);
        ts_.drawIn(r, Font::Medium, 12, {cx - step / 2, c.bottom() + 6, step, 16}, bs[i].label,
                   Color::white(hv ? 0.95f : 0.78f), 1);
        r.setOpacity(1);
        hits_.push_back({bs[i].id, {cx - step / 2 + 8, c.y - 4, step - 16, 62}});
    }
}

void Greeter::drawStatus(gfx::Renderer& r, float W, float a) {
    int pct = sysinfo::batteryPercent();
    if (pct < 0) return;
    const char* sym = sysinfo::batteryCharging() ? "battery.100percent.bolt"
                    : pct > 87 ? "battery.100percent" : pct > 62 ? "battery.75percent"
                    : pct > 37 ? "battery.50percent" : pct > 12 ? "battery.25percent" : "battery.0percent";
    std::string s = std::to_string(pct) + "%";
    float tw = ts_.measure(Font::Medium, 13, s);
    Rect ic{W - 16 - 28, 10, 28, 18};
    r.setOpacity(a);
    icons_.symbol(r, ic, sym, Color::white(0.92f), 0);
    ts_.drawIn(r, Font::Medium, 13, {ic.x - 6 - tw, 10, tw, 18}, s, Color::white(0.92f), 2);
    r.setOpacity(1);
}

std::string Greeter::hitAt(float x, float y) const {
    for (auto it = hits_.rbegin(); it != hits_.rend(); ++it)
        if (x >= it->second.x && x < it->second.right() && y >= it->second.y && y < it->second.bottom())
            return it->first;
    return "";
}

// ---------------------------------------------------------------- input

void Greeter::input(const platform::InputEvent& e) {
    using platform::EventType;
    if (phase_ == Phase::Leaving) return;
    switch (e.type) {
    case EventType::Motion: {
        mx_ = e.x, my_ = e.y;
        std::string h = hitAt(mx_, my_);
        if (h != hover_) {
            hover_ = h;
            main_->surf->setCursor(h.empty() || h == "field" ? (h == "field" ? "text" : "default") : "pointer");
            main_->surf->requestRedraw();
        }
        break;
    }
    case EventType::Leave:
        mx_ = my_ = -1;
        hover_.clear();
        main_->surf->requestRedraw();
        break;
    case EventType::Button:
        if (e.pressed && e.button == 0x110) click(hitAt(e.x, e.y));   // BTN_LEFT
        break;
    case EventType::Key:
        if (e.pressed) key(e);
        break;
    default: break;
    }
}

void Greeter::click(const std::string& id) {
    if (id.rfind("user:", 0) == 0) choose(atoi(id.c_str() + 5));
    else if (id == "back") back();
    else if (id == "go") submit();
    else if (id == "power:sleep") runDetached(cfg_.sleep);
    else if (id == "power:restart") runDetached(cfg_.restart);
    else if (id == "power:shutdown") runDetached(cfg_.shutdown);
    main_->surf->requestRedraw();
}

void Greeter::choose(int i) {
    if (i < 0 || i >= (int)users_.size() || phase_ != Phase::Typing) return;
    sel_ = shown_ = focus_ = i;
    selE_.go(1, now(), 0.42f);
    wipe(text_);
    message_.clear();
    prompt_.clear();
    promptVisible_ = false;
}

void Greeter::back() {
    if (!multi() || sel_ < 0) return;
    if (conv_) cancel();
    sel_ = -1;
    selE_.go(0, now(), 0.36f);
    wipe(text_);
    message_.clear();
    prompt_.clear();
    promptVisible_ = false;
    phase_ = Phase::Typing;
}

void Greeter::key(const platform::InputEvent& e) {
    uint32_t k = e.keysym;
    main_->surf->requestRedraw();
    typedAt_ = now();
    if (sel_ == -1) {   // choosing someone: arrows, Return
        int n = (int)users_.size();
        if (k == XKB_KEY_Left || k == XKB_KEY_Up || (k == XKB_KEY_Tab && e.shift))
            focus_ = (focus_ + n - 1) % n, shown_ = focus_;
        else if (k == XKB_KEY_Right || k == XKB_KEY_Down || k == XKB_KEY_Tab)
            focus_ = (focus_ + 1) % n, shown_ = focus_;
        else if (k == XKB_KEY_Return || k == XKB_KEY_KP_Enter || k == XKB_KEY_space) choose(focus_);
        else if (e.utf32 >= 0x20 && e.utf32 != 0x7f && !e.ctrl && !e.alt) {   // typing starts with the focused person
            choose(focus_);
            key(e);
        }
        return;
    }
    if (k == XKB_KEY_Escape) {
        if (phase_ == Phase::Asking) {
            cancel();
            phase_ = Phase::Typing;
        } else if (!text_.empty()) {
            wipe(text_);
        } else if (sel_ == -2 && !otherName_.empty()) {
            if (conv_) cancel();
            otherName_.clear();
            prompt_.clear();
            promptVisible_ = false;
        } else {
            back();
        }
        return;
    }
    if (phase_ != Phase::Typing) return;
    if (k == XKB_KEY_Return || k == XKB_KEY_KP_Enter) { submit(); return; }
    if (k == XKB_KEY_BackSpace) {
        if (e.ctrl || e.alt) { wipe(text_); return; }
        while (!text_.empty() && ((unsigned char)text_.back() & 0xC0) == 0x80) text_.pop_back();
        if (!text_.empty()) text_.pop_back();
        return;
    }
    if (e.ctrl && (e.latin == XKB_KEY_u || e.latin == XKB_KEY_a)) { wipe(text_); return; }
    uint32_t c = e.utf32;
    if (c < 0x20 || c == 0x7f || e.ctrl || text_.size() > 512) return;
    char b[4];
    int n = c < 0x80 ? (b[0] = (char)c, 1)
          : c < 0x800 ? (b[0] = (char)(0xC0 | c >> 6), b[1] = (char)(0x80 | (c & 63)), 2)
          : c < 0x10000 ? (b[0] = (char)(0xE0 | c >> 12), b[1] = (char)(0x80 | (c >> 6 & 63)),
                           b[2] = (char)(0x80 | (c & 63)), 3)
          : (b[0] = (char)(0xF0 | c >> 18), b[1] = (char)(0x80 | (c >> 12 & 63)), b[2] = (char)(0x80 | (c >> 6 & 63)),
             b[3] = (char)(0x80 | (c & 63)), 4);
    text_.append(b, n);
    if (!message_.empty() && !conv_) message_.clear();
}

// ---------------------------------------------------------------- greetd

void Greeter::submit() {
    if (phase_ != Phase::Typing) return;
    if (lock_) {   // PAM, on a thread of its own (it waits after a wrong password)
        const greeter::User* u = who();
        if (!u || text_.empty() || pamBusy_ || pamPipe_[1] < 0) return;
        message_.clear();
        phase_ = Phase::Asking;
        pamBusy_ = true;
        std::string user = u->name, pw = text_;
        wipe(text_);
        int out = pamPipe_[1];
        std::thread([this, user, pw, out]() mutable {
            std::string said;
            bool ok;
            const char* test = getenv("VELOCITY_LOCK_TEST_PASSWORD");
            if (test && getenv("VELOCITY_TEST")) {   // tests
                usleep(300000);
                ok = pw == test;
            } else {
                ok = greeter::pamCheck(user, pw, &said);
            }
            wipe(pw);
            pamSaid_ = said;
            char c = ok ? '1' : '0';
            if (write(out, &c, 1) != 1) {}
        }).detach();
        return;
    }
    if (!gd_.connected()) {
        failed(tr("Can't reach the login service (greetd)."));
        return;
    }
    message_.clear();
    if (conv_ && waiting_) {   // answering what PAM asked
        waiting_ = false;
        bool ok = gd_.respond(&text_);
        wipe(text_);
        if (!ok) { failed(tr("Can't reach the login service (greetd).")); return; }
        phase_ = Phase::Asking;
        return;
    }
    if (conv_) return;   // (still waiting for greetd)
    std::string user;
    if (sel_ == -2) {
        if (otherName_.empty()) {   // "Other": the name first, then the password
            otherName_ = trim(text_);
            wipe(text_);
            if (otherName_.empty()) return;
            user = otherName_;
            havePending_ = false;   // PAM asks for the password next
        } else {
            user = otherName_;
            pending_ = text_;
            havePending_ = true;
            wipe(text_);
        }
    } else if (const greeter::User* u = who()) {
        user = u->name;
        pending_ = text_;
        havePending_ = true;
        wipe(text_);
    } else {
        return;
    }
    if (!gd_.createSession(user)) { failed(tr("Can't reach the login service (greetd).")); return; }
    conv_ = true;
    waiting_ = false;
    phase_ = Phase::Asking;
}

void Greeter::cancel() {
    if (conv_ && gd_.connected()) gd_.cancelSession();
    conv_ = waiting_ = false;
    wipe(pending_);
    havePending_ = false;
    prompt_.clear();
    promptVisible_ = false;
}

void Greeter::failed(const std::string& why) {
    shakeT0_ = now();
    message_ = why;
    wipe(text_);
    phase_ = Phase::Typing;
    if (sel_ == -2) otherName_.clear();
    if (main_) main_->surf->requestRedraw();
}

// ---------------------------------------------------------------- the lock screen

int Greeter::runLock() {
    if (!dpy_.connect(0)) return 1;
    if (!dpy_.hasSessionLock()) {
        fprintf(stderr, "[lock] the compositor can't lock the screen (no ext-session-lock-v1)\n");
        return 1;
    }
    if (!ts_.init(1.f)) {
        fprintf(stderr, "[lock] no usable font found (fontconfig)\n");
        return 1;
    }
    if (pipe2(pamPipe_, O_CLOEXEC) != 0) return 1;
    if (!dpy_.lockSession()) {   // locked already (another lock screen has it): nothing to do
        fprintf(stderr, "[lock] the screen is locked already\n");
        return 0;
    }
    fprintf(stderr, "[lock] locked (%s)\n", users_[0].name.c_str());
    dpy_.watch(pamPipe_[0], [this] { lockAnswer(); });
    dpy_.onOutputsChanged = [this] { syncScreens(); };
    syncScreens();
    dpy_.run([this] { tick(); }, 250);
    return 0;
}

// a lock surface on every screen; the main one (the clock, the password) at the layout's origin, else the
// first; when it goes, another takes over
void Greeter::syncLockScreens() {
    const auto& outs = dpy_.outputs();
    for (auto it = screens_.begin(); it != screens_.end();) {
        Screen& s = **it;
        auto o = std::find_if(outs.begin(), outs.end(), [&](auto& x) { return x.global == s.global; });
        if (o != outs.end() && o->ready && !s.surf->closed()) {
            ++it;
            continue;
        }
        if (main_ == &s) main_ = nullptr;
        dpy_.destroy(s.surf);
        it = screens_.erase(it);
    }
    for (auto& o : outs) {
        if (!o.ready || !o.output) continue;
        if (std::any_of(screens_.begin(), screens_.end(), [&](auto& s) { return s->global == o.global; })) continue;
        addScreen(&o);
    }
    if (!main_ && !screens_.empty()) {
        Screen* pick = screens_.front().get();
        for (auto& s : screens_) {
            auto o = std::find_if(outs.begin(), outs.end(), [&](auto& x) { return x.global == s->global; });
            if (o != outs.end() && o->x == 0 && o->y == 0) pick = s.get();
        }
        makeMain(pick);
    }
    redrawAll();
}

void Greeter::makeMain(Screen* s) {
    s->main = true;
    main_ = s;
    s->surf->onInput = [this](const platform::InputEvent& e) { input(e); };
    s->surf->setInputRegionAll();
}

void Greeter::lockAnswer() {
    char c = 0;
    if (read(pamPipe_[0], &c, 1) != 1) return;
    pamBusy_ = false;
    if (c == '1') {   // unlocked: the surfaces go, then the lock
        fprintf(stderr, "[lock] unlocked\n");
        main_ = nullptr;
        for (auto& s : screens_) dpy_.destroy(s->surf);
        screens_.clear();
        dpy_.unlockSession();
        dpy_.quit();
        return;
    }
    failed(pamSaid_);
}

void Greeter::replies() {
    std::vector<std::pair<greeter::Req, greeter::Reply>> rs;
    bool alive = gd_.read(rs);
    for (auto& [kind, r] : rs) {
        if (kind == greeter::Req::Cancel) continue;   // (we have moved on already)
        if (!conv_) continue;                         // answers to a session cancelled since
        fprintf(stderr, "[greeter] greetd: %s%s%s\n", r.type.c_str(), r.authType.empty() ? "" : " ",
                r.authType.c_str());
        if (r.type == "auth_message") {
            if (r.authType == "secret" || r.authType == "visible") {
                if (havePending_ && r.authType == "secret") {
                    gd_.respond(&pending_);
                    wipe(pending_);
                    havePending_ = false;
                } else {   // a question for the person: shown in the field
                    std::string q = trim(r.authMessage);
                    while (!q.empty() && q.back() == ':') q.pop_back();
                    std::string lower = q;
                    for (auto& c : lower) c = (char)tolower((unsigned char)c);
                    prompt_ = lower == "password" ? "" : q;
                    promptVisible_ = r.authType == "visible";
                    waiting_ = true;
                    phase_ = Phase::Typing;
                    wipe(text_);
                }
            } else {   // info / error: shown, then on
                message_ = trim(r.authMessage);
                gd_.respond(nullptr);
            }
        } else if (r.type == "success") {
            if (kind == greeter::Req::Start) {
                leave();
            } else {   // authenticated: the session is set up and starts once we are gone
                std::vector<std::string> cmd = splitWords(cfg_.session);
                std::vector<std::string> env =
                    {"VELOCITY_LOGIN_INTRO=1", "XDG_SESSION_TYPE=wayland", "XDG_SESSION_DESKTOP=velocityos",
                                                "XDG_CURRENT_DESKTOP=VelocityOS"};
                if (!gd_.startSession(cmd, env)) failed(tr("Can't reach the login service (greetd)."));
            }
        } else {   // error
            bool wrong = r.errorType == "auth_error";
            cancel();
            failed(wrong ? std::string() : r.description.empty() ? tr("You can't log in right now.") : r.description);
        }
    }
    if (!alive) {
        dpy_.unwatch(gdFd_);
        gdFd_ = -1;
        conv_ = waiting_ = false;
        if (phase_ != Phase::Leaving) failed(tr("The login service stopped."));
    }
    if (main_) main_->surf->requestRedraw();
}

void Greeter::leave() {
    phase_ = Phase::Leaving;
    leaveT0_ = now();
    hover_.clear();
    // who logged in comes first next time
    if (std::string f = lastUserFile(); !f.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(f).parent_path(), ec);
        std::ofstream(f) << (sel_ == -2 ? otherName_ : who() ? who()->name : "") << "\n";
    }
    redrawAll();
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    if (getenv("VELOCITY_GREETER_SHOT")) signal(SIGUSR1, [](int) { gShot = 1; });
    Greeter g;
    return g.run(argc, argv);
}
