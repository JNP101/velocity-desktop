// velocity-settings: System Settings. Every pane reads and changes the real
// machine through sphere/system.h (NetworkManager, BlueZ, UPower, logind,
// PulseAudio/PipeWire, systemd, AccountsService, GSettings...); the shell's
// own options (dock, menu bar) live in ~/.config/velocityos/settings.conf.
// Layout: a page is a list of groups of
// rows (value, switch, pop-up menu, slider, link, button), and links push
// sub-pages with a back button.
//   velocity-settings [wifi | bluetooth | network | battery | general | about | storage | datetime | login | language |
//                    accessibility | appearance | controlcenter | dock | displays | wallpaper | notifications |
//                    sound | focus | lock | privacy | users | keyboard | mouse | trackpad | printers |
//                    softwareupdate | mirrors]
//   velocity-settings privacy camera | microphone | location | screenshot | background | speakers |
//                   notification | disks     (what was allowed in the "Allow … ?" dialogs)
//   velocity-settings settings://PANE[/SUB...]   the same as a link (settings://privacy/camera,
//                   settings://general/about); xdg-open settings://... comes here too
// One window: launched again while open, it shows the page in the window that is open and ends.
#include "sphere/app.h"
#include "sphere/fonts.h"
#include "sphere/sysinfo.h"
#include "sphere/version.h"
#include "sphere/system.h"
#include "sphere/wallpaper.h"

#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <fstream>
#include <functional>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <map>
#include <tuple>
#include <sstream>
#include <sys/utsname.h>
#include "updates.h"
#include "mirrors.h"
#include "appaccess.h"
#include "boot.h"
#include "sysimage.h"
#include "sphere/appindex.h"
#include "sphere/keyboard.h"
#include "sphere/permissions.h"
#include "sphere/firewall.h"

using namespace sphere;
using namespace text;
namespace S = sphere::sys;

namespace {

// ================================================================ model
enum class Kind { Value, Toggle, Popup, Slider, Link, Button, Check, Custom };

struct Row {
    Kind kind = Kind::Value;
    std::string label, detail, value;
    std::string icon;                     // leading tile symbol ("" = none)
    Color tile = Color::rgb(142, 142, 147);
    std::string image;                    // leading picture instead of a tile (avatar)
    std::vector<std::string> trail;       // small symbols before the control (lock, signal)
    bool busy = false;                    // a spinner before the control (searching, loading)
    bool on = false;
    std::function<void(bool)> toggle;
    std::vector<std::string> options;
    int sel = -1;
    std::function<void(int)> choose;
    float f = 0;                          // slider 0..1
    float limit = -1;                     // slider: a red mark here, the fill past it red (volume over 100%)
    std::function<void(float)> slide;
    std::string symL, symR;
    std::function<void()> act;            // Link, Button, Check
    std::string button;                   // Button caption ("…" on a Link: a "more" button)
    bool enabled = true, danger = false;
    bool primary = false;                 // Button: the accent-coloured default button
    float height = 0;                     // Custom
    std::function<void(ui::Node&)> custom;
};
struct Group {
    std::string title, subtitle;
    std::vector<Row> rows;
    bool busy = false;   // a spinner by the title (looking for networks, devices)
};
struct Page {
    std::vector<Group> groups;
    std::string heroTitle, heroText, heroIcon;   // big icon + text above the groups
    Color heroTile;
};
using Builder = std::function<Page()>;

Row value(std::string l, std::string v) { Row r; r.label = std::move(l); r.value = std::move(v); return r; }
Row toggle(std::string l, bool on, std::function<void(bool)> f, std::string detail = "") {
    Row r; r.kind = Kind::Toggle; r.label = std::move(l); r.on = on; r.toggle = std::move(f); r.detail = std::move(detail);
    return r;
}
Row popup(std::string l, std::vector<std::string> opts, int sel, std::function<void(int)> f) {
    Row r; r.kind = Kind::Popup; r.label = std::move(l); r.options = std::move(opts); r.sel = sel; r.choose = std::move(f);
    return r;
}
Row slider(std::string l, float v, std::function<void(float)> f, std::string symL = "", std::string symR = "") {
    Row r; r.kind = Kind::Slider; r.label = std::move(l); r.f = std::clamp(v, 0.f, 1.f); r.slide = std::move(f);
    r.symL = std::move(symL); r.symR = std::move(symR);
    return r;
}
Row link(std::string l, std::function<void()> f, std::string v = "") {
    Row r; r.kind = Kind::Link; r.label = std::move(l); r.act = std::move(f); r.value = std::move(v);
    return r;
}
Row button(std::string l, std::string caption, std::function<void()> f) {
    Row r; r.kind = Kind::Button; r.label = std::move(l); r.button = std::move(caption); r.act = std::move(f);
    return r;
}
Row check(std::string l, bool on, std::function<void()> f) {
    Row r; r.kind = Kind::Check; r.label = std::move(l); r.on = on; r.act = std::move(f);
    return r;
}
Row withIcon(Row r, std::string sym, Color c) { r.icon = std::move(sym); r.tile = c; return r; }
Row withDetail(Row r, std::string d) { r.detail = std::move(d); return r; }

const Color cBlue = Color::rgb(10, 122, 255), cGray = Color::rgb(142, 142, 147), cGreen = Color::rgb(52, 199, 89),
            cRed = Color::rgb(255, 59, 48), cPink = Color::rgb(255, 55, 95), cIndigo = Color::rgb(94, 92, 230),
            cTeal = Color::rgb(48, 176, 199), cOrange = Color::rgb(255, 149, 0), cPurple = Color::rgb(175, 82, 222),
            cBlack = Color::rgb(28, 28, 30);
// Privacy & Security ▸ Allowed Access: each kind's colour (as on the shell's "Allow … ?" dialog)
Color accessTint(const std::string& id) {
    if (id == "camera") return cGreen;
    if (id == "microphone") return cOrange;
    if (id == "screenshot") return cPurple;
    if (id == "background") return cIndigo;
    if (id == "speakers") return cPink;
    if (id == "notification") return cRed;
    return cBlue;
}

Color lighter(Color c) {
    return Color{std::min(1.f, c.r * 1.15f + 0.04f), std::min(1.f, c.g * 1.15f + 0.04f), std::min(1.f, c.b * 1.15f + 0.04f), c.a};
}

// ---------------------------------------------------------- formatting
std::string bytes(uint64_t b) {
    char s[32];
    double g = b / 1e9;
    if (g >= 1000) snprintf(s, sizeof s, "%.2f TB", g / 1000);
    else if (g >= 10) snprintf(s, sizeof s, "%.0f GB", g);
    else snprintf(s, sizeof s, "%.1f GB", g);
    return s;
}
std::string duration(int64_t sec) {
    if (sec <= 0) return "";
    char s[32];
    snprintf(s, sizeof s, "%lld:%02lld", (long long)(sec / 3600), (long long)(sec % 3600 / 60));
    return s;
}
std::string pct(float v) { return std::to_string((int)std::lround(v)) + "%"; }
std::string cap(std::string s) {
    if (!s.empty()) s[0] = (char)toupper((unsigned char)s[0]);
    for (auto& c : s) if (c == '-' || c == '_') c = ' ';
    return s;
}
// durations in pop-up menus
std::string seconds(int n) { return trn("%1 second", "%1 seconds", n); }
std::string minutes(int n) { return trn("%1 minute", "%1 minutes", n); }
std::string hours(int n) { return trn("%1 hour", "%1 hours", n); }
std::string days(int n) { return trn("%1 day", "%1 days", n); }
// hostnamectl's chassis ("laptop") in words
std::string chassisName(const std::string& c) {
    static const std::map<std::string, const char*> names = {
        {"desktop", N_("Desktop Computer")}, {"laptop", N_("Laptop")}, {"convertible", N_("Convertible")},
        {"server", N_("Server")}, {"tablet", N_("Tablet")}, {"handset", N_("Handset")}, {"watch", N_("Watch")},
        {"embedded", N_("Embedded")}, {"vm", N_("Virtual Machine")}, {"container", N_("Container")}};
    auto it = names.find(c);
    return it != names.end() ? tr(it->second) : cap(c);
}
bool serviceActive(const char* unit) {
    std::string r = sysinfo::runCommand("/", std::string("systemctl is-active ") + unit + " 2>/dev/null");
    return r.rfind("active", 0) == 0;
}

// GSettings shorthands
constexpr const char* IFACE = "org.gnome.desktop.interface";
constexpr const char* POWER = "org.gnome.settings-daemon.plugins.power";
constexpr const char* COLOR = "org.gnome.settings-daemon.plugins.color";
constexpr const char* PRIV = "org.gnome.desktop.privacy";
constexpr const char* MOUSE = "org.gnome.desktop.peripherals.mouse";
constexpr const char* TOUCH = "org.gnome.desktop.peripherals.touchpad";
constexpr const char* KBD = "org.gnome.desktop.peripherals.keyboard";
constexpr const char* A11Y = "org.gnome.desktop.a11y.applications";
constexpr const char* A11YK = "org.gnome.desktop.a11y.keyboard";
constexpr const char* NOTIF = "org.gnome.desktop.notifications";
constexpr const char* BG = "org.gnome.desktop.background";
constexpr const char* WM = "org.gnome.desktop.wm.preferences";
constexpr const char* LOCK = "org.gnome.desktop.lockdown";
constexpr const char* SAVER = "org.gnome.desktop.screensaver";
constexpr const char* SOUND = "org.gnome.desktop.sound";
// the time of day as the clock shows it (12- or 24-hour, the "clock-format" setting)
bool clock12() { return S::gsString(IFACE, "clock-format") == "12h"; }
std::string clockTime(const std::tm& t) { return i18n::strftime(clock12() ? "%-I:%M %p" : "%H:%M", t); }

// a GSettings switch row (dimmed when the key doesn't exist here)
Row gsToggle(const std::string& l, const char* schema, const char* key, bool invert = false, std::string detail = "") {
    Row r = toggle(l, S::gsBool(schema, key) != invert, [schema, key, invert](bool v) { S::gsSetBool(schema, key, v != invert); },
                   std::move(detail));
    r.enabled = S::gsHas(schema, key);
    return r;
}
// pop-up over an enum/string key, with display names
Row gsEnum(const std::string& l, const char* schema, const char* key, std::vector<std::pair<std::string, std::string>> vals) {
    std::string cur = S::gsString(schema, key);
    std::vector<std::string> names;
    int sel = -1;
    for (size_t i = 0; i < vals.size(); i++) {
        names.push_back(vals[i].second);
        if (vals[i].first == cur) sel = (int)i;
    }
    Row r = popup(l, names, sel, [schema, key, vals](int i) { S::gsSetString(schema, key, vals[i].first); });
    r.enabled = S::gsHas(schema, key);
    return r;
}
// pop-up over an integer key (seconds, pixels...)
Row gsIntChoice(const std::string& l, const char* schema, const char* key, std::vector<std::pair<int, std::string>> vals) {
    const int none = -123456;
    int cur = S::gsInt(schema, key, none);
    std::vector<std::string> names;
    int sel = -1;
    for (size_t i = 0; i < vals.size(); i++) {
        names.push_back(vals[i].second);
        if (vals[i].first == cur) sel = (int)i;
    }
    if (sel < 0 && cur != none) {   // a value set elsewhere
        names.push_back(std::to_string(cur));
        vals.push_back({cur, names.back()});
        sel = (int)names.size() - 1;
    }
    Row r = popup(l, names, sel, [schema, key, vals](int i) { S::gsSetInt(schema, key, vals[i].first); });
    r.enabled = S::gsHas(schema, key);
    return r;
}

// =============================================================== panes
// name: English, translated where it is shown; key: the id for `velocity-settings <key>`
struct Pane { const char* name; const char* key; const char* sym; Color tile; int group; };
const std::vector<Pane>& panes() {
    static const std::vector<Pane> p = {
        {N_("Wi-Fi"), "wifi", "wifi", cBlue, 0},
        {N_("Bluetooth"), "bluetooth", "bluetooth", cBlue, 0},
        {N_("Network"), "network", "network", cBlue, 0},
        {N_("Firewall"), "firewall", "shield.fill", cRed, 0},
        {N_("Battery"), "battery", "battery.100percent", cGreen, 0},
        {N_("General"), "general", "gearshape.fill", cGray, 1},
        {N_("Accessibility"), "accessibility", "accessibility", cBlue, 1},
        {N_("Appearance"), "appearance", "circle.lefthalf.filled", cBlack, 1},
        {N_("Control Center"), "controlcenter", "switch.2", cGray, 1},
        {N_("Desktop & Dock"), "dock", "dock.rectangle", cBlack, 1},
        {N_("Displays"), "displays", "sun.max.fill", cBlue, 1},
        {N_("Wallpaper"), "wallpaper", "camera.macro", cTeal, 1},
        {N_("Notifications"), "notifications", "bell.badge.fill", cRed, 2},
        {N_("Sound"), "sound", "speaker.wave.3.fill", cPink, 2},
        {N_("Focus"), "focus", "moon.fill", cIndigo, 2},
        {N_("Lock Screen"), "lock", "lock.fill", cBlack, 3},
        {N_("Privacy & Security"), "privacy", "hand.raised.fill", cBlue, 3},
        {N_("Users & Groups"), "users", "person.2.fill", cBlue, 3},
        {N_("Keyboard"), "keyboard", "keyboard.fill", cGray, 4},
        {N_("Mouse"), "mouse", "computermouse.fill", cGray, 4},
        {N_("Trackpad"), "trackpad", "rectangle.and.hand.point.up.left.fill", cGray, 4},
        {N_("Printers & Scanners"), "printers", "printer.fill", cGray, 4},
    };
    return p;
}
// What the sidebar's Search finds: the panes by their names and these words, and the pages inside
// General by name (sub). The words are translated too (both the English and the user's language match).
struct Topic { const char* pane; const char* sub; const char* title; const char* words; };
const std::vector<Topic>& topics() {
    static const std::vector<Topic> t = {
        {"wifi", "", nullptr, N_("wireless network internet hotspot password ssid airport")},
        {"bluetooth", "", nullptr, N_("devices pair headphones speaker keyboard mouse controller")},
        {"network", "", nullptr, N_("ethernet wired vpn wireguard openvpn proxy ip address dns network drives")},
        {"firewall", "", nullptr, N_("ufw ports incoming connections block allow security network")},
        {"battery", "", nullptr, N_("power energy charging low power mode sleep")},
        {"general", "", nullptr, N_("system computer")},
        {"general", "about", N_("About"), N_("computer name hostname version serial memory processor graphics model")},
        {"general", "softwareupdate", N_("Software Update"), N_("upgrade updates packages download server mirror")},
        {"general", "storage", N_("Storage"), N_("disk space free used capacity")},
        {"general", "login", N_("Login Items"), N_("startup autostart open at login apps")},
        {"general", "boot", N_("Boot Manager"), N_("grub boot menu startup kernel parameters modules driver blacklist timeout default entry dual boot")},
        {"general", "defaultapps", N_("Default Apps"), N_("default browser web email mail open with file types pictures music videos pdf text editor")},
        {"general", "language", N_("Language & Region"), N_("language thai english region format input sources keyboard layout")},
        {"general", "datetime", N_("Date & Time"), N_("clock time zone 24-hour date")},
        {"general", "sharing", N_("Sharing"), N_("file sharing remote login ssh screen sharing samba hostname nearby send files")},
        {"accessibility", "", nullptr, N_("reduce motion transparency zoom contrast larger text vision")},
        {"appearance", "", nullptr, N_("dark mode light mode accent color highlight theme glass transparency font fonts typeface")},
        {"controlcenter", "", nullptr, N_("menu bar status items modules")},
        {"dock", "", nullptr, N_("desktop dock magnification hide minimize hot corners windows")},
        {"displays", "", nullptr, N_("monitor screen resolution brightness night shift scale refresh rate graphics renderer gpu nvidia touch screen")},
        {"wallpaper", "", nullptr, N_("background picture desktop image photo")},
        {"notifications", "", nullptr, N_("alerts banners badges")},
        {"sound", "", nullptr, N_("volume output input microphone speakers headphones alert sound")},
        {"focus", "", nullptr, N_("do not disturb silence")},
        {"lock", "", nullptr, N_("screen saver require password login window lock")},
        {"privacy", "", nullptr, N_("permissions camera microphone location files disks security")},
        {"privacy", "disks", N_("Disks"), N_("external disks usb drives allow")},
        {"users", "", nullptr, N_("accounts user administrator password guest login group")},
        {"keyboard", "", nullptr, N_("shortcuts key repeat layout input sources typing")},
        {"mouse", "", nullptr, N_("pointer tracking speed scrolling natural")},
        {"trackpad", "", nullptr, N_("tap to click gestures scrolling natural touch")},
        {"printers", "", nullptr, N_("print printer scanner cups")},
    };
    return t;
}

int paneIndex(const std::string& key) {
    for (size_t i = 0; i < panes().size(); i++)
        if (key == panes()[i].key) return (int)i;
    return -1;
}

// rescanned each time the Wallpaper pane opens, so pictures saved meanwhile show up
std::vector<std::string>& wallpapers() {
    static std::vector<std::string> w = S::wallpaperChoices();
    return w;
}
void rescanWallpapers() { wallpapers() = S::wallpaperChoices(); }

// settings://PANE[/SUB[/MORE]] (or settings:PANE/SUB): the words the app takes on its command line,
// e.g. settings://privacy/camera = privacy camera, settings://general/about = about
std::vector<std::string> linkWords(const std::vector<std::string>& args) {
    if (args.empty() || args[0].rfind("settings:", 0) != 0) return args;
    std::string p = args[0].substr(9);
    if (auto q = p.find_first_of("?#"); q != std::string::npos) p.resize(q);
    std::vector<std::string> out;
    std::string w;
    auto flush = [&] {
        if (!w.empty()) out.push_back(w);
        w.clear();
    };
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i] == '/') flush();
        else if (p[i] == '%' && i + 2 < p.size() && isxdigit((unsigned char)p[i + 1]) && isxdigit((unsigned char)p[i + 2])) {
            w += (char)strtol(p.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else w += p[i];
    }
    flush();
    if (out.size() > 1 && out[0] == "general") out.erase(out.begin());   // general/about: About is one of General's pages
    out.insert(out.end(), args.begin() + 1, args.end());
    return out;
}

// =============================================================== the app
class SystemSettings : public App {
public:
    SystemSettings() : App(*findApp("settings"), 801, 625) {}
    // the socket other launches hand their page to (see main): this window shows it, not a second one
    void takeLinks(int fd) { linksFd_ = fd; }

protected:
    void started(const std::vector<std::string>& args) override;
    std::vector<Menu> menus() override {
        std::vector<MenuEntry> view = {{tr("Back"), "⌘[", 1, false, stack_.size() < 2}, {tr("Forward"), "⌘]", 2, false, forward_.empty()},
                                       separator(), {tr("Search"), "⌘F", 3}, separator()};
        for (size_t i = 0; i < panes().size(); i++) {
            if (i && panes()[i].group != panes()[i - 1].group) view.push_back(separator());
            view.push_back({tr(panes()[i].name), "", 100 + (int)i});
        }
        return {{tr("Edit"), {{tr("Undo"), "⌘Z", 0, false, true}, {tr("Copy"), "⌘C", 0, false, true}, {tr("Paste"), "⌘V", 0, false, true}}},
                {trc("menu", "View"), view}};
    }
    void action(int id) override {
        if (id >= 100 && id < 100 + (int)panes().size()) openPane(id - 100);
        else if (id == 1) back();
        else if (id == 2) fwd();
        else if (id == 3) {   // to the sidebar's Search field
            searching_ = true;
            query_.set(query_.text, 0, query_.text.size());
            caretT0_ = now();
            redraw();
        }
    }
    void click(const std::string& part, bool) override;
    void drag(float x, float y) override;
    bool touchScrolls(const std::string& hit, float dx, float dy) override {
        if (hit == "arr") return false;   // a screen in Displays' arrangement moves any way
        return App::touchScrolls(hit, dx, dy);
    }
    void release() override {
        if (drag_ == "arr") dropScreen();
        if (!drag_.empty()) { drag_.clear(); refreshArea(); }
    }
    void scroll(const std::string& hit, float dy) override {
        if (popup_.open) {   // long menus scroll
            popupScroll_ = std::clamp(popupScroll_ + dy * 2.5f, 0.f, popupMax_);
            redraw();
            return;
        }
        if (sheet_.open) return;
        if (hit == "side" || hit.rfind("set:", 0) == 0) sideScroll_ = std::clamp(sideScroll_ + dy * 2.5f, 0.f, sideMax_);
        else scroll_ = std::clamp(scroll_ + dy * 2.5f, 0.f, contentMax_);
        redraw();
    }
    bool key(const platform::InputEvent& e) override;
    void tick() override;
    void settingsChanged() override { redraw(); }
    // the page titles are kept in English (stack_): the window's title again in the new language
    void languageChanged() override {
        if (!stack_.empty()) setTitle(shown(stack_.back()));
    }
    void build(ui::Node& root, bool focused) override;

private:
    // ---- navigation
    // title: English, translated when shown; raw: a name as it is (a network's, a device's)
    struct Level { std::string title; Builder build; float scroll = 0; bool raw = false; };
    static std::string shown(const Level& l) { return l.raw ? l.title : tr(l.title); }
    void openPane(int i);
    Group glassGroup();   // Appearance > Glass
    Page advancedAppearance();                 // Appearance > Advanced: fonts
    Page fontList(int which);                  // 0 International, 1 Thai, 2 CJK, 3 monospaced
    void setFonts(const sphere::fonts::Prefs& p);   // saved, here at once, everywhere else
    void push(const std::string& title, Builder b, bool raw = false);
    void back();
    void fwd();
    Page current() { return stack_.empty() ? Page{} : stack_.back().build(); }
    Row* findRow(const std::string& id);
    void refreshArea();

    // ---- alerts (text entry: ask(), the toolkit's text input dialog)
    struct Sheet {
        bool open = false;
        std::string title, message, ok;
        std::function<void()> done;
        bool risky = false;      // a warning: Cancel is the default button (Return), the other only a click
    };
    // a warning with Cancel and `ok`; done() only if the user clicks `ok`
    void confirm(std::string title, std::string msg, std::string ok, std::function<void()> done) {
        sheet_ = Sheet{true, std::move(title), std::move(msg), std::move(ok), std::move(done)};
        sheet_.risky = true;
        redraw();
    }
    // volume above 100% (up to 200%): the switch in Sound, shared with the shell through settings.conf
    float maxVolume() { return settings().flag("sound.overamplify") ? 2.f : 1.f; }
    void setOveramplify(bool on);
    // a password typed again: why it won't do (" ": not yet, and nothing to say while it may still become it)
    static std::string sameAgain(const std::string& again, const std::string& first) {
        if (again == first) return "";
        return again.size() < first.size() && first.compare(0, again.size(), again) == 0 ? " " : tr("The passwords don't match.");
    }
    // one line of text (the current value starts selected); check: why the answer won't do yet ("" = it will)
    void ask(std::string title, std::string msg, std::string ok, bool password, std::function<void(const std::string&)> done,
             std::string prefill = "", std::function<std::string(const std::string&)> check = {}) {
        TextQuestion q;
        q.title = std::move(title);
        q.message = std::move(msg);
        q.ok = std::move(ok);
        q.secure = password;
        q.initial = std::move(prefill);
        q.done = std::move(done);
        q.check = std::move(check);
        askText(std::move(q));
    }
    // the desktop's file chooser, else zenity (filter: its "--file-filter" value, "" = all files)
    bool openFile(const std::string& title, const std::vector<std::string>& mimes, const std::string& folder,
                  const std::string& filter, std::function<void(std::vector<std::string>)> take);
    std::string pickResult_;   // zenity fallback: the file its answer lands in
    std::function<void(std::vector<std::string>)> pickTake_;
    void alert(std::string title, std::string msg) {
        sheet_ = Sheet{true, std::move(title), std::move(msg), tr("OK"), nullptr};
        redraw();
    }
    void rename();

    // ---- pop-up menus
    struct Popup { bool open = false; std::string row; std::vector<std::string> options; int sel = -1; Rect anchor; };

    // ---- page builders
    Builder paneBuilder(int i);
    Page wifiPage();
    Page wifiDetail(const std::string& ssid);
    void joinWifi(const S::WifiNet& n);
    Page bluetoothPage();
    Page networkPage();
    Group vpnGroup();
    Page vpnDetail(const std::string& path);
    Page addVpnPage();
    Page wireguardForm();
    Page vpnForm(const std::string& plugin);
    void connectVpn(const S::Vpn& v);
    void askVpnLogin(const S::Vpn& v, std::function<void()> then);
    void importVpn();
    void vpnCreated(bool ok, const std::string& err);
    S::WireGuardConf wgDraft_;
    S::VpnSettings vpnDraft_;
    std::string vpnWatch_;     // the VPN being connected: an alert if it ends up down
    float vpnWatchT_ = 0;
    bool vpnWatchSeen_ = false;   // it was seen connecting (or up) since
    Page batteryPage();
    int battRange_ = 0;   // Battery's usage: 0 the last 24 hours, 1 the last 7 days
    void batteryUsage(Page& p);
    // Firewall (ufw through sphere::fw): what listens is read again every few seconds
    Page firewallPage();
    void firewallDone(bool ok, const std::string& err, const std::string& what);
    void addFirewallRule();
    std::vector<sphere::fw::Listener> fwListeners_;
    float fwListenAt_ = -100;
    bool fwBusy_ = false;
    Row barChart(struct BarChart c);
    Page generalPage();
    Page about();
    Page softwareUpdate();
    Page systemUpdate();   // Velocity OS's read-only System (sysimage.h)
    void openSystemUpdate() {
        push(N_("Software Update"), [this] { return systemUpdate(); });
        sysimage::refresh();
    }
    bool installWhenListed_ = false;
    Page updateLog();
    Page allUpdates();
    Row updateRow(const upd::Pkg& k);
    Page downloadServer();
    void openDownloadServer();
    Page storage();
    Page loginItems();
    Page defaultApps();
    Page bootManager();
    Page bootKernels();
    Page bootModules();
    Page moduleDetail(const std::string& name);
    Page bootItems();
    Page bootItemEdit();
    Page bootEntry(const std::string& value);
    boot::Item itemDraft_;   // the boot item being edited: saved only with Save
    bool itemIsNew_ = false;
    std::function<void()> pendingItems_;   // a boot item change waiting for the one before it
    void editItem(boot::Item it, bool isNew);
    void backToItems() {   // from an item (and the entry it was copied from) to the list of them
        do back();
        while (stack_.size() > 1 && stack_.back().title != "Boot Items");
    }
    void saveItems(const std::vector<boot::Item>& items, bool first, const char* doing) {
        bootChange(boot::itemsArgs(items, first), doing);
    }
    void openBootManager();
    void bootChange(std::vector<std::string> args, const char* doing);
    void bootGrub(std::vector<std::string> args) {   // KEY VALUE...: GRUB's settings, then the menu made again
        args.insert(args.begin(), "grub");
        bootChange(std::move(args), N_("Updating the boot menu…"));
    }
    Page language();
    void setLanguage(const std::string& code);
    Page dateTime();
    Page timezonePicker();
    // input sources (Keyboard, Language & Region): the list, adding by language, the switching shortcut
    Group inputSourcesGroup();
    Page addSourceLanguages();
    Page addSourceLayouts(const std::string& lang);
    void setSources(const std::vector<kbd::Source>& s);
    // Region: every locale; its formats; generating one that isn't installed
    Page regionPicker();
    bool installingLocale_ = false;
    Page sharing();
    Page accessibility();
    Page appearance();
    Page controlCenter();
    Row batteryPercentRow(const std::string& label);
    Page dock();
    Page displays();
    void graphicsGroup(Page& p);
    float graphicsAt_ = -1;   // the compositor answers a change of graphics: read it again then
    void changeDisplay(const S::DisplayChange& c);
    // the screens drawn where they are, with their wallpapers: dragged to arrange them (Displays), or
    // clicked to pick the one a wallpaper is for (Wallpaper)
    Row arrangement(bool forWallpaper);
    struct ArrScreen { std::string connector; Rect r; };   // r: on the window
    std::vector<ArrScreen> arrShown_;
    float arrK_ = 1, arrOX_ = 0, arrOY_ = 0;               // layout px -> window: x * k + ox
    std::string arrDrag_;                                  // the screen being dragged
    float arrGrabX_ = 0, arrGrabY_ = 0, arrX_ = 0, arrY_ = 0, arrDownX_ = 0, arrDownY_ = 0;   // layout px
    bool arrMoved_ = false;
    void dropScreen();
    std::string wallScreen_;                               // Wallpaper: the screen it's for ("" = every screen)
    Page wallpaper();
    void chooseWallpaper();
    void useWallpaper(const std::string& path);
    Page notifications();
    Page sound();
    Page focus();
    Page lockScreen();
    Page privacy();
    Page accessPage(const appaccess::Kind& k);
    Page disksPage();
    Page usersPage();
    // Users & Groups: administrator changes behind a lock (polkit's user-administration, kept a few minutes)
    bool usersUnlocked_ = false, usersAsked_ = false, usersBusy_ = false;
    void unlockUsers(bool on);
    Page userDetail(const std::string& login);
    Page addUserPage();
    struct UserDraft {
        std::string name, login, password;
        bool admin = false, loginTyped = false;
    } userDraft_;
    bool keepHome_ = true;
    // after a change: an alert when it failed (title says what), the page drawn again
    void userDone(bool ok, const std::string& err, const std::string& failTitle);
    Page keyboard();
    Page mouse();
    Page trackpad();
    Page printersPage();

    // ---- drawing
    void drawRow(ui::Node& box, const Row& r, const std::string& id, bool last, float width);
    void tile(const Rect& f, float rad, Color c, const std::string& sym, float margin);
    void smallSwitch(const Rect& f, bool on, bool enabled);
    void buildPopup(ui::Node& root);
    void buildSheet(ui::Node& root);

    int pane_ = 0;
    std::vector<Level> stack_, forward_;
    Page cached_;
    float scroll_ = 0, contentMax_ = 0, sideScroll_ = 0, sideMax_ = 0, lastRefresh_ = 0, lastScan_ = -100;
    std::string drag_;
    std::map<std::string, Rect> sliderRects_, controlRects_;
    Popup popup_;
    Sheet sheet_;
    Presence sheetShown_;
    bool mirApplying_ = false;   // the mirrors' Apply is running under a progress dialog
    bool caretPhase_ = false;
    float caretT0_ = 0;   // the sheet field's caret blinks from here (the last key)
    // the sidebar's Search: the panes (and General's pages) whose names or words have the text
    sphere::TextEdit query_;
    bool searching_ = false;   // the field has the keyboard
    std::vector<int> found_;   // into topics()
    void search();
    void openTopic(int t);
    void openSub(const std::string& sub);
    void go(const std::vector<std::string>& words);   // to the page these words (or a settings:// link) name
    void linkArrived();
    int linksFd_ = -1;
    float popupScroll_ = 0, popupMax_ = 0;
    // Sharing: the services' state (systemctl, read again after 2 s), and whether an administrator unlocked them
    std::vector<S::Service> services_;
    float servicesAt_ = -100;
    bool sharingUnlocked_ = false, sharingAsked_ = false, sharingBusy_ = false;
    void unlockSharing(bool on);
};

// =========================================================== navigation
void SystemSettings::started(const std::vector<std::string>& args) {
    S::refresh();
    if (linksFd_ >= 0) watchFd(linksFd_, [this] { linkArrived(); });
    go(args);
}

// another launch of Settings (the menu bar, the Dock, an app, xdg-open settings://...): its page, here
void SystemSettings::linkArrived() {
    int c = accept4(linksFd_, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) return;
    std::string line;
    pollfd pf{c, POLLIN, 0};
    char buf[4096];
    while (line.find('\n') == std::string::npos && poll(&pf, 1, 500) > 0) {
        ssize_t n = recv(c, buf, sizeof buf, 0);
        if (n <= 0) break;
        line.append(buf, (size_t)n);
    }
    if (auto nl = line.find('\n'); nl != std::string::npos) {
        Msg m = ipcDecode(line.substr(0, nl));
        if (m.size() >= 2 && m[0] == "open") {
            static const char ok[] = "ok\n";
            (void)!send(c, ok, sizeof ok - 1, MSG_NOSIGNAL);
            activateWith(m[1]);
            // a question open (a password, a warning): it stays, over the page it was asked on
            if (!sheet_.open && !mirApplying_) {
                popup_.open = false;
                searching_ = false;
                go(std::vector<std::string>(m.begin() + 2, m.end()));
            }
            redraw();
        }
    }
    close(c);
}

void SystemSettings::go(const std::vector<std::string>& words) {
    std::vector<std::string> args = linkWords(words);
    int p = paneIndex("general");
    std::string sub;
    if (!args.empty()) {
        static const char* subs[] = {"about", "storage", "datetime", "login", "defaultapps", "boot", "language", "sharing", "softwareupdate", "mirrors"};
        for (const char* s : subs)
            if (args[0] == s) sub = s;
        if (int i = paneIndex(args[0]); sub.empty() && i >= 0) p = i;
    }
    openPane(p);
    if (sub == "softwareupdate" && sysimage::present()) {
        openSystemUpdate();
    } else if (sub == "softwareupdate") {
        push(N_("Software Update"), [this] { return softwareUpdate(); });
        upd::check(false);
        installWhenListed_ = args.size() > 1 && args[1] == "install";   // softwareupdate install: start installing (tests, faked)
    } else if (sub == "mirrors") {
        push(N_("Software Update"), [this] { return softwareUpdate(); });
        upd::check(false);
        openDownloadServer();
    } else if (!sub.empty()) {
        openSub(sub);
        if (sub == "boot" && args.size() > 1 && args[1] == "modules")   // boot modules [NAME]
            push(N_("Kernel Modules"), [this] { return bootModules(); });
        if (sub == "boot" && args.size() > 2 && args[1] == "modules") {
            std::string m = args[2];
            push(m, [this, m] { return moduleDetail(m); }, true);
        }
        if (sub == "boot" && args.size() > 1 && args[1] == "items")   // boot items
            push(N_("Boot Items"), [this] { return bootItems(); });
    } else if (!args.empty() && args[0] == "fonts") {   // Appearance > Advanced
        openPane(paneIndex("appearance"));
        push(N_("Advanced"), [this] { return advancedAppearance(); });
    } else if (args.size() > 1 && args[0] == "privacy") {   // privacy camera | microphone | ... | disks
        if (args[1] == "disks") push(N_("Disks"), [this] { return disksPage(); });
        for (const auto& k : appaccess::kinds())
            if (args[1] == k.id) push(k.label, [this, k] { return accessPage(k); });
    }
}

// a page inside General (or Privacy's Disks), over the pane already open
void SystemSettings::openSub(const std::string& sub) {
    if (sub == "about") push(N_("About"), [this] { return about(); });
    else if (sub == "storage") push(N_("Storage"), [this] { return storage(); });
    else if (sub == "datetime") push(N_("Date & Time"), [this] { return dateTime(); });
    else if (sub == "login") push(N_("Login Items"), [this] { return loginItems(); });
    else if (sub == "defaultapps") push(N_("Default Apps"), [this] { return defaultApps(); });
    else if (sub == "boot") openBootManager();
    else if (sub == "language") push(N_("Language & Region"), [this] { return language(); });
    else if (sub == "sharing") push(N_("Sharing"), [this] { return sharing(); });
    else if (sub == "disks") push(N_("Disks"), [this] { return disksPage(); });
    else if (sub == "softwareupdate") {
        push(N_("Software Update"), [this] { return softwareUpdate(); });
        if (upd::status().state == upd::State::Idle) upd::check(false);
    }
}

void SystemSettings::search() {
    found_.clear();
    std::string q = query_.text;
    for (auto& c : q) c = (char)tolower((unsigned char)c);
    while (!q.empty() && q.back() == ' ') q.pop_back();
    while (!q.empty() && q.front() == ' ') q.erase(0, 1);
    if (q.empty()) return;
    auto has = [&](std::string s) {
        for (auto& c : s) c = (char)tolower((unsigned char)c);
        return s.find(q) != std::string::npos;
    };
    const auto& T = topics();
    for (size_t i = 0; i < T.size(); i++) {
        const Topic& t = T[i];
        int pi = paneIndex(t.pane);
        if (pi < 0) continue;
        bool hit = has(t.words) || has(tr(t.words));
        if (t.title) hit = hit || has(t.title) || has(tr(t.title));
        else hit = hit || has(panes()[pi].name) || has(tr(panes()[pi].name)) || has(t.pane);
        if (hit) found_.push_back((int)i);
    }
}

void SystemSettings::openTopic(int ti) {
    const auto& T = topics();
    if (ti < 0 || ti >= (int)T.size()) return;
    openPane(paneIndex(T[ti].pane));
    if (*T[ti].sub) openSub(T[ti].sub);
}

void SystemSettings::openPane(int i) {
    int bt = paneIndex("bluetooth");
    if (pane_ == bt && i != bt) S::setBluetoothDiscovering(false);
    pane_ = std::clamp(i, 0, (int)panes().size() - 1);
    stack_.clear();
    stack_.push_back({panes()[pane_].name, paneBuilder(pane_)});   // English: shown()
    forward_.clear();
    scroll_ = 0;
    popup_.open = false;
    refreshArea();
    std::string k = panes()[pane_].key;
    if (k == "wifi") { S::wifiScan(); lastScan_ = now(); }
    if (k == "wallpaper") rescanWallpapers();
    if (k == "printers") S::refreshPrinters();   // (lpstat: not at start, it takes a second)
    if (k == "firewall") {   // the rules: through the helper (no password for the person at the computer)
        fwListenAt_ = -100;
        sphere::fw::refresh([this] { redraw(); });
    }
    if (k == "bluetooth" && S::bluetooth().powered) S::setBluetoothDiscovering(true);
    setTitle(tr(panes()[pane_].name));
    redraw();
}
void SystemSettings::push(const std::string& title, Builder b, bool raw) {
    stack_.back().scroll = scroll_;
    stack_.push_back({title, std::move(b), 0, raw});
    forward_.clear();
    scroll_ = 0;
    setTitle(shown(stack_.back()));
    redraw();
}
void SystemSettings::back() {
    if (stack_.size() < 2) return;
    forward_.push_back(stack_.back());
    stack_.pop_back();
    scroll_ = stack_.back().scroll;
    setTitle(shown(stack_.back()));
    redraw();
}
void SystemSettings::fwd() {
    if (forward_.empty()) return;
    stack_.back().scroll = scroll_;
    stack_.push_back(forward_.back());
    forward_.pop_back();
    scroll_ = 0;
    setTitle(shown(stack_.back()));
    redraw();
}
Row* SystemSettings::findRow(const std::string& id) {
    int g = -1, r = -1;
    if (sscanf(id.c_str(), "%d:%d", &g, &r) != 2) return nullptr;
    cached_ = current();
    if (g < 0 || g >= (int)cached_.groups.size() || r < 0 || r >= (int)cached_.groups[g].rows.size()) return nullptr;
    return &cached_.groups[g].rows[r];
}
void SystemSettings::setOveramplify(bool on) {
    settings().setFlag("sound.overamplify", on);
    saveSettings();   // the shell's Control Center and volume keys follow
    S::gsSetBool(SOUND, "allow-volume-above-100-percent", on);   // GNOME apps' own volume controls
    if (!on && S::audio().ok && S::audio().volume > 1.f) S::setVolume(1.f);   // back within 100%
    redraw();
}

void SystemSettings::refreshArea() {
    std::string k = panes()[pane_].key;
    if (k == "wifi" || k == "network") S::refreshNetwork();
    else if (k == "bluetooth") S::refreshBluetooth();
    else if (k == "battery") S::refreshPower();
    else if (k == "firewall") sphere::fw::refreshQuick();
    else if (k == "sound") S::refreshAudio();
    else if (k == "general") S::refreshMachine();
    else if (k == "displays") S::refreshMonitors();
    else if (k == "users" && !usersBusy_) S::refreshUsers();
    lastRefresh_ = now();
}

// =============================================================== builders
Builder SystemSettings::paneBuilder(int i) {
    using F = Page (SystemSettings::*)();
    static const std::map<std::string, F> m = {
        {"wifi", &SystemSettings::wifiPage}, {"bluetooth", &SystemSettings::bluetoothPage},
        {"network", &SystemSettings::networkPage}, {"battery", &SystemSettings::batteryPage},
        {"firewall", &SystemSettings::firewallPage},
        {"general", &SystemSettings::generalPage}, {"accessibility", &SystemSettings::accessibility},
        {"appearance", &SystemSettings::appearance}, {"controlcenter", &SystemSettings::controlCenter},
        {"dock", &SystemSettings::dock}, {"displays", &SystemSettings::displays},
        {"wallpaper", &SystemSettings::wallpaper}, {"notifications", &SystemSettings::notifications},
        {"sound", &SystemSettings::sound}, {"focus", &SystemSettings::focus}, {"lock", &SystemSettings::lockScreen},
        {"privacy", &SystemSettings::privacy}, {"users", &SystemSettings::usersPage},
        {"keyboard", &SystemSettings::keyboard}, {"mouse", &SystemSettings::mouse},
        {"trackpad", &SystemSettings::trackpad}, {"printers", &SystemSettings::printersPage}};
    F f = m.at(panes()[i].key);
    return [this, f] { return (this->*f)(); };
}

// ---------------------------------------------------------------- Wi-Fi
void SystemSettings::joinWifi(const S::WifiNet& n) {
    std::string ssid = n.ssid;
    auto done = [this, ssid](bool ok, const std::string& err) {
        if (!ok) alert(trf("Couldn't join “%1”", ssid), err.empty() ? tr("The network didn't accept the connection.") : err);
        redraw();
    };
    if (n.known || !n.secure) {
        S::wifiConnect(ssid, "", done);
        return;
    }
    ask(trf("The Wi-Fi network “%1” requires a password.", ssid), tr("Enter the password to join the network."), tr("Join"), true,
        [ssid, done](const std::string& pw) { S::wifiConnect(ssid, pw, done); });
}

Page SystemSettings::wifiPage() {
    const S::Wifi& w = S::wifi();
    Page p;
    p.heroTitle = tr("Wi-Fi");
    p.heroText = tr("Set up Wi-Fi to wirelessly connect this computer to the internet. Turn on Wi-Fi, then choose a network to join.");
    p.heroIcon = "wifi";
    p.heroTile = cBlue;
    if (!w.present) {
        p.groups.push_back({"", "", {value(tr("Wi-Fi"), tr("No Wi-Fi hardware installed"))}});
        return p;
    }
    Group g;
    g.rows.push_back(withIcon(toggle(tr("Wi-Fi"), w.enabled, [](bool v) { S::setWifiEnabled(v); }), "wifi", cBlue));
    if (w.enabled) {
        for (auto& n : w.nets)
            if (n.active) {
                Row r = link(n.ssid, [this, s = n.ssid] { push(s, [this, s] { return wifiDetail(s); }, true); });
                r.detail = tr("Connected");
                if (n.secure) r.trail.push_back("lock.fill");
                r.trail.push_back(sys::wifiSymbol(n.strength));
                g.rows.push_back(r);
            }
        if (w.connecting && w.current.empty()) {
            g.rows.push_back(value(tr("Connecting…"), ""));
            g.rows.back().busy = true;
        }
    }
    p.groups.push_back(g);
    if (!w.enabled) return p;

    Group known{tr("Known Networks")}, other{tr("Other Networks")};
    other.busy = S::wifiScanning();   // looking for networks: a spinner by the list
    for (auto& n : w.nets) {
        if (n.active) continue;
        Row r = link(n.ssid, [this, n] { joinWifi(n); });
        if (n.secure) r.trail.push_back("lock.fill");
        r.trail.push_back(sys::wifiSymbol(n.strength));
        r.value = n.strength >= 70 ? "" : n.strength >= 40 ? tr("Fair") : tr("Weak");
        (n.known ? known : other).rows.push_back(r);
    }
    if (!known.rows.empty()) p.groups.push_back(known);
    if (other.rows.empty()) other.rows.push_back(value(other.busy ? tr("Searching…") : tr("No other networks found"), ""));
    other.rows.push_back(button(tr("Join a hidden network"), tr("Other…"), [this] {
        ask(tr("Find and join a Wi-Fi network."), tr("Enter the name of the network you want to join."), tr("Next"), false,
            [this](const std::string& ssid) {
                if (ssid.empty()) return;
                S::WifiNet n;
                n.ssid = ssid;
                n.secure = true;
                joinWifi(n);
            });
    }));
    p.groups.push_back(other);
    return p;
}

Page SystemSettings::wifiDetail(const std::string& ssid) {
    Page p;
    const S::NetDev* dev = nullptr;
    for (auto& d : S::netDevices())
        if (d.iface == S::wifi().device) dev = &d;
    bool active = S::wifi().current == ssid;
    Group g;
    g.rows.push_back(withIcon(value(ssid, active ? tr("Connected") : tr("Not Connected")), "wifi", cBlue));
    if (active && dev) {
        g.rows.push_back(value(tr("IP address"), dev->ip4.empty() ? "—" : dev->ip4));
        g.rows.push_back(value(tr("Wi-Fi address"), dev->mac));
        g.rows.push_back(value(tr("Interface"), dev->iface));
    }
    p.groups.push_back(g);
    Group a;
    if (active) a.rows.push_back(button(tr("Disconnect from this network"), tr("Disconnect"), [this] { S::wifiDisconnect(); back(); }));
    Row forget = button(tr("Remove the saved password and settings"), tr("Forget This Network…"), [this, ssid] {
        S::wifiForget(ssid);
        back();
    });
    forget.danger = true;
    a.rows.push_back(forget);
    p.groups.push_back(a);
    return p;
}

// ------------------------------------------------------------ Bluetooth
std::string btSym(const std::string& icon) {
    if (icon.find("audio") != std::string::npos || icon.find("headset") != std::string::npos) return "headphones";
    if (icon.find("mouse") != std::string::npos) return "computermouse.fill";
    if (icon.find("keyboard") != std::string::npos) return "keyboard.fill";
    if (icon.find("phone") != std::string::npos) return "smartphone";
    if (icon.find("computer") != std::string::npos) return "desktopcomputer";
    if (icon.find("game") != std::string::npos) return "gamecontroller.fill";
    return "bluetooth";
}

Page SystemSettings::bluetoothPage() {
    const S::Bluetooth& b = S::bluetooth();
    Page p;
    p.heroTitle = tr("Bluetooth");
    p.heroText = tr("Connect to accessories you can use for activities such as streaming music, typing, and gaming.");
    p.heroIcon = "bluetooth";
    p.heroTile = cBlue;
    if (!b.present) {
        p.groups.push_back({"", "", {value(tr("Bluetooth"), tr("No Bluetooth adapter found"))}});
        return p;
    }
    Group g;
    g.rows.push_back(withIcon(toggle(tr("Bluetooth"), b.powered, [](bool v) {
        S::setBluetoothPowered(v);
        if (v) S::setBluetoothDiscovering(true);
    }, b.powered ? trf("Discoverable as “%1” while Bluetooth settings are open", b.alias) : ""), "bluetooth", cBlue));
    p.groups.push_back(g);
    if (!b.powered) return p;
    Group mine{tr("My Devices")}, near{tr("Nearby Devices")};
    near.busy = b.discovering;   // looking for devices: a spinner by the list
    auto failed = [this](const char* what) {   // what: English
        return [this, what](bool ok, const std::string& e) {
            if (!ok) alert(tr(what), e);
            redraw();
        };
    };
    for (auto& d : b.devices) {
        Row r;
        r.kind = Kind::Button;
        r.label = d.name;
        r.icon = btSym(d.icon);
        r.tile = d.connected ? cBlue : cGray;
        r.enabled = !d.busy;
        std::string path = d.path;
        if (d.paired) {
            r.detail = d.busy ? tr("Connecting…") : d.connected ? (d.battery >= 0 ? trf("Connected · %1%%", d.battery) : tr("Connected"))
                                                               : tr("Not Connected");
            r.button = d.connected ? tr("Disconnect") : tr("Connect");
            bool c = d.connected;
            r.act = [this, path, c, failed] {
                S::btConnect(path, !c, failed(c ? N_("Couldn't disconnect") : N_("Connection failed")));
                redraw();
            };
            mine.rows.push_back(r);
        } else {
            r.button = d.busy ? tr("Connecting…") : tr("Connect");
            r.act = [this, path, failed] {
                S::btPair(path, failed(N_("Pairing failed")));
                redraw();
            };
            near.rows.push_back(r);
        }
    }
    if (!mine.rows.empty()) p.groups.push_back(mine);
    if (near.rows.empty()) {
        near.rows.push_back(value(b.discovering ? tr("Searching…") : tr("No devices found"), ""));
    }
    p.groups.push_back(near);
    return p;
}

// ------------------------------------------------------------- Network
Page SystemSettings::networkPage() {
    Page p;
    Group g;
    for (auto& d : S::netDevices()) {
        std::string sym = d.kind == "Wi-Fi" ? "wifi" : d.kind == "Bluetooth" ? "bluetooth" : d.kind == "Ethernet" ? "cable.connector" : "globe";
        Row r = link(d.kind == "Wi-Fi" || d.kind == "Ethernet" ? tr(d.kind) : trf("%1 (%2)", tr(d.kind), d.iface), [this, d] {
            push(d.kind, [d] {   // d.kind: English (sphere/system.h), translated when shown
                Page q;
                Group g;
                g.rows.push_back(value(tr("Status"), tr(d.state)));
                if (!d.connection.empty()) g.rows.push_back(value(tr("Connection"), d.connection));
                g.rows.push_back(value(tr("Interface"), d.iface));
                if (!d.ip4.empty()) g.rows.push_back(value(tr("IP address"), d.ip4));
                if (!d.mac.empty()) g.rows.push_back(value(tr("Hardware address"), d.mac));
                q.groups.push_back(g);
                return q;
            });
        });
        r.detail = d.connected ? (d.connection.empty() ? tr("Connected") : trf("Connected · %1", d.connection)) : tr(d.state);
        r.icon = sym;
        r.tile = d.connected ? (d.kind == "Wi-Fi" ? cBlue : cGreen) : cGray;
        g.rows.push_back(r);
    }
    if (g.rows.empty()) g.rows.push_back(value(tr("No network interfaces"), ""));
    p.groups.push_back(g);
    p.groups.push_back(vpnGroup());
    Group f;
    static const bool fw = serviceActive("ufw") || serviceActive("firewalld");
    f.rows.push_back(withIcon(value(tr("Firewall"), fw ? tr("Active") : tr("Inactive")), "shield.lefthalf.filled", cGray));
    f.rows.push_back(withIcon(value(tr("Local hostname"), S::machine().hostname + ".local"), "desktopcomputer", cGray));
    p.groups.push_back(f);
    return p;
}

// ----------------------------------------------------------------- VPN
// "WireGuard · vpn.example.com", or what it is doing
static std::string vpnStatus(const S::Vpn& v) {
    if (v.connecting) return tr("Connecting…");
    if (v.active) return v.kind.empty() ? tr("Connected") : trf("Connected · %1", v.kind);
    if (v.server.empty()) return v.kind;
    return v.kind.empty() ? v.server : v.kind + " · " + v.server;
}

Group SystemSettings::vpnGroup() {
    Group g{tr("VPN")};
    for (auto& v : S::vpns()) {
        S::Vpn vc = v;
        Row r = toggle(v.name, v.active || v.connecting, [this, vc](bool on) {
            if (on) connectVpn(vc);
            else S::vpnDisconnect(vc.path, [this](bool ok, const std::string& e) {
                if (!ok) alert(tr("Couldn't disconnect"), e);
                S::refreshNetwork();
                redraw();
            });
        }, vpnStatus(v));
        r.icon = "lock.fill";
        r.tile = v.active ? cBlue : cGray;
        std::string path = v.path, name = v.name;
        r.act = [this, path, name] { push(name, [this, path] { return vpnDetail(path); }, true); };   // the ⓘ button
        g.rows.push_back(r);
    }
    g.rows.push_back(withIcon(link(tr("Add VPN Configuration…"), [this] { push(N_("Add VPN Configuration"), [this] { return addVpnPage(); }); }),
                              "plus", cGray));
    return g;
}

void SystemSettings::connectVpn(const S::Vpn& v) {
    // no secret agent in Velocity OS: a VPN that needs a password gets it here first, then keeps it
    if (v.needsPassword) {
        askVpnLogin(v, [this, v] {
            S::Vpn again = v;
            again.needsPassword = false;
            connectVpn(again);
        });
        return;
    }
    vpnWatch_ = v.path;
    vpnWatchT_ = now();
    vpnWatchSeen_ = false;
    std::string name = v.name;
    S::vpnConnect(v.path, [this, name](bool ok, const std::string& e) {
        if (!ok) {
            vpnWatch_.clear();
            alert(trf("Couldn't connect to “%1”", name), e);
        }
        S::refreshNetwork();
        redraw();
    });
    redraw();
}

void SystemSettings::askVpnLogin(const S::Vpn& v, std::function<void()> then) {
    std::string uuid = v.uuid, name = v.name;
    auto withPassword = [this, uuid, name, then](std::string user) {
        ask(tr("Password"), trf("The password for “%1”. It is kept with the VPN's settings.", name), tr("OK"), true,
            [this, uuid, user, then](const std::string& pw) {
                S::vpnSetPassword(uuid, user, pw, [this, then](bool ok, const std::string& e) {
                    if (!ok) { alert(tr("Couldn't save the password"), e); return; }
                    S::refreshNetwork();
                    if (then) then();
                    redraw();
                });
            });
    };
    ask(tr("User Name"), trf("Your user name on “%1”.", name), tr("Continue"), false,
        [withPassword](const std::string& user) { withPassword(user); }, v.user);
}

Page SystemSettings::vpnDetail(const std::string& path) {
    Page p;
    const S::Vpn* vp = nullptr;
    for (auto& x : S::vpns())
        if (x.path == path) vp = &x;
    if (!vp) {   // removed
        p.groups.push_back({"", "", {value(tr("This VPN configuration was removed."), "")}});
        return p;
    }
    S::Vpn v = *vp;
    Group g;
    Row head = toggle(v.name, v.active || v.connecting, [this, v](bool on) {
        if (on) connectVpn(v);
        else S::vpnDisconnect(v.path, [this](bool, const std::string&) { S::refreshNetwork(); redraw(); });
    }, v.connecting ? tr("Connecting…") : v.active ? tr("Connected") : tr("Not Connected"));
    head.icon = "lock.fill";
    head.tile = v.active ? cBlue : cGray;
    g.rows.push_back(head);
    g.rows.push_back(value(tr("Type"), v.kind.empty() ? "—" : v.kind));
    if (!v.server.empty()) g.rows.push_back(value(tr("Server"), v.server));
    if (!v.user.empty()) g.rows.push_back(value(tr("User name"), v.user));
    if (v.active)
        for (auto& d : S::netDevices())
            if (d.connection == v.name && !d.ip4.empty()) g.rows.push_back(value(tr("IP address"), d.ip4));
    p.groups.push_back(g);
    Group a;
    if (v.kind != "WireGuard" && (v.kind != "OpenVPN" || !v.user.empty() || v.needsPassword))   // password logins
        a.rows.push_back(button(tr("User name and password"), tr("Change…"), [this, v] { askVpnLogin(v, nullptr); }));
    static const bool editor = system("command -v nm-connection-editor >/dev/null 2>&1") == 0;
    if (editor) {
        std::string uuid = v.uuid;
        a.rows.push_back(button(tr("Certificates, routes and other options"), tr("Edit…"), [uuid] {
            std::string cmd = "nm-connection-editor --edit=" + uuid + " >/dev/null 2>&1 &";
            if (system(cmd.c_str()) != 0) {}
        }));
    }
    std::string name = v.name;
    Row rm = button(tr("Remove this VPN and its settings"), tr("Remove VPN…"), [this, path, name] {
        confirm(trf("Remove “%1”?", name), tr("Its settings, keys and saved password are deleted from this computer."), tr("Remove"),
                [this, path] {
                    S::vpnDelete(path, [this](bool ok, const std::string& e) {
                        if (!ok) alert(tr("Couldn't remove the VPN"), e);
                        S::refreshNetwork();
                        back();
                        redraw();
                    });
                });
    });
    rm.danger = true;
    a.rows.push_back(rm);
    p.groups.push_back(a);
    return p;
}

void SystemSettings::vpnCreated(bool ok, const std::string& err) {
    if (!ok) {
        alert(tr("Couldn't add the VPN"), err);
        return;
    }
    S::refreshNetwork();
    // back to Network, where it is listed
    while (stack_.size() > 1) back();
    redraw();
}

void SystemSettings::importVpn() {
    auto take = [this](std::vector<std::string> paths) {
        if (paths.empty()) return;   // cancelled
        S::vpnImport(paths[0], [this](bool ok, const std::string& e) { vpnCreated(ok, e); });
    };
    if (openFile(tr("Choose a VPN Configuration"), {}, sysinfo::homeDir() + "/Downloads",
                 "VPN | *.ovpn *.conf *.pcf *.OVPN *.CONF", take))
        return;
    alert(tr("No file chooser"), tr("Install xdg-desktop-portal-gtk (or zenity)."));
}

Page SystemSettings::addVpnPage() {
    Page p;
    p.heroTitle = tr("VPN");
    p.heroText = tr("Import the configuration file your VPN provider or administrator gave you, or enter the settings yourself.");
    p.heroIcon = "lock.fill";
    p.heroTile = cBlue;
    Group f;
    f.rows.push_back(withIcon(withDetail(link(tr("Import from File…"), [this] { importVpn(); }),
                                         tr("WireGuard (.conf), OpenVPN (.ovpn), Cisco (.pcf) and others")),
                              "document", cBlue));
    p.groups.push_back(f);
    Group m{tr("Enter Settings")};
    m.rows.push_back(withIcon(link("WireGuard", [this] {
        wgDraft_ = S::WireGuardConf{};
        wgDraft_.name = "WireGuard";
        push("WireGuard", [this] { return wireguardForm(); }, true);
    }), "lock.fill", cGray));
    auto plugins = S::vpnPlugins();
    for (auto& pl : plugins) {
        if (!S::vpnSimplePlugin(pl.name)) continue;
        std::string name = pl.name, label = pl.label;
        m.rows.push_back(withIcon(link(label, [this, name, label] {
            vpnDraft_ = S::VpnSettings{};
            vpnDraft_.plugin = name;
            vpnDraft_.name = label;
            push(label, [this, name] { return vpnForm(name); }, true);
        }), "lock.fill", cGray));
    }
    p.groups.push_back(m);
    // the rest: what is installed, and how to get more
    std::string others;
    for (auto& pl : plugins)
        if (!S::vpnSimplePlugin(pl.name)) others += (others.empty() ? "" : ", ") + pl.label;
    Group o;
    o.subtitle = others.empty() ? tr("Other kinds of VPN need their NetworkManager plugin, such as network-manager-openvpn.")
                                : trf("%1: import its configuration file. Other kinds need their NetworkManager plugin.", others);
    static const bool editor = system("command -v nm-connection-editor >/dev/null 2>&1") == 0;
    if (editor)
        o.rows.push_back(withIcon(link(tr("Other Settings in Connection Editor…"), [] {
            if (system("nm-connection-editor --create --type=vpn >/dev/null 2>&1 &") != 0) {}
        }), "network", cGray));
    if (!o.rows.empty() || !o.subtitle.empty()) p.groups.push_back(o);
    return p;
}

// a text field as a row: its value, edited in a sheet
static std::string shortKey(const std::string& k) { return k.size() > 16 ? k.substr(0, 8) + "…" + k.substr(k.size() - 6) : k; }

Page SystemSettings::wireguardForm() {
    Page p;
    auto field = [this](std::string label, std::string* dst, std::string shown, std::string hint, bool secret = false) {
        std::string l = label;
        return link(label, [this, l, dst, hint, secret] {
            ask(l, hint, tr("OK"), secret, [this, dst](const std::string& v) {
                *dst = v;
                redraw();
            }, secret ? "" : *dst);
        }, shown);
    };
    auto& d = wgDraft_;
    Group n;
    n.rows.push_back(field(tr("Name"), &d.name, d.name, tr("The name shown in the menu bar and in Network settings.")));
    p.groups.push_back(n);
    Group me{tr("This Computer (Interface)")};
    me.rows.push_back(field(tr("Private key"), &d.privateKey, d.privateKey.empty() ? tr("Required") : "••••••••",
                            tr("Paste the private key from your configuration, or generate a new one."), true));
    std::string pub = S::wireguardPublicKey(d.privateKey);
    if (!d.privateKey.empty()) {
        Row r = value(tr("Public key"), pub.empty() ? tr("Not a valid key") : shortKey(pub));
        if (!pub.empty()) r.detail = tr("Give this one to the server's administrator");
        me.rows.push_back(r);
    }
    if (d.privateKey.empty())
        me.rows.push_back(button(tr("No key yet?"), tr("Generate Key Pair"), [this] {
            std::string k = S::wireguardGenerateKey();
            if (k.empty()) alert(tr("Couldn't make a key"), tr("Install wireguard-tools (or openssl)."));
            wgDraft_.privateKey = k;
            redraw();
        }));
    me.rows.push_back(field(tr("IP addresses"), &d.address, d.address.empty() ? tr("Required") : d.address,
                            tr("This computer's address in the VPN, such as 10.0.0.2/32 (several: separate them with commas).")));
    me.rows.push_back(field(tr("DNS servers"), &d.dns, d.dns.empty() ? tr("Automatic") : d.dns,
                            tr("Name servers to use while connected, such as 10.0.0.1 (optional).")));
    p.groups.push_back(me);
    Group peer{tr("Server (Peer)")};
    peer.rows.push_back(field(tr("Public key"), &d.publicKey, d.publicKey.empty() ? tr("Required") : shortKey(d.publicKey),
                              tr("The server's public key.")));
    peer.rows.push_back(field(tr("Endpoint"), &d.endpoint, d.endpoint.empty() ? tr("Required") : d.endpoint,
                              tr("The server's address and port, such as vpn.example.com:51820.")));
    peer.rows.push_back(field(tr("Allowed IPs"), &d.allowedIps, d.allowedIps.empty() ? tr("All traffic") : d.allowedIps,
                              tr("What goes through the VPN: leave empty for all traffic (0.0.0.0/0, ::/0), or list networks "
                                 "such as 10.0.0.0/24.")));
    peer.rows.push_back(field(tr("Preshared key"), &d.presharedKey, d.presharedKey.empty() ? tr("None") : "••••••••",
                              tr("An extra shared secret, if the server uses one (optional)."), true));
    p.groups.push_back(peer);
    Group c;
    bool ready = !pub.empty() && !d.address.empty() && !d.publicKey.empty() && !d.endpoint.empty();
    Row create = button(ready ? tr("Ready to add") : tr("Fill in the required settings"), tr("Create"), [this] {
        S::vpnAddWireGuard(wgDraft_, [this](bool ok, const std::string& e) { vpnCreated(ok, e); });
    });
    create.primary = true;
    create.enabled = ready;
    c.rows.push_back(create);
    p.groups.push_back(c);
    return p;
}

Page SystemSettings::vpnForm(const std::string& plugin) {
    Page p;
    auto& d = vpnDraft_;
    auto field = [this](std::string label, std::string* dst, std::string shown, std::string hint, bool secret = false) {
        std::string l = label;
        return link(label, [this, l, dst, hint, secret] {
            ask(l, hint, tr("OK"), secret, [this, dst](const std::string& v) {
                *dst = v;
                redraw();
            }, secret ? "" : *dst);
        }, shown);
    };
    Group g;
    g.rows.push_back(field(tr("Name"), &d.name, d.name, tr("The name shown in the menu bar and in Network settings.")));
    g.rows.push_back(field(tr("Server"), &d.server, d.server.empty() ? tr("Required") : d.server,
                           tr("The VPN server's name or address, such as vpn.example.com.")));
    g.rows.push_back(field(tr("User name"), &d.user, d.user.empty() ? tr("Required") : d.user, tr("Your user name on the VPN.")));
    g.rows.push_back(field(tr("Password"), &d.password, d.password.empty() ? tr("Ask when connecting") : "••••••••",
                           tr("Kept with the VPN's settings. Leave it empty to be asked when you connect."), true));
    if (plugin == "l2tp")
        g.rows.push_back(field(tr("Shared secret"), &d.sharedSecret, d.sharedSecret.empty() ? tr("None") : "••••••••",
                               tr("The IPsec pre-shared key, if the server uses L2TP over IPsec."), true));
    p.groups.push_back(g);
    if (plugin == "pptp") {
        Group w;
        w.subtitle = tr("PPTP is not secure: use it only if the server offers nothing else.");
        p.groups.push_back(w);
    }
    Group c;
    bool ready = !d.server.empty() && !d.user.empty();
    Row create = button(ready ? tr("Ready to add") : tr("Fill in the required settings"), tr("Create"), [this] {
        S::vpnAdd(vpnDraft_, [this](bool ok, const std::string& e) { vpnCreated(ok, e); });
    });
    create.primary = true;
    create.enabled = ready;
    c.rows.push_back(create);
    p.groups.push_back(c);
    return p;
}

// ------------------------------------------------------------- Battery
// "6 h 40 min", "45 min", "3 h"
static std::string span(int64_t sec) {
    int64_t m = (sec + 30) / 60, h = m / 60;
    m %= 60;
    if (h == 0) return trf("%1 min", m);
    if (m == 0) return trf("%1 h", h);
    return trf("%1 h %2 min", h, m);
}
static std::string clockAt(int64_t t, const char* pattern = "%H:%M") {
    time_t tt = (time_t)t;
    std::tm lt{};
    localtime_r(&tt, &lt);
    return i18n::strftime(pattern, lt);
}
static int64_t localMidnight(int64_t t) {
    time_t tt = (time_t)t;
    std::tm lt{};
    localtime_r(&tt, &lt);
    lt.tm_hour = lt.tm_min = lt.tm_sec = 0;
    lt.tm_isdst = -1;
    return (int64_t)mktime(&lt);
}
// a battery level's colour: red at 10 % and under, orange to 20 %, else green
static Color levelColor(float v) { return v <= 10 ? cRed : v <= 20 ? cOrange : cGreen; }

// a bar chart in a Settings box: bars from the bottom, a dashed grid with its labels on the right,
// times along the bottom; a band under the bars marks spans (charging), and the bar under the pointer
// shows its tooltip above the chart
struct BarChart {
    std::string id, title, legend;      // legend: what the band means ("" = no band)
    std::vector<float> v;               // < 0: no data
    std::vector<Color> col;
    std::vector<bool> band;
    std::vector<std::string> tip;
    float max = 100;
    std::vector<std::pair<float, std::string>> grid;     // fraction of max, label
    std::vector<std::pair<int, std::string>> ticks;      // bar index, label (centred under it)
    bool valueOnTop = false;            // the value above each bar (a week's days)
    std::vector<std::string> top;
    std::vector<bool> strong;           // labels in the ink (today)
};

Row SystemSettings::barChart(BarChart c) {
    Row row;
    row.kind = Kind::Custom;
    const float plotH = c.valueOnTop ? 118 : 104;
    row.height = 30 + 24 + plotH + 22 + 10;
    row.custom = [this, c, plotH](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.column().align(YGAlignStretch).pad(14, 0).padEdge(YGEdgeTop, 12).padEdge(YGEdgeBottom, 10);
        ui::Node& head = L.box().row().h(18).align(YGAlignCenter).gap(6);
        head.add(L.label(c.title, Semibold, 13, kInk).grow().shrink(1));
        if (!c.legend.empty()) {
            ui::Node& dot = L.box().size(10, 4);
            dot.onPaint([&R](const Rect& f) { R.rect(f, 2, cGreen); });
            head.add(dot);
            head.add(L.label(c.legend, Regular, 11, kInk2));
        }
        n.add(head);
        // the plot: one hit box per bar (the tooltip), the axis labels in its padding
        const float axisW = c.grid.empty() ? 0 : 38, tipH = 24, labH = 22;
        const size_t count = c.v.size();
        ui::Node& plot = L.box().row().h(tipH + plotH + labH).margin(YGEdgeTop, 2)
                             .padEdge(YGEdgeTop, tipH).padEdge(YGEdgeBottom, labH).padEdge(YGEdgeRight, axisW);
        for (size_t i = 0; i < count; i++) plot.add(L.box().grow().hit("bar:" + c.id + ":" + std::to_string(i)));
        std::string pre = "bar:" + c.id + ":";
        std::string hv = hover();
        int hot = hv.rfind(pre, 0) == 0 ? std::atoi(hv.c_str() + pre.size()) : -1;
        plot.onPaint([this, &R, c, axisW, tipH, labH, count, hot](const Rect& f) {
            Rect pr{f.x, f.y + tipH, f.w - axisW, f.h - tipH - labH};
            const float bandH = c.legend.empty() ? 0 : 4;
            Rect bars{pr.x, pr.y, pr.w, pr.h - bandH - (bandH ? 3 : 0)};
            // the grid: dashed lines, the labels right of them
            for (auto& [g, label] : c.grid) {
                float y = std::round(bars.bottom() - bars.h * g) - 0.5f;
                for (float x = pr.x; x < pr.right(); x += 6) R.rect({x, y, std::min(3.f, pr.right() - x), 1}, 0, fg(g == 0 ? 0.16f : 0.09f));
                ts().drawIn(R, Regular, 10, {pr.right() + 6, y - 7, axisW - 6, 14}, label, fg(0.42f), 0);
            }
            float slot = count ? pr.w / count : pr.w;
            float gapW = count > 40 ? std::max(1.f, slot * 0.22f) : slot * 0.38f;
            float bw = std::max(1.f, slot - gapW), rad = std::min(bw / 2, count > 40 ? 1.5f : 5.f);
            for (size_t i = 0; i < count; i++) {
                float x = pr.x + slot * i + gapW / 2;
                if (bandH && i < c.band.size() && c.band[i]) {
                    bool prev = i > 0 && c.band[i - 1], next = i + 1 < count && c.band[i + 1];
                    float bx = pr.x + slot * i - (prev ? 0.5f : -gapW / 2), bx2 = pr.x + slot * (i + 1) + (next ? 0.5f : -gapW / 2);
                    R.rect({bx, pr.bottom() - bandH, bx2 - bx, bandH}, (prev || next) ? 0 : 2, Color{cGreen.r, cGreen.g, cGreen.b, 0.85f});
                    if (!prev) R.rect({bx, pr.bottom() - bandH, 2, bandH}, 1, cGreen);
                }
                float v = c.v[i];
                if (v < 0) continue;
                float h = std::max(v > 0 ? 2.f : 0.f, bars.h * std::min(1.f, v / c.max));
                if (h <= 0) continue;
                Color cc = i < c.col.size() ? c.col[i] : cGreen;
                bool lit = (int)i == hot;
                float k = hot < 0 || lit ? 1.f : 0.62f;
                Color top = lighter(lighter(cc)), bot = cc;
                top.a *= k; bot.a *= k;
                R.rectGradient({x, bars.bottom() - h, bw, h}, rad, top, bot);
                if (c.valueOnTop && i < c.top.size())
                    ts().drawIn(R, Medium, 10.5f, {x - 12, bars.bottom() - h - 16, bw + 24, 14}, c.top[i], fg(lit || hot < 0 ? 0.7f : 0.4f), 1);
            }
            // the times (or days) under the bars
            for (auto& [i, label] : c.ticks) {
                float cx = pr.x + slot * (i + 0.5f);
                bool strong = (size_t)i < c.strong.size() && c.strong[i];
                float lw = ts().measure(Regular, 10.5f, label) + 4, lx = std::clamp(cx - lw / 2, f.x, pr.right() - lw);
                ts().drawIn(R, strong ? Semibold : Regular, 10.5f, {lx, pr.bottom() + 6, lw, 14}, label, strong ? kInk : fg(0.45f), 1);
            }
            // the pointer's bar: a line down to it and its tooltip above the chart
            if (hot >= 0 && (size_t)hot < count && (size_t)hot < c.tip.size() && !c.tip[hot].empty()) {
                float cx = pr.x + slot * (hot + 0.5f);
                if (count > 40) R.rect({cx - 0.5f, f.y + tipH - 4, 1, pr.h + 4}, 0, fg(0.25f));
                float tw = ts().measure(Medium, 11, c.tip[hot]) + 18;
                Rect tipR{std::clamp(cx - tw / 2, f.x, f.right() - tw), f.y + 1, tw, 20};
                R.shadow(tipR, 10, 8, Color::black(isDark() ? 0.5f : 0.14f));
                R.rect(tipR, 10, isDark() ? Color::rgb(70, 70, 76) : Color::white());
                R.rectBorder(tipR, 10, Color::black(0), 0.5f, fg(0.12f));
                ts().drawIn(R, Medium, 11, tipR.inset(9, 3), c.tip[hot], kInk, 1);
            }
        });
        n.add(plot);
    };
    return row;
}

void SystemSettings::batteryUsage(Page& page) {
    const int64_t now = time(nullptr);
    // sleep and shutdown leave no samples: a sample on battery holds for at most this long
    const int64_t kHold = 45 * 60;
    std::vector<S::PowerSample> charge = S::powerHistory("charge", 7 * 86400);
    Group g{tr("Battery Usage")};
    // Last 24 Hours | Last 7 Days
    Row seg;
    seg.kind = Kind::Custom;
    seg.height = 52;
    int range = battRange_;
    seg.custom = [this, range](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().center();
        ui::Node& cap = L.box().row().size(320, 28).pad(2, 2);
        cap.onPaint([&R](const Rect& f) { R.rect(f, 8, fg(0.07f)); });
        const char* names[2] = {N_("Last 24 Hours"), N_("Last 7 Days")};
        for (int k = 0; k < 2; k++) {
            bool sel = k == range;
            std::string hid = "batt:range:" + std::to_string(k);
            bool hot = hover() == hid;
            ui::Node& o = L.box().grow().center().hit(hid);
            o.onPaint([&R, sel, hot](const Rect& f) {
                if (sel) {
                    R.shadow(f, 6.5f, 4, Color::black(isDark() ? 0.35f : 0.12f));
                    R.rect(f, 6.5f, isDark() ? Color::white(0.2f) : Color::white());
                } else if (hot) {
                    R.rect(f, 6.5f, fg(0.05f));
                }
            });
            o.add(L.label(tr(names[k]), sel ? Semibold : Regular, 12, sel ? kInk : kInk2));
            cap.add(o);
        }
        n.add(cap);
    };
    g.rows.push_back(seg);
    if (charge.empty()) {
        g.rows.push_back(value(tr("No usage recorded yet"), ""));
        page.groups.push_back(g);
        return;
    }
    // the level at time t (the sample before it), -1 when there is none or it is too old (asleep)
    auto levelAt = [&](int64_t t, int* state) -> float {
        auto it = std::upper_bound(charge.begin(), charge.end(), t, [](int64_t x, const S::PowerSample& s) { return x < s.time; });
        if (it == charge.begin()) return -1;
        --it;
        if (it->state == 2 && t - it->time > kHold) return -1;
        if (state) *state = it->state;
        return it->value;
    };
    // battery used (drops while on battery) and time on battery between a and b, per day if asked
    auto tally = [&](int64_t a, int64_t b, float& used, int64_t& onBattery) {
        used = 0;
        onBattery = 0;
        for (size_t i = 0; i + 1 < charge.size(); i++) {
            const auto &s0 = charge[i], &s1 = charge[i + 1];
            if (s1.time <= a || s0.time >= b) continue;
            if (s0.state == 2) {
                int64_t t0 = std::max(s0.time, a), t1 = std::min({s1.time, b, s0.time + kHold});
                if (t1 > t0) onBattery += t1 - t0;
            }
            if (s1.state == 2 && s1.value < s0.value && s1.time > a && s1.time <= b) used += s0.value - s1.value;
        }
        if (!charge.empty() && charge.back().state == 2 && charge.back().time < b) {
            int64_t t0 = std::max(charge.back().time, a), t1 = std::min({now, b, charge.back().time + kHold});
            if (t1 > t0) onBattery += t1 - t0;
        }
    };
    if (battRange_ == 0) {
        // 96 quarter hours, the last one holding now
        const int64_t q = 900, end = (now / q + 1) * q, start = end - 86400;
        BarChart lv;
        lv.id = "level";
        lv.title = tr("Battery Level");
        lv.legend = tr("Charging");
        lv.grid = {{0, "0%"}, {0.5f, "50%"}, {1, "100%"}};
        for (int i = 0; i < 96; i++) {
            int64_t b0 = start + i * q, b1 = std::min(b0 + q, now);
            int st = 0;
            float v = b0 > now ? -1 : levelAt(b1, &st);
            bool chg = false;
            for (auto& s : charge)
                if (s.time >= b0 && s.time < b0 + q && (s.state == 1)) chg = true;
            if (v >= 0 && st == 1) chg = true;
            lv.v.push_back(v);
            lv.col.push_back(levelColor(v));
            lv.band.push_back(chg);
            lv.tip.push_back(v < 0 ? "" : clockAt(b0) + "–" + clockAt(b0 + q) + "  " + pct(v));
            if (b0 % (6 * 3600) == localMidnight(b0) % (6 * 3600)) lv.ticks.push_back({i, clockAt(b0)});
        }
        // the power drawn on battery, as an average per quarter hour
        std::vector<S::PowerSample> rate = S::powerHistory("rate", 86400);
        BarChart pw;
        pw.id = "rate";
        pw.title = tr("Power Draw on Battery");
        float top = 0;
        double wSum = 0, tSum = 0;
        for (int i = 0; i < 96; i++) {
            int64_t b0 = start + i * q, b1 = std::min(b0 + q, now);
            double e = 0, dt = 0;
            for (size_t k = 0; k < rate.size(); k++) {
                const auto& s = rate[k];
                if (s.state != 2) continue;
                int64_t s0 = std::max(s.time, b0);
                int64_t s1 = std::min({k + 1 < rate.size() ? rate[k + 1].time : now, b1, s.time + kHold});
                if (s1 > s0) { e += s.value * (s1 - s0); dt += s1 - s0; }
            }
            float w = dt >= 60 ? (float)(e / dt) : -1;
            wSum += e;
            tSum += dt;
            top = std::max(top, w);
            pw.v.push_back(w);
            pw.col.push_back(cBlue);
            pw.tip.push_back(w < 0 ? "" : clockAt(b0) + "–" + clockAt(b0 + q) + "  " + trf("%1 W", (int)std::lround(w)));
            if (b0 % (6 * 3600) == localMidnight(b0) % (6 * 3600)) pw.ticks.push_back({i, clockAt(b0)});
        }
        float niceTop = top <= 10 ? 10 : top <= 20 ? 20 : top <= 30 ? 30 : std::ceil(top / 20) * 20;
        pw.max = niceTop;
        pw.grid = {{0, "0 W"}, {0.5f, trf("%1 W", (int)(niceTop / 2))}, {1, trf("%1 W", (int)niceTop)}};
        // the last time it came off the charger
        for (size_t i = charge.size(); i-- > 1;)
            if (charge[i].state == 2 && (charge[i - 1].state == 1 || charge[i - 1].state == 4)) {
                const auto& c = charge[i - 1];
                bool today = localMidnight(c.time) == localMidnight(now);
                std::string when = today ? trf("Today at %1", clockAt(c.time))
                                 : localMidnight(c.time) == localMidnight(now - 86400) ? trf("Yesterday at %1", clockAt(c.time))
                                 : clockAt(c.time, "%a %H:%M");
                g.rows.push_back(withIcon(value(trf("Last charged to %1", pct(c.value)), when), "bolt.fill", cGreen));
                break;
            }
        g.rows.push_back(barChart(lv));
        if (top > 0) g.rows.push_back(barChart(pw));
        float used;
        int64_t onBatt;
        tally(start, now, used, onBatt);
        page.groups.push_back(g);
        Group st;
        st.rows.push_back(value(tr("Time on Battery"), onBatt > 0 ? span(onBatt) : "—"));
        st.rows.push_back(value(tr("Battery Used"), pct(used)));
        if (tSum > 0) {
            char w[32];
            snprintf(w, sizeof w, "%.1f", wSum / tSum);
            st.rows.push_back(value(tr("Average Power Draw"), trf("%1 W", w)));
        }
        page.groups.push_back(st);
        return;
    }
    // the last 7 days, today last
    BarChart use, onb;
    use.id = "used";
    use.title = tr("Battery Used per Day");
    use.valueOnTop = true;
    onb.id = "onbatt";
    onb.title = tr("Time on Battery");
    onb.valueOnTop = true;
    float useMax = 0, hourMax = 0, useSum = 0;
    int64_t battSum = 0;
    int days = 0;
    const int64_t today = localMidnight(now);
    for (int d = 6; d >= 0; d--) {
        int64_t a = localMidnight(today - d * 86400 + 43200), b = d == 0 ? now : localMidnight(a + 86400 + 43200);
        float used;
        int64_t onBatt;
        tally(a, b, used, onBatt);
        bool any = std::any_of(charge.begin(), charge.end(), [&](const S::PowerSample& s) { return s.time >= a && s.time < b; }) || onBatt > 0;
        int i = 6 - d;
        time_t tt = (time_t)a;
        std::tm lt{};
        localtime_r(&tt, &lt);
        std::string day = d == 0 ? tr("Today") : i18n::weekdayName(lt.tm_wday, true);
        std::string date = i18n::strftime(tr("%a %b %-d"), lt);
        use.v.push_back(any ? used : -1);
        use.col.push_back(d == 0 ? cGreen : Color{cGreen.r, cGreen.g, cGreen.b, 0.75f});
        use.top.push_back(any ? pct(used) : "");
        use.tip.push_back(any ? date + "  " + pct(used) : "");
        use.ticks.push_back({i, day});
        use.strong.push_back(d == 0);
        float hrs = onBatt / 3600.f;
        onb.v.push_back(any ? hrs : -1);
        onb.col.push_back(d == 0 ? cBlue : Color{cBlue.r, cBlue.g, cBlue.b, 0.75f});
        onb.top.push_back(any && onBatt > 0 ? span(onBatt) : "");
        onb.tip.push_back(any ? date + "  " + (onBatt > 0 ? span(onBatt) : tr("Plugged in")) : "");
        onb.ticks.push_back({i, day});
        onb.strong.push_back(d == 0);
        useMax = std::max(useMax, used);
        hourMax = std::max(hourMax, hrs);
        if (any) { days++; useSum += used; battSum += onBatt; }
    }
    use.max = std::max(100.f, std::ceil(useMax / 50) * 50) * 1.12f;
    onb.max = std::max(4.f, std::ceil(hourMax / 2) * 2) * 1.12f;
    g.rows.push_back(barChart(use));
    g.rows.push_back(barChart(onb));
    page.groups.push_back(g);
    if (days > 0) {
        Group st{tr("Daily Average")};
        st.rows.push_back(value(tr("Battery Used"), pct(useSum / days)));
        st.rows.push_back(value(tr("Time on Battery"), span(battSum / days)));
        page.groups.push_back(st);
    }
}

Page SystemSettings::batteryPage() {
    const S::Power& pw = S::power();
    Page p;
    Group g;
    if (pw.hasBattery) {
        // the battery as it is now: a big battery, its level and what it is doing
        Row hero;
        hero.kind = Kind::Custom;
        hero.height = 88;
        float level = pw.percent;
        bool charging = pw.charging, onAC = pw.onAC, full = pw.full;
        std::string left = duration(pw.secondsLeft);
        std::string state = charging ? (pw.secondsLeft > 0 ? trf("Charging · %1 until full", span(pw.secondsLeft)) : tr("Charging"))
                          : full || onAC ? tr("Power Adapter · Fully charged")
                          : pw.secondsLeft > 0 ? trf("On battery · %1 remaining", span(pw.secondsLeft)) : tr("On battery");
        if (onAC && !charging && !full) state = tr("Power Adapter · Not charging");
        hero.custom = [this, level, charging, onAC, state](ui::Node& n) {
            auto& L = layout();
            auto& R = r();
            n.row().align(YGAlignCenter).pad(18, 0).gap(18);
            ui::Node& bat = L.box().size(68, 34);
            bat.onPaint([this, &R, level, charging, onAC](const Rect& f) {
                Rect body{f.x, f.y, f.w - 6, f.h};
                R.rectBorder(body, 9, Color::black(0), 2, fg(0.35f));
                R.rect({body.right() + 2, f.cy() - 6, 4, 12}, 2, fg(0.35f));
                Rect in = body.inset(4.5f);
                Color c = charging || onAC ? cGreen : levelColor(level);
                float w = std::max(in.h * 0.5f, in.w * std::clamp(level / 100.f, 0.f, 1.f));
                R.rectGradient({in.x, in.y, w, in.h}, 5, lighter(c), c);
                if (charging) symbol(Rect{f.x + (f.w - 6) / 2 - 9, f.cy() - 9, 18, 18}, "bolt.fill", Color::white(), 0);
            });
            n.add(bat);
            ui::Node& col = L.box().column().gap(2).grow().shrink(1);
            col.add(L.label(pct(level), Semibold, 26, kInk));
            col.add(L.label(state, Regular, 12.5f, kInk2));
            n.add(col);
        };
        g.rows.push_back(hero);
        (void)left;
        if (pw.health >= 0) {
            g.rows.push_back(value(tr("Battery Health"), pw.health >= 80 ? tr("Normal") : tr("Service Recommended")));
            g.rows.push_back(value(tr("Maximum Capacity"), pct(pw.health)));
        }
        if (pw.cycles > 0) g.rows.push_back(value(tr("Cycle Count"), std::to_string(pw.cycles)));
    } else {
        g.rows.push_back(value(tr("Power Source"), tr("Power Adapter")));
    }
    p.groups.push_back(g);
    if (pw.hasBattery) batteryUsage(p);
    if (!pw.profiles.empty()) {
        static const std::map<std::string, std::string> names = {
            {"power-saver", N_("Low Power")}, {"balanced", N_("Automatic")}, {"performance", N_("High Power")}};
        std::vector<std::string> opts;
        int sel = -1;
        for (size_t i = 0; i < pw.profiles.size(); i++) {
            auto it = names.find(pw.profiles[i]);
            opts.push_back(it != names.end() ? tr(it->second) : cap(pw.profiles[i]));
            if (pw.profiles[i] == pw.profile) sel = (int)i;
        }
        auto profs = pw.profiles;
        Group e;
        e.rows.push_back(withDetail(popup(tr("Energy Mode"), opts, sel, [profs](int i) { S::setPowerProfile(profs[i]); }),
                                    tr("Low Power saves energy; High Power may run the fans louder")));
        p.groups.push_back(e);
    }
    Group o{tr("Options")};
    o.rows.push_back(batteryPercentRow(tr("Battery percentage in the menu bar")));
    o.rows.push_back(gsToggle(tr("Slightly dim the display when idle"), POWER, "idle-dim"));
    const std::vector<std::pair<std::string, std::string>> idle = {
        {"suspend", tr("Sleep")}, {"hibernate", tr("Hibernate")}, {"blank", tr("Turn Display Off")}, {"nothing", tr("Do Nothing")}};
    o.rows.push_back(gsEnum(tr("When idle on battery"), POWER, "sleep-inactive-battery-type", idle));
    o.rows.push_back(gsIntChoice(tr("Sleep on battery after"), POWER, "sleep-inactive-battery-timeout",
                                 {{300, minutes(5)}, {600, minutes(10)}, {900, minutes(15)}, {1200, minutes(20)},
                                  {1800, minutes(30)}, {3600, hours(1)}}));
    o.rows.push_back(gsEnum(tr("When idle on power adapter"), POWER, "sleep-inactive-ac-type", idle));
    o.rows.push_back(gsEnum(tr("Power button"), POWER, "power-button-action",
                            {{"suspend", tr("Sleep")}, {"hibernate", tr("Hibernate")}, {"interactive", tr("Ask")}, {"nothing", tr("Do Nothing")}}));
    p.groups.push_back(o);
    return p;
}

// ------------------------------------------------------------ Firewall
// ufw through sphere::fw. Changes go through pkexec (an administrator, kept a few minutes); the rules
// are read through the status helper. The shell asks about apps that start accepting connections
// (firewall.dontAsk turns that off); their answers are listed here to forget.
namespace {
std::string protoName(const std::string& p) { return p == "udp" ? "UDP" : p == "tcp" ? "TCP" : tr("TCP and UDP"); }
// a process by the app it belongs to: the installed app whose executable it is, else its own name
std::string listenerName(const sphere::fw::Listener& l) {
    if (l.pid < 0) return tr("System Service");
    std::string base = l.exe.substr(l.exe.rfind('/') + 1);
    for (auto& a : sphere::apps::all())
        if (!a.exec.empty() && (a.exec == base || a.exec == l.comm)) return a.displayName();
    return !l.comm.empty() ? l.comm : base;
}
}

void SystemSettings::firewallDone(bool ok, const std::string& err, const std::string& what) {
    fwBusy_ = false;
    fwListenAt_ = -100;
    // pkexec's dialog was closed: nothing to say
    if (!ok && err.find("Not authorized") == std::string::npos && err.find("dismissed") == std::string::npos)
        alert(what, err);
    redraw();
}

void SystemSettings::addFirewallRule() {
    ask(tr("Allow a Port"), tr("Other computers can connect to this port: 8080/tcp, 53/udp, or a range such as 6000:6010/tcp."),
        tr("Allow"), false, [this](const std::string& in) {
            std::string t = in;
            while (!t.empty() && t.back() == ' ') t.pop_back();
            while (!t.empty() && t.front() == ' ') t.erase(0, 1);
            std::string port = t.substr(0, t.find(' ')), name = t.find(' ') == std::string::npos ? "" : t.substr(t.find(' ') + 1);
            if (port.empty()) return;
            fwBusy_ = true;
            sphere::fw::add("allow", port, name, [this, port](bool ok, const std::string& e) {
                firewallDone(ok, e.rfind("Not a port", 0) == 0 ? trf("“%1” isn't a port. Type a number from 1 to 65535, with /tcp or /udp if you like.", port) : e,
                             tr("Couldn't add the rule"));
            });
            redraw();
        }, "", [](const std::string& in) { return in.find_first_not_of(' ') == std::string::npos ? std::string(" ") : std::string(); });
}

Page SystemSettings::firewallPage() {
    namespace fw = sphere::fw;
    const fw::State& st = fw::state();
    if (now() - fwListenAt_ > 4) {   // (every few seconds: the page is built on each redraw)
        fwListeners_ = fw::listeners(true, true);
        fw::owners(fwListeners_);
        fwListenAt_ = now();
    }
    bool on = st.installed && st.enabled, open = st.incoming == "allow";
    Page p;
    Group g;
    {   // how it stands: a shield, and what that means
        Row hero;
        hero.kind = Kind::Custom;
        hero.height = 84;
        std::string title = !st.read ? tr("Firewall") : !st.installed ? tr("Firewall Isn't Installed") : on ? tr("Firewall Is On") : tr("Firewall Is Off");
        std::string sub = !st.installed ? tr("Install ufw to block connections you didn't allow.")
                        : !on ? tr("Other computers can connect to any app that waits for them.")
                        : open ? tr("On, but connections get in unless a rule blocks them.")
                        : tr("Connections from other computers are blocked unless you allow them.");
        Color c = !on ? cGray : open ? cOrange : cGreen;
        std::string sym = !on ? "shield.slash.fill" : open ? "exclamationmark.shield.fill" : "checkmark.shield.fill";
        hero.custom = [this, title, sub, c, sym](ui::Node& n) {
            auto& L = layout();
            auto& R = r();
            n.row().align(YGAlignCenter).pad(16, 0).gap(16);
            ui::Node& ic = L.box().size(52, 52);
            ic.onPaint([this, &R, c, sym](const Rect& f) {
                R.shadow(f.offset(0, 2), 26, 6, c.alpha(0.35f));
                R.rectGradient(f, 26, lighter(c), c);
                symbol(f.inset(12), sym, Color::white(), 0);
            });
            n.add(ic);
            ui::Node& col = L.box().column().gap(3).grow().shrink(1);
            col.add(L.label(title, Semibold, 17, kInk));
            col.add(L.label(sub, Regular, 12.5f, kInk2));
            n.add(col);
        };
        g.rows.push_back(hero);
    }
    if (st.read && !st.installed) {
        std::string cmd = upd::detect() == upd::Pm::Pacman ? "sudo pacman -S ufw" : "sudo apt install ufw";
        g.rows.push_back(withDetail(value(tr("To install it"), cmd), tr("Type it in Terminal, then open this pane again")));
    } else {
        Row t = toggle(tr("Firewall"), on, [this](bool v) {
            fwBusy_ = true;
            fw::setEnabled(v, [this, v](bool ok, const std::string& e) {
                firewallDone(ok, e, v ? tr("Couldn't turn the firewall on") : tr("Couldn't turn the firewall off"));
            });
            redraw();
        }, tr("Changes ask for an administrator's password"));
        t.enabled = st.installed && !fwBusy_;
        t.busy = fwBusy_;
        g.rows.push_back(t);
    }
    p.groups.push_back(g);
    if (!st.installed) return p;

    Group in{tr("Incoming Connections")};
    {
        Row d = popup(tr("Connections from other computers"), {tr("Block"), tr("Allow")}, open ? 1 : 0, [this, open](int i) {
            if ((i == 1) == open) return;
            fwBusy_ = true;
            fw::setIncoming(i == 1 ? "allow" : "deny", [this](bool ok, const std::string& e) { firewallDone(ok, e, tr("Couldn't change the firewall")); });
            redraw();
        });
        d.detail = open ? tr("Everything gets in except what a rule blocks") : tr("Only the ports you allow are open");
        d.enabled = on && !fwBusy_;
        in.rows.push_back(withIcon(d, "network", cBlue));
    }
    {
        Row a = toggle(tr("Ask before an app accepts connections"), !settings().flag("firewall.dontAsk"), [this](bool v) {
            settings().setFlag("firewall.dontAsk", !v);
            saveSettings();   // the shell reads it
            redraw();
        }, tr("When an app starts waiting for other computers, you choose"));
        in.rows.push_back(withIcon(a, "hand.raised.fill", cBlue));
    }
    p.groups.push_back(in);

    Group rules{tr("Rules"), tr("An allowed port is open to whatever app is listening on it.")};
    if (!st.rulesKnown) {
        Row r = button(tr("Rules"), tr("Show…"), [this] { fw::refresh([this] { redraw(); }, true); });
        r.detail = !st.error.empty() ? st.error : tr("Reading them asks for an administrator's password");
        rules.rows.push_back(withIcon(r, "lock.fill", cGray));
    } else {
        for (const fw::Rule& ru : st.rules) {
            std::string svc = ru.simple() && !ru.portTo ? fw::serviceName(ru.port, ru.proto.empty() ? "tcp" : ru.proto) : "";
            std::string label = !ru.comment.empty() ? ru.comment : !svc.empty() ? svc : ru.text();
            if (label.rfind("velocity: ", 0) == 0) label = label.substr(10);   // the shell's (an app's name)
            std::string act = ru.action == "allow" ? tr("Allowed") : ru.action == "limit" ? tr("Allowed, limited")
                            : ru.action == "reject" ? tr("Refused") : tr("Blocked");
            std::string where = ru.simple() ? (ru.portTo ? trf("Ports %1–%2", ru.port, ru.portTo) : trf("Port %1", ru.port)) + " (" + protoName(ru.proto) + ")"
                                            : ru.text();
            if (!ru.simple()) {   // "from 192.168.1.0/24 to any port 445 proto tcp": Port 445 (TCP) · from 192.168.1.0/24
                std::string port, proto, from;
                bool plain = true;
                for (size_t i = 0; i + 1 < ru.words.size(); i += 2) {
                    const std::string &k = ru.words[i], &v = ru.words[i + 1];
                    if (k == "port") port = v;
                    else if (k == "proto") proto = v;
                    else if (k == "from") from = v;
                    else if (!(k == "to" && v == "any")) plain = false;
                }
                if (plain && ru.words.size() % 2 == 0 && !port.empty() && port.find_first_not_of("0123456789:") == std::string::npos) {
                    auto c = port.find(':');
                    where = (c == std::string::npos ? trf("Port %1", port) : trf("Ports %1–%2", port.substr(0, c), port.substr(c + 1))) +
                            " (" + protoName(proto) + ")";
                    if (!from.empty() && from != "any") where += " · " + trf("from %1", from);
                }
            }
            fw::Rule copy = ru;
            Row r = button(label, tr("Remove"), [this, copy] {
                fwBusy_ = true;
                fw::remove(copy, [this](bool ok, const std::string& e) { firewallDone(ok, e, tr("Couldn't remove the rule")); });
                redraw();
            });
            r.detail = act + " · " + where;
            r.enabled = ru.removable() && !fwBusy_;
            bool allow = ru.action == "allow" || ru.action == "limit";
            rules.rows.push_back(withIcon(r, allow ? "checkmark.shield.fill" : "shield.slash.fill", allow ? cGreen : cRed));
        }
        if (st.rules.empty()) rules.rows.push_back(value(tr("No rules yet"), ""));
    }
    {
        Row add = button(tr("Open a port for other computers"), tr("Add Rule…"), [this] { addFirewallRule(); });
        add.enabled = !fwBusy_;
        rules.rows.push_back(withIcon(add, "plus", cBlue));
    }
    p.groups.push_back(rules);

    Group ls{tr("Waiting for Connections"), tr("Apps and services on this computer that other computers can try to reach.")};
    int local = 0;
    for (const fw::Listener& l : fwListeners_) {
        if (l.loopback) { local++; continue; }
        std::string name = listenerName(l);
        std::string svc = fw::serviceName(l.port, l.proto);
        std::string where = trf("Port %1", l.port) + " (" + protoName(l.proto) + ")" + (svc.empty() ? "" : " · " + svc);
        if (std::string base = l.exe.substr(l.exe.rfind('/') + 1); l.pid >= 0 && !base.empty() && base != name) where += " · " + base;
        bool gets = fw::allows(l.port, l.proto);
        const fw::Rule* rule = fw::ruleFor(l.port, l.proto);
        Row r;
        if (!gets && on && st.rulesKnown) {
            std::string port = std::to_string(l.port) + "/" + l.proto;
            r = button(name, tr("Allow"), [this, port, name] {
                fwBusy_ = true;
                fw::add("allow", port, "velocity: " + name, [this](bool ok, const std::string& e) { firewallDone(ok, e, tr("Couldn't add the rule")); });
                redraw();
            });
            r.enabled = !fwBusy_;
            r.value = tr("Blocked");
        } else {
            r = value(name, !on ? tr("Firewall off") : gets ? (rule ? tr("Allowed") : tr("Open")) : tr("Blocked"));
        }
        r.detail = where;
        Color c = gets ? (on ? cGreen : cGray) : cRed;
        ls.rows.push_back(withIcon(r, l.pid < 0 ? "gearshape.fill" : "terminal.fill", c));
    }
    if (ls.rows.empty()) ls.rows.push_back(value(tr("Nothing is waiting for other computers"), ""));
    if (local > 0) ls.rows.push_back(withDetail(value(tr("Only on this computer"), std::to_string(local)), tr("Not reachable from other computers")));
    p.groups.push_back(ls);

    Group apps{tr("Apps You Answered"), tr("What you said when an app asked. Forget one and it asks again.")};
    for (auto& e : sphere::perms::load()) {
        if (e.kind != "firewall") continue;
        std::string id = e.id, port = id.substr(id.rfind(' ') + 1);
        Row r = button(e.label.empty() ? id : e.label, tr("Forget"), [this, id] {
            sphere::perms::forget("firewall", id);
            redraw();
        });
        std::string pn = port.substr(0, port.find('/')), pr = port.find('/') == std::string::npos ? "" : port.substr(port.find('/') + 1);
        r.detail = (e.allow ? tr("Allowed") : tr("Not allowed")) + " · " + trf("Port %1", pn) + " (" + protoName(pr) + ")";
        apps.rows.push_back(withIcon(r, e.allow ? "checkmark.shield.fill" : "shield.slash.fill", e.allow ? cGreen : cRed));
    }
    if (apps.rows.empty()) apps.rows.push_back(value(tr("No apps yet"), ""));
    p.groups.push_back(apps);
    return p;
}

// ------------------------------------------------------------- General
Page SystemSettings::generalPage() {
    Page p;
    p.heroTitle = tr("General");
    p.heroText = tr("Manage your overall setup and preferences for this computer, such as storage, login items and the date.");
    p.heroIcon = "gearshape.fill";
    p.heroTile = cGray;
    Group a, b, c;
    a.rows.push_back(withIcon(link(tr("About"), [this] { push(N_("About"), [this] { return about(); }); }), "desktopcomputer", cGray));
    {
        const upd::Status& u = upd::status();
        std::string v = u.state == upd::State::Ready && !u.pkgs.empty() ? trf("%1 available", u.pkgs.size())
                      : u.state == upd::State::Installing ? tr("Installing…") : "";
        if (sysimage::present())
            a.rows.push_back(withIcon(link(tr("Software Update"), [this] { openSystemUpdate(); },
                                           sysimage::status().busy ? tr("Installing…") : ""), "gearshape.fill", cGray));
        else if (upd::detect() != upd::Pm::None)
            a.rows.push_back(withIcon(link(tr("Software Update"), [this] {
                push(N_("Software Update"), [this] { return softwareUpdate(); });
                if (upd::status().state == upd::State::Idle) upd::check(false);
            }, v), "gearshape.fill", cGray));
    }
    a.rows.push_back(withIcon(link(tr("Storage"), [this] { push(N_("Storage"), [this] { return storage(); }); }), "internaldrive.fill", cGray));
    b.rows.push_back(withIcon(link(tr("Login Items"), [this] { push(N_("Login Items"), [this] { return loginItems(); }); }), "list.bullet", cGray));
    b.rows.push_back(withIcon(link(tr("Default Apps"), [this] { push(N_("Default Apps"), [this] { return defaultApps(); }); }), "app", cBlue));
    b.rows.push_back(withIcon(link(tr("Language & Region"), [this] { push(N_("Language & Region"), [this] { return language(); }); }), "globe", cBlue));
    b.rows.push_back(withIcon(link(tr("Date & Time"), [this] { push(N_("Date & Time"), [this] { return dateTime(); }); }), "calendar.badge.clock", cBlue));
    c.rows.push_back(withIcon(link(tr("Sharing"), [this] { push(N_("Sharing"), [this] { return sharing(); }); }), "square.and.arrow.up.fill", cGray));
    Group adv{tr("Advanced")};
    adv.rows.push_back(withIcon(link(tr("Boot Manager"), [this] { openBootManager(); }), "power", cGray));
    p.groups = {a, b, c, adv};
    return p;
}

void SystemSettings::rename() {
    const S::Machine& m = S::machine();
    ask(tr("Computer name"), tr("Other computers on your local network see this computer by this name."), tr("Rename"), false,
        [this](const std::string& s) {
            if (s.empty()) return;
            S::setHostname(s, [this](bool ok, const std::string& e) {
                if (!ok) alert(tr("Couldn't rename this computer"), e);
                redraw();
            });
        },
        m.prettyName.empty() ? m.hostname : m.prettyName);
}

// ------------------------------------------------------- Software Update
static std::string whenText(time_t t) {
    if (!t) return trc("last checked", "never");
    time_t now = time(nullptr);
    tm a{}, b{};
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    std::string hm = clockTime(a);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) return trf("Today at %1", hm);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday - 1) return trf("Yesterday at %1", hm);
    return i18n::strftime(tr("%b %-d, %Y"), a);
}

Page SystemSettings::systemUpdate() {
    const sysimage::Status& s = sysimage::status();
    const S::Machine& m = S::machine();
    Page p;
    p.heroTitle = m.os.empty() ? "Velocity OS" : m.os;
    p.heroText = tr("Kept apart from your files and settings, and replaced whole: a new version starts at the next restart, and the one before stays a restart away.");
    p.heroIcon = "gearshape.fill";
    p.heroTile = cGray;
    auto slotName = [](const std::string& sl) { return sl == "b" ? tr("System B") : tr("System A"); };

    if (s.busy) {
        Group b;
        std::string what = s.stage.empty() ? tr("Working…") : tr(s.stage.c_str());
        Row r = value(what, s.progress >= 0 ? std::to_string(s.progress) + "%" : "");
        r.busy = true;
        b.rows.push_back(r);
        p.groups.push_back(b);
    } else if (!s.error.empty()) {
        Group e;
        Row r = value(tr("The update couldn't be installed"), "");
        r.detail = tr(s.error.c_str());
        e.rows.push_back(withIcon(r, "exclamationmark.triangle.fill", cOrange));
        p.groups.push_back(e);
    }

    Group sys{tr("System")};
    if (!s.read) sys.rows.push_back(value(tr("Reading…"), ""));
    else {
        Row run = value(trf("%1 · running", slotName(s.slot)), s.running);
        sys.rows.push_back(withIcon(run, "checkmark.shield.fill", cGreen));
        std::string other = s.slot == "b" ? "a" : "b";
        Row o = value(slotName(other), s.other.empty() ? tr("Empty") : s.other);
        if (s.next == other) o.detail = tr("Starts at the next restart");
        sys.rows.push_back(withIcon(o, "internaldrive", cGray));
        if (!s.next.empty() && s.next != s.slot) {
            Row r = button(tr("Restart to start the new version"), tr("Restart…"), [this] {
                confirm(tr("Restart now?"), tr("Save your work first: apps that are open close."), tr("Restart"),
                        [] { (void)system("systemctl reboot >/dev/null 2>&1 &"); });
            });
            sys.rows.push_back(r);
        }
    }
    p.groups.push_back(sys);

    Group up{tr("Updates"), tr("A Velocity OS update is a .system file (with its .sha256 beside it, checked when there is one).")};
    Row f = button(tr("Install an update from a file"), tr("Choose…"), [this] {
        std::string home = getenv("HOME") ? getenv("HOME") : "/";
        std::string dl = home + "/Downloads";
        if (!openFile(tr("Choose a Velocity OS update"), {}, access(dl.c_str(), F_OK) == 0 ? dl : home,
                      tr("Velocity OS update") + " | *.system", [this](std::vector<std::string> files) {
                          if (files.empty()) return;
                          sysimage::update(files.front());
                          redraw();
                      }))
            alert(tr("No file chooser"), tr("Install one (xdg-desktop-portal or zenity), or run: sudo velocity-system update FILE"));
    });
    f.enabled = !s.busy && s.read;
    up.rows.push_back(f);
    std::string other = s.slot == "b" ? "a" : "b";
    if (!s.other.empty()) {
        Row sw = button(trf("Start %1 at the next restart", s.other), tr("Use…"), [this] {
            confirm(tr("Start the other version?"),
                    tr("At the next restart the computer starts the other version. If it doesn't start, restart again for this one."),
                    tr("Use It"), [this] {
                        sysimage::switchOther();
                        redraw();
                    });
        });
        sw.enabled = !s.busy && s.read && s.next != other;
        up.rows.push_back(sw);
    }
    p.groups.push_back(up);

    if (s.read && s.dataSize > 0) {
        Group d{tr("Your Data"), tr("Home folders, accounts, settings and Flatpak apps: they stay when the system is replaced.")};
        char used[32], size[32];
        auto gb = [](char* out, size_t n, long long b) { snprintf(out, n, "%.1f GB", b / 1e9); };
        gb(used, sizeof used, s.dataSize - s.dataFree);
        gb(size, sizeof size, s.dataSize);
        d.rows.push_back(value(tr("Used"), trf("%1 of %2", used, size)));
        d.rows.push_back(value(tr("Encrypted"), s.encrypted ? tr("Yes") : tr("No")));
        p.groups.push_back(d);
    }
    return p;
}

Page SystemSettings::softwareUpdate() {
    using upd::State;
    const upd::Status& u = upd::status();
    const S::Machine& m = S::machine();
    Page p;
    int security = 0;
    for (auto& k : u.pkgs) security += k.security;
    const int n = (int)u.pkgs.size();
    std::string title, sub;
    switch (u.state) {
    case State::Idle:
    case State::Checking: title = tr("Checking for updates…"); break;
    case State::Ready:
        title = n ? trn("%1 update is available", "%1 updates are available", n) : tr("Your system is up to date");
        break;
    case State::Installing: title = tr("Installing updates…"); break;
    case State::Done:
        title = u.rebootRequired ? tr("Restart to finish installing updates")
                                 : trn("%1 update installed", "%1 updates installed", u.installed);
        break;
    case State::Failed: title = tr("Couldn't update the system"); break;
    }
    std::string os = m.os.empty() ? "Velocity OS" : m.os;
    sub = os + " · " + upd::pmName(u.pm);
    if (u.state == State::Installing) sub = u.stage.empty() ? tr("Preparing…") : u.stage.str();
    else if (u.state == State::Failed) sub = u.error.str();
    else if (u.state == State::Ready && n && security) sub = trn("%1 security update", "%1 security updates", security) + " · " + sub;

    Group g;
    Row hero;
    hero.kind = Kind::Custom;
    hero.height = u.state == State::Installing ? 104 : 84;
    const bool spin = u.state == State::Checking || u.state == State::Idle || (u.state == State::Installing && u.progress < 0);
    const bool bar = u.state == State::Installing;
    const float prog = u.progress;
    const State st = u.state;
    hero.custom = [this, title, sub, spin, bar, prog, st](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().align(YGAlignCenter).pad(14, 12).gap(14);
        ui::Node& ic = L.box().size(52, 52).shrink(0);
        ic.onPaint([this, &R, st](const Rect& f) {
            Color c = st == State::Failed ? cRed : st == State::Done ? cGreen : cGray;
            tile(f, 12, c, st == State::Failed ? "exclamationmark.triangle.fill" : st == State::Done ? "checkmark" : "gearshape.fill", 0.2f);
        });
        n.add(ic);
        ui::Node& col = L.box().column().grow().shrink(1).gap(4);
        col.add(L.label(title, Semibold, 15, kInk));
        col.add(L.label(ts().ellipsize(Regular, 12, sub, 460), Regular, 12, kInk2));
        if (bar) {
            ui::Node& b = L.box().h(6).margin(YGEdgeTop, 8);
            float t = now();
            b.onPaint([&R, prog, t](const Rect& f) {
                R.rect(f, 3, fg(0.12f));
                if (prog >= 0) {
                    R.rect({f.x, f.y, std::max(6.f, f.w * std::clamp(prog, 0.f, 1.f)), f.h}, 3, kAccent);
                } else {   // not known yet: a segment sweeping across
                    float w = f.w * 0.25f, x = f.x + std::fmod(t * 0.6f, 1.25f) * f.w - w;
                    R.pushClip(f);
                    R.rect({x, f.y, w, f.h}, 3, kAccent);
                    R.popClip();
                }
            });
            col.add(b);
        }
        n.add(col);
        if (spin) {
            ui::Node& sp = L.box().size(20, 20).shrink(0);
            sp.onPaint([this](const Rect& f) { spinner(f, fg(0.7f)); });
            n.add(sp);
        }
    };
    g.rows.push_back(hero);
    if (st == State::Ready && n) {
        Row b = button(tr("Install all updates now"), tr("Update Now"), [] { upd::install(); });
        b.primary = true;
        b.detail = tr("You'll be asked for your password.");
        g.rows.push_back(b);
    }
    if (st == State::Done && u.rebootRequired) {
        Row b = button(tr("Some updates need a restart"), tr("Restart Now"), [this] {
            sheet_ = Sheet{true, tr("Restart now?"), tr("Open apps will be closed."), tr("Restart"),
                           [] { S::sessionAction(S::SessionAction::Restart); }};
            redraw();
        });
        b.primary = true;
        g.rows.push_back(b);
    }
    if (st == State::Failed) g.rows.push_back(button(tr("Try again"), tr("Try Again"), [] { upd::check(false); }));
    if (st == State::Ready || st == State::Done || st == State::Failed) {
        Row c = button(trf("Last checked: %1", whenText(u.lastCheck)), tr("Check Now"), [] { upd::check(true); });
        c.enabled = u.refreshable;
        if (u.refreshAsks && u.pm == upd::Pm::Pacman)
            c.detail = tr("Checking asks for your password. Install pacman-contrib to check without it.");
        g.rows.push_back(c);
    }
    p.groups.push_back(g);

    if (st != State::Installing) {
        const mir::State& ms = mir::state();
        std::string where;
        if (ms.pm == upd::Pm::Apt) where = mir::host(ms.primary);
        else if (ms.pm == upd::Pm::Pacman) {
            auto use = mir::pacInUse();
            if (!use.empty()) where = mir::host(ms.pac[(size_t)use[0]].url) + (use.size() > 1 ? " +" + std::to_string(use.size() - 1) : "");
        }
        Group sv;
        sv.rows.push_back(withIcon(link(tr("Download Server"), [this] { openDownloadServer(); }, where), "globe", cBlue));
        p.groups.push_back(sv);
    }

    if (!u.pkgs.empty()) {
        // the first five (security first); the rest on their own page
        constexpr int kShown = 5;
        Group l{trn("%1 Update", "%1 Updates", n)};
        for (int i = 0; i < std::min(n, kShown); i++) l.rows.push_back(updateRow(u.pkgs[(size_t)i]));
        if (n > kShown)
            l.rows.push_back(link(tr("See More"), [this] { push(N_("All Updates"), [this] { return allUpdates(); }); },
                                  trf("%1 more", n - kShown)));
        p.groups.push_back(l);
    }
    if (!u.log.empty() && st != State::Checking) {
        Group d;
        d.rows.push_back(link(tr("Show Details"), [this] { push(N_("Details"), [this] { return updateLog(); }); }));
        p.groups.push_back(d);
    }
    return p;
}

// ------------------------------------------------------- Download Server (mirrors)
void SystemSettings::openDownloadServer() {
    if (!mir::busy()) mir::load();
    push(N_("Download Server"), [this] { return downloadServer(); });
}

// a country of the mirror list as shown: its English name, but the two made-up groups in words
static std::string countryName(const std::string& c) {
    if (c == "Other") return trc("mirror country", "Other");
    if (c == "Added") return trc("mirror country", "Added");
    return c;
}

static std::string msText(int ms) {
    return ms == -2 ? "" : ms < 0 ? tr("No answer") : std::to_string(ms) + " ms";
}

Page SystemSettings::downloadServer() {
    const mir::State& m = mir::state();
    const bool busy = mir::busy();
    Page p;
    auto ordinal = [](int i) {
        int n = i + 1;
        if (n == 1) return tr("First");
        if (i18n::thai()) return trf("No. %1", n);   // ลำดับที่ 2
        static const char* sfx[] = {"th", "st", "nd", "rd"};
        int k = n % 100 >= 11 && n % 100 <= 13 ? 0 : n % 10 <= 3 ? n % 10 : 0;
        return std::to_string(n) + sfx[k];
    };

    if (m.pm == upd::Pm::Apt) {
        // ---- where the distribution's own software comes from
        auto presets = mir::aptPresets();
        std::vector<std::string> opts;
        int sel = -1;
        for (size_t i = 0; i < presets.size(); i++) {
            opts.push_back(presets[i].label);
            std::string a = presets[i].uri, b = m.primary;
            while (!a.empty() && a.back() == '/') a.pop_back();
            if (a == b) sel = (int)i;
        }
        opts.push_back(tr("Other…"));
        std::string distro = m.distro == "ubuntu" ? "Ubuntu" : m.distro == "debian" ? "Debian" : m.distro;
        Group g{tr("Download From"), trf("Where %1's software and updates are downloaded from.", distro)};
        Row srv = popup(tr("Server"), opts, sel, [this, presets](int i) {
            if (i < (int)presets.size()) { mir::setPrimary(presets[(size_t)i].uri); return; }
            ask(tr("Use a Different Server"), trf("Enter the address of a mirror, for example %1", "https://mirror.example.org/ubuntu"),
                tr("Use"), false, [](const std::string& s) { mir::setPrimary(s); }, mir::state().primary);
        });
        srv.detail = m.primary.empty() ? tr("No server found in the software sources") : m.primary;
        srv.enabled = !busy;
        g.rows.push_back(withIcon(srv, "globe", cBlue));

        // ---- speed test
        Row t = button(m.running == mir::Op::Probe ? tr("Testing servers…") : tr("Find the fastest server"), tr("Test Speed"),
                       [] { mir::probe(); });
        t.enabled = !busy;
        t.busy = m.running == mir::Op::Probe;
        t.detail = tr("Times the servers near you; this takes a few seconds.");
        g.rows.push_back(t);
        int shown = 0;
        for (auto& pr : m.probes) {
            if (shown++ >= 10) break;
            std::string url = pr.url;
            Row c = check(mir::host(url), url == m.primary, [url] { mir::setPrimary(url); });
            c.detail = msText(pr.ms) + (pr.ms >= 0 ? " · " + url : "");
            c.enabled = !busy && pr.ms >= 0;
            g.rows.push_back(c);
        }
        p.groups.push_back(g);

        // ---- components
        const std::map<std::string, const char*> what = {
            {"main", m.distro == "ubuntu" ? N_("Free software supported by Canonical") : N_("Free software")},
            {"restricted", N_("Proprietary drivers for devices")},
            {"universe", N_("Free software maintained by the community")},
            {"multiverse", N_("Software restricted by copyright or legal issues")},
            {"contrib", N_("Free software that depends on non-free software")},
            {"non-free", N_("Software with restrictive licenses")},
            {"non-free-firmware", N_("Firmware for devices")}};
        Group c{trf("Software from %1", distro)};
        for (auto& comp : mir::aptComponents()) {
            auto it = what.find(comp);
            Row r = toggle(comp, mir::compOn(comp), [comp](bool on) { mir::setComp(comp, on); },
                           it == what.end() ? "" : tr(it->second));
            r.enabled = !busy && !(comp == "main");
            c.rows.push_back(r);
        }
        p.groups.push_back(c);

        // ---- everything else: PPAs, vendors
        Group o{tr("Other Software")};
        for (int i = 0; i < (int)m.entries.size(); i++) {
            const mir::AptEntry& e = m.entries[(size_t)i];
            if (mir::isPrimary(e) || e.uris.empty()) continue;
            std::string file = m.files[(size_t)e.file].path;
            file = file.substr(file.rfind('/') + 1);
            std::string suite = e.suites.empty() ? "" : e.suites[0];
            Row r = toggle(mir::host(e.uris[0]) + (suite.empty() || suite == "/" || suite == "./" ? "" : "  " + suite), e.enabled,
                           [i](bool on) { mir::setEntryEnabled(i, on); });
            std::string types;
            bool binaryOnly = true;
            for (auto& ty : e.types) {
                types += (types.empty() ? "" : ", ") + (ty == "deb-src" ? tr("Source") : tr("Binary"));
                binaryOnly = binaryOnly && ty != "deb-src";
            }
            std::string comps;
            for (auto& x : e.comps) comps += (comps.empty() ? "" : " ") + x;
            r.detail = file + (comps.empty() ? "" : " · " + comps) + (binaryOnly && e.types.size() == 1 ? "" : " · " + types);
            r.enabled = !busy;
            o.rows.push_back(r);
        }
        if (o.rows.empty()) o.rows.push_back(value(tr("No other software sources"), ""));
        p.groups.push_back(o);
    } else if (m.pm == upd::Pm::Pacman) {
        // ---- in use, in order
        auto use = mir::pacInUse();
        Group g{tr("Mirrors in Use"), tr("pacman tries them in this order and moves on when one fails.")};
        std::vector<std::string> order;
        for (size_t i = 0; i < use.size(); i++) order.push_back(ordinal((int)i));
        order.push_back(tr("Don't Use"));
        for (size_t i = 0; i < use.size(); i++) {
            const mir::PacMirror& pm = m.pac[(size_t)use[i]];
            std::string url = pm.url;
            int n = (int)use.size();
            Row r = popup(mir::host(url), order, (int)i, [url, n](int k) {
                if (k >= n) mir::setMirrorEnabled(url, false);
                else mir::moveTo(url, k);
            });
            std::string ms = msText(mir::probeMs(url));
            r.detail = countryName(pm.country) + (ms.empty() ? "" : " · " + ms);
            r.enabled = !busy && !(n == 1);
            g.rows.push_back(r);
        }
        if (use.empty()) g.rows.push_back(value(tr("No mirror is in use"), tr("pacman can't download anything")));
        Row add = button(tr("Add a mirror by its address"), tr("Add…"), [this] {
            ask(tr("Add a Mirror"), trf("Enter the mirror's address, for example %1", "https://mirror.example.org/archlinux"), tr("Add"), false,
                [](const std::string& s) { mir::addMirror(s); });
        });
        add.enabled = !busy;
        g.rows.push_back(add);
        p.groups.push_back(g);

        // ---- the others, by country
        Group c{tr("More Mirrors")};
        int sel = -1;
        std::vector<std::string> countries;
        for (size_t i = 0; i < m.countries.size(); i++) {
            countries.push_back(countryName(m.countries[i]));
            if (m.countries[i] == m.country) sel = (int)i;
        }
        Row cr = popup(tr("Country"), countries, sel, [](int i) {
            const auto& cs = mir::state().countries;
            if (i >= 0 && i < (int)cs.size()) mir::setCountry(cs[(size_t)i]);
        });
        cr.enabled = !busy;
        c.rows.push_back(withIcon(cr, "globe", cBlue));
        Row f = button(m.running == mir::Op::Fetch ? tr("Downloading the mirror list…") : tr("Latest mirrors from archlinux.org"),
                       tr("Update List"), [] { mir::fetchCountry(); });
        f.enabled = !busy;
        f.busy = m.running == mir::Op::Fetch;
        c.rows.push_back(f);
        Row t = button(m.running == mir::Op::Probe ? tr("Testing mirrors…") : trf("Test the mirrors in use and in %1", countryName(m.country)),
                       tr("Test Speed"), [] { mir::probe(); });
        t.enabled = !busy;
        t.busy = m.running == mir::Op::Probe;
        c.rows.push_back(t);
        int ok = 0;
        for (auto& pr : m.probes) ok += pr.ms >= 0;
        if (ok) {
            Row u = button(trf("Use the %1 fastest, in order", std::min(ok, 3)), tr("Use Fastest"), [] { mir::useFastest(3); });
            u.enabled = !busy;
            c.rows.push_back(u);
        }
        std::vector<const mir::PacMirror*> rest;
        for (auto& pm : m.pac)
            if (!pm.enabled && pm.country == m.country) rest.push_back(&pm);
        // tested ones first, fastest first
        std::stable_sort(rest.begin(), rest.end(), [](auto* a, auto* b) {
            int x = mir::probeMs(a->url), y = mir::probeMs(b->url);
            auto key = [](int v) { return v >= 0 ? v : v == -2 ? 1000000 : 2000000; };
            return key(x) < key(y);
        });
        for (auto* pm : rest) {
            std::string url = pm->url;
            Row r = toggle(mir::host(url), false, [url](bool on) { if (on) mir::setMirrorEnabled(url, true); });
            std::string ms = msText(mir::probeMs(url));
            r.detail = url.rfind("https", 0) == 0 ? "HTTPS" : "HTTP";
            if (!ms.empty()) r.detail += " · " + ms;
            r.enabled = !busy;
            c.rows.push_back(r);
        }
        if (rest.empty())
            c.rows.push_back(value(m.country.empty() ? tr("No other mirrors in this list") : trf("No other mirrors in %1", countryName(m.country)), ""));
        p.groups.push_back(c);
    } else {
        Group g;
        g.rows.push_back(value(tr("No supported package manager"), tr("apt or pacman")));
        p.groups.push_back(g);
        return p;
    }

    // ---- saving
    Group s;
    if (!m.error.empty()) s.rows.push_back(withIcon(value(m.error.str(), ""), "exclamationmark.triangle.fill", cOrange));
    else if (!m.info.empty() && !busy) s.rows.push_back(withIcon(value(m.info.str(), ""), "checkmark", cGreen));
    const bool dirty = mir::dirty();
    if (m.running == mir::Op::Apply) {
        s.rows.push_back(value(tr("Saving and reloading the package lists…"), ""));
        s.rows.back().busy = true;
    } else {
        Row rv = button(dirty ? tr("You have changes that aren't saved yet") : tr("No changes"), tr("Revert"), [] { mir::load(); });
        rv.enabled = dirty && !busy;
        s.rows.push_back(rv);
        Row ap = button(tr("Save the changes and reload the package lists"), tr("Apply"), [this] {
            mir::apply();
            if (!mir::busy()) return;
            mirApplying_ = true;
            showProgress(tr("Saving and reloading the package lists…"),
                         tr("The package manager downloads the lists from the new servers. This can take a minute."));
        });
        ap.primary = true;
        ap.enabled = dirty && !busy;
        ap.detail = trf("You'll be asked for your password. A copy of each file is kept as %1.", ".velocity-bak");
        s.rows.push_back(ap);
    }
    p.groups.push_back(s);
    return p;
}

Row SystemSettings::updateRow(const upd::Pkg& k) {
    Row r = value(k.name, k.from.empty() ? k.to : k.from + "  →  " + k.to);
    if (k.security) r.detail = trf("Security · %1", k.repo);
    else if (!k.repo.empty()) r.detail = k.repo;
    if (k.security) r.trail = {"lock.fill"};
    return r;
}

Page SystemSettings::allUpdates() {
    const auto& pkgs = upd::status().pkgs;
    const int n = (int)pkgs.size();
    Page p;
    Group sec{tr("Security Updates")}, other{tr("Other Updates")};
    for (auto& k : pkgs) (k.security ? sec : other).rows.push_back(updateRow(k));
    if (sec.rows.empty()) other.title = trn("%1 Update", "%1 Updates", n);
    if (!sec.rows.empty()) p.groups.push_back(sec);
    if (!other.rows.empty()) p.groups.push_back(other);
    if (n == 0) {   // installed meanwhile
        Group g;
        g.rows.push_back(value(tr("No updates"), ""));
        p.groups.push_back(g);
    }
    return p;
}

Page SystemSettings::updateLog() {
    const auto& log = upd::status().log;
    Page p;
    Group g{tr("Package manager output")};
    Row out;
    out.kind = Kind::Custom;
    size_t first = log.size() > 200 ? log.size() - 200 : 0;
    std::vector<std::string> lines(log.begin() + (long)first, log.end());
    out.height = 20 + 15 * (float)lines.size();
    out.custom = [this, lines](ui::Node& n) {
        auto& R = r();
        ui::Node& b = layout().box().grow().h(15 * (float)lines.size());
        b.onPaint([this, &R, lines](const Rect& f) {
            float y = f.y;
            for (auto& l : lines) {
                ts().draw(R, Mono, 11, f.x, y, ts().ellipsize(Mono, 11, l, f.w), kInk2);
                y += 15;
            }
        });
        n.pad(12, 10).add(b);
    };
    g.rows.push_back(out);
    p.groups.push_back(g);
    return p;
}

Page SystemSettings::about() {
    const S::Machine& m = S::machine();
    Page p;
    // Velocity OS's logo on Velocity OS; with Velocity Shell Desktop on another distribution, that one's
    // logo where we have it (Ubuntu, Arch and their derivatives), else Velocity OS's
    static const std::string distro = sysinfo::distroFamily();
    p.heroIcon = !sysinfo::isVelocityOS() && (distro == "ubuntu" || distro == "arch") ? "logo." + distro : "velocity";
    p.heroTitle = !m.model.empty() ? m.model : "Velocity OS";
    // the release: its city and number (src/sphere/version.h); Velocity Shell Desktop on another distribution
    const char* product = sysinfo::isVelocityOS() ? "Velocity OS" : "Velocity Shell Desktop";
    p.heroText = *version::name() ? trf("%1 %2 · Version %3", product, version::name(), version::number())
                                  : trf("%1 · Version %2", product, version::number());
    // read once per language (the CPU line is translated: "(8 threads)")
    static i18n::Lang cachedFor = (i18n::Lang)-1;
    static std::string cpu, mem;
    if (cachedFor != i18n::lang()) cachedFor = i18n::lang(), cpu = sysinfo::cpuModel(), mem = sysinfo::memoryTotal();
    static const std::string gpu = r().glRendererName();
    Group g;
    g.rows.push_back(link(tr("Name"), [this] { rename(); }, m.prettyName.empty() ? m.hostname : m.prettyName));
    if (!m.vendor.empty()) g.rows.push_back(value(tr("Manufacturer"), m.vendor));
    if (!m.chassis.empty()) g.rows.push_back(value(tr("Chassis"), chassisName(m.chassis)));
    g.rows.push_back(value(tr("Processor"), cpu));
    g.rows.push_back(value(tr("Memory"), mem));
    g.rows.push_back(value(tr("Graphics"), gpu));
    p.groups.push_back(g);
    Group os{tr("Operating System")};
    os.rows.push_back(value(product, version::full()));
    if (!m.os.empty() && !sysinfo::isVelocityOS()) os.rows.push_back(value(tr("Distribution"), m.os));
    os.rows.push_back(value(tr("Kernel"), m.kernel));
    const char* wd = getenv("WAYLAND_DISPLAY");
    const char* cur = getenv("XDG_CURRENT_DESKTOP");
    os.rows.push_back(value(tr("Session"), std::string(cur && *cur ? cur : "Wayland").substr(0, std::string(cur && *cur ? cur : "Wayland").find(':')) + " · " + (wd ? wd : "wayland-0")));
    p.groups.push_back(os);
    Group d{tr("Displays")};
    for (auto& mo : S::monitors()) {
        char s[96];
        snprintf(s, sizeof s, "%d × %d · %.0f Hz", mo.width, mo.height, mo.refresh);
        d.rows.push_back(withIcon(value(mo.builtin ? tr("Built-in Display") : mo.product, s), "display", cBlue));
    }
    if (!d.rows.empty()) p.groups.push_back(d);
    Group st{tr("Storage")};
    for (auto& v : S::volumes())
        st.rows.push_back(withIcon(value(v.mount == "/" ? "Velocity HD" : v.mount.substr(v.mount.rfind('/') + 1),
                                         trf("%1 available of %2", bytes(v.free), bytes(v.total))), "internaldrive.fill", cGray));
    st.rows.push_back(link(tr("Storage Settings…"), [this] { push(N_("Storage"), [this] { return storage(); }); }));
    p.groups.push_back(st);
    return p;
}

Page SystemSettings::storage() {
    Page p;
    for (auto& v : S::volumes()) {
        Group g;
        g.title = v.mount == "/" ? "Velocity HD" : v.mount.substr(v.mount.rfind('/') + 1);
        Row bar;
        bar.kind = Kind::Custom;
        bar.height = 70;
        uint64_t used = v.total - v.free;
        float frac = v.total ? (float)used / v.total : 0;
        std::string txt = trf("%1 of %2 used", bytes(used), bytes(v.total));
        bar.custom = [this, frac, txt](ui::Node& n) {
            auto& L = layout();
            auto& R = r();
            n.column().align(YGAlignStretch).justify(YGJustifyCenter).pad(14, 0).gap(9);
            n.add(L.label(txt, Semibold, 13, kInk));
            ui::Node& b = L.box().h(16);
            b.onPaint([&R, frac](const Rect& f) {
                R.rect(f, 5, fg(0.10f));
                R.pushClip({f.x, f.y, std::max(10.f, f.w * frac), f.h});
                R.rectGradient(f, 5, frac > 0.9f ? cRed : Color::rgb(80, 160, 255), frac > 0.9f ? cRed : cBlue);
                R.popClip();
            });
            n.add(b);
        };
        g.rows.push_back(bar);
        g.rows.push_back(value(tr("Device"), v.device));
        g.rows.push_back(value(tr("Format"), v.fs));
        g.rows.push_back(value(tr("Available"), bytes(v.free)));
        p.groups.push_back(g);
    }
    Group t{tr("Recommendations")};
    t.rows.push_back(gsToggle(tr("Empty Trash automatically"), PRIV, "remove-old-trash-files", false,
                              tr("Delete items that have been in the Trash for a while")));
    t.rows.push_back(gsToggle(tr("Remove old temporary files"), PRIV, "remove-old-temp-files"));
    p.groups.push_back(t);
    return p;
}

Page SystemSettings::loginItems() {
    Page p;
    Group g{tr("Open at Login"), tr("These items open automatically when you log in.")};
    for (auto& li : S::loginItems()) {
        std::string id = li.id;
        Row r = toggle(li.name, li.enabled, [id](bool v) { S::setLoginItemEnabled(id, v); });
        r.detail = li.exec.size() > 60 ? li.exec.substr(0, 57) + "…" : li.exec;
        g.rows.push_back(r);
    }
    if (g.rows.empty()) g.rows.push_back(value(tr("No login items"), ""));
    p.groups.push_back(g);
    return p;
}

// ---------------------------------------------------------- Default Apps
// What opens links and each kind of file: the same choice Files' Open With and every other app follow
// (GIO's defaults, kept in ~/.config/mimeapps.list).
struct DefaultKind {
    const char* name;                 // English (tr)
    const char* sym;
    Color tile;
    std::vector<const char*> types;   // the first one decides what is listed and what is shown as chosen
};
static const std::vector<DefaultKind>& defaultKinds() {
    static const std::vector<DefaultKind> k = {
        {N_("Web Browser"), "globe", cBlue, {"x-scheme-handler/https", "x-scheme-handler/http", "text/html", "application/xhtml+xml"}},
        {N_("Email"), "envelope", cTeal, {"x-scheme-handler/mailto"}},
        {N_("Folders"), "folder.fill", cBlue, {"inode/directory"}},
        {N_("Text"), "text.document", cGray, {"text/plain", "text/markdown", "text/x-log"}},
        {N_("PDF Documents"), "document", cRed, {"application/pdf"}},
        {N_("Pictures"), "photo", cOrange,
         {"image/jpeg", "image/png", "image/gif", "image/webp", "image/bmp", "image/tiff", "image/avif", "image/heif", "image/svg+xml"}},
        {N_("Music"), "music.note", cPink,
         {"audio/mpeg", "audio/flac", "audio/x-flac", "audio/ogg", "audio/x-vorbis+ogg", "audio/opus", "audio/x-wav", "audio/wav",
          "audio/mp4", "audio/x-m4a", "audio/aac"}},
        {N_("Videos"), "film", cPurple,
         {"video/mp4", "video/x-matroska", "video/webm", "video/quicktime", "video/x-msvideo", "video/mpeg", "video/ogg"}},
    };
    return k;
}

// an app's name as the rest of the system shows it (Launchpad's, in the user's language)
static std::string appName(GAppInfo* a) {
    std::string id = g_app_info_get_id(a) ? g_app_info_get_id(a) : "";
    for (auto& app : sphere::apps::all()) {
        bool ours = app.sphere && id == "org.velocityos." + app.sphereAppId + ".desktop";
        if (app.id == id || ours) return app.displayName();
    }
    return g_app_info_get_display_name(a);
}

static bool supports(GAppInfo* a, const char* type) {
    if (const char** t = g_app_info_get_supported_types(a))
        for (; *t; t++)
            if (g_content_type_equals(*t, type)) return true;
    return false;
}

Page SystemSettings::defaultApps() {
    Page p;
    p.heroTitle = tr("Default Apps");
    p.heroText = tr("Choose the app that opens links, email addresses and each kind of file when you open them.");
    p.heroIcon = "app";
    p.heroTile = cBlue;
    Group g;
    for (const auto& k : defaultKinds()) {
        const char* main = k.types[0];
        std::vector<std::string> ids, names;
        int sel = -1;
        GAppInfo* cur = g_app_info_get_default_for_type(main, FALSE);
        std::string curId = cur && g_app_info_get_id(cur) ? g_app_info_get_id(cur) : "";
        GList* all = g_app_info_get_all_for_type(main);
        for (GList* l = all; l; l = l->next) {
            GAppInfo* a = G_APP_INFO(l->data);
            std::string id = g_app_info_get_id(a) ? g_app_info_get_id(a) : "";
            if (id.empty() || std::find(ids.begin(), ids.end(), id) != ids.end()) continue;
            if (!g_app_info_should_show(a) && id != curId) continue;   // helpers that are not apps
            ids.push_back(id);
            names.push_back(appName(a));
        }
        g_list_free_full(all, g_object_unref);
        if (cur) g_object_unref(cur);
        // by name, the same name twice told apart by its id
        std::vector<size_t> order(ids.size());
        for (size_t i = 0; i < order.size(); i++) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return names[a] < names[b]; });
        std::vector<std::string> sortedIds, opts;
        for (size_t i : order) {
            sortedIds.push_back(ids[i]);
            int same = (int)std::count(names.begin(), names.end(), names[i]);
            opts.push_back(same > 1 ? names[i] + " (" + ids[i].substr(0, ids[i].size() - 8) + ")" : names[i]);
            if (ids[i] == curId) sel = (int)opts.size() - 1;
        }
        Row r;
        if (opts.empty()) {
            r = value(tr(k.name), tr("No app installed"));
        } else {
            std::vector<const char*> types = k.types;
            r = popup(tr(k.name), opts, sel, [this, sortedIds, types](int i) {
                if (i < 0 || i >= (int)sortedIds.size()) return;
                GDesktopAppInfo* d = g_desktop_app_info_new(sortedIds[i].c_str());
                if (!d) return;
                GAppInfo* a = G_APP_INFO(d);
                std::string err;
                for (size_t t = 0; t < types.size(); t++) {
                    // the first type always (it is what the user chose for); the rest only where the app opens them
                    if (t > 0 && !supports(a, types[t])) continue;
                    GError* e = nullptr;
                    if (!g_app_info_set_as_default_for_type(a, types[t], &e) && e) {
                        if (err.empty()) err = e->message;
                        g_error_free(e);
                    }
                }
                g_object_unref(d);
                if (!err.empty()) alert(tr("The default app couldn't be changed."), err);
                redraw();
            });
            if (sel < 0) r.detail = tr("Not chosen: apps ask which one to use");
        }
        g.rows.push_back(withIcon(r, k.sym, k.tile));
    }
    p.groups.push_back(g);
    Group reset;
    reset.rows.push_back(button(tr("Use the apps that came with the system"), tr("Reset…"), [this] {
        confirm(tr("Use the apps that came with the system?"),
                tr("The defaults chosen here go back to the ones your system was set up with."), tr("Reset"), [this] {
                    for (const auto& k : defaultKinds())
                        for (const char* t : k.types) g_app_info_reset_type_associations(t);
                    redraw();
                });
    }));
    p.groups.push_back(reset);
    return p;
}

// ---------------------------------------------------------- Boot Manager
// GRUB's menu and settings, the kernels, and the kernel's modules (boot.h). Changes go through
// velocity-boot (an administrator); they count from the next start.
static std::string sizeText(long long b) {
    char s[32];
    if (b >= 1000LL * 1000 * 1000) snprintf(s, sizeof s, "%.1f GB", b / 1e9);
    else if (b >= 1000 * 1000) snprintf(s, sizeof s, "%.0f MB", b / 1e6);
    else snprintf(s, sizeof s, "%.0f KB", std::max(1.0, b / 1e3));
    return s;
}

void SystemSettings::openBootManager() {
    push(N_("Boot Manager"), [this] { return bootManager(); });
    boot::refresh([this] { redraw(); });
}

void SystemSettings::bootChange(std::vector<std::string> args, const char* doing) {
    boot::change(std::move(args), doing, [this](bool ok, const std::string& err) {
        if (!ok) alert(tr("The change couldn't be made."), tr(err.c_str()));
        if (auto next = std::move(pendingItems_)) {
            pendingItems_ = nullptr;
            if (ok) next();
        }
        redraw();
    });
    redraw();
}

Page SystemSettings::bootManager() {
    const boot::State& st = boot::state();
    const boot::Grub& g = st.grub;
    Page p;
    p.heroTitle = tr("Boot Manager");
    p.heroText = tr("Choose what happens when this computer starts: the boot menu, the kernel and its modules. Changes count from the next restart.");
    p.heroIcon = "power";
    p.heroTile = cGray;
    if (!boot::busy().empty()) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    const bool idle = boot::busy().empty();

    // ---- the boot menu (GRUB)
    Group menu{tr("Boot Menu"), g.present ? (g.version.empty() ? std::string("GRUB") : "GRUB " + g.version) : ""};
    if (!st.read) {
        menu.rows.push_back(value(tr("Reading…"), ""));
        menu.rows.back().busy = true;
    } else if (!g.present) {
        menu.rows.push_back(value(tr("This computer doesn't start with GRUB"), ""));
    } else {
        // when the menu shows
        std::string style = g.get("GRUB_TIMEOUT_STYLE", "menu");
        int timeout = atoi(g.get("GRUB_TIMEOUT", "5").c_str());
        static const char* styles[] = {"menu", "countdown", "hidden"};
        int ss = style == "hidden" ? 2 : style == "countdown" ? 1 : 0;
        Row show = popup(tr("Show the menu"), {tr("Always"), tr("As a countdown"), tr("Only when Esc is held")}, ss,
                         [this](int i) { bootGrub({"TIMEOUT_STYLE", styles[std::clamp(i, 0, 2)]}); });
        show.enabled = idle;
        menu.rows.push_back(withIcon(show, "list.bullet", cGray));
        // how long
        std::vector<std::pair<int, std::string>> waits = {{0, tr("Start right away")}, {3, seconds(3)}, {5, seconds(5)},
                                                          {10, seconds(10)}, {30, seconds(30)}, {-1, tr("Until I choose")}};
        int ws = -1;
        std::vector<std::string> wn;
        for (size_t i = 0; i < waits.size(); i++) {
            wn.push_back(waits[i].second);
            if (waits[i].first == timeout) ws = (int)i;
        }
        if (ws < 0) {
            waits.push_back({timeout, seconds(timeout)});
            wn.push_back(waits.back().second);
            ws = (int)wn.size() - 1;
        }
        Row wait = popup(tr("Wait before starting"), wn, ws, [this, waits](int i) {
            if (i >= 0 && i < (int)waits.size()) bootGrub({"TIMEOUT", std::to_string(waits[i].first)});
        });
        wait.enabled = idle;
        menu.rows.push_back(withIcon(wait, "clock.fill", cGray));
        // what starts
        std::string def = g.get("GRUB_DEFAULT", "0");
        std::vector<std::string> opts = {tr("The first entry"), tr("The one used last time")}, values = {"0", "saved"};
        for (auto& e : g.entries) {
            if (e.submenu) continue;
            opts.push_back(e.inside ? "    " + e.title : e.title);
            values.push_back(e.value);
        }
        for (auto& it : st.items)   // yours, before the menu is read again
            if (std::find(values.begin(), values.end(), it.id) == values.end()) {
                opts.push_back(it.title);
                values.push_back(it.id);
            }
        int ds = -1;
        for (size_t i = 0; i < values.size(); i++)
            if (values[i] == def) ds = (int)i;
        if (ds < 0 && !def.empty() && def.find_first_not_of("0123456789") == std::string::npos) {
            // a number: the menu's top-level entry by position
            int n = atoi(def.c_str()), k = 0;
            for (size_t i = 0; i < g.entries.size(); i++)
                if (!g.entries[i].inside && k++ == n) {
                    for (size_t j = 2; j < values.size(); j++)
                        if (values[j] == g.entries[i].value) ds = (int)j;
                    if (n == 0) ds = 0;
                }
            if (g.entries.empty() && n == 0) ds = 0;
        }
        if (ds < 0) {   // set to something not in the menu now (an entry since removed, a title)
            opts.push_back(def);
            values.push_back(def);
            ds = (int)opts.size() - 1;
        }
        Row start = popup(tr("Start"), opts, ds, [this, values](int i) {
            if (i < 0 || i >= (int)values.size()) return;
            bootGrub({"DEFAULT", values[i], "SAVEDEFAULT", values[i] == "saved" ? "true" : "false"});
        });
        start.enabled = idle;
        if (!g.entriesKnown) start.detail = tr("The menu's entries can be read once Velocity OS is installed with its system files.");
        menu.rows.push_back(withIcon(start, "play.fill", cGray));
        size_t shown = st.items.size();
        for (auto& e : g.entries)
            if (!e.submenu && e.id.rfind("velocityos-", 0) != 0) shown++;
        menu.rows.push_back(withIcon(link(tr("Boot Items"), [this] { push(N_("Boot Items"), [this] { return bootItems(); }); },
                                          g.entriesKnown || !st.items.empty() ? trf("%1 in the menu", shown) : ""),
                                     "list.clipboard", cGray));
        Row others = toggle(tr("Look for other systems"), g.get("GRUB_DISABLE_OS_PROBER", "true") != "true",
                            [this](bool on) { bootGrub({"DISABLE_OS_PROBER", on ? "false" : "true"}); },
                            tr("Windows or another Linux on this computer gets an entry in the menu"));
        others.enabled = idle;
        menu.rows.push_back(withIcon(others, "desktopcomputer", cGray));
    }
    p.groups.push_back(menu);

    // ---- the kernel
    Group k{tr("Kernel")};
    {
        std::string running;
        for (auto& kr : st.kernels)
            if (kr.running) running = kr.version;
        if (running.empty()) {
            struct utsname u{};
            uname(&u);
            running = u.release;
        }
        k.rows.push_back(withIcon(link(tr("Installed Kernels"), [this] { push(N_("Installed Kernels"), [this] { return bootKernels(); }); },
                                       trf("%1 installed", st.kernels.size())),
                                  "cpu", cGray));
        k.rows.back().detail = trf("Running: %1", running);
        if (g.present) {
            std::string cmd = g.get("GRUB_CMDLINE_LINUX_DEFAULT");
            auto words = [](const std::string& s) {
                std::vector<std::string> w;
                std::istringstream in(s);
                std::string x;
                while (in >> x) w.push_back(x);
                return w;
            };
            auto ws = words(cmd);
            bool quiet = std::find(ws.begin(), ws.end(), "quiet") != ws.end();
            Row verbose = toggle(tr("Show messages while starting"), !quiet, [this, ws](bool on) {
                std::string out;
                for (auto& w : ws)
                    if (w != "quiet" && w != "splash") out += (out.empty() ? "" : " ") + w;
                if (!on) out = "quiet splash" + std::string(out.empty() ? "" : " ") + out;
                bootGrub({"CMDLINE_LINUX_DEFAULT", out});
            }, tr("Instead of the startup animation, what the system is doing"));
            verbose.enabled = idle;
            k.rows.push_back(withIcon(verbose, "terminal.fill", cGray));
            Row params = link(tr("Kernel Parameters"), [this, cmd] {
                ask(tr("Kernel Parameters"),
                    tr("What the kernel is told when this computer starts, separated by spaces (for example: quiet splash nvidia-drm.modeset=1). A wrong parameter can keep the computer from starting: the boot menu's other entries still work."),
                    tr("Save"), false, [this](const std::string& v) { bootGrub({"CMDLINE_LINUX_DEFAULT", v}); }, cmd,
                    [](const std::string& v) -> std::string {
                        if (v.size() > 1024) return tr("That's too long.");
                        if (v.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._,:=/+@%~-") != std::string::npos)
                            return tr("Only letters, digits, spaces and . _ , : = / + @ % ~ - can be used.");
                        return "";
                    });
            }, cmd.empty() ? tr("None") : cmd.size() > 36 ? cmd.substr(0, 33) + "…" : cmd);
            params.enabled = idle;
            k.rows.push_back(withIcon(params, "pencil", cGray));
        }
    }
    p.groups.push_back(k);

    // ---- modules
    Group m{tr("Kernel Modules"), tr("The kernel's drivers and features that load when they are needed.")};
    std::string sum = trf("%1 loaded", st.loaded.size());
    if (!st.blocked.empty()) sum += " · " + trf("%1 blocked", st.blocked.size());
    m.rows.push_back(withIcon(link(tr("Kernel Modules"), [this] { push(N_("Kernel Modules"), [this] { return bootModules(); }); }, sum),
                              "square.stack.3d.up", cGray));
    p.groups.push_back(m);

    if (g.present && !g.writes.empty()) {
        Group note{"", trf("Velocity OS keeps these choices in %1.", g.writes)};
        p.groups.push_back(note);
    }
    return p;
}

Page SystemSettings::bootKernels() {
    const boot::State& st = boot::state();
    Page p;
    Group g{tr("Installed Kernels"), tr("The boot menu has an entry for each. Your package manager installs and removes them.")};
    for (auto& kr : st.kernels) {
        Row r = value(kr.version, sizeText(kr.size));
        std::tm t{};
        localtime_r(&kr.installed, &t);
        r.detail = kr.running ? trf("Running now · installed %1", i18n::strftime("%-d %b %Y", t))
                              : trf("Installed %1", i18n::strftime("%-d %b %Y", t));
        if (kr.running) r.trail.push_back("checkmark");
        g.rows.push_back(withIcon(r, "cpu", kr.running ? cGreen : cGray));
    }
    if (g.rows.empty()) g.rows.push_back(value(tr("No kernels found in /boot"), ""));
    p.groups.push_back(g);
    return p;
}

Page SystemSettings::bootModules() {
    const boot::State& st = boot::state();
    Page p;
    const bool idle = boot::busy().empty();
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    auto nameCheck = [](const std::string& v) -> std::string {
        if (v.empty() || v.size() > 64 || v.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            return tr("A module's name is letters, digits, _ and -.");
        return "";
    };
    // kept from loading
    Group blocked{tr("Blocked"), tr("These don't load by themselves, at startup or when a device needs them.")};
    for (auto& name : st.blocked) {
        Row r = button(name, tr("Unblock"), [this, name] { bootChange({"module", "unblock", name}, N_("Updating the startup files…")); });
        r.enabled = idle;
        blocked.rows.push_back(r);
    }
    Row addB = button(st.blocked.empty() ? tr("No modules blocked") : "", tr("Block a Module…"), [this, nameCheck] {
        ask(tr("Block a Module"), tr("The module's name, as the list of loaded modules shows it (for example: nouveau)."), tr("Block"), false,
            [this](const std::string& v) { bootChange({"module", "block", v}, N_("Updating the startup files…")); }, "", nameCheck);
    });
    addB.enabled = idle;
    blocked.rows.push_back(addB);
    p.groups.push_back(blocked);
    // loaded at every start
    Group autoload{tr("Load at Startup"), tr("These load every time the computer starts, needed or not.")};
    for (auto& name : st.autoload) {
        Row r = button(name, tr("Remove"), [this, name] { bootChange({"module", "noautoload", name}, N_("Saving…")); });
        r.enabled = idle;
        autoload.rows.push_back(r);
    }
    Row addA = button(st.autoload.empty() ? tr("None added") : "", tr("Add a Module…"), [this, nameCheck] {
        ask(tr("Load a Module at Startup"), tr("The module's name (for example: v4l2loopback)."), tr("Add"), false,
            [this](const std::string& v) { bootChange({"module", "autoload", v}, N_("Saving…")); }, "", nameCheck);
    });
    addA.enabled = idle;
    autoload.rows.push_back(addA);
    p.groups.push_back(autoload);
    // loaded now
    Group now{trf("Loaded Now (%1)", st.loaded.size())};
    for (auto& mod : st.loaded) {
        std::string name = mod.name;
        Row r = link(name, [this, name] { push(name, [this, name] { return moduleDetail(name); }, true); }, sizeText(mod.size));
        if (!mod.usedBy.empty()) {
            std::string by;
            for (size_t i = 0; i < mod.usedBy.size() && i < 4; i++) by += (i ? ", " : "") + mod.usedBy[i];
            if (mod.usedBy.size() > 4) by += ", …";
            r.detail = trf("Used by %1", by);
        }
        if (st.options.count(name)) r.trail.push_back("gearshape.fill");
        now.rows.push_back(r);
    }
    p.groups.push_back(now);
    return p;
}

Page SystemSettings::moduleDetail(const std::string& name) {
    const boot::State& st = boot::state();
    const bool idle = boot::busy().empty();
    boot::ModInfo mi = boot::info(name);
    const boot::Module* loaded = nullptr;
    for (auto& m : st.loaded)
        if (m.name == name) loaded = &m;
    Page p;
    p.heroTitle = name;
    p.heroText = mi.description.empty() ? tr("A kernel module") : mi.description;
    p.heroIcon = "square.stack.3d.up";
    p.heroTile = cGray;
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    Group about;
    about.rows.push_back(value(tr("Status"), loaded ? tr("Loaded") : tr("Not loaded")));
    if (loaded) {
        about.rows.push_back(value(tr("Size in memory"), sizeText(loaded->size)));
        std::string by;
        for (auto& u : loaded->usedBy) by += (by.empty() ? "" : ", ") + u;
        about.rows.push_back(value(tr("Used by"), by.empty() ? (loaded->users ? trf("%1 users", loaded->users) : tr("Nothing")) : by));
    }
    if (!mi.version.empty()) about.rows.push_back(value(tr("Version"), mi.version));
    if (!mi.license.empty()) about.rows.push_back(value(tr("License"), mi.license));
    if (!mi.file.empty()) {
        std::string f = mi.file.size() > 48 ? "…" + mi.file.substr(mi.file.size() - 46) : mi.file;
        about.rows.push_back(value(tr("File"), f));
    }
    p.groups.push_back(about);

    Group startup{tr("At Startup")};
    bool isBlocked = std::find(st.blocked.begin(), st.blocked.end(), name) != st.blocked.end();
    bool isAuto = std::find(st.autoload.begin(), st.autoload.end(), name) != st.autoload.end();
    Row a = toggle(tr("Load at every start"), isAuto, [this, name](bool on) {
        bootChange({"module", on ? "autoload" : "noautoload", name}, N_("Saving…"));
    });
    a.enabled = idle && !isBlocked;
    startup.rows.push_back(a);
    Row b = toggle(tr("Block"), isBlocked, [this, name](bool on) {
        bootChange({"module", on ? "block" : "unblock", name}, N_("Updating the startup files…"));
    }, tr("Keeps it from loading by itself; it stays loaded until the next restart"));
    b.enabled = idle;
    startup.rows.push_back(b);
    auto opt = st.options.find(name);
    std::string cur = opt == st.options.end() ? "" : opt->second;
    Row o = link(tr("Options"), [this, name, cur] {
        ask(tr("Options"), tr("Given to the module each time it loads, separated by spaces (for example: modeset=1). Leave it empty for none."),
            tr("Save"), false,
            [this, name](const std::string& v) { bootChange({"module", "options", name, v}, N_("Updating the startup files…")); }, cur,
            [](const std::string& v) -> std::string {
                if (v.size() > 512) return tr("That's too long.");
                if (v.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.,:=+- ") != std::string::npos)
                    return tr("Only letters, digits, spaces and _ . , : = + - can be used.");
                return "";
            });
    }, cur.empty() ? tr("None") : cur);
    o.enabled = idle;
    startup.rows.push_back(o);
    p.groups.push_back(startup);

    if (!mi.params.empty()) {
        Group params{tr("Parameters"), tr("What its options can set.")};
        for (size_t i = 0; i < mi.params.size() && i < 40; i++) {
            Row r = value(mi.params[i].first, "");
            std::string d = mi.params[i].second;
            r.detail = d.size() > 110 ? d.substr(0, 107) + "…" : d;
            params.rows.push_back(r);
        }
        p.groups.push_back(params);
    }

    Group now;
    if (loaded) {
        Row u = button(tr("Unload it now"), tr("Unload"), [this, name] {
            confirm(trf("Unload “%1”?", name),
                    tr("Devices and programs using it stop working until it is loaded again. Some modules can't be unloaded while in use."),
                    tr("Unload"), [this, name] { bootChange({"module", "unload", name}, N_("Unloading…")); });
        });
        u.danger = true;
        u.enabled = idle && loaded->users == 0;
        if (loaded->users) u.detail = tr("In use: it can't be unloaded now");
        now.rows.push_back(u);
    } else {
        Row l = button(tr("Load it now"), tr("Load"), [this, name] { bootChange({"module", "load", name}, N_("Loading…")); });
        l.enabled = idle && !isBlocked;
        now.rows.push_back(l);
    }
    p.groups.push_back(now);
    return p;
}

// ---- the boot menu's items: yours (made in a page of their own) and the system's (read only, copied to edit)
static const char* kItemKinds[] = {"linux", "efi", "firmware", "reboot", "halt"};
static const char* kItemKindNames[] = {N_("A Linux kernel"), N_("Another EFI program"), N_("The firmware settings"), N_("Restart"),
                                       N_("Shut down")};
static const char* itemIcon(const std::string& kind) {
    return kind == "linux" ? "cpu" : kind == "efi" ? "internaldrive" : kind == "firmware" ? "gearshape.fill"
         : kind == "reboot" ? "arrow.clockwise" : "power";
}
// what a new item is called until it is named
static std::string itemDefaultTitle(const std::string& kind) {
    return kind == "linux" ? tr("Velocity OS (my settings)") : kind == "efi" ? tr("Windows") : kind == "firmware" ? tr("Firmware Settings")
         : kind == "reboot" ? tr("Restart") : tr("Shut Down");
}
static std::string itemKindName(const std::string& kind) {
    for (size_t i = 0; i < 5; i++)
        if (kind == kItemKinds[i]) return tr(kItemKindNames[i]);
    return kind;
}

void SystemSettings::editItem(boot::Item it, bool isNew) {
    itemDraft_ = std::move(it);
    itemIsNew_ = isNew;
    push(isNew ? N_("New Boot Item") : N_("Boot Item"), [this] { return bootItemEdit(); });
}

Page SystemSettings::bootItems() {
    const boot::State& st = boot::state();
    const boot::Grub& g = st.grub;
    const bool idle = boot::busy().empty();
    Page p;
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    if (!g.present) {
        Group none;
        none.rows.push_back(value(tr("This computer doesn't start with GRUB"), ""));
        p.groups.push_back(none);
        return p;
    }
    std::string def = g.get("GRUB_DEFAULT", "0");

    // yours
    Group mine{tr("Your Items"), tr("A kernel with parameters of its own, another system, the firmware settings…")};
    for (auto& it : st.items) {
        boot::Item copy = it;
        Row r = link(it.title, [this, copy] { editItem(copy, false); });
        if (it.kind == "linux") r.detail = it.a.substr(it.a.rfind('/') + 1) + (it.params.empty() ? "" : " · " + it.params);
        else if (it.kind == "efi") r.detail = it.a;
        else r.detail = itemKindName(it.kind);
        if (r.detail.size() > 70) r.detail = r.detail.substr(0, 67) + "…";
        if (def == it.id) r.trail.push_back("checkmark");
        mine.rows.push_back(withIcon(r, itemIcon(it.kind), cBlue));
    }
    Row add = button(st.items.empty() ? tr("None added") : "", tr("Add an Item…"), [this] {
        boot::Item it;
        it.id = boot::newItemId();
        it.kind = "linux";
        auto ks = boot::kernelFiles();
        if (!ks.empty()) {
            it.a = ks.front();
            it.b = boot::initrdFor(it.a);
        }
        it.params = boot::state().grub.get("GRUB_CMDLINE_LINUX_DEFAULT");
        it.title = itemDefaultTitle("linux");
        editItem(it, true);
    });
    add.enabled = idle;
    mine.rows.push_back(add);
    if (!st.items.empty()) {
        Row place = popup(tr("Place them"), {tr("Before the system's entries"), tr("After the system's entries")}, st.itemsFirst ? 0 : 1,
                          [this](int i) { saveItems(boot::state().items, i == 0, N_("Updating the boot menu…")); });
        place.enabled = idle;
        mine.rows.push_back(place);
    }
    p.groups.push_back(mine);

    // the system's
    Group sys{tr("System Entries"), tr("Made again each time the menu is made: copy one to change it.")};
    if (!g.entriesKnown) sys.rows.push_back(value(tr("The menu's entries can be read once Velocity OS is installed with its system files."), ""));
    for (auto& e : g.entries) {
        if (e.id.rfind("velocityos-", 0) == 0) continue;   // yours, above
        if (e.submenu) {
            Row r = value(e.title, tr("Submenu"));
            sys.rows.push_back(withIcon(r, "list.bullet", cGray));
            continue;
        }
        std::string v = e.value;
        Row r = link(e.inside ? "      " + e.title : e.title, [this, v] { push(N_("Boot Entry"), [this, v] { return bootEntry(v); }); });
        if (def == e.value) r.trail.push_back("checkmark");
        sys.rows.push_back(e.inside ? r : withIcon(r, e.kernel.empty() ? "gearshape.fill" : "cpu", cGray));
    }
    p.groups.push_back(sys);

    // how the system lists them
    Group how{tr("How the System Lists Them")};
    Row rec = toggle(tr("Recovery mode entries"), g.get("GRUB_DISABLE_RECOVERY", "false") != "true",
                     [this](bool on) { bootGrub({"DISABLE_RECOVERY", on ? "false" : "true"}); },
                     tr("A way into a root shell for repairs, for each kernel"));
    rec.enabled = idle;
    how.rows.push_back(rec);
    std::string noSub = g.get("GRUB_DISABLE_SUBMENU", "false");
    Row sub = toggle(tr("Older kernels in a submenu"), noSub != "true" && noSub != "y" && noSub != "yes",
                     [this](bool on) { bootGrub({"DISABLE_SUBMENU", on ? "false" : "true"}); },
                     tr("Off: every kernel has an entry in the menu itself"));
    sub.enabled = idle;
    how.rows.push_back(sub);
    std::string dist = g.get("GRUB_DISTRIBUTOR");
    Row name = link(tr("System name"), [this, dist] {
        ask(tr("System Name"), tr("What the system's entries are called in the boot menu (for example: Velocity OS)."), tr("Save"), false,
            [this](const std::string& v) { bootGrub({"DISTRIBUTOR", v}); }, dist, [](const std::string& v) -> std::string {
                boot::Item t;
                t.kind = "reboot";
                t.title = v;
                std::string why = boot::itemProblem(t);
                return why.empty() ? "" : tr(why.c_str());
            });
    }, dist);
    name.enabled = idle;
    how.rows.push_back(name);
    p.groups.push_back(how);
    return p;
}

Page SystemSettings::bootEntry(const std::string& v) {
    const boot::State& st = boot::state();
    const boot::Grub& g = st.grub;
    const bool idle = boot::busy().empty();
    const boot::Entry* e = nullptr;
    for (auto& x : g.entries)
        if (x.value == v) e = &x;
    Page p;
    if (!e) {
        Group gone;
        gone.rows.push_back(value(tr("This entry isn't in the menu any more"), ""));
        p.groups.push_back(gone);
        return p;
    }
    p.heroTitle = e->title;
    p.heroText = tr("Made by the system: changes to it would be undone the next time the menu is made. Make a copy to change it.");
    p.heroIcon = e->kernel.empty() ? "gearshape.fill" : "cpu";
    p.heroTile = cGray;
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    Group about;
    if (!e->id.empty()) about.rows.push_back(value(tr("ID"), e->id.size() > 44 ? "…" + e->id.substr(e->id.size() - 42) : e->id));
    if (!e->kernel.empty()) {
        about.rows.push_back(value(tr("Kernel"), e->kernel));
        about.rows.push_back(value(tr("Initramfs"), e->initrd.empty() ? tr("None") : e->initrd));
        Row pr = value(tr("Kernel Parameters"), "");
        pr.detail = e->params.empty() ? tr("None") : e->params;
        about.rows.push_back(pr);
    }
    p.groups.push_back(about);

    Group act;
    bool isDefault = g.get("GRUB_DEFAULT", "0") == e->value;
    Row d = button(isDefault ? tr("Starts by default") : tr("Start it by default"), tr("Use"), [this, v] {
        bootGrub({"DEFAULT", v, "SAVEDEFAULT", "false"});
    });
    d.enabled = idle && !isDefault;
    act.rows.push_back(d);
    if (!e->kernel.empty()) {
        boot::Entry copy = *e;
        Row c = button(tr("Make a copy to change"), tr("Copy…"), [this, copy] {
            boot::Item it = boot::copyOf(copy);
            it.id = boot::newItemId();
            it.title = trf("%1 (copy)", copy.title);
            if (it.title.size() > 200) it.title = it.title.substr(0, 200);
            editItem(it, true);
        });
        c.detail = tr("Starts the same kernel; its name and parameters are yours to change");
        c.enabled = idle;
        act.rows.push_back(c);
    }
    p.groups.push_back(act);
    return p;
}

Page SystemSettings::bootItemEdit() {
    const bool idle = boot::busy().empty();
    boot::Item& it = itemDraft_;
    Page p;
    p.heroTitle = it.title.empty() ? tr("New Boot Item") : it.title;
    p.heroText = itemIsNew_ ? tr("It appears in the boot menu once it is saved.") : tr("Changes count once they are saved.");
    p.heroIcon = itemIcon(it.kind);
    p.heroTile = cBlue;
    if (!idle) {
        Group b;
        b.rows.push_back(value(tr(boot::busy().c_str()), ""));
        b.rows.back().busy = true;
        p.groups.push_back(b);
    }
    auto nameCheck = [](const std::string& v) -> std::string {
        boot::Item t;
        t.kind = "reboot";
        t.title = v;
        std::string why = boot::itemProblem(t);
        return why.empty() ? "" : tr(why.c_str());
    };
    Group what;
    what.rows.push_back(link(tr("Name"), [this, nameCheck] {
        ask(tr("Name"), tr("What the boot menu shows for it."), tr("OK"), false,
            [this](const std::string& v) { itemDraft_.title = v; redraw(); }, itemDraft_.title, nameCheck);
    }, it.title.size() > 40 ? it.title.substr(0, 37) + "…" : it.title));
    std::vector<std::string> kinds;
    int ks = 0;
    for (size_t i = 0; i < 5; i++) {
        kinds.push_back(tr(kItemKindNames[i]));
        if (it.kind == kItemKinds[i]) ks = (int)i;
    }
    what.rows.push_back(popup(tr("It starts"), kinds, ks, [this](int i) {
        boot::Item& d = itemDraft_;
        std::string k = kItemKinds[std::clamp(i, 0, 4)];
        if (k == d.kind) return;
        if (d.title == itemDefaultTitle(d.kind)) d.title = itemDefaultTitle(k);
        d.kind = k;
        d.a = d.b = d.params = "";
        if (k == "linux") {
            auto files = boot::kernelFiles();
            if (!files.empty()) {
                d.a = files.front();
                d.b = boot::initrdFor(d.a);
            }
            d.params = boot::state().grub.get("GRUB_CMDLINE_LINUX_DEFAULT");
        } else if (k == "efi") d.a = "/boot/efi/EFI/Microsoft/Boot/bootmgfw.efi";
        redraw();
    }));
    p.groups.push_back(what);

    if (it.kind == "linux") {
        Group lx{tr("Linux")};
        auto files = boot::kernelFiles();
        if (!it.a.empty() && std::find(files.begin(), files.end(), it.a) == files.end()) files.push_back(it.a);
        std::vector<std::string> names;
        int sel = -1;
        for (size_t i = 0; i < files.size(); i++) {
            std::string n = files[i].substr(files[i].rfind('/') + 1);
            if (n.rfind("vmlinuz-", 0) == 0) n = n.substr(8);
            names.push_back(n);
            if (files[i] == it.a) sel = (int)i;
        }
        if (names.empty()) lx.rows.push_back(value(tr("Kernel"), tr("No kernels found in /boot")));
        else
            lx.rows.push_back(popup(tr("Kernel"), names, std::max(sel, 0), [this, files](int i) {
                if (i < 0 || i >= (int)files.size()) return;
                itemDraft_.a = files[i];
                itemDraft_.b = boot::initrdFor(files[i]);
                redraw();
            }));
        lx.rows.push_back(value(tr("Initramfs"), it.b.empty() ? tr("None") : it.b.substr(it.b.rfind('/') + 1)));
        lx.rows.push_back(link(tr("Kernel Parameters"), [this] {
            ask(tr("Kernel Parameters"),
                tr("What the kernel is told when this item starts it, separated by spaces (for example: nomodeset). Without root=, it starts this system."),
                tr("OK"), false, [this](const std::string& v) { itemDraft_.params = v; redraw(); }, itemDraft_.params,
                [](const std::string& v) -> std::string {
                    boot::Item t;
                    t.kind = "linux";
                    t.title = "x";
                    t.a = "/boot/x";
                    t.params = v;
                    std::string why = boot::itemProblem(t);
                    return why.empty() ? "" : tr(why.c_str());
                });
        }, it.params.empty() ? tr("None") : it.params.size() > 36 ? it.params.substr(0, 33) + "…" : it.params));
        p.groups.push_back(lx);
    } else if (it.kind == "efi") {
        Group efi{tr("EFI Program"), tr("On the EFI system partition, for example /boot/efi/EFI/Microsoft/Boot/bootmgfw.efi for Windows.")};
        efi.rows.push_back(link(tr("Program"), [this] {
            ask(tr("EFI Program"), tr("Its full path, ending in .efi."), tr("OK"), false,
                [this](const std::string& v) { itemDraft_.a = v; redraw(); }, itemDraft_.a, [](const std::string& v) -> std::string {
                    boot::Item t;
                    t.kind = "efi";
                    t.title = "x";
                    t.a = v;
                    std::string why = boot::itemProblem(t);
                    return why.empty() ? "" : tr(why.c_str());
                });
        }, it.a.size() > 40 ? "…" + it.a.substr(it.a.size() - 38) : it.a));
        p.groups.push_back(efi);
    }

    Group save;
    std::string why = boot::itemProblem(it);
    Row s = button(why.empty() ? (itemIsNew_ ? tr("Add it to the boot menu") : tr("Save the changes")) : tr(why.c_str()),
                   itemIsNew_ ? tr("Add") : tr("Save"), [this] {
        std::vector<boot::Item> items = boot::state().items;
        bool found = false;
        for (auto& x : items)
            if (x.id == itemDraft_.id) {
                x = itemDraft_;
                found = true;
            }
        if (!found) items.push_back(itemDraft_);
        saveItems(items, boot::state().itemsFirst, N_("Updating the boot menu…"));
        backToItems();
    });
    bool changed = itemIsNew_;
    for (auto& x : boot::state().items)
        if (x.id == it.id)
            changed = x.kind != it.kind || x.title != it.title || x.a != it.a || x.b != it.b || x.params != it.params;
    s.enabled = idle && why.empty() && changed;
    save.rows.push_back(s);
    p.groups.push_back(save);

    if (!itemIsNew_) {
        const auto& items = boot::state().items;
        int at = -1;
        for (size_t i = 0; i < items.size(); i++)
            if (items[i].id == it.id) at = (int)i;
        Group order;
        if (at >= 0 && items.size() > 1) {
            auto move = [this](int by) {
                std::vector<boot::Item> v = boot::state().items;
                for (size_t i = 0; i < v.size(); i++)
                    if (v[i].id == itemDraft_.id) {
                        size_t j = (size_t)((int)i + by);
                        if (j < v.size()) std::swap(v[i], v[j]);
                        break;
                    }
                saveItems(v, boot::state().itemsFirst, N_("Updating the boot menu…"));
            };
            Row up = button(tr("Move up in the menu"), tr("Move Up"), [move] { move(-1); });
            up.enabled = idle && at > 0;
            order.rows.push_back(up);
            Row down = button(tr("Move down in the menu"), tr("Move Down"), [move] { move(1); });
            down.enabled = idle && at + 1 < (int)items.size();
            order.rows.push_back(down);
        }
        bool isDefault = boot::state().grub.get("GRUB_DEFAULT") == it.id;
        Row d = button(isDefault ? tr("Starts by default") : tr("Start it by default"), tr("Use"), [this] {
            bootGrub({"DEFAULT", itemDraft_.id, "SAVEDEFAULT", "false"});
        });
        d.enabled = idle && !isDefault && at >= 0;
        order.rows.push_back(d);
        Row del = button(tr("Remove it from the boot menu"), tr("Remove…"), [this] {
            confirm(trf("Remove “%1”?", itemDraft_.title), tr("It is taken out of the boot menu. The kernel or program it starts stays."),
                    tr("Remove"), [this] {
                std::vector<boot::Item> v;
                for (auto& x : boot::state().items)
                    if (x.id != itemDraft_.id) v.push_back(x);
                // starting it by default: the first entry instead
                if (boot::state().grub.get("GRUB_DEFAULT") == itemDraft_.id)
                    bootChange({"grub", "DEFAULT", "0", "SAVEDEFAULT", "false"}, N_("Updating the boot menu…"));
                // (one change at a time: the list once that is done)
                std::string id = itemDraft_.id;
                bool first = boot::state().itemsFirst;
                if (boot::busy().empty()) saveItems(v, first, N_("Updating the boot menu…"));
                else pendingItems_ = [this, v, first] { saveItems(v, first, N_("Updating the boot menu…")); };
                backToItems();
            });
        });
        del.danger = true;
        del.enabled = idle && at >= 0;
        order.rows.push_back(del);
        p.groups.push_back(order);
    }
    return p;
}

void SystemSettings::setLanguage(const std::string& code) {
    settings().setStr("language", code);   // "" (follow the system), "en", "th"
    saveSettings();                        // the shell tells the other apps; not this one
    if (i18n::reload()) languageChanged();
    redraw();
}

Page SystemSettings::language() {
    const S::Machine& m = S::machine();
    Page p;
    Group g{tr("Preferred Languages"), tr("The language of menus, dialogs and apps.")};
    // each language by its own name, whatever the language of the moment
    static const char* codes[] = {"", "en", "th"};
    std::string cur = i18n::setting();
    int sel = cur == "en" ? 1 : cur == "th" ? 2 : 0;
    Row lr = withIcon(popup(tr("Language"), {tr("Automatic"), "English", "ไทย"}, sel,
                            [this](int i) { setLanguage(codes[std::clamp(i, 0, 2)]); }),
                      "globe", cBlue);
    lr.detail = sel == 0 ? trf("Automatic: the system's language (%1)", i18n::thai() ? "ไทย" : "English") : "";
    g.rows.push_back(lr);
    const char* lang = getenv("LANG");
    g.rows.push_back(value(tr("System language"), m.locale.empty() ? (lang ? lang : "C") : m.locale));
    // apps from outside Velocity OS take the language at login (the session sets LANGUAGE, LC_MESSAGES)
    if (!cur.empty()) {
        std::string loc = cur == "th" ? "th_TH.UTF-8" : "en_US.UTF-8";
        if (!kbd::localeInstalled(loc)) {
            Row in = button(trf("%1 isn't installed for other apps", cur == "th" ? "ไทย" : "English"),
                            installingLocale_ ? tr("Installing…") : tr("Install…"), [this, loc] {
                installingLocale_ = true;
                redraw();
                kbd::installLocale(loc, [this](bool ok) {
                    installingLocale_ = false;
                    if (!ok) alert(tr("Couldn't install the language"), tr("Generating the locale needs an administrator's password."));
                    redraw();
                });
            });
            in.detail = tr("Velocity OS's own apps use it already. Other apps need its locale (locale-gen).");
            in.enabled = !installingLocale_;
            g.rows.push_back(withIcon(in, "exclamationmark.triangle.fill", cOrange));
        }
    }
    g.subtitle = tr("The language of menus, dialogs and apps. Velocity OS's apps change at once; other apps after you log out and back in.");
    p.groups.push_back(g);
    Group r{tr("Region"), tr("The formats of dates, times, numbers and money, and the units apps use.")};
    std::string region = kbd::region();
    r.rows.push_back(withIcon(link(tr("Region"), [this] { push(N_("Region"), [this] { return regionPicker(); }); },
                                   region.empty() ? tr("Automatic") : kbd::regionName(region)),
                              "globe.asia.australia.fill", cBlue));
    r.rows.push_back(link(tr("Time zone"), [this] { push(N_("Time Zone"), [this] { return timezonePicker(); }); }, m.timezone));
    r.rows.push_back(gsEnum(tr("Time format"), IFACE, "clock-format", {{"24h", tr("24-Hour")}, {"12h", tr("12-Hour")}}));
    time_t t = time(nullptr);
    tm now{};
    localtime_r(&t, &now);
    Row df = value(tr("Date format"), i18n::strftime(tr("%A, %B %-d, %Y"), now));
    df.detail = i18n::strftime(tr("%b %-d, %Y"), now) + "  " + clockTime(now);
    r.rows.push_back(df);
    p.groups.push_back(r);
    if (!region.empty()) {   // the region's own formats, as apps show them
        Group f{tr("Region formats"), tr("Apps outside Velocity OS use these after you log out and back in.")};
        if (!kbd::localeInstalled(region)) {
            Row in = button(tr("Not installed on this computer"), installingLocale_ ? tr("Installing…") : tr("Install…"), [this, region] {
                installingLocale_ = true;
                redraw();
                kbd::installLocale(region, [this](bool ok) {
                    installingLocale_ = false;
                    if (!ok) alert(tr("Couldn't install the region's formats"), tr("Generating the locale needs an administrator's password."));
                    redraw();
                });
            });
            in.detail = tr("Its formats need to be generated (locale-gen) before apps can use them.");
            in.enabled = !installingLocale_;
            f.rows.push_back(withIcon(in, "exclamationmark.triangle.fill", cOrange));
        } else {
            kbd::Formats x = kbd::formats(region);
            f.rows.push_back(value(tr("Date"), x.longDate));
            Row sd = value(tr("Short date"), x.date);
            f.rows.push_back(sd);
            f.rows.push_back(value(tr("Time"), x.time));
            f.rows.push_back(value(tr("Numbers"), x.number));
            f.rows.push_back(value(tr("Currency"), x.currency));
            f.rows.push_back(value(tr("Measurement units"), x.metric ? tr("Metric") : tr("US")));
            tm d{};
            d.tm_wday = x.firstDay;
            f.rows.push_back(value(tr("First day of week"), i18n::strftime("%A", d)));
        }
        p.groups.push_back(f);
    }
    p.groups.push_back(inputSourcesGroup());
    return p;
}

// ------------------------------------------------------- input sources
void SystemSettings::setSources(const std::vector<kbd::Source>& s) {
    kbd::setSources(s);
    kbd::apply();   // the running compositor types with them at once
    redraw();
}

Group SystemSettings::inputSourcesGroup() {
    Group k{tr("Input Sources"), tr("Switch between them in the menu bar or with a shortcut.")};
    auto src = kbd::sources();
    int xkbCount = 0;
    for (auto& s : src) xkbCount += s.first == "xkb";
    for (size_t i = 0; i < src.size(); i++) {
        const auto [type, id] = src[i];
        std::string name = type == "xkb" ? kbd::layoutName(id) : id;
        Row r = button(name, tr("Remove"), [this, i] {
            auto s = kbd::sources();
            if (i < s.size()) s.erase(s.begin() + (long)i);
            setSources(s);
        });
        if (src.size() == 1) r = value(name, "");   // one is always left: nothing to remove
        std::string badge;
        if (type == "xkb") {
            if (const kbd::Layout* l = kbd::findLayout(id)) {
                if (!l->languages.empty()) r.detail = kbd::languageName(l->languages[0]);
                badge = l->shortName;
            }
        } else {
            r.detail = trf("Input method (%1)", type);
        }
        if (i == 0) r.detail += std::string(r.detail.empty() ? "" : " · ") + tr("Used first");
        r = withIcon(r, "keyboard.fill", cGray);
        k.rows.push_back(r);
    }
    k.rows.push_back(withIcon(link(tr("Add Input Source…"), [this] { push(N_("Add Input Source"), [this] { return addSourceLanguages(); }); }),
                              "plus", cBlue));
    if (xkbCount >= 2) {
        const auto& ch = kbd::switchChoices();
        std::vector<std::string> labels;
        int sel = 0;
        std::string cur = kbd::switchOption();
        for (size_t i = 0; i < ch.size(); i++) {
            labels.push_back(tr(ch[i].label));
            if (cur == ch[i].option) sel = (int)i;
        }
        k.rows.push_back(withIcon(popup(tr("Switch input sources with"), labels, sel, [](int i) {
                                      const auto& ch = kbd::switchChoices();
                                      if (i < 0 || i >= (int)ch.size()) return;
                                      kbd::setSwitchOption(ch[i].option);
                                      kbd::apply();
                                  }),
                                  "globe", cGray));
    }
    return k;
}

Page SystemSettings::addSourceLanguages() {
    Page p;
    auto langs = kbd::layoutLanguages();
    // first: the languages of the interface and the region, and English
    std::vector<std::string> want = {i18n::thai() ? "tha" : "eng", "eng", "tha"};
    std::string reg = kbd::region();
    if (!reg.empty()) {
        std::string l2 = reg.substr(0, reg.find('_'));
        for (auto& l : langs)
            if (kbd::languageName(l2) == l.name) want.insert(want.begin(), l.code);
    }
    Group sug{tr("Suggested")};
    std::vector<std::string> shown;
    for (auto& code : want) {
        if (std::find(shown.begin(), shown.end(), code) != shown.end()) continue;
        for (auto& l : langs)
            if (l.code == code) {
                std::string c = l.code, n = l.name;
                sug.rows.push_back(link(n, [this, c, n] { push(n, [this, c] { return addSourceLayouts(c); }, true); }));
                shown.push_back(code);
            }
    }
    if (!sug.rows.empty()) p.groups.push_back(sug);
    Group all{tr("All Languages")};
    for (auto& l : langs) {
        std::string c = l.code, n = l.name;
        all.rows.push_back(link(n, [this, c, n] { push(n, [this, c] { return addSourceLayouts(c); }, true); }));
    }
    p.groups.push_back(all);
    return p;
}

Page SystemSettings::addSourceLayouts(const std::string& lang) {
    Page p;
    Group g{"", tr("Choose a layout. The variants type some characters on other keys.")};
    auto have = kbd::sources();
    for (const kbd::Layout* l : kbd::layoutsFor(lang)) {
        std::string id = l->id;
        bool added = std::find(have.begin(), have.end(), kbd::Source{"xkb", id}) != have.end();
        Row r = check(l->name, added, [this, id] {
            auto s = kbd::sources();
            if (std::find(s.begin(), s.end(), kbd::Source{"xkb", id}) == s.end()) s.push_back({"xkb", id});
            setSources(s);
            back();   // the layouts, then the languages
            back();
        });
        r.enabled = !added;
        r.detail = id.find('+') == std::string::npos ? "" : id;
        g.rows.push_back(r);
    }
    p.groups.push_back(g);
    return p;
}

Page SystemSettings::regionPicker() {
    Page p;
    std::string cur = kbd::region();
    auto pick = [this](const std::string& loc) {
        return [this, loc] {
            kbd::setRegion(loc);
            back();
        };
    };
    Group a;
    a.rows.push_back(check(tr("Automatic"), cur.empty(), pick("")));
    a.rows.back().detail = tr("The formats of the system's language");
    p.groups.push_back(a);
    Group inst{tr("On This Computer")}, other{tr("Other Regions"), tr("Their formats need to be generated first: after you choose one, Language & Region offers to, with an administrator's password.")};
    for (const kbd::Region& r : kbd::regions()) {
        auto norm = [](std::string x) {   // th_TH.UTF-8 = th_TH.utf8
            std::string o;
            for (char c : x)
                if (c != '-') o += (char)tolower((unsigned char)c);
            return o;
        };
        Row row = check(r.name, !cur.empty() && norm(cur) == norm(r.locale), pick(r.locale));
        row.detail = r.locale;
        (r.installed ? inst : other).rows.push_back(row);
    }
    if (!inst.rows.empty()) p.groups.push_back(inst);
    p.groups.push_back(other);
    return p;
}

Page SystemSettings::dateTime() {
    const S::Machine& m = S::machine();
    Page p;
    Group g;
    time_t t = time(nullptr);
    tm now{};
    localtime_r(&t, &now);
    std::string when = i18n::strftime(clock12() ? tr("%b %-d, %Y at %-I:%M %p") : tr("%b %-d, %Y at %H:%M"), now);
    Row ntp = toggle(tr("Set time and date automatically"), m.ntp, [](bool v) { S::setNtp(v); }, tr("Synchronized with network time (NTP)"));
    ntp.enabled = m.canNtp;
    g.rows.push_back(ntp);
    g.rows.push_back(value(tr("Date and time"), when));
    p.groups.push_back(g);
    Group z;
    z.rows.push_back(gsToggle(tr("Set time zone automatically"), "org.gnome.desktop.datetime", "automatic-timezone", false,
                              tr("Uses your current location")));
    z.rows.push_back(link(tr("Time zone"), [this] { push(N_("Time Zone"), [this] { return timezonePicker(); }); }, m.timezone));
    p.groups.push_back(z);
    Group c{tr("Clock")};
    c.rows.push_back(gsEnum(tr("Time format"), IFACE, "clock-format", {{"24h", tr("24-Hour")}, {"12h", tr("12-Hour")}}));
    c.rows.push_back(gsToggle(tr("Show the day of the week"), IFACE, "clock-show-weekday"));
    c.rows.push_back(gsToggle(tr("Show the date"), IFACE, "clock-show-date"));
    c.rows.push_back(gsToggle(tr("Display the time with seconds"), IFACE, "clock-show-seconds"));
    p.groups.push_back(c);
    return p;
}

Page SystemSettings::timezonePicker() {
    static const std::vector<std::string> all = S::timezones();
    Page p;
    std::string cur = S::machine().timezone;
    std::map<std::string, Group> regions;
    for (auto& tz : all) {
        auto slash = tz.find('/');
        std::string region = slash == std::string::npos ? "" : tz.substr(0, slash);   // "": UTC, GMT... last
        std::string city = slash == std::string::npos ? tz : tz.substr(slash + 1);
        for (auto& ch : city) if (ch == '_') ch = ' ';
        Group& g = regions[region];
        g.title = region.empty() ? trc("time zones", "Other") : region;
        g.rows.push_back(check(city, tz == cur, [this, tz] {
            S::setTimezone(tz);
            back();
        }));
    }
    std::string curRegion = cur.substr(0, cur.find('/'));
    if (regions.count(curRegion)) p.groups.push_back(regions[curRegion]);   // current region first
    for (auto& [k, g] : regions)
        if (k != curRegion && !k.empty()) p.groups.push_back(g);
    if (regions.count("") && !curRegion.empty()) p.groups.push_back(regions[""]);
    return p;
}

Page SystemSettings::sharing() {
    Page p;
    Group g;
    g.rows.push_back(withIcon(link(tr("Local hostname"), [this] { rename(); }, S::machine().hostname + ".local"), "desktopcomputer", cGray));
    p.groups.push_back(g);
    {   // Nearby (src/apps/nearby): this computer found by others close by, and their files taken in after asking
        Group n{tr("Nearby"), tr("Phones and computers on this network can find this one and offer it files. You are asked before anything is saved in Downloads.")};
        n.rows.push_back(withIcon(toggle(tr("Let others find this computer"), !settings().flag("nearby.off"), [this](bool on) {
            settings().setFlag("nearby.off", !on);
            saveSettings();
            refreshArea();
        }), "dot.radiowaves.left.and.right", cBlue));
        n.rows.push_back(link(tr("Send Files Nearby…"), [this] { openApp("nearby"); }));
        p.groups.push_back(n);
    }
    // each service by its unit names (Arch first, then Debian / Ubuntu), its symbol and tile
    struct Svc { const char* label; std::vector<std::string> units; const char* sym; Color tile; };
    static const Svc svcs[] = {
        {N_("Remote Login (SSH)"), {"sshd.service", "ssh.service"}, "terminal.fill", Color::rgb(44, 44, 46)},
        {N_("File Sharing (Samba)"), {"smb.service", "smbd.service"}, "folder.fill", cBlue},
        {N_("Printer Sharing (CUPS)"), {"cups.service"}, "printer.fill", cGray},
        {N_("Local Network Discovery (Avahi)"), {"avahi-daemon.service"}, "network", cBlue},
        {N_("Remote Desktop"), {"gnome-remote-desktop.service"}, "display", cGray}};
    if (now() - servicesAt_ > 2) {
        std::vector<std::vector<std::string>> names;
        for (auto& v : svcs) names.push_back(v.units);
        services_ = S::services(names);
        servicesAt_ = now();
    }
    if (!sharingAsked_) {   // still unlocked from a moment ago (polkit keeps it a few minutes)?
        sharingAsked_ = true;
        S::authorize("org.freedesktop.systemd1.manage-unit-files", false, [this](bool ok) {
            if (ok != sharingUnlocked_) {
                sharingUnlocked_ = ok;
                redraw();
            }
        });
    }
    Group s{tr("Services"), sharingUnlocked_ ? tr("Running system services (systemd). Turn them on or off; they stay so after a restart.")
                                            : tr("Running system services (systemd). Unlock with an administrator's password to turn them on or off.")};
    {   // the lock
        Row l = withIcon(button(sharingUnlocked_ ? tr("Unlocked") : tr("Locked"), sharingUnlocked_ ? tr("Lock") : tr("Unlock…"),
                                [this] { unlockSharing(!sharingUnlocked_); }),
                         sharingUnlocked_ ? "lock.open.fill" : "lock.fill", sharingUnlocked_ ? cOrange : cGray);
        l.detail = sharingUnlocked_ ? tr("Changes need no password for a few minutes.") : tr("Administrator rights are needed to make changes.");
        l.primary = !sharingUnlocked_;
        l.enabled = !sharingBusy_;
        s.rows.push_back(l);
    }
    for (size_t i = 0; i < std::size(svcs) && i < services_.size(); i++) {
        const S::Service sv = services_[i];
        Row r;
        if (!sv.installed) {
            r = value(tr(svcs[i].label), tr("Not installed"));
        } else {
            r = toggle(tr(svcs[i].label), sv.active, [this, sv](bool on) {
                sharingBusy_ = true;
                S::setService(sv, on, [this, sv, on](bool ok, const std::string& e) {
                    sharingBusy_ = false;
                    servicesAt_ = -100;   // read them again
                    if (!ok) {
                        S::authorize("org.freedesktop.systemd1.manage-unit-files", false, [this](bool still) {
                            sharingUnlocked_ = still;
                            redraw();
                        });
                        alert(on ? tr("Couldn't turn the service on") : tr("Couldn't turn the service off"), e);
                    }
                    redraw();
                });
            });
            r.enabled = sharingUnlocked_ && !sharingBusy_;
            if (sv.active && !sv.enabled) r.detail = tr("On until the next restart");
            else if (!sv.active && sv.enabled) r.detail = tr("Starts at the next restart");
        }
        s.rows.push_back(withIcon(r, svcs[i].sym, svcs[i].tile));
    }
    p.groups.push_back(s);
    return p;
}

void SystemSettings::unlockSharing(bool on) {
    if (!on) {
        S::revokeAuthorizations();
        sharingUnlocked_ = false;
        redraw();
        return;
    }
    sharingBusy_ = true;
    redraw();
    // systemd's "manage unit files" includes starting and stopping them: one password for both
    S::authorize("org.freedesktop.systemd1.manage-unit-files", true, [this](bool ok) {
        sharingBusy_ = false;
        sharingUnlocked_ = ok;
        redraw();
    });
}

// ------------------------------------------------------- Accessibility
Page SystemSettings::accessibility() {
    Page p;
    p.heroTitle = tr("Accessibility");
    p.heroText = tr("Personalize this computer in ways that work best for you with accessibility features.");
    p.heroIcon = "accessibility";
    p.heroTile = cBlue;
    Group v{tr("Vision")};
    v.rows.push_back(withIcon(gsToggle(tr("Screen Reader"), A11Y, "screen-reader-enabled", false, tr("Describes items on the screen aloud")),
                              "person.wave.2.fill", cBlue));
    v.rows.push_back(withIcon(gsToggle(tr("Zoom"), A11Y, "screen-magnifier-enabled", false, tr("Magnify the screen")), "plus.magnifyingglass", cBlue));
    v.rows.push_back(withIcon(gsToggle(tr("Increase contrast"), "org.gnome.desktop.a11y.interface", "high-contrast"), "circle.lefthalf.filled", cBlue));
    v.rows.push_back(withIcon(gsToggle(tr("Reduce motion"), IFACE, "enable-animations", true), "display", cBlue));
    {
        double f = S::gsDouble(IFACE, "text-scaling-factor", 1);
        std::vector<double> vals = {0.9, 1.0, 1.15, 1.25, 1.5, 1.75, 2.0};
        std::vector<std::string> names = {tr("Small"), tr("Default"), tr("Medium"), tr("Large"), tr("Larger"), tr("Extra Large"), tr("Largest")};
        int sel = -1;
        for (size_t i = 0; i < vals.size(); i++)
            if (std::fabs(vals[i] - f) < 0.01) sel = (int)i;
        Row r = withIcon(popup(tr("Text size"), names, sel, [vals](int i) { S::gsSetDouble(IFACE, "text-scaling-factor", vals[i]); }),
                         "textformat.size", cBlue);
        r.enabled = S::gsHas(IFACE, "text-scaling-factor");
        v.rows.push_back(r);
    }
    v.rows.push_back(withIcon(gsIntChoice(tr("Pointer size"), IFACE, "cursor-size",
                                          {{24, tr("Default")}, {32, tr("Medium")}, {48, tr("Large")}, {64, tr("Larger")}, {96, tr("Largest")}}),
                              "cursorarrow", cBlue));
    p.groups.push_back(v);
    Group h{tr("Hearing")};
    h.rows.push_back(withIcon(gsToggle(tr("Flash the screen"), WM, "visual-bell", false, tr("Flash the screen when an alert sound occurs")),
                              "ear", cBlue));
    p.groups.push_back(h);
    Group m{tr("Motor")};
    m.rows.push_back(withIcon(gsToggle(tr("On-screen keyboard"), A11Y, "screen-keyboard-enabled"), "keyboard.fill", cBlue));
    m.rows.push_back(withIcon(gsToggle(tr("Sticky keys"), A11YK, "stickykeys-enable", false, tr("Press modifier keys one at a time")),
                              "keyboard.fill", cBlue));
    m.rows.push_back(withIcon(gsToggle(tr("Slow keys"), A11YK, "slowkeys-enable", false, tr("Delay between a key press and its acceptance")),
                              "keyboard.fill", cBlue));
    m.rows.push_back(withIcon(gsToggle(tr("Mouse keys"), A11YK, "mousekeys-enable", false, tr("Move the pointer with the numeric keypad")),
                              "computermouse.fill", cBlue));
    p.groups.push_back(m);
    return p;
}

// ---------------------------------------------------------- Appearance
// Appearance > Glass: how the desktop's glass looks (the menu bar's and the Dock's, menus, sidebars, controls):
// four looks, each shown as a lens over a colourful scene, then opacity, the accent's tint, edge light
Group SystemSettings::glassGroup() {
    Group g{tr("Glass"), tr("Glass in the menu bar, the Dock, menus, sidebars and controls.")};
    Row pick;
    pick.kind = Kind::Custom;
    pick.height = 112;
    int cur = (int)settings().num("glass.style");
    float opacity = settings().num("glass.opacity");
    bool accent = settings().flag("glass.accent"), edges = settings().flag("glass.edges");
    pick.custom = [this, cur, opacity, accent, edges](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().align(YGAlignCenter).justify(YGJustifySpaceAround).pad(10, 0);
        const char* names[4] = {NC_("glass", "Clear"), NC_("glass", "Standard"), NC_("glass", "Realistic"), NC_("glass", "Frosted")};
        for (int k = 0; k < 4; k++) {
            bool sel = k == cur;
            ui::Node& opt = L.box().column().align(YGAlignCenter).gap(7).w(104).hit("glass:" + std::to_string(k));
            ui::Node& th = L.box().size(88, 58);
            th.onPaint([&R, k, sel, opacity, accent, edges](const Rect& f) {
                // a small colourful scene: sky, sun, hills, stripes (what glass shows best)
                R.pushClip(f);
                R.rectGradient(f, 8, Color::rgb(70, 150, 255), Color::rgb(255, 140, 90));
                R.rect({f.x + f.w * 0.62f, f.y + 7, 18, 18}, 9, Color::rgb(255, 214, 80));
                R.rect({f.x - 10, f.y + f.h * 0.58f, f.w * 0.7f, f.h}, f.h * 0.5f, Color::rgb(40, 170, 110));
                R.rect({f.x + f.w * 0.45f, f.y + f.h * 0.66f, f.w * 0.8f, f.h}, f.h * 0.5f, Color::rgb(30, 120, 90));
                for (int i = 0; i < 5; i++) R.rect({f.x + 8 + i * 16.f, f.y + 14, 5, f.h - 22}, 2.5f, Color::white(0.85f));
                R.popClip();
                // the lens over it, as this look draws glass
                gfx::GlassTuning keep = gfx::glassTuning();
                gfx::setGlassTuning(glassTuningFor(k, opacity, accent, edges));
                bool see = R.seeThrough();
                R.setSeeThrough(false);
                R.captureBackdrop();
                Rect lens{f.x + 10, f.y + f.h * 0.5f - 13, f.w - 20, 26};
                R.shadow(lens.offset(0, 2), 13, 6, Color::black(0.25f));
                R.glass(lens, 13, liquidGlass());
                R.setSeeThrough(see);
                gfx::setGlassTuning(keep);
                R.forgetBackdrop();   // (what is drawn later: the next glass captures again)
                if (sel) R.rectBorder(f.inset(-3), 11, Color::black(0), 2.5f, kAccent);
                else R.rectBorder(f, 8, Color::black(0), 0.5f, fg(0.15f));
            });
            opt.add(th);
            opt.add(L.label(trc("glass", names[k]), sel ? Semibold : Regular, 11.5f, sel ? kInk : kInk2));
            n.add(opt);
        }
    };
    g.rows.push_back(pick);
    g.rows.push_back(slider(tr("Opacity"), opacity, [this](float v) {
        settings().set("glass.opacity", v);
        applyGlass(settings());
        saveSettings();
    }));
    g.rows.push_back(toggle(tr("Tint glass with the accent color"), accent, [this](bool v) {
        settings().setFlag("glass.accent", v);
        applyGlass(settings());
        saveSettings();
        redraw();
    }));
    g.rows.push_back(toggle(tr("Edge highlights"), edges, [this](bool v) {
        settings().setFlag("glass.edges", v);
        applyGlass(settings());
        saveSettings();
        redraw();
    }, tr("Light catching the rim of glass")));
    Row reset = button(tr("Back to the standard glass"), tr("Reset"), [this] {
        for (const char* k : {"glass.style", "glass.opacity", "glass.accent", "glass.edges"}) settings().unset(k);
        applyGlass(settings());
        saveSettings();
        redraw();
    });
    g.rows.push_back(reset);
    return g;
}

Page SystemSettings::appearance() {
    Page p;
    Group g;
    g.subtitle = tr("Auto: light by day, dark from 19:00 to 07:00.");
    Row themes;
    themes.kind = Kind::Custom;
    themes.height = 104;
    int cur = sphere::appearance(settings());   // 0 light, 1 dark, 2 auto
    themes.custom = [this, cur](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().align(YGAlignCenter).pad(14, 0).gap(6);
        n.add(L.label(tr("Appearance"), Regular, 13, kInk).grow());
        const char* names[3] = {N_("Light"), N_("Dark"), N_("Auto")};
        for (int k = 0; k < 3; k++) {
            bool sel = k == cur;
            ui::Node& opt = L.box().column().align(YGAlignCenter).gap(7).w(84).hit("scheme:" + std::to_string(k));
            ui::Node& th = L.box().size(68, 46);
            th.onPaint([&R, k, sel](const Rect& f) {
                Color light = Color::rgb(222, 226, 234), dark = Color::rgb(36, 38, 44);
                R.rect(f, 7, k == 0 ? light : dark);
                if (k == 2) { R.pushClip({f.x, f.y, f.w / 2, f.h}); R.rect(f, 7, light); R.popClip(); }
                Rect win{f.x + 10, f.y + 9, f.w - 20, f.h - 18};
                for (int half = 0; half < (k == 2 ? 2 : 1); half++) {
                    bool lt = k == 0 || (k == 2 && half == 0);
                    if (k == 2) R.pushClip(half == 0 ? Rect{f.x, f.y, f.w / 2, f.h} : Rect{f.cx(), f.y, f.w / 2, f.h});
                    R.rect(win, 4, lt ? Color::white() : Color::rgb(64, 66, 72));
                    R.rect({win.x + 4, win.y + 4, win.w * 0.45f, 4}, 2, kAccent);
                    R.rect({win.x + 4, win.y + 11, win.w * 0.7f, 3}, 1.5f, lt ? Color::black(0.12f) : Color::white(0.18f));
                    if (k == 2) R.popClip();
                }
                if (sel) R.rectBorder(f.inset(-3), 10, Color::black(0), 2.5f, kAccent);
                else R.rectBorder(f, 7, Color::black(0), 0.5f, fg(0.15f));
            });
            opt.add(th);
            opt.add(L.label(tr(names[k]), sel ? Semibold : Regular, 11.5f, sel ? kInk : kInk2));
            n.add(opt);
        }
    };
    g.rows.push_back(themes);
    if (S::gsHas(IFACE, "accent-color")) {   // GNOME 47+
        Row acc;
        acc.kind = Kind::Custom;
        acc.height = 44;
        std::string a = S::gsString(IFACE, "accent-color");
        acc.custom = [this, a](ui::Node& n) {
            auto& L = layout();
            auto& R = r();
            n.row().align(YGAlignCenter).pad(14, 0).gap(9);
            n.add(L.label(tr("Accent color"), Regular, 13, kInk).grow());
            // Velocity's own first (the default; GNOME's accent-color goes back to its default then)
            static const std::pair<const char*, Color> cols[] = {
                {"velocity", kVelocityAccent}, {"blue", cBlue}, {"purple", cPurple}, {"pink", cPink}, {"red", cRed},
                {"orange", cOrange}, {"yellow", Color::rgb(255, 204, 0)}, {"green", cGreen}, {"teal", cTeal},
                {"slate", cGray}};
            bool vel = velocityAccent();
            for (auto& [name, c] : cols) {
                bool sel = std::string(name) == "velocity" ? vel : !vel && a == name;
                ui::Node& dot = L.box().size(18, 18).hit(std::string("accent:") + name);
                Color cc = c;
                dot.onPaint([&R, cc, sel](const Rect& f) {
                    R.rectGradient(f, f.w / 2, lighter(cc), cc);
                    R.rectBorder(f, f.w / 2, Color::black(0), 0.5f, Color::black(0.3f));
                    if (sel) R.rect(Rect{f.cx() - 3, f.cy() - 3, 6, 6}, 3, Color::white());
                });
                n.add(dot);
            }
        };
        g.rows.push_back(acc);
    }
    p.groups.push_back(g);
    p.groups.push_back(glassGroup());
    Group s;
    s.rows.push_back(gsToggle(tr("Always show scroll bars"), IFACE, "overlay-scrolling", true));
    s.rows.push_back(value(tr("Icon theme"), S::gsString(IFACE, "icon-theme", "—")));
    p.groups.push_back(s);
    Group adv;
    adv.rows.push_back(withIcon(link(tr("Advanced"), [this] { push(N_("Advanced"), [this] { return advancedAppearance(); }); },
                                     tr("Fonts")), "textformat.size", cGray));
    p.groups.push_back(adv);
    return p;
}

// ---- Appearance > Advanced: fonts for each kind of writing, for Velocity OS and the other apps
static const char* fontDefault(int which) {
    static const char* d[4] = {"Inter", "Google Sans", "Noto Sans CJK", "JetBrains Mono"};
    return d[which];
}

void SystemSettings::setFonts(const sphere::fonts::Prefs& p) {
    namespace F = sphere::fonts;
    F::save(settings(), p);
    if (F::useHere(p)) ts().reloadFonts();   // this window at once
    F::apply(p);                             // fontconfig, GTK, Qt
    saveSettings();                          // the shell and the other apps
    redraw();
}

Page SystemSettings::advancedAppearance() {
    namespace F = sphere::fonts;
    Page p;
    F::Prefs fp = F::load(settings());
    Group g{tr("Fonts"), tr("Velocity OS apps change at once. Other apps use the fonts the next time they open.")};
    auto shownName = [](const std::string& chosen, int which) {
        return chosen.empty() ? trf("Default (%1)", fontDefault(which)) : chosen;
    };
    const char* labels[4] = {N_("International"), N_("Thai"), N_("Chinese, Japanese, Korean"), N_("Monospaced")};
    const char* details[4] = {N_("Latin, Greek, Cyrillic and most other writing"), N_("Thai text"),
                              N_("Han characters, kana and Hangul"), N_("Code, Terminal")};
    const std::string* vals[4] = {&fp.ui, &fp.thai, &fp.cjk, &fp.mono};
    const char* icons[4] = {"globe", "textformat.size", "globe.asia.australia.fill", "terminal.fill"};
    for (int k = 0; k < 4; k++) {
        const char* title = labels[k];
        Row r = link(tr(labels[k]), [this, k, title] { push(title, [this, k] { return fontList(k); }); }, shownName(*vals[k], k));
        r.detail = tr(details[k]);
        g.rows.push_back(withIcon(r, icons[k], k == 3 ? cGray : cBlue));
    }
    // a line in each, as Velocity OS draws it now
    Row sample;
    sample.kind = Kind::Custom;
    sample.height = 92;
    sample.custom = [this](ui::Node& n) {
        auto& L = layout();
        n.column().justify(YGJustifyCenter).pad(14, 8).gap(4);
        n.add(L.label("The quick brown fox jumps over the lazy dog", Regular, 15, kInk));
        n.add(L.label("สวัสดีครับ ภาษาไทยอ่านง่าย · 你好，世界 · こんにちは · 안녕하세요", Regular, 15, kInk));
        n.add(L.label("int main() { return 0; }  // 0O 1lI", Mono, 13, kInk2));
    };
    g.rows.push_back(sample);
    p.groups.push_back(g);

    Group o{tr("Other Apps"), tr("GTK 3 and 4, Qt, browsers and other apps that ask fontconfig.")};
    o.rows.push_back(toggle(tr("Use these fonts in other apps"), fp.others, [this](bool v) {
        auto q = sphere::fonts::load(settings());
        q.others = v;
        setFonts(q);
    }));
    std::vector<std::string> sizes;
    for (int s = 8; s <= 16; s++) sizes.push_back(std::to_string(s));
    Row size = popup(tr("Text size in other apps"), sizes, std::clamp(fp.size - 8, 0, 8), [this](int i) {
        auto q = sphere::fonts::load(settings());
        q.size = 8 + i;
        setFonts(q);
    });
    size.enabled = fp.others;
    o.rows.push_back(size);
    o.rows.push_back(gsEnum(tr("Font smoothing"), IFACE, "font-antialiasing",
                            {{"grayscale", tr("Standard")}, {"rgba", tr("Subpixel (LCD)")}, {"none", tr("Off")}}));
    o.rows.push_back(gsEnum(tr("Font hinting"), IFACE, "font-hinting",
                            {{"none", tr("None")}, {"slight", tr("Slight")}, {"medium", tr("Medium")}, {"full", tr("Full")}}));
    p.groups.push_back(o);

    Group r;
    r.rows.push_back(button(tr("Back to the standard fonts"), tr("Reset"), [this] {
        sphere::fonts::Prefs q;
        setFonts(q);
    }));
    p.groups.push_back(r);
    return p;
}

// one kind of writing's font: the default, then every installed family that can write it
Page SystemSettings::fontList(int which) {
    namespace F = sphere::fonts;
    Page p;
    F::Prefs fp = F::load(settings());
    std::string* cur = which == 0 ? &fp.ui : which == 1 ? &fp.thai : which == 2 ? &fp.cjk : &fp.mono;
    std::vector<std::string> fams;
    if (which == 1) fams = F::families("th");
    else if (which == 2) {   // any of Chinese, Japanese, Korean
        for (const char* l : {"zh-cn", "ja", "ko"})
            for (auto& f : F::families(l))
                if (std::find(fams.begin(), fams.end(), f) == fams.end()) fams.push_back(f);
        std::sort(fams.begin(), fams.end(), [](const std::string& a, const std::string& b) { return strcasecmp(a.c_str(), b.c_str()) < 0; });
    } else {
        fams = F::families(which == 0 ? "en" : "", which == 3);
    }
    const char* heads[4] = {N_("International"), N_("Thai"), N_("Chinese, Japanese, Korean"), N_("Monospaced")};
    Group g{tr(heads[which]), trf("%1 fonts on this computer", std::to_string(fams.size()))};
    auto choose = [this, which](const std::string& fam) {
        auto q = sphere::fonts::load(settings());
        (which == 0 ? q.ui : which == 1 ? q.thai : which == 2 ? q.cjk : q.mono) = fam;
        setFonts(q);
    };
    g.rows.push_back(check(trf("Default (%1)", fontDefault(which)), cur->empty(), [choose] { choose(""); }));
    for (auto& f : fams) g.rows.push_back(check(f, *cur == f, [choose, f] { choose(f); }));
    p.groups.push_back(g);
    return p;
}

// the menu bar's battery percentage: off, beside the battery (GNOME's key), or in it (menubar.battery)
Row SystemSettings::batteryPercentRow(const std::string& label) {
    bool on = S::gsBool(IFACE, "show-battery-percentage", true);
    int sel = !on ? 0 : settings().str("menubar.battery") == "inside" ? 2 : 1;
    Row r = popup(label, {tr("Off"), tr("Beside the Icon"), tr("Inside the Icon")}, sel, [this](int i) {
        settings().setStr("menubar.battery", i == 2 ? "inside" : "");
        saveSettings();   // (the shell reads it again)
        S::gsSetBool(IFACE, "show-battery-percentage", i != 0);
    });
    r.enabled = S::gsHas(IFACE, "show-battery-percentage");
    return r;
}

// ------------------------------------------------------ Control Center
Page SystemSettings::controlCenter() {
    Page p;
    Group cc{tr("Control Center Modules"), tr("These modules always appear in Control Center.")};
    for (auto [label, sym, col] : {std::tuple{N_("Wi-Fi"), "wifi", cBlue}, {N_("Bluetooth"), "bluetooth", cBlue},
                                   {N_("Focus"), "moon.fill", cIndigo}, {N_("Display"), "sun.max.fill", cBlue},
                                   {N_("Sound"), "speaker.wave.3.fill", cPink}, {N_("Now Playing"), "play.fill", cPink}})
        cc.rows.push_back(withIcon(value(tr(label), tr("Show in Control Center")), sym, col));
    p.groups.push_back(cc);
    Group mb{tr("Menu Bar")};
    mb.rows.push_back(withIcon(batteryPercentRow(tr("Battery percentage")), "battery.100percent", cGreen));
    mb.rows.push_back(withIcon(toggle(tr("Spotlight"), settings().flag("menubar.spotlight"), [this](bool v) {
        settings().set("menubar.spotlight", v ? 1 : 0);
        saveSettings();
    }), "magnifyingglass", cGray));
    p.groups.push_back(mb);
    Group clk{tr("Clock")};
    clk.rows.push_back(gsEnum(tr("Time format"), IFACE, "clock-format", {{"24h", tr("24-Hour")}, {"12h", tr("12-Hour")}}));
    clk.rows.push_back(gsToggle(tr("Show the day of the week"), IFACE, "clock-show-weekday"));
    clk.rows.push_back(gsToggle(tr("Show the date"), IFACE, "clock-show-date"));
    clk.rows.push_back(gsToggle(tr("Display the time with seconds"), IFACE, "clock-show-seconds"));
    p.groups.push_back(clk);
    return p;
}

// ------------------------------------------------------ Desktop & Dock
Page SystemSettings::dock() {
    Page p;
    Group g{tr("Dock")};
    float sz = settings().num("dock.size");
    if (sz <= 0) sz = 56;
    g.rows.push_back(slider(tr("Size"), (sz - 32) / 40, [this](float v) {
        settings().set("dock.size", std::round(32 + v * 40));
        saveSettings();
    }, "dock.rectangle", "dock.rectangle"));
    g.rows.push_back(toggle(tr("Magnification"), settings().flag("dock.magnify"), [this](bool v) {
        settings().set("dock.magnify", v ? 1 : 0);
        saveSettings();
    }, tr("Enlarge icons under the pointer")));
    float mg = settings().num("dock.magnify.size");
    if (mg <= 0) mg = 1.6f;
    g.rows.push_back(slider(tr("Magnification size"), (mg - 1.2f) / 1.0f, [this](float v) {
        settings().set("dock.magnify.size", 1.2f + v * 1.0f);
        saveSettings();
    }, "minus", "plus"));
    g.rows.push_back(toggle(tr("Show indicators for open applications"), settings().flag("dock.indicators"), [this](bool v) {
        settings().set("dock.indicators", v ? 1 : 0);
        saveSettings();
    }));
    int hideMode = (int)std::round(settings().num("dock.hide"));
    if (hideMode == 0 && settings().flag("dock.autohide")) hideMode = 2;
    int hideSel = hideMode == 1 ? 0 : hideMode == 2 ? 1 : 2;
    g.rows.push_back(withDetail(popup(tr("Hide the Dock"),
                                      {tr("When a window touches it"), tr("Automatically"), tr("Never")},
                                      hideSel, [this](int idx) {
        int m = idx == 0 ? 1 : idx == 1 ? 2 : 0;
        settings().set("dock.hide", (float)m);
        settings().set("dock.autohide", m == 2 ? 1.f : 0.f);
        saveSettings();
    }), tr("Reveal it by moving the pointer to the bottom edge")));
    g.rows.push_back(toggle(tr("Animate opening applications"), settings().flag("dock.animate"), [this](bool v) {
        settings().set("dock.animate", v ? 1 : 0);
        saveSettings();
    }, tr("Bounce the icon while an app starts")));
    g.rows.push_back(toggle(tr("Minimize windows into application icon"), settings().flag("dock.minimizeToApp"), [this](bool v) {
        settings().set("dock.minimizeToApp", v ? 1 : 0);
        saveSettings();
    }, tr("Off: each minimized window gets its own tile next to the Trash")));
    p.groups.push_back(g);
    Group w{tr("Windows")};
    w.rows.push_back(gsEnum(tr("Double-click a window's title bar to"), WM, "action-double-click-titlebar",
                            {{"toggle-maximize", tr("Zoom")}, {"minimize", tr("Minimize")}, {"none", tr("Do Nothing")}}));
    w.rows.push_back(gsToggle(tr("Drag windows to screen edges to tile"), "org.gnome.mutter", "edge-tiling"));
    Row ff = toggle(tr("Focus follows the pointer"), S::gsString(WM, "focus-mode", "click") != "click",
                    [](bool v) { S::gsSetString(WM, "focus-mode", v ? "sloppy" : "click"); });
    ff.enabled = S::gsHas(WM, "focus-mode");
    w.rows.push_back(ff);
    w.rows.push_back(gsToggle(tr("Hot corner shows all windows"), IFACE, "enable-hot-corners"));
    p.groups.push_back(w);
    return p;
}

// ----------------------------------------------------------- Displays
void SystemSettings::changeDisplay(const S::DisplayChange& c) {
    std::string err;
    if (!S::applyDisplay(c, true, &err)) {   // ask Mutter first; nothing changes yet
        alert(tr("This display setting isn't supported"), err);
        return;
    }
    if (!S::applyDisplay(c, false, &err)) alert(tr("Couldn't change the display"), err);
    else if (S::displaysApplyAtLogin())
        alert(tr("Log out to use the new setting"), tr("Velocity OS sets up displays when you log in. The change is saved and "
                                                       "takes effect the next time you log in."));
    redraw();
}

Row SystemSettings::arrangement(bool forWallpaper) {
    Row row;
    row.kind = Kind::Custom;
    row.height = forWallpaper ? 150 : 190;
    float bh = row.height - 20;
    row.custom = [this, forWallpaper, bh](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.pad(12, 10);
        ui::Node& box = L.box().grow().h(bh).hit(forWallpaper ? "arrw" : "arr");
        box.onPaint([this, &R, forWallpaper](const Rect& f) {
            struct Scr { const S::Monitor* m; float x, y, w, h; };
            std::vector<Scr> scr;
            for (auto& m : S::monitors())
                if (m.active) scr.push_back({&m, (float)m.x, (float)m.y, (float)S::layoutWidth(m), (float)S::layoutHeight(m)});
            if (scr.empty() || f.w < 40 || f.h < 30) return;
            // the whole desktop, fitted into the box (kept still while a screen is dragged)
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (auto& s : scr) x0 = std::min(x0, s.x), y0 = std::min(y0, s.y), x1 = std::max(x1, s.x + s.w), y1 = std::max(y1, s.y + s.h);
            if (drag_ != "arr") {
                arrK_ = std::min({(f.w - 24) / std::max(1.f, x1 - x0), (f.h - 16) / std::max(1.f, y1 - y0), 0.16f});
                arrOX_ = f.x + (f.w - (x1 - x0) * arrK_) / 2 - x0 * arrK_;
                arrOY_ = f.y + (f.h - (y1 - y0) * arrK_) / 2 - y0 * arrK_;
            }
            WallFit fit = wallpaperFit(settings());
            bool span = fit == WallFit::Span;
            Rect all{x0 * arrK_ + arrOX_, y0 * arrK_ + arrOY_, (x1 - x0) * arrK_, (y1 - y0) * arrK_};
            auto picture = [&](const std::string& path, const Rect& area, const Rect& clip) {
                gfx::Texture t = path.empty() ? gfx::Texture{} : R.loadImageAsync(path, (int)(area.w * 2), (int)(area.h * 2));
                R.pushClip(clip);
                if (t.id) {
                    float k = std::max(area.w / t.w, area.h / t.h);
                    R.image({area.cx() - t.w * k / 2, area.cy() - t.h * k / 2, t.w * k, t.h * k}, t.id, 0);
                } else {
                    R.rectGradient(area, 0, Color::rgb(255, 160, 90), Color::rgb(120, 40, 90));
                }
                R.popClip();
            };
            arrShown_.clear();
            // the dragged screen last, on top
            std::stable_sort(scr.begin(), scr.end(), [this](const Scr& a, const Scr& b) {
                return (a.m->connector == arrDrag_ && drag_ == "arr") < (b.m->connector == arrDrag_ && drag_ == "arr");
            });
            for (auto& s : scr) {
                bool dragged = drag_ == "arr" && s.m->connector == arrDrag_;
                float sx = dragged ? arrX_ : s.x, sy = dragged ? arrY_ : s.y;
                Rect r{std::round(sx * arrK_ + arrOX_), std::round(sy * arrK_ + arrOY_), std::round(s.w * arrK_), std::round(s.h * arrK_)};
                arrShown_.push_back({s.m->connector, r});
                Rect in = r.inset(1.5f);
                std::string path = resolveWallpaper(settings(), span ? "" : s.m->connector).path;
                picture(path, span && !dragged ? Rect{all.x + 1.5f, all.y + 1.5f, all.w - 3, all.h - 3} : in, in);
                if (s.m->primary && scr.size() > 1) {   // the menu bar: the main display
                    R.rect({in.x, in.y, in.w, std::max(3.f, in.h * 0.06f)}, 0, Color::white(0.92f));
                }
                std::string name = s.m->builtin ? tr("Built-in Display") : s.m->product;
                name = ts().ellipsize(Semibold, 11, name, in.w - 10);
                Rect lb{in.x, in.cy() - 9, in.w, 18};
                ts().drawIn(R, Semibold, 11, lb.offset(0, 0.8f), name, Color::black(0.55f), 1);
                ts().drawIn(R, Semibold, 11, lb, name, Color::white(0.97f), 1);
                bool sel = forWallpaper ? wallScreen_.empty() || wallScreen_ == s.m->connector : dragged;
                if (sel) R.rectBorder(r.inset(-1), 4, Color::black(0), 2.5f, kAccent);
                else R.rectBorder(r, 3, Color::black(0), 1, Color::black(0.45f));
            }
        });
        n.add(box);
    };
    return row;
}

// A screen let go in the arrangement: it lands against the nearest edge of another screen (aligned with
// its edges or centre when close), never on top of one, and the layout is applied.
void SystemSettings::dropScreen() {
    std::string con = arrDrag_;
    arrDrag_.clear();
    if (!arrMoved_ || con.empty()) { redraw(); return; }
    struct R4 { std::string con; float x, y, w, h; };
    std::vector<R4> others;
    R4 me{};
    bool found = false;
    for (auto& m : S::monitors()) {
        if (!m.active) continue;
        R4 r{m.connector, (float)m.x, (float)m.y, (float)S::layoutWidth(m), (float)S::layoutHeight(m)};
        if (m.connector == con) { me = r; found = true; }
        else others.push_back(r);
    }
    if (!found || others.empty()) { redraw(); return; }
    float px = arrX_, py = arrY_, w = me.w, h = me.h;
    float snap = 10 / arrK_;   // 10 px on the screen
    auto overlaps = [&](float x, float y) {
        for (auto& o : others)
            if (x < o.x + o.w - 0.5f && x + w > o.x + 0.5f && y < o.y + o.h - 0.5f && y + h > o.y + 0.5f) return true;
        return false;
    };
    // along an edge: keep some of it shared, and snap to the other screen's edges / centre
    auto along = [&](float v, float len, float o, float olen) {
        float minShare = std::min(len, olen) / 8;
        v = std::clamp(v, o - len + minShare, o + olen - minShare);
        for (float t : {o, o + olen - len, o + (olen - len) / 2})
            if (std::fabs(v - t) < snap) return t;
        return v;
    };
    float bx = me.x, by = me.y, best = 1e30f;
    for (auto& o : others) {
        float cand[4][2] = {{o.x + o.w, along(py, h, o.y, o.h)}, {o.x - w, along(py, h, o.y, o.h)},
                            {along(px, w, o.x, o.w), o.y + o.h}, {along(px, w, o.x, o.w), o.y - h}};
        for (auto& c : cand) {
            if (overlaps(c[0], c[1])) continue;
            float d = (c[0] - px) * (c[0] - px) + (c[1] - py) * (c[1] - py);
            if (d < best) best = d, bx = c[0], by = c[1];
        }
    }
    int nx = (int)std::lround(bx), ny = (int)std::lround(by);
    fprintf(stderr, "[settings] display %s dropped at %.0f,%.0f: placed at %d,%d (was %.0f,%.0f)\n", con.c_str(), px, py, nx, ny, me.x, me.y);
    if (nx == (int)me.x && ny == (int)me.y) { redraw(); return; }
    std::vector<S::DisplayPos> pos;
    for (auto& o : others) pos.push_back({o.con, (int)o.x, (int)o.y});
    pos.push_back({con, nx, ny});
    std::string err;
    if (!S::arrangeDisplays(pos, &err)) alert(tr("Couldn't arrange the displays"), err);
    else if (S::displaysApplyAtLogin())
        alert(tr("Log out to use the new setting"), tr("Velocity OS sets up displays when you log in. The change is saved and "
                                                       "takes effect the next time you log in."));
    redraw();
}

Page SystemSettings::displays() {
    Page p;
    bool brightnessShown = false, canSet = S::canConfigureDisplays();
    int active = 0;
    for (auto& mo : S::monitors()) active += mo.active;
    if (active > 1) {
        Group a{tr("Arrangement"), canSet ? tr("Drag the displays to arrange them. The white bar marks the main display.")
                                          : tr("Where the displays are.")};
        a.rows.push_back(arrangement(false));
        p.groups.push_back(a);
    }
    for (auto& mo : S::monitors()) {
        if (!mo.active) continue;
        Group g;
        if (active > 1) g.title = mo.builtin ? tr("Built-in Display") : mo.product;
        std::string con = mo.connector;
        g.rows.push_back(withIcon(withDetail(value(mo.builtin ? tr("Built-in Display") : mo.product, mo.connector),
                                             mo.primary && active > 1 ? trf("%1 · Main display", mo.vendor) : mo.vendor), "display", cBlue));
        if (mo.builtin && S::hasBacklight() && !brightnessShown) {
            brightnessShown = true;
            g.rows.push_back(slider(tr("Brightness"), S::brightness(), [](float v) { S::setBrightness(v); }, "sun.min", "sun.max.fill"));
            if (!S::displaysApplyAtLogin() && !S::displaysLive())   // (GNOME's settings daemon; not in the Velocity OS session)
                g.rows.push_back(gsToggle(tr("Automatically adjust brightness"), POWER, "ambient-enabled"));
        }
        if (!canSet) {
            char res[64], hz[32], sc[32];
            snprintf(res, sizeof res, "%d × %d", mo.width, mo.height);
            snprintf(hz, sizeof hz, "%.0f Hz", mo.refresh);
            snprintf(sc, sizeof sc, "%.0f%%", mo.scale * 100);
            g.rows.push_back(value(tr("Resolution"), res));
            g.rows.push_back(value(tr("Refresh rate"), hz));
            g.rows.push_back(value(tr("Scale"), sc));
            p.groups.push_back(g);
            continue;
        }
        if (active > 1)
            g.rows.push_back(popup(tr("Use as"), {tr("Main display"), tr("Extended display")}, mo.primary ? 0 : 1, [this, con](int i) {
                if (i == 0) changeDisplay({con, "", 0, -1, true});
            }));
        // resolutions: unique sizes, largest first
        const S::DisplayMode* cur = nullptr;
        for (auto& m : mo.modes)
            if (m.current) cur = &m;
        std::vector<std::pair<int, int>> sizes;
        std::pair<int, int> prefSize{0, 0};
        for (auto& m : mo.modes) {
            if (m.preferred) prefSize = {m.width, m.height};
            if (std::find(sizes.begin(), sizes.end(), std::pair{m.width, m.height}) == sizes.end()) sizes.push_back({m.width, m.height});
        }
        std::sort(sizes.begin(), sizes.end(), [](auto a, auto b) { return a.first * a.second > b.first * b.second; });
        std::vector<std::string> resNames;
        int resSel = -1;
        for (size_t i = 0; i < sizes.size(); i++) {
            char b[64];
            snprintf(b, sizeof b, "%d × %d", sizes[i].first, sizes[i].second);
            resNames.push_back(sizes[i] == prefSize ? trf("%1 (Default)", b) : std::string(b));
            if (sizes[i] == std::pair{mo.width, mo.height}) resSel = (int)i;
        }
        auto modes = mo.modes;
        double curRate = mo.refresh;
        bool curVar = cur && cur->variable;
        g.rows.push_back(popup(tr("Resolution"), resNames, resSel, [this, con, sizes, modes, curRate, curVar](int i) {
            // keep the refresh rate (and VRR) as close as the new size allows
            const S::DisplayMode* best = nullptr;
            for (auto& m : modes) {
                if (std::pair{m.width, m.height} != sizes[i]) continue;
                auto cost = [&](const S::DisplayMode& x) { return std::fabs(x.refresh - curRate) + (x.variable != curVar ? 1000 : 0); };
                if (!best || cost(m) < cost(*best)) best = &m;
            }
            if (best) changeDisplay({con, best->id});
        }));
        // refresh rates of the current size; "+vrr" modes become "Variable"
        std::vector<std::string> rateNames, rateIds;
        int rateSel = -1;
        for (auto& m : mo.modes) {
            if (m.width != mo.width || m.height != mo.height) continue;
            char hz[32];
            snprintf(hz, sizeof hz, "%.0f Hz", m.refresh);
            std::string b = m.variable ? trf("Variable (up to %1)", hz) : std::string(hz);
            auto it = std::find(rateNames.begin(), rateNames.end(), b);
            if (it == rateNames.end()) {
                rateNames.push_back(b);
                rateIds.push_back(m.id);
                if (m.current) rateSel = (int)rateNames.size() - 1;
            } else if (m.current) {   // several modes round to the same label: keep the current one
                rateSel = (int)(it - rateNames.begin());
                rateIds[rateSel] = m.id;
            }
        }
        if (rateNames.size() > 1)
            g.rows.push_back(popup(tr("Refresh rate"), rateNames, rateSel, [this, con, rateIds](int i) { changeDisplay({con, rateIds[i]}); }));
        else if (!rateNames.empty())
            g.rows.push_back(value(tr("Refresh rate"), rateNames[0]));
        // scales the current mode supports, with the size the desktop then looks like
        if (cur && !cur->scales.empty()) {
            std::vector<std::string> scNames;
            std::vector<double> scales = cur->scales;
            int scSel = -1;
            bool rot = mo.transform % 2 == 1;
            int w = rot ? mo.height : mo.width, h = rot ? mo.width : mo.height;
            for (size_t i = 0; i < scales.size(); i++) {
                char pc[16], sz[48];
                snprintf(pc, sizeof pc, "%.0f%%", scales[i] * 100);
                snprintf(sz, sizeof sz, "%d × %d", (int)std::lround(w / scales[i]), (int)std::lround(h / scales[i]));
                std::string b = trf("%1  ·  looks like %2", pc, sz);
                scNames.push_back(std::fabs(scales[i] - cur->preferredScale) < 0.01 ? trf("%1 (Default)", b) : b);
                if (std::fabs(scales[i] - mo.scale) < 0.01) scSel = (int)i;
            }
            Row sr = popup(tr("Scale"), scNames, scSel, [this, con, scales](int i) { changeDisplay({con, "", scales[i]}); });
            g.rows.push_back(sr);
        }
        g.rows.push_back(popup(tr("Rotation"), {tr("Standard"), "90°", "180°", "270°"}, (int)(mo.transform & 3),
                               [this, con](int i) { changeDisplay({con, "", 0, i}); }));
        p.groups.push_back(g);
    }
    if (!brightnessShown && S::hasBacklight()) {
        Group g;
        g.rows.push_back(slider(tr("Brightness"), S::brightness(), [](float v) { S::setBrightness(v); }, "sun.min", "sun.max.fill"));
        p.groups.insert(p.groups.begin(), g);
    }
    if (canSet)
        for (auto& g : p.groups)
            if (!g.rows.empty() && g.rows[0].icon == "display") {
                g.subtitle = S::displaysApplyAtLogin() ? tr("Changes take effect the next time you log in.")
                             : S::displaysLive()          ? ""
                                                          : tr("You'll be asked to keep a new setting; otherwise it reverts after 20 seconds.");
                break;
            }
    if (S::displaysApplyAtLogin() || S::displaysLive()) {   // Night Shift is GNOME's settings daemon: not here
        graphicsGroup(p);
        return p;
    }
    Group n{tr("Night Shift"), tr("Shifts the colors of the display to the warmer end of the spectrum after dark.")};
    n.rows.push_back(gsToggle(tr("Night Shift"), COLOR, "night-light-enabled"));
    Row sch = toggle(tr("Sunset to sunrise"), S::gsBool(COLOR, "night-light-schedule-automatic", true),
                     [](bool v) { S::gsSetBool(COLOR, "night-light-schedule-automatic", v); }, tr("Follows your location's sunset"));
    sch.enabled = S::gsHas(COLOR, "night-light-schedule-automatic");
    n.rows.push_back(sch);
    if (S::gsHas(COLOR, "night-light-temperature")) {
        int t = S::gsInt(COLOR, "night-light-temperature", 2700);   // 1700 K (more warm) .. 4700 K (less warm)
        n.rows.push_back(slider(tr("Color temperature"), 1 - (t - 1700) / 3000.f,
                                [](float v) { S::gsSetInt(COLOR, "night-light-temperature", (int)std::lround(4700 - v * 3000)); },
                                "sun.min", "sun.max.fill"));
    }
    p.groups.push_back(n);
    graphicsGroup(p);
    return p;
}

// Graphics: what velocity-compositor draws with, and whether the glass is blurred (Full) or flat (Lite).
// Automatic measures what the blur costs on this graphics card and goes Lite when it can't keep up.
void SystemSettings::graphicsGroup(Page& p) {
    S::GraphicsInfo g = S::graphicsInfo();
    if (!g.known) return;   // other compositors, GNOME: their own rendering
    Group gr{tr("Graphics"), tr("Full: blurred glass. Lite: flat panels, for graphics cards that can't keep up.")};
    // "OpenGL ES 3.2 NVIDIA 580.196.07" / "OpenGL ES 3.2 Mesa 25.1.4": the driver
    std::string drv = g.driver;
    if (drv.rfind("OpenGL ES ", 0) == 0) {
        drv = drv.substr(10);
        size_t sp = drv.find(' ');
        if (sp != std::string::npos && isdigit((unsigned char)drv[0])) drv = drv.substr(sp + 1);
    }
    gr.rows.push_back(withIcon(withDetail(value(tr("Graphics card"), ""), g.gpu + (drv.empty() ? "" : "  ·  " + drv)),
                               "cpu", cGray));

    int sel = g.want == "full" ? 1 : g.want == "lite" ? 2 : 0;
    Row eff = popup(tr("Effects"), {tr("Automatic"), tr("Full"), tr("Lite")}, sel, [this](int i) {
        S::setGraphicsMode(i == 1 ? "full" : i == 2 ? "lite" : "auto");
        graphicsAt_ = now() + 0.3f;
    });
    eff.detail = sel == 0 ? tr("Full, unless this graphics card is too slow for it")
                 : sel == 1 ? tr("Blur always, whatever it costs")
                            : tr("No blur: flat panels");
    gr.rows.push_back(eff);

    std::string nowV, nowD;
    if (g.mode == "full") {
        nowV = tr("Full");
        if (g.blurMs > 0) {
            char ms[16], bud[16];
            snprintf(ms, sizeof ms, "%.1f", g.blurMs);
            snprintf(bud, sizeof bud, "%.0f", g.budgetMs);
            nowD = trf("Blur takes %1 ms a frame (up to %2 ms is smooth)", ms, bud);
        }
    } else {
        nowV = tr("Lite");
        if (g.why.find("too slow for blur before") != std::string::npos) nowD = tr("This graphics card was measured too slow for blur");
        else if (g.why.find("took") != std::string::npos) nowD = tr("The blur was too slow on this graphics card");
        else if (g.why == "chosen in System Settings" || g.why == "VELOCITY_GRAPHICS=lite") nowD = tr("Chosen above");
        else if (g.why.find("software rendering") != std::string::npos) nowD = tr("No graphics acceleration (software rendering)");
        else if (g.why.find("not GLES2") != std::string::npos || g.why.find("this renderer") != std::string::npos)
            nowD = tr("The renderer has no blur: choose OpenGL ES below");
        else nowD = g.why;
    }
    gr.rows.push_back(withDetail(value(tr("Now"), nowV), nowD));
    if (g.mode == "lite" && g.want == "auto" && (g.why.find("too slow") != std::string::npos || g.why.find("took") != std::string::npos))
        gr.rows.push_back(button(tr("Measure the graphics card again"), tr("Measure Again"), [this] {
            S::measureGraphicsAgain();
            graphicsAt_ = now() + 0.3f;
        }));

    // the renderer: at the next login (wlroots picks it once)
    std::string want = S::sessionConf("WLR_RENDERER");
    const std::vector<std::string> keys{"", "gles2", "vulkan", "pixman"};
    int rs = 0;
    for (size_t i = 0; i < keys.size(); i++)
        if (keys[i] == want) rs = (int)i;
    auto name = [](const std::string& k) {
        return k == "gles2" ? std::string("OpenGL ES") : k == "vulkan" ? std::string("Vulkan") : k == "pixman" ? tr("Software") : tr("Automatic");
    };
    Row rr = popup(tr("Renderer"), {tr("Automatic"), "OpenGL ES", "Vulkan", tr("Software")}, rs, [this, keys](int i) {
        S::setSessionConf("WLR_RENDERER", keys[i]);
        redraw();
    });
    std::string cur = name(g.renderer);
    rr.detail = want == g.renderer || (want.empty() && !g.renderer.empty())
                    ? trf("Now %1. Blur needs OpenGL ES.", cur)
                    : trf("Now %1; takes effect the next time you log in.", cur);
    gr.rows.push_back(rr);
    p.groups.push_back(gr);
}

// ----------------------------------------------------------- Wallpaper
Page SystemSettings::wallpaper() {
    Page p;
    std::string own = settings().str("wallpaper");
    bool procedural = own == "procedural";
    // what the desktop shows: Velocity OS's own setting, GNOME's when someone set it, else the default picture
    std::string shown = procedural ? "" : !own.empty() ? own : resolveWallpaper(settings()).path;
    // several screens: each can have its own picture (not when one picture spans them all)
    WallFit fit = wallpaperFit(settings());
    std::vector<const S::Monitor*> screens;
    for (auto& m : S::monitors())
        if (m.active) screens.push_back(&m);
    const S::Monitor* forScreen = nullptr;
    for (auto* m : screens)
        if (m->connector == wallScreen_) forScreen = m;
    if (screens.size() < 2 || fit == WallFit::Span) forScreen = nullptr;
    if (!forScreen) wallScreen_.clear();
    std::string mine = forScreen ? settings().str(wallpaperKey(wallScreen_)) : "";
    if (forScreen && !mine.empty()) {
        procedural = mine == "procedural";
        shown = procedural ? "" : mine;
    }
    if (screens.size() > 1 && fit != WallFit::Span) {
        Group d{tr("Displays"), tr("Click a display to give it a wallpaper of its own, or the space around them for all displays.")};
        d.rows.push_back(arrangement(true));
        std::vector<std::string> names{tr("All Displays")};
        int sel = 0;
        for (size_t i = 0; i < screens.size(); i++) {
            names.push_back(screens[i]->builtin ? tr("Built-in Display") : screens[i]->product);
            if (screens[i] == forScreen) sel = (int)i + 1;
        }
        std::vector<std::string> cons;
        for (auto* m : screens) cons.push_back(m->connector);
        d.rows.push_back(popup(tr("Wallpaper for"), names, sel, [this, cons](int i) {
            wallScreen_ = i == 0 ? "" : cons[i - 1];
            redraw();
        }));
        p.groups.push_back(d);
    }
    {   // a picture chosen from anywhere is offered first
        auto& ws = wallpapers();
        if (!shown.empty() && S::isPicture(shown) && std::find(ws.begin(), ws.end(), shown) == ws.end())
            ws.insert(ws.begin(), shown);
    }
    Group g;
    Row hero;
    hero.kind = Kind::Custom;
    hero.height = 112;
    hero.custom = [this, shown](ui::Node& n) {
        auto& L = layout();
        auto& R = r();
        n.row().align(YGAlignCenter).pad(12, 12).gap(14);
        ui::Node& th = L.box().size(136, 86);
        th.onPaint([this, &R, shown](const Rect& f) {
            gfx::Texture t = shown.empty() ? gfx::Texture{} : R.loadImageAsync(shown, 272, 172);
            if (t.id) R.image(f, t.id, 8);
            else {
                R.rectGradient(f, 8, Color::rgb(255, 160, 90), Color::rgb(120, 40, 90));
                symbol(f.inset(30, 24), "logo.velocity", Color::white(0.9f), 0);
            }
            R.rectBorder(f, 8, Color::black(0), 0.5f, fg(0.15f));
        });
        n.add(th);
        ui::Node& col = L.box().column().grow().shrink(1).gap(4);
        std::string name = shown.empty() ? "Golden Hour" : shown.substr(shown.rfind('/') + 1);
        col.add(L.label(name, Semibold, 13, kInk));
        col.add(L.label(shown.empty() ? tr("Velocity OS built-in scene") : shown.substr(0, shown.rfind('/')), Regular, 11, kInk2));
        n.add(col);
    };
    g.rows.push_back(hero);
    {   // Velocity OS's own setting; GNOME's picture-options follows, so a GNOME session agrees
        std::vector<std::string> fits = {tr("Fill Screen"), tr("Fit to Screen"), tr("Stretch to Fill Screen"), tr("Center"), tr("Tile")};
        if (screens.size() > 1 || fit == WallFit::Span) fits.push_back(tr("Span Displays"));
        g.rows.push_back(popup(tr("Fit"), fits, (int)fit, [this](int i) {
            static const char* gnome[] = {"zoom", "scaled", "stretched", "centered", "wallpaper", "spanned"};
            settings().setStr("wallpaper-fit", wallFitName((WallFit)i));
            saveSettings();
            if (S::gsHas(BG, "picture-options")) S::gsSetString(BG, "picture-options", gnome[i]);
            redraw();
        }));
    }
    g.rows.push_back(button(tr("Use a picture of your own"), tr("Choose…"), [this] { chooseWallpaper(); }));
    if (forScreen && !mine.empty())
        g.rows.push_back(button(tr("This display has its own wallpaper"), tr("Use the Same as All Displays"), [this] {
            settings().setStr(wallpaperKey(wallScreen_), "");
            saveSettings();
        }));
    else if (!own.empty() && !forScreen)
        g.rows.push_back(button(tr("Velocity OS shows its own wallpaper"), tr("Use Desktop Wallpaper"), [this] {
            settings().setStr("wallpaper", "");
            saveSettings();
        }));
    p.groups.push_back(g);
    Group pics{tr("Pictures")};
    Row grid;
    grid.kind = Kind::Custom;
    size_t n = wallpapers().size() + (procedural ? 1 : 0);   // (the old built-in scene: only while it is chosen)
    grid.height = (float)((n + 3) / 4) * 76.f + 20;
    std::string sel = procedural ? "" : shown;
    grid.custom = [this, sel, procedural](ui::Node& nd) {
        auto& L = layout();
        auto& R = r();
        nd.row().wrap().pad(12, 10).gap(12, 10).alignContent(YGAlignFlexStart).align(YGAlignFlexStart);
        const auto& ws = wallpapers();
        for (size_t i = 0; i < ws.size() + (procedural ? 1 : 0); i++) {
            bool builtin = i == ws.size();
            std::string path = builtin ? "" : ws[i];
            bool on = builtin ? procedural : path == sel;
            std::string hid = "wall:" + std::to_string(i);
            bool hot = hover() == hid;
            ui::Node& th = L.box().size(108, 66).hit(hid);
            th.onPaint([this, &R, path, on, hot, builtin](const Rect& f) {
                if (builtin) {
                    R.rectGradient(f, 7, Color::rgb(255, 160, 90), Color::rgb(120, 40, 90));
                    symbol(f.inset(36, 22), "logo.velocity", Color::white(0.9f), 0);
                } else {
                    gfx::Texture t = R.loadImageAsync(path, 216, 132);
                    if (t.id) R.image(f, t.id, 7);
                    else R.rect(f, 7, Color::rgb(60, 60, 64));
                }
                if (on) R.rectBorder(f.inset(-3), 9, Color::black(0), 2.5f, kAccent);
                else if (hot) R.rectBorder(f.inset(-2), 8, Color::black(0), 1.5f, fg(0.35f));
            });
            nd.add(th);
        }
    };
    pics.rows.push_back(grid);
    p.groups.push_back(pics);
    return p;
}

void SystemSettings::useWallpaper(const std::string& path) {
    if (!wallScreen_.empty()) {   // one screen's own picture
        settings().setStr(wallpaperKey(wallScreen_), path);
    } else {
        // the desktop setting (GNOME's, which the shell follows); Velocity OS's own override is cleared so it
        // shows, and so are the screens' own pictures: every screen shows this one
        S::setWallpaper(path);
        settings().setStr("wallpaper", "");
        for (auto& m : S::monitors()) settings().setStr(wallpaperKey(m.connector), "");
    }
    saveSettings();
    auto& ws = wallpapers();
    if (std::find(ws.begin(), ws.end(), path) == ws.end()) ws.insert(ws.begin(), path);
    refreshArea();
    redraw();
}

void SystemSettings::chooseWallpaper() {
    std::string pics = sysinfo::homeDir() + "/Pictures";
    auto take = [this](std::vector<std::string> paths) {
        if (paths.empty()) return;   // cancelled
        if (!S::isPicture(paths[0])) {
            alert(tr("This file isn't a picture"), tr("Choose a JPEG, PNG, WebP, HEIC or similar image."));
            return;
        }
        useWallpaper(paths[0]);
    };
    if (openFile(tr("Choose a Wallpaper"), {"image/*"}, pics,
                 "Pictures | *.jpg *.jpeg *.png *.webp *.bmp *.gif *.tif *.tiff *.avif *.heic *.JPG *.JPEG *.PNG", take))
        return;
    alert(tr("No file chooser"), tr("Install xdg-desktop-portal-gtk (or zenity), or put pictures in ~/Pictures/Wallpapers."));
}

bool SystemSettings::openFile(const std::string& title, const std::vector<std::string>& mimes, const std::string& folder,
                              const std::string& filter, std::function<void(std::vector<std::string>)> take) {
    if (S::pickFiles(title, mimes, folder, false, take)) return true;
    // no desktop portal: zenity, without blocking the window
    if (system("command -v zenity >/dev/null 2>&1") != 0) return false;
    auto q = [](std::string s) {   // single-quoted for sh
        std::string o = "'";
        for (char c : s) o += c == '\'' ? std::string("'\\''") : std::string(1, c);
        return o + "'";
    };
    std::string out = "/tmp/velocity-settings-pick-" + std::to_string(getpid());
    std::string cmd = "zenity --file-selection --title=" + q(title) + (filter.empty() ? "" : " --file-filter=" + q(filter)) +
                      " --filename=" + q(folder + "/") + " > '" + out + ".part' 2>/dev/null; mv '" + out + ".part' '" + out + "'";
    if (pid_t pid = fork(); pid == 0) {   // double fork: no zombie left behind
        setsid();
        if (fork() == 0) execl("/bin/sh", "sh", "-c", cmd.c_str(), (char*)nullptr);
        _exit(0);
    } else if (pid > 0) waitpid(pid, nullptr, 0);
    pickResult_ = out;
    pickTake_ = take;
    return true;
}

// -------------------------------------------------------- Notifications
Page SystemSettings::notifications() {
    Page p;
    Group g{tr("Notification Center")};
    g.rows.push_back(gsToggle(tr("Show notification banners"), NOTIF, "show-banners"));
    g.rows.push_back(gsToggle(tr("Show previews on the lock screen"), NOTIF, "show-in-lock-screen"));
    p.groups.push_back(g);
    Group a{tr("Application Notifications")};
    for (auto& id : S::notificationApps()) {
        std::string i = id;
        a.rows.push_back(toggle(S::appDisplayName(id), S::notificationsEnabled(id), [i](bool v) { S::setNotificationsEnabled(i, v); }));
    }
    if (a.rows.empty()) a.rows.push_back(value(tr("No applications have sent notifications"), ""));
    p.groups.push_back(a);
    return p;
}

// --------------------------------------------------------------- Sound
Page SystemSettings::sound() {
    const S::Audio& a = S::audio();
    Page p;
    static std::string outputError, inputError;   // the last pick that failed (a device in use...)

    // Audio Output: what the hardware has (ALSA), whether or not the sound server opened it
    Group o{tr("Audio Output")};
    o.subtitle = outputError;
    if (a.ok) {
        float mx = maxVolume();   // 200% with the switch below on: the slider covers that
        Row ov = slider(tr("Output volume"), std::min(1.f, a.volume / mx), [mx](float v) { S::setVolume(v * mx); },
                        "speaker.fill", "speaker.wave.3.fill");
        if (mx > 1) {
            ov.detail = tr("Up to 200%");
            ov.limit = 0.5f;   // 100%
        }
        o.rows.push_back(ov);
        o.rows.push_back(toggle(tr("Mute"), a.muted, [](bool v) { S::setMuted(v); }));
    }
    for (auto& d : a.alsa) {
        S::AlsaOutput copy = d;
        Row r = check(tr(d.name), d.active, [this, copy] {
            std::string err;
            if (S::setAlsaOutput(copy, &err)) {
                outputError.clear();
                settings().setStr("sound.output", copy.pcm);   // the shell reopens it after a restart
                saveSettings();
            } else {
                outputError = err;
            }
        });
        r.detail = !d.plugged ? tr("Not connected") : !d.detail.empty() ? d.detail : d.sink.empty() ? d.pcm : "";
        r.enabled = d.plugged && a.ok;
        r.icon = d.kind == S::AlsaOutput::Headphones ? "headphones" : d.kind == S::AlsaOutput::Hdmi ? "tv"
               : d.kind == S::AlsaOutput::Usb ? "hifispeaker.fill" : "speaker.wave.3.fill";
        r.tile = d.active ? cPink : cGray;
        o.rows.push_back(r);
    }
    // the server's other outputs: Bluetooth, network, virtual
    for (auto& d : a.outputs) {
        if (d.name == "auto_null" || d.alsaCard >= 0 || !d.alsaPath.empty()) continue;
        bool alsaKnown = false;
        for (auto& x : a.alsa) alsaKnown = alsaKnown || x.sink == d.name;
        if (alsaKnown) continue;
        std::string n = d.name;
        Row r = check(d.description, d.isDefault, [this, n] {
            S::setDefaultOutput(n);
            outputError.clear();
            settings().setStr("sound.output", "");
            saveSettings();
        });
        r.icon = n.find("bluez") != std::string::npos ? "earbuds" : "hifispeaker.fill";
        r.tile = d.isDefault ? cPink : cGray;
        o.rows.push_back(r);
    }
    if (a.alsa.empty() && o.rows.size() <= 2) o.rows.push_back(value(tr("Output"), tr("No sound cards found (ALSA)")));
    if (!a.ok) o.rows.push_back(value(tr("Sound server"), tr("Not running (PipeWire or PulseAudio): outputs can't be switched")));
    p.groups.push_back(o);

    // Audio Input: the microphones ALSA has (built-in, the mic / headset jack, USB), then the server's others
    Group i{tr("Audio Input")};
    i.subtitle = inputError;
    if (a.ok) {
        i.rows.push_back(slider(tr("Input volume"), a.inputVolume, [](float v) { S::setInputVolume(v); }, "microphone.fill", "microphone.fill"));
        i.rows.push_back(toggle(tr("Mute input"), a.inputMuted, [](bool v) { S::setInputMuted(v); }));
    }
    for (auto& d : a.alsaIn) {
        S::AlsaInput copy = d;
        Row r = check(tr(d.name), d.active, [this, copy] {
            std::string err;
            if (S::setAlsaInput(copy, &err)) {
                inputError.clear();
                settings().setStr("sound.input", copy.pcm);   // the shell reopens it after a restart
                saveSettings();
            } else {
                inputError = err;
            }
        });
        r.detail = !d.plugged ? tr("Not connected") : !d.detail.empty() ? d.detail : d.sink.empty() ? d.pcm : "";
        r.enabled = d.plugged && a.ok;
        r.icon = d.kind == S::AlsaOutput::MicJack ? "headset" : "microphone.fill";
        r.tile = d.active ? cOrange : cGray;
        i.rows.push_back(r);
    }
    for (auto& d : a.inputs) {   // Bluetooth headsets, network and virtual sources
        if (d.alsaCard >= 0 || !d.alsaPath.empty()) continue;
        bool alsaKnown = false;
        for (auto& x : a.alsaIn) alsaKnown = alsaKnown || x.sink == d.name;
        if (alsaKnown) continue;
        std::string n = d.name;
        Row r = check(d.description, d.isDefault, [this, n] {
            S::setDefaultInput(n);
            inputError.clear();
            settings().setStr("sound.input", "");
            saveSettings();
        });
        r.icon = n.find("bluez") != std::string::npos ? "earbuds" : "microphone.fill";
        r.tile = d.isDefault ? cOrange : cGray;
        i.rows.push_back(r);
    }
    if (a.alsaIn.empty() && i.rows.size() <= 2) i.rows.push_back(value(tr("Input"), tr("No microphones found (ALSA)")));
    p.groups.push_back(i);
    if (!a.ok) return p;

    Group s{tr("Sound Effects")};
    s.rows.push_back(gsToggle(tr("Play user interface sound effects"), SOUND, "event-sounds"));
    s.rows.push_back(gsToggle(tr("Play feedback when volume is changed"), SOUND, "input-feedback-sounds"));
    s.rows.push_back(toggle(tr("Allow volume above 100%"), settings().flag("sound.overamplify"), [this](bool on) {
        if (!on) {
            setOveramplify(false);
            return;
        }
        confirm(tr("Allow volume above 100%?"),
                tr("The volume can then go up to 200%. Above 100% the sound is boosted in software: it can distort, "
                   "damage your speakers and harm your hearing, above all with headphones. Lower the volume before you "
                   "go past 100%."),
                tr("Allow"), [this] { setOveramplify(true); });
    }, tr("Up to 200%. Sound may distort and can harm your hearing.")));
    p.groups.push_back(s);
    return p;
}

// --------------------------------------------------------------- Focus
Page SystemSettings::focus() {
    Page p;
    p.heroTitle = tr("Focus");
    p.heroText = tr("Focus lets you silence notifications. Turn it on when you need to concentrate or step away.");
    p.heroIcon = "moon.fill";
    p.heroTile = cIndigo;
    bool dnd = !S::gsBool(NOTIF, "show-banners", true);
    Group g;
    g.rows.push_back(withIcon(toggle(tr("Do Not Disturb"), dnd, [this](bool v) {
        S::gsSetBool(NOTIF, "show-banners", !v);
        settings().set("focus", v ? 1 : 0);   // the shell's Control Center
        saveSettings();
    }, tr("Silences notification banners on this computer")), "moon.fill", cIndigo));
    p.groups.push_back(g);
    Group o;
    o.rows.push_back(gsToggle(tr("Show notifications on the lock screen"), NOTIF, "show-in-lock-screen"));
    p.groups.push_back(o);
    return p;
}

// --------------------------------------------------------- Lock Screen
Page SystemSettings::lockScreen() {
    Page p;
    Group g;
    g.rows.push_back(gsIntChoice(tr("Turn display off when inactive"), "org.gnome.desktop.session", "idle-delay",
                                 {{60, minutes(1)}, {120, minutes(2)}, {300, minutes(5)}, {600, minutes(10)},
                                  {900, minutes(15)}, {1800, minutes(30)}, {3600, hours(1)}, {0, tr("Never")}}));
    g.rows.push_back(gsIntChoice(tr("Sleep on power adapter when inactive"), POWER, "sleep-inactive-ac-timeout",
                                 {{900, minutes(15)}, {1200, minutes(20)}, {1800, minutes(30)}, {3600, hours(1)},
                                  {7200, hours(2)}, {0, tr("Never")}}));
    p.groups.push_back(g);
    Group l;
    l.rows.push_back(gsToggle(tr("Lock the screen when the display turns off"), SAVER, "lock-enabled"));
    l.rows.push_back(gsIntChoice(tr("Require password after the display turns off"), SAVER, "lock-delay",
                                 {{0, tr("Immediately")}, {30, seconds(30)}, {60, minutes(1)}, {300, minutes(5)},
                                  {900, minutes(15)}, {3600, hours(1)}}));
    l.rows.push_back(gsToggle(tr("Show notifications on the lock screen"), NOTIF, "show-in-lock-screen"));
    p.groups.push_back(l);
    Group u{tr("Login Window")};
    u.rows.push_back(gsToggle(tr("Allow switching users"), LOCK, "disable-user-switching", true));
    u.rows.push_back(gsToggle(tr("Allow logging out"), LOCK, "disable-log-out", true));
    u.rows.push_back(gsToggle(tr("Allow locking the screen"), LOCK, "disable-lock-screen", true));
    p.groups.push_back(u);
    return p;
}

// ---------------------------------------------------- Privacy & Security
Page SystemSettings::privacy() {
    Page p;
    Group g{tr("Privacy")};
    g.rows.push_back(withIcon(gsToggle(tr("Location Services"), "org.gnome.system.location", "enabled", false,
                                       tr("Apps may use your approximate location")), "location.fill", cBlue));
    g.rows.push_back(withIcon(gsToggle(tr("Camera"), PRIV, "disable-camera", true, tr("Allow apps to use the camera")), "camera.fill", cGray));
    g.rows.push_back(withIcon(gsToggle(tr("Microphone"), PRIV, "disable-microphone", true, tr("Allow apps to use the microphone")),
                              "microphone.fill", cOrange));
    g.rows.push_back(withIcon(gsToggle(tr("Recent files"), PRIV, "remember-recent-files", false, tr("Remember recently used files")),
                              "clock.fill", cBlue));
    g.rows.push_back(withIcon(gsToggle(tr("Report technical problems"), PRIV, "report-technical-problems"),
                              "exclamationmark.bubble.fill", cGray));
    p.groups.push_back(g);

    // what was allowed in the "Allow … ?" dialogs
    Group a{tr("Allowed Access"), tr("Apps ask before they use these. Change your answers here.")};
    for (const auto& k : appaccess::kinds()) {
        auto gs = appaccess::grantsFor(k);
        int on = 0;
        for (auto& x : gs) on += x.allowed();
        std::string v = gs.empty() ? tr("None") : trf("%1 of %2", on, gs.size());
        a.rows.push_back(withIcon(link(tr(k.label), [this, k] { push(k.label, [this, k] { return accessPage(k); }); }, v), k.symbol, accessTint(k.id)));
    }
    int disks = 0;
    for (auto& e : sphere::perms::load()) disks += e.kind == "disk" && e.allow;
    a.rows.push_back(withIcon(link(tr("Disks"), [this] { push(N_("Disks"), [this] { return disksPage(); }); },
                                   settings().flag("disks.allowAll") ? tr("Always allowed") : disks ? trf("%1 allowed", disks) : tr("Ask")),
                              "externaldrive", cGray));
    p.groups.push_back(a);
    Group s{tr("Security")};
    s.rows.push_back(gsToggle(tr("Protect against unknown USB devices"), PRIV, "usb-protection", false,
                              tr("Block new USB devices while the screen is locked")));
    s.rows.push_back(gsToggle(tr("Hide identity on the lock screen"), PRIV, "hide-identity"));
    static const std::string sb = sysinfo::runCommand("/", "mokutil --sb-state 2>/dev/null");
    s.rows.push_back(value(tr("Secure Boot"), sb.find("enabled") != std::string::npos ? tr("On")
                                            : sb.find("disabled") != std::string::npos ? tr("Off") : tr("Unknown")));
    static const bool fw = serviceActive("ufw") || serviceActive("firewalld");
    s.rows.push_back(value(tr("Firewall"), fw ? tr("Active") : tr("Inactive")));
    p.groups.push_back(s);
    Group t{tr("Trash and Temporary Files")};
    t.rows.push_back(gsToggle(tr("Empty Trash automatically"), PRIV, "remove-old-trash-files"));
    t.rows.push_back(gsToggle(tr("Remove old temporary files"), PRIV, "remove-old-temp-files"));
    t.rows.push_back(gsIntChoice(tr("Remove files older than"), PRIV, "old-files-age", {{1, days(1)}, {7, days(7)}, {14, days(14)}, {30, days(30)}}));
    p.groups.push_back(t);
    return p;
}

// an app by its id ("com.google.Chrome"): its name and icon file, from its desktop entry (even one
// Launchpad doesn't show)
static std::pair<std::string, std::string> appLook(const std::string& id) {
    for (auto& app : sphere::apps::all())
        if (app.id == id + ".desktop") return {app.name, app.iconPath};
    std::string name = id, icon;
    if (GDesktopAppInfo* d = g_desktop_app_info_new((id + ".desktop").c_str())) {
        name = g_app_info_get_name(G_APP_INFO(d));
        if (GIcon* gi = g_app_info_get_icon(G_APP_INFO(d))) {
            if (G_IS_THEMED_ICON(gi)) {
                const gchar* const* names = g_themed_icon_get_names(G_THEMED_ICON(gi));
                if (names && names[0]) icon = sphere::apps::findIcon(names[0]);
            } else if (G_IS_FILE_ICON(gi)) {
                if (gchar* p = g_file_get_path(g_file_icon_get_file(G_FILE_ICON(gi)))) { icon = p; g_free(p); }
            }
        }
        g_object_unref(d);
    }
    return {name, icon};
}

// one kind of access: every app that asked, on or off
Page SystemSettings::accessPage(const appaccess::Kind& k) {
    Page p;
    p.heroTitle = tr(k.label);
    p.heroIcon = k.symbol;
    p.heroTile = accessTint(k.id);
    p.heroText = tr("Apps that asked to use this. An app that is switched off is told no without asking again.");
    Group g;
    auto gs = appaccess::grantsFor(k);
    std::string err = appaccess::error();
    for (auto& x : gs) {
        auto [name, icon] = appLook(x.app);
        Row r = toggle(name, x.allowed(), [x](bool v) { appaccess::set(x, v); });
        if (name != x.app) r.detail = x.app;
        r.image = icon;
        r.icon = "@app";
        g.rows.push_back(r);
    }
    if (gs.empty()) g.rows.push_back(value(err.empty() ? tr("No apps have asked yet") : err, ""));
    p.groups.push_back(g);
    if (!gs.empty()) {
        Group r;
        r.rows.push_back(button(tr("Ask again"), tr("Reset"), [k] {
            for (auto& x : appaccess::grantsFor(k)) appaccess::remove(x);
        }));
        r.rows.back().detail = tr("Forget every answer: apps ask the next time they need it");
        p.groups.push_back(r);
    }
    return p;
}

// disks (USB sticks, SD cards) open only once allowed (velocity-shell asks)
Page SystemSettings::disksPage() {
    Page p;
    Group g;
    g.rows.push_back(toggle(tr("Ask before opening new disks"), !settings().flag("disks.allowAll"), [this](bool v) {
        settings().set("disks.allowAll", v ? 0 : 1);
        saveSettings();
    }, tr("A disk you plug in opens only after you allow it")));
    p.groups.push_back(g);
    Group d{tr("Allowed Disks")};
    for (auto& e : sphere::perms::load()) {
        if (e.kind != "disk" || !e.allow) continue;
        std::string id = e.id;
        Row r = button(e.label.empty() ? id : e.label, tr("Forget"), [id] { sphere::perms::forget("disk", id); });
        r.detail = id;
        r.icon = "externaldrive";
        r.tile = cGray;
        d.rows.push_back(r);
    }
    if (d.rows.empty()) d.rows.push_back(value(tr("No disks yet"), ""));
    p.groups.push_back(d);
    return p;
}

// ----------------------------------------------------- Users & Groups
Page SystemSettings::usersPage() {
    Page p;
    const bool manage = S::usersManageable();
    if (manage && !usersAsked_) {   // still unlocked from a moment ago?
        usersAsked_ = true;
        S::authorize(S::kUserAdminAction, false, [this](bool ok) {
            if (ok != usersUnlocked_) {
                usersUnlocked_ = ok;
                redraw();
            }
        });
    }
    Group g;
    for (auto& u : S::users()) {
        std::string kind = u.admin ? tr("Admin") : trc("account", "Standard");
        if (u.locked) kind = tr("Turned off");
        std::string login = u.login, title = u.name.empty() ? u.login : u.name;
        Row r = manage ? link(title, [this, login, title] {
            push(title, [this, login] { return userDetail(login); }, true);
        }, kind) : value(u.name.empty() ? u.login : u.name, kind);
        r.detail = u.current ? trf("%1 · Current user", u.login) : u.login;
        r.image = u.icon.empty() ? "@person" : u.icon;
        g.rows.push_back(r);
    }
    if (g.rows.empty()) g.rows.push_back(value(sysinfo::username(), ""));
    p.groups.push_back(g);
    if (manage) {
        Group a;
        Row l = withIcon(button(usersUnlocked_ ? tr("Unlocked") : tr("Locked"), usersUnlocked_ ? tr("Lock") : tr("Unlock…"),
                                [this] { unlockUsers(!usersUnlocked_); }),
                         usersUnlocked_ ? "lock.open.fill" : "lock.fill", usersUnlocked_ ? cOrange : cGray);
        l.detail = usersUnlocked_ ? tr("You can add, change and delete users.") : tr("Unlock to add, change or delete users.");
        l.primary = !usersUnlocked_;
        l.enabled = !usersBusy_;
        a.rows.push_back(l);
        Row add = button(tr("New user account"), tr("Add User…"), [this] {
            userDraft_ = {};
            push(N_("New User"), [this] { return addUserPage(); }, false);
        });
        add.enabled = usersUnlocked_ && !usersBusy_;
        a.rows.push_back(add);
        p.groups.push_back(a);
    }
    Group o;
    o.rows.push_back(gsToggle(tr("Show the user list at login"), "org.gnome.login-screen", "disable-user-list", true));
    if (manage) {   // automatic login: one user, or none
        std::vector<std::string> names{tr("Off")};
        std::vector<std::string> logins{""};
        int sel = 0;
        for (auto& u : S::users()) {
            if (u.locked) continue;
            names.push_back(u.name.empty() ? u.login : u.name);
            logins.push_back(u.login);
            if (u.autoLogin) sel = (int)logins.size() - 1;
        }
        Row al = popup(tr("Automatic login"), names, sel, [this, logins, sel](int i) {
            const auto& us = S::users();
            auto find = [&](const std::string& l) -> const S::User* {
                for (auto& u : us) if (u.login == l) return &u;
                return nullptr;
            };
            const S::User* u = find(logins[i]);
            const S::User* was = find(logins[sel]);
            if (u) S::setUserAutoLogin(*u, true, [this](bool ok, const std::string& e) { userDone(ok, e, tr("Couldn't change automatic login")); });
            else if (was) S::setUserAutoLogin(*was, false, [this](bool ok, const std::string& e) { userDone(ok, e, tr("Couldn't change automatic login")); });
        });
        al.detail = tr("Logs in without a password when the computer starts");
        al.enabled = usersUnlocked_ && !usersBusy_;
        o.rows.push_back(al);
    }
    p.groups.push_back(o);
    return p;
}

void SystemSettings::unlockUsers(bool on) {
    if (!on) {
        S::revokeAuthorizations();
        usersUnlocked_ = false;
        redraw();
        return;
    }
    usersBusy_ = true;
    redraw();
    S::authorize(S::kUserAdminAction, true, [this](bool ok) {
        usersBusy_ = false;
        usersUnlocked_ = ok;
        redraw();
    });
}

void SystemSettings::userDone(bool ok, const std::string& err, const std::string& failTitle) {
    usersBusy_ = false;
    if (!ok) {
        // a refused password prompt says "Not authorized": the lock is shut again
        S::authorize(S::kUserAdminAction, false, [this](bool still) { usersUnlocked_ = still; redraw(); });
        alert(failTitle, err.find("ot authorized") != std::string::npos ? tr("An administrator's password is needed for this.") : err);
    }
    redraw();
}

// one user: name, picture, password, administrator, may log in, details, delete
Page SystemSettings::userDetail(const std::string& login) {
    Page p;
    const S::User* found = nullptr;
    for (auto& u : S::users())
        if (u.login == login) found = &u;
    if (!found) {   // deleted (or renamed elsewhere): back to the list
        p.groups.push_back({"", "", {value(tr("This user no longer exists."), "")}});
        return p;
    }
    const S::User u = *found;
    // the current user changes their own name and picture without unlocking; others need the lock open
    const bool can = usersUnlocked_ && !usersBusy_;
    const bool canOwn = (u.current || usersUnlocked_) && !usersBusy_;
    const std::string shownName = u.name.empty() ? u.login : u.name;

    Group h;
    Row head = value(shownName, u.admin ? tr("Admin") : trc("account", "Standard"));
    head.detail = u.current ? trf("%1 · Current user", u.login) : u.login;
    head.image = u.icon.empty() ? "@person" : u.icon;
    h.rows.push_back(head);
    Row nm = link(tr("Full name"), [this, u] {
        ask(tr("Full name"), tr("The name shown at login and in the menu bar."), tr("OK"), false, [this, u](const std::string& v) {
            if (v.empty() || v == u.name) return;
            usersBusy_ = true;
            S::setUserName(u, v, [this](bool ok, const std::string& e) { userDone(ok, e, tr("Couldn't change the name")); });
        }, u.name);
    }, shownName);
    nm.enabled = canOwn;
    h.rows.push_back(nm);
    Row pic = button(tr("Picture"), tr("Choose…"), [this, u] {
        auto take = [this, u](std::vector<std::string> paths) {
            if (paths.empty()) return;
            if (!S::isPicture(paths[0])) {
                alert(tr("This file isn't a picture"), tr("Choose a JPEG, PNG, WebP, HEIC or similar image."));
                return;
            }
            usersBusy_ = true;
            S::setUserIcon(u, paths[0], [this](bool ok, const std::string& e) { userDone(ok, e, tr("Couldn't change the picture")); });
        };
        openFile(tr("Choose a Picture"), {"image/*"}, sysinfo::homeDir() + "/Pictures",
                 "Pictures | *.jpg *.jpeg *.png *.webp *.bmp *.gif *.JPG *.JPEG *.PNG", take);
    });
    pic.enabled = canOwn;
    h.rows.push_back(pic);
    p.groups.push_back(h);

    Group a{tr("Account")};
    if (u.current) {
        Row pw = button(tr("Password"), tr("Change Password…"), [this] {
            ask(tr("Change Password"), tr("Enter your current password."), tr("Next"), true, [this](const std::string& cur) {
                ask(tr("Change Password"), tr("Enter a new password."), tr("Next"), true, [this, cur](const std::string& fresh) {
                    ask(tr("Change Password"), tr("Enter the new password again."), tr("Change Password"), true,
                        [this, cur, fresh](const std::string&) {
                            usersBusy_ = true;
                            showProgress(tr("Changing the password…"));
                            S::changeOwnPassword(cur, fresh, [this](bool ok, const std::string& e) {
                                usersBusy_ = false;
                                closeProgress();
                                if (ok) alert(tr("Password changed"), tr("Use the new password the next time you log in or unlock."));
                                else alert(tr("Couldn't change the password"), e);
                            });
                        }, "", [fresh](const std::string& again) { return sameAgain(again, fresh); });
                });
            });
        });
        pw.enabled = !usersBusy_;
        a.rows.push_back(pw);
    } else {
        Row pw = button(tr("Password"), tr("Reset Password…"), [this, u] {
            ask(tr("Reset Password"), trf("A new password for %1.", u.name.empty() ? u.login : u.name), tr("Next"), true,
                [this, u](const std::string& fresh) {
                    if (fresh.empty()) return;
                    ask(tr("Reset Password"), tr("Enter the new password again."), tr("Reset Password"), true,
                        [this, u, fresh](const std::string&) {
                            usersBusy_ = true;
                            S::setUserPassword(u, fresh, [this](bool ok, const std::string& e) { userDone(ok, e, tr("Couldn't reset the password")); });
                        }, "", [fresh](const std::string& again) { return sameAgain(again, fresh); });
                });
        });
        pw.enabled = can;
        if (u.passwordMode == 1) pw.detail = tr("Chooses a password at the next login");
        a.rows.push_back(pw);
    }
    Row adm = toggle(tr("Allow this user to administer this computer"), u.admin, [this, u](bool on) {
        usersBusy_ = true;
        S::setUserAdmin(u, on, [this](bool ok, const std::string& e) { userDone(ok, e, tr("Couldn't change the account type")); });
    }, tr("Administrators can install software, change system settings and manage users"));
    adm.enabled = can;
    a.rows.push_back(adm);
    if (!u.current) {
        Row on = toggle(tr("Allow this user to log in"), !u.locked, [this, u](bool v) {
            usersBusy_ = true;
            S::setUserLocked(u, !v, [this](bool ok, const std::string& e) { userDone(ok, e, tr("Couldn't change the account")); });
        }, u.locked ? tr("Turned off: the account and its files are kept") : "");
        on.enabled = can;
        a.rows.push_back(on);
    }
    Row auto_ = toggle(tr("Log in automatically"), u.autoLogin, [this, u](bool v) {
        usersBusy_ = true;
        S::setUserAutoLogin(u, v, [this](bool ok, const std::string& e) { userDone(ok, e, tr("Couldn't change automatic login")); });
    });
    auto_.enabled = can && !u.locked;
    a.rows.push_back(auto_);
    p.groups.push_back(a);

    Group d{tr("Details")};
    d.rows.push_back(value(tr("Account name"), u.login));
    d.rows.push_back(value(tr("User ID"), std::to_string(u.uid)));
    if (!u.home.empty()) d.rows.push_back(value(tr("Home folder"), u.home));
    if (!u.shell.empty()) d.rows.push_back(value(tr("Shell"), u.shell));
    std::string groups;
    for (auto& g : S::userGroups(u)) groups += (groups.empty() ? "" : ", ") + g;
    if (!groups.empty()) d.rows.push_back(value(tr("Groups"), groups));
    if (u.lastLogin > 0) {
        time_t t = (time_t)u.lastLogin;
        std::tm tm{};
        localtime_r(&t, &tm);
        d.rows.push_back(value(tr("Last login"), i18n::strftime(tr("%b %-d, %Y at %H:%M"), tm)));
    } else {
        d.rows.push_back(value(tr("Last login"), tr("Never")));
    }
    p.groups.push_back(d);

    if (!u.current) {
        Group x;
        x.rows.push_back(check(tr("Keep the home folder"), keepHome_, [this] { keepHome_ = !keepHome_; redraw(); }));
        x.rows.back().enabled = can;
        Row del = button(tr("Delete this user and their settings"), tr("Delete User…"), [this, u, shownName] {
            confirm(trf("Delete “%1”?", shownName),
                    keepHome_ ? trf("The account is removed; the home folder %1 stays on this computer.", u.home)
                              : trf("The account and everything in %1 are deleted. This can't be undone.", u.home),
                    tr("Delete User"), [this, u] {
                        usersBusy_ = true;
                        S::deleteUser(u, !keepHome_, [this](bool ok, const std::string& e) {
                            userDone(ok, e, tr("Couldn't delete the user"));
                            if (ok) back();
                        });
                    });
        });
        del.danger = true;
        del.enabled = can;
        x.rows.push_back(del);
        p.groups.push_back(x);
    }
    return p;
}

// New User: full name (the account name follows it until typed), password, administrator
Page SystemSettings::addUserPage() {
    Page p;
    auto& d = userDraft_;
    Group g{"", tr("The account name is the name of the home folder and can't be changed later.")};
    g.rows.push_back(link(tr("Full name"), [this] {
        ask(tr("Full name"), tr("The person's name, as shown at login."), tr("OK"), false, [this](const std::string& v) {
            userDraft_.name = v;
            if (!userDraft_.loginTyped) userDraft_.login = v.empty() ? "" : S::suggestLogin(v);
            redraw();
        }, userDraft_.name);
    }, d.name.empty() ? tr("Required") : d.name));
    std::string why = d.login.empty() ? "" : S::checkLogin(d.login);
    Row ln = link(tr("Account name"), [this] {
        ask(tr("Account name"), tr("Lowercase letters, digits, - and _, such as somchai."), tr("OK"), false, [this](const std::string& v) {
            userDraft_.login = v;
            userDraft_.loginTyped = !v.empty();
            redraw();
        }, userDraft_.login, [](const std::string& v) { return v.empty() ? std::string() : S::checkLogin(v); });
    }, d.login.empty() ? tr("Required") : d.login);
    if (!why.empty()) ln.detail = why;
    g.rows.push_back(ln);
    g.rows.push_back(link(tr("Password"), [this] {
        ask(tr("Password"), tr("Leave it empty to let them choose one when they first log in."), tr("Next"), true, [this](const std::string& v) {
            if (v.empty()) {
                userDraft_.password.clear();
                redraw();
                return;
            }
            ask(tr("Password"), tr("Enter the password again."), tr("OK"), true, [this, v](const std::string&) {
                userDraft_.password = v;
                redraw();
            }, "", [v](const std::string& again) { return sameAgain(again, v); });
        });
    }, d.password.empty() ? tr("Set at first login") : "••••••••"));
    g.rows.push_back(popup(tr("Account type"), {trc("account", "Standard"), tr("Administrator")}, d.admin ? 1 : 0,
                           [this](int i) { userDraft_.admin = i == 1; redraw(); }));
    p.groups.push_back(g);
    Group c;
    bool ready = !d.name.empty() && !d.login.empty() && why.empty();
    Row create = button(ready ? tr("Ready to create") : tr("Fill in the required settings"), tr("Create User"), [this] {
        usersBusy_ = true;
        showProgress(tr("Creating the account…"), trf("Setting up a home folder for %1.", userDraft_.login));
        S::createUser(userDraft_.login, userDraft_.name, userDraft_.admin, userDraft_.password, [this](bool ok, const std::string& e) {
            closeProgress();
            userDone(ok, e, tr("Couldn't create the user"));
            if (ok) {
                userDraft_ = {};
                back();
            }
        });
    });
    create.primary = true;
    create.enabled = ready && usersUnlocked_ && !usersBusy_;
    c.rows.push_back(create);
    p.groups.push_back(c);
    return p;
}

// ------------------------------------------------ Keyboard, mouse, pad
Page SystemSettings::keyboard() {
    Page p;
    Group g;
    g.rows.push_back(gsToggle(tr("Key repeat"), KBD, "repeat"));
    int iv = S::gsInt(KBD, "repeat-interval", 30), dl = S::gsInt(KBD, "delay", 500);
    // "Key repeat rate" slow..fast, "Delay until repeat" long..short
    Row rate = slider(tr("Key repeat rate"), 1 - std::clamp((iv - 10) / 140.f, 0.f, 1.f),
                      [](float v) { S::gsSetInt(KBD, "repeat-interval", (int)std::lround(150 - v * 140)); }, "tortoise.fill", "hare.fill");
    rate.enabled = S::gsHas(KBD, "repeat-interval");
    g.rows.push_back(rate);
    Row delay = slider(tr("Delay until repeat"), 1 - std::clamp((dl - 150) / 1850.f, 0.f, 1.f),
                       [](float v) { S::gsSetInt(KBD, "delay", (int)std::lround(2000 - v * 1850)); }, "tortoise.fill", "hare.fill");
    delay.enabled = S::gsHas(KBD, "delay");
    g.rows.push_back(delay);
    p.groups.push_back(g);
    Group k = inputSourcesGroup();
    k.rows.push_back(gsToggle(tr("Use a different input source for each window"), "org.gnome.desktop.input-sources", "per-window"));
    p.groups.push_back(k);
    return p;
}

Page SystemSettings::mouse() {
    Page p;
    Group g;
    Row speed = slider(tr("Tracking speed"), (float)(S::gsDouble(MOUSE, "speed", 0) + 1) / 2,
                       [](float v) { S::gsSetDouble(MOUSE, "speed", v * 2 - 1); }, "tortoise.fill", "hare.fill");
    speed.enabled = S::gsHas(MOUSE, "speed");
    g.rows.push_back(speed);
    g.rows.push_back(gsToggle(tr("Natural scrolling"), MOUSE, "natural-scroll", false, tr("Content tracks finger movement")));
    Row prim = popup(tr("Primary mouse button"), {tr("Left"), tr("Right")}, S::gsBool(MOUSE, "left-handed") ? 1 : 0,
                     [](int i) { S::gsSetBool(MOUSE, "left-handed", i == 1); });
    prim.enabled = S::gsHas(MOUSE, "left-handed");
    g.rows.push_back(prim);
    g.rows.push_back(gsEnum(tr("Pointer acceleration"), MOUSE, "accel-profile", {{"default", tr("Default")}, {"adaptive", tr("On")}, {"flat", tr("Off")}}));
    p.groups.push_back(g);
    if (S::gsHas(MOUSE, "double-click")) {
        int dc = S::gsInt(MOUSE, "double-click", 400);
        Group d;
        d.rows.push_back(slider(tr("Double-click speed"), 1 - std::clamp((dc - 100) / 900.f, 0.f, 1.f),
                                [](float v) { S::gsSetInt(MOUSE, "double-click", (int)std::lround(1000 - v * 900)); },
                                "tortoise.fill", "hare.fill"));
        p.groups.push_back(d);
    }
    return p;
}

Page SystemSettings::trackpad() {
    Page p;
    if (!S::gsHas(TOUCH, "speed")) {
        p.groups.push_back({"", "", {value(tr("Trackpad"), tr("No trackpad settings on this system"))}});
        return p;
    }
    Group g{tr("Point & Click")};
    g.rows.push_back(slider(tr("Tracking speed"), (float)(S::gsDouble(TOUCH, "speed", 0) + 1) / 2,
                            [](float v) { S::gsSetDouble(TOUCH, "speed", v * 2 - 1); }, "tortoise.fill", "hare.fill"));
    g.rows.push_back(gsToggle(tr("Tap to click"), TOUCH, "tap-to-click", false, tr("Tap with one finger")));
    g.rows.push_back(gsEnum(tr("Secondary click"), TOUCH, "click-method",
                            {{"fingers", tr("Click with Two Fingers")}, {"areas", tr("Click in Bottom Right Corner")}, {"default", tr("Default")}}));
    g.rows.push_back(gsToggle(tr("Disable while typing"), TOUCH, "disable-while-typing"));
    p.groups.push_back(g);
    Group s{tr("Scroll & Zoom")};
    s.rows.push_back(gsToggle(tr("Natural scrolling"), TOUCH, "natural-scroll", false, tr("Content tracks finger movement")));
    s.rows.push_back(gsToggle(tr("Two-finger scrolling"), TOUCH, "two-finger-scrolling-enabled"));
    s.rows.push_back(gsToggle(tr("Edge scrolling"), TOUCH, "edge-scrolling-enabled"));
    p.groups.push_back(s);
    // three-finger gestures (velocity-compositor's; settings.conf: the shell passes them on)
    Group ge{tr("More Gestures"), tr("Two-finger gestures, such as pinch to zoom, go to the app you are using.")};
    auto gesture = [this](const std::string& label, const std::string& key, const std::string& detail, const char* icon, Color tile) {
        Row r = toggle(label, settings().flag(key), [this, key](bool v) {
            settings().setFlag(key, v);
            saveSettings();   // the shell tells velocity-compositor
            redraw();
        }, detail);
        return withIcon(r, icon, tile);
    };
    ge.rows.push_back(gesture(tr("Mission Control"), "gesture.mission", tr("Swipe up with three fingers, down to leave"), "rectangle.3.group", cBlue));
    ge.rows.push_back(gesture(tr("Switch between apps"), "gesture.apps", tr("Swipe left or right with three fingers"), "rectangle.on.rectangle", cPurple));
    ge.rows.push_back(gesture(tr("Launchpad"), "gesture.launchpad", tr("Pinch with your thumb and three fingers, spread to leave"), "square.grid.3x3.fill", cGray));
    p.groups.push_back(ge);
    Group o;
    o.rows.push_back(gsEnum(tr("Trackpad"), TOUCH, "send-events",
                            {{"enabled", tr("On")}, {"disabled-on-external-mouse", tr("Off with an External Mouse")}, {"disabled", tr("Off")}}));
    p.groups.push_back(o);
    return p;
}

Page SystemSettings::printersPage() {
    Page p;
    Group g;
    for (auto& pr : S::printers()) {
        std::string n = pr.name;
        Row r = check(pr.name, pr.isDefault, [n] { S::setDefaultPrinter(n); });
        r.detail = pr.isDefault ? trf("%1 · Default", tr(pr.state)) : tr(pr.state);
        r.icon = "printer.fill";
        r.tile = cGray;
        g.rows.push_back(r);
    }
    if (g.rows.empty()) g.rows.push_back(withIcon(value(tr("No printers"), trf("Add one in CUPS: %1", "localhost:631")), "printer.fill", cGray));
    p.groups.push_back(g);
    return p;
}

// ================================================================ input
void SystemSettings::click(const std::string& part, bool) {
    if (sheet_.open) {
        if (part == "sheet:ok") {
            auto done = sheet_.done;
            sheet_.open = false;
            if (done) done();
        } else if (part == "sheet:cancel") {
            sheet_.open = false;
        }
        redraw();
        return;
    }
    if (popup_.open) {
        if (part.rfind("opt:", 0) == 0) {
            int i = std::stoi(part.substr(4));
            if (Row* r = findRow(popup_.row); r && r->choose) r->choose(i);
            refreshArea();
        }
        popup_.open = false;
        redraw();
        return;
    }
    if (part == "side:search") {   // the sidebar's Search field
        searching_ = true;
        caretT0_ = now();
        redraw();
        return;
    }
    if (part == "side:clear") {
        query_ = {};
        search();
        searching_ = false;
        redraw();
        return;
    }
    if (part != "side" && part.rfind("rclick:", 0) != 0) searching_ = false;
    if (part.rfind("topic:", 0) == 0) {
        openTopic(std::stoi(part.substr(6)));
    } else if (part.rfind("set:", 0) == 0) {
        openPane(std::stoi(part.substr(4)));
    } else if (part == "nav:back") {
        back();
    } else if (part == "nav:fwd") {
        fwd();
    } else if (part.rfind("tog:", 0) == 0) {
        if (Row* r = findRow(part.substr(4)); r && r->toggle && r->enabled) {
            auto f = r->toggle;
            f(!r->on);
            refreshArea();
        }
    } else if (part.rfind("pop:", 0) == 0) {
        std::string id = part.substr(4);
        if (Row* r = findRow(id); r && r->enabled) {
            popup_ = {true, id, r->options, r->sel, controlRects_[id]};
            popupScroll_ = -1;   // placed on first build
        }
    } else if (part.rfind("sld:", 0) == 0) {
        if (Row* r = findRow(part.substr(4)); r && r->enabled) {
            drag_ = part.substr(4);
            drag(mouseX(), mouseY());
        }
    } else if (part.rfind("act:", 0) == 0) {
        if (Row* r = findRow(part.substr(4)); r && r->act && r->enabled) {
            auto f = r->act;
            f();
            if (!stack_.empty()) refreshArea();
        }
    } else if (part.rfind("batt:range:", 0) == 0) {
        battRange_ = part.back() == '1';
    } else if (part.rfind("scheme:", 0) == 0) {   // Appearance: light, dark or auto
        setAppearance(settings(), atoi(part.c_str() + 7));
        saveSettings();       // the shell keeps Auto's hour and tells the compositor and GTK apps
        followAppearance();   // this window now, fading
        refreshArea();
    } else if (part.rfind("accent:", 0) == 0) {
        std::string name = part.substr(7);
        settings().setStr("accent", name);   // "velocity": ours; other apps get the distribution's default
        if (name == "velocity") S::gsReset(IFACE, "accent-color");
        else S::gsSetString(IFACE, "accent-color", name);
        saveSettings();           // the shell and the other apps take the accent again
        applyGlass(settings());   // this window too, now
    } else if (part.rfind("glass:", 0) == 0) {   // Appearance: the glass's style
        settings().set("glass.style", (float)atoi(part.c_str() + 6));
        saveSettings();
        applyGlass(settings());   // this window too, now
    } else if (part == "arr" || part == "arrw") {   // the screens' arrangement
        const ArrScreen* hitScreen = nullptr;
        for (auto& a : arrShown_)
            if (a.r.contains(mouseX(), mouseY())) hitScreen = &a;
        if (part == "arrw") {   // Wallpaper: which screen
            wallScreen_ = hitScreen ? hitScreen->connector : "";
        } else if (hitScreen && S::canConfigureDisplays()) {
            for (auto& m : S::monitors())
                if (m.connector == hitScreen->connector) {
                    drag_ = "arr";
                    arrDrag_ = m.connector;
                    arrX_ = arrDownX_ = (float)m.x;
                    arrY_ = arrDownY_ = (float)m.y;
                    arrGrabX_ = (mouseX() - arrOX_) / arrK_ - m.x;
                    arrGrabY_ = (mouseY() - arrOY_) / arrK_ - m.y;
                    arrMoved_ = false;
                }
        }
    } else if (part.rfind("wall:", 0) == 0) {
        size_t i = std::stoul(part.substr(5));
        if (i < wallpapers().size()) {
            useWallpaper(wallpapers()[i]);
        } else if (!wallScreen_.empty()) {
            settings().setStr(wallpaperKey(wallScreen_), "procedural");
        } else {
            settings().setStr("wallpaper", "procedural");
            for (auto& m : S::monitors()) settings().setStr(wallpaperKey(m.connector), "");
        }
        saveSettings();
    }
    redraw();
}

void SystemSettings::drag(float x, float y) {
    if (drag_.empty()) return;
    if (drag_ == "arr") {   // a screen in Displays' arrangement
        arrX_ = (x - arrOX_) / arrK_ - arrGrabX_;
        arrY_ = (y - arrOY_) / arrK_ - arrGrabY_;
        arrMoved_ |= std::hypot(arrX_ - arrDownX_, arrY_ - arrDownY_) * arrK_ > 3;
        redraw();
        return;
    }
    auto it = sliderRects_.find(drag_);
    if (it == sliderRects_.end() || it->second.w <= 0) return;
    float v = std::clamp((x - it->second.x - 11) / std::max(1.f, it->second.w - 22), 0.f, 1.f);
    if (Row* r = findRow(drag_); r && r->slide) r->slide(v);
    if (panes()[pane_].key == std::string("sound")) S::refreshAudio();
    redraw();
}

bool SystemSettings::key(const platform::InputEvent& e) {
    if (sheet_.open) {
        if (e.keysym == XKB_KEY_Escape) sheet_.open = false;
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) click(sheet_.risky ? "sheet:cancel" : "sheet:ok", false);
        redraw();
        return true;
    }
    if (popup_.open && e.keysym == XKB_KEY_Escape) { popup_.open = false; redraw(); return true; }
    bool cmd = e.ctrl || e.super;
    if (cmd && (e.keysym == XKB_KEY_f || e.keysym == XKB_KEY_F)) {   // ⌘F: to the Search field
        searching_ = true;
        query_.set(query_.text, 0, query_.text.size());
        caretT0_ = now();
        redraw();
        return true;
    }
    if (searching_) {
        if (e.keysym == XKB_KEY_Escape) {   // gone: all the panes again
            query_ = {};
            search();
            searching_ = false;
            redraw();
            return true;
        }
        if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {   // the first result
            if (!found_.empty()) openTopic(found_[0]);
            searching_ = false;
            redraw();
            return true;
        }
        if (textKey(query_, e, [this] { search(); redraw(); })) {
            search();
            sideScroll_ = 0;
            caretT0_ = now();
            redraw();
            return true;
        }
    }
    if ((cmd && e.keysym == XKB_KEY_bracketleft) || (e.alt && e.keysym == XKB_KEY_Left)) { back(); return true; }
    if ((cmd && e.keysym == XKB_KEY_bracketright) || (e.alt && e.keysym == XKB_KEY_Right)) { fwd(); return true; }
    if (!cmd && (e.keysym == XKB_KEY_Up || e.keysym == XKB_KEY_Down)) {
        int n = (int)panes().size();
        openPane((pane_ + (e.keysym == XKB_KEY_Down ? 1 : n - 1)) % n);
        return true;
    }
    return false;
}

void SystemSettings::tick() {
    S::pump();
    if (r().takeDecoded()) redraw();   // wallpaper thumbnails
    if (upd::poll()) redraw();
    if (sysimage::poll()) redraw();
    if (installWhenListed_ && upd::status().state == upd::State::Ready) {
        installWhenListed_ = false;
        upd::install();
    }
    if (mir::poll()) redraw();
    if (mirApplying_ && !mir::busy()) {   // Apply finished: its outcome shows on the page
        mirApplying_ = false;
        closeProgress();
    }
    if (upd::busy() || mir::busy()) animate();        // the spinner
    if (!pickResult_.empty() && access(pickResult_.c_str(), F_OK) == 0) {
        std::ifstream f(pickResult_);
        std::string line;
        std::getline(f, line);
        unlink(pickResult_.c_str());
        pickResult_.clear();
        auto take = std::move(pickTake_);
        if (take) take(line.empty() ? std::vector<std::string>{} : std::vector<std::string>{line});
    }
    float t = now();
    if (searching_) {   // caret blink
        bool phase = std::fmod(t - caretT0_, 1.f) < 0.55f;
        if (phase != caretPhase_) { caretPhase_ = phase; redraw(); }
    }
    if (graphicsAt_ > 0 && t >= graphicsAt_) {
        graphicsAt_ = -1;
        redraw();
    }
    if (graphicsAt_ > 0) animate();
    std::string k = panes()[pane_].key;
    // (while Wi-Fi looks for networks: often, so the list fills and the spinner stops when it is done)
    float every = k == "sound" ? 1.f : k == "wifi" && S::wifiScanning() ? 0.7f : k == "wifi" || k == "bluetooth" ? 2.5f : 5.f;
    if (drag_.empty() && !popup_.open && t - lastRefresh_ > every) {
        refreshArea();
        redraw();
    }
    if (k == "wifi" && t - lastScan_ > 20) {
        S::wifiScan();
        lastScan_ = t;
    }
    // a VPN that was asked to connect: NetworkManager answers at once, and gives up later (a wrong password,
    // no answer from the server): then say so
    if (!vpnWatch_.empty() && k == "network") {
        const S::Vpn* v = nullptr;
        for (auto& x : S::vpns())
            if (x.path == vpnWatch_) v = &x;
        if (!v || v->active) vpnWatch_.clear();
        else if (v->connecting) vpnWatchSeen_ = true;
        else if (vpnWatchSeen_ || t - vpnWatchT_ > 20) {
            std::string name = v->name;
            vpnWatch_.clear();
            alert(trf("Couldn't connect to “%1”", name),
                  tr("The VPN server didn't accept the connection. Check the server address, your user name and password, "
                     "and that the network allows VPNs."));
        }
    }
}

// ============================================================== drawing
void SystemSettings::tile(const Rect& f, float rad, Color c, const std::string& sym, float margin) {
    auto& R = r();
    R.rectGradient(f, rad, lighter(c), c);
    R.rectBorder(f, rad, Color::black(0), 0.5f, fg(0.12f));
    symbol(f.inset(f.w * margin), sym, Color::white(), 0);
}

void SystemSettings::smallSwitch(const Rect& f, bool on, bool enabled) {
    // small switch: 36 x 16 track, 20 x 12 white pill knob
    auto& R = r();
    const float TW = 36, TH = 16;
    Rect t{f.right() - TW, f.cy() - TH / 2, TW, TH};
    Color c = on ? kAccent : fg(0.18f);
    if (!enabled) c.a *= 0.5f;
    R.rect(t, TH / 2, c);
    float kw = 20, kx = t.x + 2 + (on ? TW - 4 - kw : 0);
    Rect k{kx, t.y + 2, kw, TH - 4};
    R.rect(k.offset(0, 0.6f), k.h / 2, Color::black(0.16f));
    R.rect(k, k.h / 2, Color::white(enabled ? 1 : 0.7f));
}

void SystemSettings::drawRow(ui::Node& box, const Row& rw, const std::string& id, bool last, float width) {
    auto& L = layout();
    auto& R = r();
    bool hasIcon = !rw.icon.empty() || !rw.image.empty();
    float h = rw.kind == Kind::Custom ? rw.height : hasIcon ? 44 : 40;
    if (!rw.detail.empty()) h = std::max(h, 50.f);
    ui::Node& row = L.box().row().h(h).align(YGAlignCenter).pad(12, 0).gap(10).shrink(0);
    std::string hid = (rw.kind == Kind::Link || rw.kind == Kind::Check) && rw.enabled ? "act:" + id : "";
    bool hot = !hid.empty() && hover() == hid;
    float sepX = hasIcon ? 12 + 26 + 10 : 12;
    row.onPaint([&R, last, hot, sepX](const Rect& f) {
        if (hot) R.rect(f.inset(5, 3), 7, kHover);
        if (!last) R.rect({f.x + sepX, f.bottom() - 0.5f, f.w - sepX - 12, 0.5f}, 0, fg(0.08f));
    });
    if (!hid.empty()) row.hit(hid);
    if (rw.kind == Kind::Custom) {
        row.pad(0, 0);
        if (rw.custom) rw.custom(row);
        box.add(row);
        return;
    }
    float alpha = rw.enabled ? 1 : 0.4f;
    if (hasIcon) {
        ui::Node& ic = L.box().size(26, 26);
        std::string sym = rw.icon, img = rw.image;
        Color c = rw.tile;
        ic.onPaint([this, &R, sym, img, c](const Rect& f) {
            if (sym == "@app") {   // an app's own icon, as it is ("app" in a tile if it has none)
                gfx::Texture t = img.empty() ? gfx::Texture{} : R.loadImage(img, 52, 52);
                if (t.id) R.image(f, t.id, 0);
                else tile(f, 6.5f, c, "app", 0.19f);
                return;
            }
            if (img.empty()) { tile(f, 6.5f, c, sym, 0.19f); return; }
            gfx::Texture t = img == "@person" ? gfx::Texture{} : R.loadImage(img, 52, 52);
            if (t.id) { R.image(f, t.id, f.w / 2); return; }
            R.rectGradient(f, f.w / 2, Color::rgb(160, 160, 168), Color::rgb(98, 98, 106));
            symbol(f.inset(6), "person.fill", Color::white(0.92f), 132);
        });
        row.add(ic);
    }
    ui::Node& col = L.box().column().grow().shrink(1).gap(2);
    Color ink = kInk.alpha(alpha), ink2 = fg(0.5f * alpha);
    col.add(L.label(rw.label, Regular, 13, ink));
    if (!rw.detail.empty()) col.add(L.label(rw.detail, Regular, 11, ink2));
    if (rw.kind == Kind::Slider) col.w(150).grow(0);
    row.add(col);

    if (rw.busy) {
        ui::Node& sp = L.box().size(16, 16).shrink(0);
        sp.onPaint([this](const Rect& f) { spinner(f, fg(0.6f)); });
        row.add(sp);
    }
    for (auto& t : rw.trail) {
        ui::Node& s = L.box().size(15, 13);
        s.onPaint([this, t](const Rect& f) { symbol(f, t, fg(0.6f), 0); });
        row.add(s);
    }
    switch (rw.kind) {
    case Kind::Value:
        if (!rw.value.empty()) row.add(L.label(rw.value, Regular, 13, ink2, 2).shrink(1).maxW(width * 0.62f));
        break;
    case Kind::Toggle: {
        if (rw.act) {   // ⓘ: the row's details
            ui::Node& ib = L.box().size(18, 18).hit("act:" + id).margin(YGEdgeRight, 10);
            bool hoti = hover() == "act:" + id;
            ib.onPaint([this, hoti](const Rect& f) { symbol(f, "info.circle", fg(hoti ? 0.8f : 0.5f), 0); });
            row.add(ib);
        }
        ui::Node& sw = L.box().size(40, 22).hit("tog:" + id);
        bool on = rw.on, en = rw.enabled;
        sw.onPaint([this, on, en](const Rect& f) { smallSwitch(f, on, en); });
        row.add(sw);
        break;
    }
    case Kind::Popup: {
        std::string cur = rw.sel >= 0 && rw.sel < (int)rw.options.size() ? rw.options[rw.sel] : "—";
        float tw = ts().measure(Regular, 13, cur);
        ui::Node& b = L.box().row().h(24).w(tw + 36).align(YGAlignCenter).padEdge(YGEdgeLeft, 10).hit("pop:" + id);
        bool hotb = hover() == "pop:" + id;
        float a = alpha;
        b.onPaint([this, &R, id, hotb, a](const Rect& f) {
            controlRects_[id] = f;
            R.rect(f, 6, fg(hotb ? 0.16f : 0.10f));
            symbol({f.right() - 17, f.cy() - 6, 8, 12}, "chevron.up.chevron.down", fg(0.75f * a), 0);
        });
        b.add(L.label(cur, Regular, 13, ink));
        row.add(b);
        break;
    }
    case Kind::Slider: {
        if (!rw.symL.empty()) {
            ui::Node& il = L.box().size(14, 14);
            std::string s = rw.symL;
            il.onPaint([this, s, alpha](const Rect& f) { symbol(f.inset(1), s, fg(0.55f * alpha), 0); });
            row.add(il);
        }
        ui::Node& track = L.box().h(22).grow().hit(rw.enabled ? "sld:" + id : "");
        float v = rw.f, limit = rw.limit;
        track.onPaint([this, &R, id, v, limit, alpha](const Rect& f) {
            sliderRects_[id] = f;
            Rect t{f.x, f.cy() - 2.5f, f.w, 5};
            R.rect(t, 2.5f, fg(0.15f));
            Rect knob{f.x + (f.w - 22) * v, f.cy() - 8, 22, 16};
            Rect fill{t.x, t.y, knob.cx() - t.x, t.h};
            if (limit < 0) {
                R.rect(fill, 2.5f, kAccent.alpha(alpha));
            } else {
                // up to the limit as usual; past it red, and the limit marked in red across the track
                const Color red = Color::rgb(255, 69, 58);
                float lx = f.x + 11 + (f.w - 22) * limit;
                R.pushClip({t.x, t.y - 1, lx - t.x, t.h + 2});
                R.rect(fill, 2.5f, kAccent.alpha(alpha));
                R.popClip();
                R.pushClip({lx, t.y - 1, t.right() - lx, t.h + 2});
                R.rect({t.x, t.y, t.w, t.h}, 2.5f, red.alpha(0.22f * alpha));   // the range above 100%
                R.rect(fill, 2.5f, red.alpha(alpha));
                R.popClip();
                R.rect({lx - 1, f.cy() - 7, 2, 14}, 1, red.alpha(alpha));
            }
            R.shadow(knob.offset(0, 1), 8, 4, Color::black(0.35f));
            R.rect(knob, 8, Color::white(alpha));
        });
        row.add(track);
        if (!rw.symR.empty()) {
            ui::Node& ir = L.box().size(16, 16);
            std::string s = rw.symR;
            ir.onPaint([this, s, alpha](const Rect& f) { symbol(f, s, fg(0.55f * alpha), 0); });
            row.add(ir);
        }
        break;
    }
    case Kind::Link: {
        if (!rw.value.empty()) row.add(L.label(rw.value, Regular, 13, ink2, 2).shrink(1).maxW(width * 0.5f));
        ui::Node& ch = L.box().size(7, 12);
        ch.onPaint([this](const Rect& f) { symbol(f, "chevron.right", fg(0.35f), 0); });
        row.add(ch);
        break;
    }
    case Kind::Button: {
        float tw = ts().measure(Regular, 13, rw.button);
        ui::Node& b = L.box().h(24).w(tw + 24).center().shrink(0);
        if (rw.enabled) b.hit("act:" + id);
        bool hotb = hover() == "act:" + id;
        bool prim = rw.primary && rw.enabled;
        b.onPaint([&R, hotb, prim](const Rect& f) {
            if (prim) {
                R.rect(f, 6, hotb ? lighter(kAccent) : kAccent);
                return;
            }
            R.rect(f, 6, fg(hotb ? 0.18f : 0.11f));
            R.rectBorder(f, 6, Color::black(0), 0.5f, fg(0.08f));
        });
        b.add(L.label(rw.button, prim ? Medium : Regular, 13, prim ? Color::white() : rw.danger ? cRed : ink));
        row.add(b);
        break;
    }
    case Kind::Check:
        if (rw.on) {
            ui::Node& c = L.box().size(14, 12);
            c.onPaint([this](const Rect& f) { symbol(f, "checkmark", kAccent, 0); });
            row.add(c);
        }
        break;
    default:
        break;
    }
    box.add(row);
}

void SystemSettings::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const float toolbarH = 52, sideW = 239;
    root.row().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kGrouped); });
    root.add(L.box().absolute(0, 0).size(W.w, toolbarH).hit("title"));
    const auto& P = panes();

    // ---------------------------------------------------------- sidebar
    ui::Node& sideOuter = L.box().w(sideW).pad(kSideInset);
    ui::Node& side = L.box().column().grow().shrink(1).padEdge(YGEdgeTop, toolbarH - kSideInset).hit("side");
    bool see = seeThrough();
    side.onPaint([&R, focused, see](const Rect& f) { sidebarPanel(R, f, focused, see); });
    // the list scrolls below the traffic lights, clipped to the panel's lower corners
    ui::Node& area = L.box().column().grow().shrink(1).clip();
    ui::Node& list = L.box().column().shrink(0).margin(YGEdgeTop, -sideScroll_).padEdge(YGEdgeLeft, 9).padEdge(YGEdgeRight, 9);
    ui::Node& search = L.box().row().h(28).pad(9, 0).gap(6).align(YGAlignCenter).margin(YGEdgeBottom, 10).shrink(0).hit("side:search");
    bool active = searching_ && focused;
    search.onPaint([&R, active](const Rect& f) {
        R.rect(f, f.h / 2, fg(0.08f));
        R.rectBorder(f, f.h / 2, Color::black(0), 0.5f, fg(0.08f));
        if (active) R.rectBorder(f.inset(-2), f.h / 2 + 2, Color::black(0), 2.5f, Color{kAccent.r, kAccent.g, kAccent.b, 0.6f});
    });
    ui::Node& mag = L.box().size(12, 12);
    mag.onPaint([this](const Rect& f) { symbol(f, "magnifyingglass", fg(0.45f), 103); });
    search.add(mag);
    if (query_.text.empty() && !active) {
        search.add(L.label(tr("Search"), Regular, 13, fg(0.35f)));
    } else {
        ui::Node& q = L.box().h(20).grow().shrink(1);
        float t0 = caretT0_;
        q.onPaint([this, t0, active](const Rect& f) {
            if (query_.text.empty()) ts().drawIn(r(), Regular, 13, f, tr("Search"), fg(0.35f), 0);
            // the field's text, selection and caret (no box of its own: the capsule is the box)
            float xa = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.a()));
            float xb = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.b()));
            if (active && xb > xa) r().rect({xa, f.y + 2, xb - xa, f.h - 4}, 2, Color{kAccent.r, kAccent.g, kAccent.b, 0.4f});
            ts().drawIn(r(), Regular, 13, f, query_.text, kInk, 0);
            float xc = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.caret));
            if (active && xb <= xa && std::fmod(now() - t0, 1.f) < 0.55f) r().rect({xc, f.y + 2, 1.5f, f.h - 4}, 0, kInk);
        });
        search.add(q);
        if (!query_.text.empty()) {   // ⓧ: clears it
            bool hot = hover() == "side:clear";
            ui::Node& x = L.box().size(16, 16).hit("side:clear");
            x.onPaint([this, &R, hot](const Rect& f) {
                R.rect(f, f.w / 2, fg(hot ? 0.45f : 0.3f));
                symbol(f.inset(4.5f), "xmark", kGrouped, 0);
            });
            search.add(x);
        }
    }
    list.add(search);

    const S::User* me = nullptr;
    for (auto& u : S::users())
        if (u.current) me = &u;
    std::string fullName = me && !me->name.empty() ? me->name : sysinfo::username();
    std::string avatar = me ? me->icon : "";
    std::string acctHit = "set:" + std::to_string(paneIndex("users"));
    bool filtering = !query_.text.empty();
    ui::Node& acct = L.box().row().h(50).pad(6, 0).gap(10).align(YGAlignCenter).margin(YGEdgeBottom, 8).hit(acctHit).shrink(0);
    bool acctHot = hover() == acctHit;
    acct.onPaint([&R, acctHot](const Rect& f) { if (acctHot) R.rect(f, 8, kHover); });
    ui::Node& av = L.box().size(38, 38);
    av.onPaint([this, &R, avatar](const Rect& f) {
        gfx::Texture t = avatar.empty() ? gfx::Texture{} : R.loadImage(avatar, 76, 76);
        if (t.id) { R.image(f, t.id, f.w / 2); return; }
        R.rectGradient(f, f.w / 2, Color::rgb(160, 160, 168), Color::rgb(98, 98, 106));
        symbol(f.inset(9), "person.fill", Color::white(0.92f), 132);
    });
    acct.add(av);
    ui::Node& who = L.box().column().shrink(1);
    who.add(L.label(fullName, Semibold, 13, kInk));
    who.add(L.label(tr("Velocity Account"), Regular, 11, kInk2));
    acct.add(who);
    if (!filtering) list.add(acct);

    // searching: the panes found, each with the pages in it that were found
    std::vector<bool> paneFound(P.size(), false);
    std::map<int, std::vector<int>> subsFound;
    for (int t : found_) {
        int pi = paneIndex(topics()[t].pane);
        paneFound[pi] = true;
        if (*topics()[t].sub) subsFound[pi].push_back(t);
    }
    if (filtering && found_.empty()) list.add(L.label(tr("No Results"), Medium, 13, fg(0.4f), 1).h(40).shrink(0));
    int lastGroup = -1;
    for (size_t i = 0; i < P.size(); i++) {
        const Pane& p = P[i];
        if (filtering && !paneFound[i]) continue;
        if (lastGroup >= 0 && p.group != lastGroup) list.add(L.box().h(10).shrink(0));
        lastGroup = p.group;
        std::string hid = "set:" + std::to_string(i);
        bool sel = pane_ == (int)i, hot = hover() == hid;
        ui::Node& row = L.box().row().h(28).pad(6, 0).gap(9).align(YGAlignCenter).hit(hid).shrink(0);
        row.onPaint([&R, sel, hot](const Rect& f) {
            Rect r = f.inset(0, 1);
            if (sel) R.rect(r, 9, kAccent);
            else if (hot) R.rect(r, 9, kHover);
        });
        ui::Node& ic = L.box().size(20, 20);
        Pane pp = p;
        ic.onPaint([this, pp](const Rect& f) { tile(f, 5, pp.tile, pp.sym, 0.19f); });   // 19 % margin
        row.add(ic);
        row.add(L.label(ts().ellipsize(Regular, 13, tr(p.name), sideW - 2 * kSideInset - 18 - 12 - 22 - 9), Regular, 13, sel ? Color::white() : kInk).shrink(1));
        list.add(row);
        for (int t : subsFound[(int)i]) {   // a page in it, indented under it
            std::string th = "topic:" + std::to_string(t);
            bool shot = hover() == th;
            ui::Node& sr = L.box().row().h(26).padEdge(YGEdgeLeft, 37).padEdge(YGEdgeRight, 6).align(YGAlignCenter).hit(th).shrink(0);
            sr.onPaint([&R, shot](const Rect& f) { if (shot) R.rect(f.inset(0, 1), 7, kHover); });
            sr.add(L.label(tr(topics()[t].title), Regular, 12.5f, kInk2).shrink(1));
            list.add(sr);
        }
    }
    list.add(L.box().h(12).shrink(0));
    area.add(list);
    area.onPaintAfter([this, &list](const Rect& f) {
        sideMax_ = std::max(0.f, list.frame.h - f.h);
        sideScroll_ = std::min(sideScroll_, sideMax_);
    });
    side.add(area);
    sideOuter.add(side);
    root.add(sideOuter);

    // ---------------------------------------------------------- content
    Page page = current();
    float contentW = W.w - sideW;
    // the page fills the pane to the top and scrolls under a floating
    // glass toolbar
    ui::Node& content = L.box().grow().shrink(1);
    ui::Node& tb = L.box().absolute(0, 0).wPct(100).row().h(toolbarH).padEdge(YGEdgeLeft, 6).gap(10).align(YGAlignCenter).hit("title");
    tb.onPaint([&R](const Rect& f) {
        scrollEdge(R, {f.x, f.y, f.w, f.h + 8}, kGrouped);
        R.captureBackdrop();   // the capsule refracts the page under it
    });
    ui::Node& nav = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
    nav.onPaint([&R](const Rect& f) { capsule(R, f); });
    bool canBack = stack_.size() > 1, canFwd = !forward_.empty();
    for (int k = 0; k < 2; k++) {
        bool en = k == 0 ? canBack : canFwd;
        std::string hid = en ? (k == 0 ? "nav:back" : "nav:fwd") : "";
        bool hot = en && hover() == hid;
        ui::Node& b = L.box().size(38, 30).hit(hid);
        b.onPaint([this, &R, k, en, hot](const Rect& f) {
            if (hot) R.rect(f, 15, fg(0.09f));
            symbol(f.inset(11, 8), k == 0 ? "chevron.left" : "chevron.right", fg(en ? 0.92f : 0.30f), 107 + k);
        });
        nav.add(b);
    }
    tb.add(nav);
    tb.add(L.label(stack_.empty() ? "" : shown(stack_.back()), kTitleFont, 15, kInk).shrink(1));

    ui::Node& view = L.box().absolute(0, 0).wPct(100).hPct(100).column().clip().hit("content");
    ui::Node& col = L.box().column().shrink(0).pad(20, 0).padEdge(YGEdgeTop, toolbarH).padEdge(YGEdgeBottom, 24).gap(18).margin(YGEdgeTop, -scroll_);
    float groupW = contentW - 40;

    if (!page.heroTitle.empty() || !page.heroIcon.empty()) {
        ui::Node& hero = L.box().column().align(YGAlignCenter).gap(5).pad(30, 4).shrink(0);
        bool velocity = page.heroIcon == "velocity", osLogo = page.heroIcon.rfind("logo.", 0) == 0;
        float ls = velocity || osLogo ? 88.f : 60.f;
        ui::Node& logo = L.box().size(ls, ls).margin(YGEdgeBottom, 6);
        std::string hs = page.heroIcon;
        Color ht = page.heroTile;
        logo.onPaint([this, &R, hs, ht, velocity, osLogo](const Rect& f) {
            if (osLogo) {   // a round badge in the distribution's colour, its logo in white
                bool arch = hs == "logo.arch";
                Color top = arch ? Color::rgb(64, 178, 234) : Color::rgb(244, 112, 62);
                Color bottom = arch ? Color::rgb(16, 124, 182) : Color::rgb(206, 64, 18);
                R.shadow(f.offset(0, 6), f.w / 2, 18, arch ? Color::rgb(16, 110, 170, 0.45f) : Color::rgb(200, 70, 20, 0.45f));
                R.rectGradient(f, f.w / 2, top, bottom);
                R.rectBorder(f, f.w / 2, Color::black(0), 1, Color::white(0.25f));
                symbol(f.inset(f.w * (arch ? 0.2f : 0.19f)), hs, Color::white(0.96f), -1);
                return;
            }
            if (velocity) {   // the app tile (art/brand/velocity-os): one colour, the appearance's ink
                bool dk = isDark();
                float rr = f.w * 0.225f;
                R.shadow(f.offset(0, 6), rr, 18, Color::black(dk ? 0.5f : 0.28f));
                R.rect(f, rr, dk ? Color::white(0.96f) : Color::rgb(12, 12, 14));
                symbol(f.inset(f.w * 0.2f), "logo.velocity", dk ? Color::rgb(12, 12, 14) : Color::white(), 0);
                return;
            }
            R.shadow(f.offset(0, 3), 14, 10, Color::black(0.3f));
            tile(f, 14, ht, hs, 0.2f);
        });
        hero.add(logo);
        if (!page.heroTitle.empty()) hero.add(L.label(page.heroTitle, Bold, 17, kInk));
        if (!page.heroText.empty()) {   // at most two lines, split near the middle
            std::string t = page.heroText;
            if (ts().measure(Regular, 12, t) > groupW - 60) {
                size_t mid = t.size() / 2, a = t.rfind(' ', mid), b = t.find(' ', mid);
                size_t sp = a == std::string::npos ? b : b == std::string::npos ? a : (mid - a < b - mid ? a : b);
                hero.add(L.label(t.substr(0, sp), Regular, 12, kInk2));
                if (sp != std::string::npos) hero.add(L.label(t.substr(sp + 1), Regular, 12, kInk2));
            } else {
                hero.add(L.label(t, Regular, 12, kInk2));
            }
        }
        col.add(hero);
    }

    for (size_t g = 0; g < page.groups.size(); g++) {
        const Group& grp = page.groups[g];
        ui::Node& gn = L.box().column().gap(7).shrink(0);
        if (!grp.title.empty() || !grp.subtitle.empty()) {
            ui::Node& hd = L.box().column().pad(4, 0).gap(2);
            if (!grp.title.empty() && grp.busy) {   // the title, and a spinner after it
                ui::Node& tl = L.box().row().align(YGAlignCenter).gap(7);
                tl.add(L.label(grp.title, Semibold, 13, kInk));
                ui::Node& sp = L.box().size(14, 14).shrink(0);
                sp.onPaint([this](const Rect& f) { spinner(f, fg(0.55f)); });
                tl.add(sp);
                hd.add(tl);
            } else if (!grp.title.empty()) hd.add(L.label(grp.title, Semibold, 13, kInk));
            if (!grp.subtitle.empty()) hd.add(L.label(grp.subtitle, Regular, 11, kInk2));
            gn.add(hd);
        }
        ui::Node& boxn = L.box().column().shrink(0);
        boxn.onPaint([&R](const Rect& f) {
            R.rect(f, 11, kCard);
            R.rectBorder(f, 11, Color::black(0), 0.5f, fg(0.07f));
        });
        for (size_t i = 0; i < grp.rows.size(); i++)
            drawRow(boxn, grp.rows[i], std::to_string(g) + ":" + std::to_string(i), i + 1 == grp.rows.size(), groupW);
        gn.add(boxn);
        col.add(gn);
    }
    view.add(col);
    view.onPaintAfter([this, &col, &R](const Rect& f) {
        float mx = std::max(0.f, col.frame.h - f.h);
        if (mx != contentMax_) contentMax_ = mx;
        if (scroll_ > contentMax_) { scroll_ = contentMax_; redraw(); }
        if (contentMax_ > 0) {   // thin overlay scroll indicator
            float top = 52, track = f.h - top;   // below the toolbar
            float h = std::max(30.f, track * f.h / col.frame.h);
            float y = f.y + top + (track - h) * (scroll_ / contentMax_);
            R.rect({f.right() - 7, y + 2, 4, h - 4}, 2, fg(0.22f));
        }
    });
    content.add(view);
    content.add(tb);
    root.add(content);

    if (popup_.open) buildPopup(root);   // menus: no animation
    sheetShown_ = presence("sheet", sheet_.open);
    if (sheetShown_.visible) buildSheet(root);
}

void SystemSettings::buildPopup(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.add(L.box().absolute(0, 0).size(W.w, W.h).hit("dismiss"));
    const float itemH = 24;
    float w = 0;
    for (auto& o : popup_.options) w = std::max(w, ts().measure(Regular, 13, o));
    w = std::max(w + 48, popup_.anchor.w + 14);
    float full = popup_.options.size() * itemH + 12;
    float h = std::min(full, W.h - 16);
    popupMax_ = full - h;
    // the menu opens with the chosen item over the button
    float want = popup_.anchor.y - 6 - std::max(0, popup_.sel) * itemH;
    float y = std::clamp(want, W.y + 8, W.bottom() - h - 8);
    if (popupScroll_ < 0) popupScroll_ = std::clamp(y - want, 0.f, popupMax_);   // keep the chosen item over the button
    float x = std::clamp(popup_.anchor.x - 24, W.x + 8, W.right() - w - 8);
    ui::Node& menu = L.box().absolute(x - W.x, y - W.y).size(w, h).column().pad(6).clip();
    ui::Node& items = L.box().column().shrink(0).margin(YGEdgeTop, -popupScroll_);
    menu.onPaint([&R](const Rect& f) {
        popoverGlass(R, f, kMenuR);
    });
    for (size_t i = 0; i < popup_.options.size(); i++) {
        std::string hid = "opt:" + std::to_string(i);
        bool hot = hover() == hid, sel = (int)i == popup_.sel;
        ui::Node& it = L.box().row().h(itemH).align(YGAlignCenter).hit(hid);
        it.onPaint([this, &R, hot, sel](const Rect& f) {
            if (hot) R.rect(f, kMenuHiR, kMenuAccent);
            if (sel) symbol({f.x + 7, f.cy() - 5.5f, 12, 11}, "checkmark", hot ? Color::white() : kInk, 0);
        });
        it.add(L.box().w(24));
        it.add(L.label(popup_.options[i], Regular, 13, hot ? Color::white() : kInk));
        items.add(it);
    }
    menu.add(items);
    root.add(menu);
}

void SystemSettings::buildSheet(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).hit("modal").fade(sheetShown_.alpha).inert(!sheetShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.35f)); });
    root.add(dim);
    const float sw = 400;
    ui::Node& sh = L.box().absolute((W.w - sw) / 2, 64).w(sw).column().pad(20).gap(8);
    pop(sh, sheetShown_);
    sh.onPaint([&R](const Rect& f) {
        popoverGlass(R, f, 22);
    });
    // long titles and messages: wrapped at spaces (Thai: between phrases), a word too long between letters
    auto lines = [&](const std::string& s, Font f, float size, Color c) {
        const float maxW = sw - 40;
        auto fits = [&](const std::string& t) { return ts().measure(f, size, t) <= maxW; };
        std::string line;
        auto flush = [&] {
            if (!line.empty()) sh.add(L.label(line, f, size, c));
            line.clear();
        };
        size_t i = 0;
        while (i <= s.size()) {
            size_t sp = s.find(' ', i);
            if (sp == std::string::npos) sp = s.size();
            std::string word = s.substr(i, sp - i);
            std::string tryLine = line.empty() ? word : line + " " + word;
            if (fits(tryLine)) line = tryLine;
            else {
                flush();
                while (!fits(word)) {   // break inside the word, never before a combining mark
                    size_t k = word.size();
                    do {
                        do k--; while (k > 0 && ((unsigned char)word[k] & 0xC0) == 0x80);
                    } while (k > 0 && (!fits(word.substr(0, k)) ||
                                       (k + 2 < word.size() && (unsigned char)word[k] == 0xE0 && (unsigned char)word[k + 1] == 0xB8 &&
                                        ((unsigned char)word[k + 2] == 0xB1 || ((unsigned char)word[k + 2] >= 0xB4 && (unsigned char)word[k + 2] <= 0xBA))) ||
                                       (k + 2 < word.size() && (unsigned char)word[k] == 0xE0 && (unsigned char)word[k + 1] == 0xB9 &&
                                        (unsigned char)word[k + 2] >= 0x87 && (unsigned char)word[k + 2] <= 0x8E)));
                    if (k == 0) break;
                    sh.add(L.label(word.substr(0, k), f, size, c));
                    word = word.substr(k);
                }
                line = word;
            }
            i = sp + 1;
        }
        flush();
    };
    lines(sheet_.title, Bold, 13, kInk);
    if (!sheet_.message.empty()) lines(sheet_.message, Regular, 11.5f, kInk2);
    ui::Node& btns = L.box().row().justify(YGJustifyFlexEnd).gap(10).margin(YGEdgeTop, 10);
    auto btn = [&](const std::string& label, const std::string& hid, bool primary) {
        float tw = ts().measure(Regular, 13, label);
        ui::Node& b = L.box().h(26).w(std::max(76.f, tw + 28)).center().hit(hid);
        bool hot = hover() == hid;
        b.onPaint([&R, primary, hot](const Rect& f) {
            if (primary) R.rect(f, f.h / 2, kAccent.alpha(hot ? 0.85f : 1));
            else R.rect(f, f.h / 2, fg(hot ? 0.2f : 0.13f));
        });
        b.add(L.label(label, primary ? Semibold : Regular, 13, primary ? Color::white() : kInk));
        btns.add(b);
    };
    if (sheet_.risky) {   // Cancel is the safe default
        btn(sheet_.ok, "sheet:ok", false);
        btn(tr("Cancel"), "sheet:cancel", true);
    } else {
        btn(sheet_.ok, "sheet:ok", true);
    }
    sh.add(btns);
    root.add(sh);
}

} // namespace

// One Settings window: a launch while one is open hands it the page (and the activation token, so it
// comes to the front) through this socket and ends; the first one listens on it.
static std::string linksPath() {
    const char* rt = getenv("XDG_RUNTIME_DIR");
    const char* wd = getenv("WAYLAND_DISPLAY");
    return std::string(rt ? rt : "/tmp") + "/velocity-settings-" + (wd ? wd : "wayland-0") + ".sock";
}

static bool linksAddr(sockaddr_un& a) {
    std::string p = linksPath();
    if (p.size() >= sizeof a.sun_path) return false;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    memcpy(a.sun_path, p.c_str(), p.size() + 1);
    return true;
}

// true: the Settings already open took it (it said "ok")
static bool handToOpen(const std::vector<std::string>& words) {
    sockaddr_un a;
    if (!linksAddr(a)) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    bool ok = false;
    if (connect(fd, (sockaddr*)&a, sizeof a) == 0) {
        const char* tok = getenv("XDG_ACTIVATION_TOKEN");
        Msg m{"open", tok ? tok : ""};
        m.insert(m.end(), words.begin(), words.end());
        std::string s = ipcEncode(m);
        if (send(fd, s.data(), s.size(), MSG_NOSIGNAL) == (ssize_t)s.size()) {
            pollfd pf{fd, POLLIN, 0};
            char buf[8] = {};
            ok = poll(&pf, 1, 2000) > 0 && recv(fd, buf, sizeof buf - 1, 0) > 0 && !strncmp(buf, "ok", 2);
        }
    }
    close(fd);
    return ok;
}

static int listenForLinks() {
    sockaddr_un a;
    if (!linksAddr(a)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    if (bind(fd, (sockaddr*)&a, sizeof a) != 0) {   // left by one that ended (or doesn't answer): ours now
        unlink(a.sun_path);
        if (bind(fd, (sockaddr*)&a, sizeof a) != 0) { close(fd); return -1; }
    }
    if (listen(fd, 8) != 0) { close(fd); return -1; }
    return fd;
}

int main(int argc, char** argv) {
    // the words (a page, a settings:// link) without the options App::run reads; scripted and
    // screenshot runs (tests) always get a window of their own
    std::vector<std::string> words;
    bool own = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--screenshot" || a == "--script") own = true;
        if (a == "--scale" || a == "--screenshot" || a == "--frames" || a == "--script" || a == "--icons" || a == "--blur") i++;
        else if (a.rfind("--", 0) != 0) words.push_back(a);
    }
    int links = -1;
    if (!own) {
        if (handToOpen(words)) return 0;
        links = listenForLinks();
    }
    SystemSettings app;
    app.takeLinks(links);
    int r = app.run(argc, argv);
    if (links >= 0) {   // closed: the next launch opens a window of its own
        sockaddr_un a;
        if (linksAddr(a)) unlink(a.sun_path);
        close(links);
    }
    return r;
}
