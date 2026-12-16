// velocity-settings' own header: the page model (rows, groups, pages), the panes, and the app
#pragma once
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

namespace settings {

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

inline Row value(std::string l, std::string v) { Row r; r.label = std::move(l); r.value = std::move(v); return r; }
inline Row toggle(std::string l, bool on, std::function<void(bool)> f, std::string detail = "") {
    Row r; r.kind = Kind::Toggle; r.label = std::move(l); r.on = on; r.toggle = std::move(f);
    r.detail = std::move(detail);
    return r;
}
inline Row popup(std::string l, std::vector<std::string> opts, int sel, std::function<void(int)> f) {
    Row r; r.kind = Kind::Popup; r.label = std::move(l); r.options = std::move(opts); r.sel = sel;
    r.choose = std::move(f);
    return r;
}
inline Row slider(std::string l, float v, std::function<void(float)> f, std::string symL = "", std::string symR = "") {
    Row r; r.kind = Kind::Slider; r.label = std::move(l); r.f = std::clamp(v, 0.f, 1.f); r.slide = std::move(f);
    r.symL = std::move(symL); r.symR = std::move(symR);
    return r;
}
inline Row link(std::string l, std::function<void()> f, std::string v = "") {
    Row r; r.kind = Kind::Link; r.label = std::move(l); r.act = std::move(f); r.value = std::move(v);
    return r;
}
inline Row button(std::string l, std::string caption, std::function<void()> f) {
    Row r; r.kind = Kind::Button; r.label = std::move(l); r.button = std::move(caption); r.act = std::move(f);
    return r;
}
inline Row check(std::string l, bool on, std::function<void()> f) {
    Row r; r.kind = Kind::Check; r.label = std::move(l); r.on = on; r.act = std::move(f);
    return r;
}
inline Row withIcon(Row r, std::string sym, Color c) { r.icon = std::move(sym); r.tile = c; return r; }
inline Row withDetail(Row r, std::string d) { r.detail = std::move(d); return r; }

const Color cBlue = Color::rgb(10, 122, 255), cGray = Color::rgb(142, 142, 147), cGreen = Color::rgb(52, 199, 89),
            cRed = Color::rgb(255, 59, 48), cPink = Color::rgb(255, 55, 95), cIndigo = Color::rgb(94, 92, 230),
            cTeal = Color::rgb(48, 176, 199), cOrange = Color::rgb(255, 149, 0), cPurple = Color::rgb(175, 82, 222),
            cBlack = Color::rgb(28, 28, 30);
// Privacy & Security ▸ Allowed Access: each kind's colour (as on the shell's "Allow … ?" dialog)
inline Color accessTint(const std::string& id) {
    if (id == "camera") return cGreen;
    if (id == "microphone") return cOrange;
    if (id == "screenshot") return cPurple;
    if (id == "background") return cIndigo;
    if (id == "speakers") return cPink;
    if (id == "notification") return cRed;
    return cBlue;
}

inline Color lighter(Color c) {
    return Color{std::min(1.f, c.r * 1.15f + 0.04f), std::min(1.f, c.g * 1.15f + 0.04f),
                 std::min(1.f, c.b * 1.15f + 0.04f), c.a};
}

// ---------------------------------------------------------- formatting
inline std::string bytes(uint64_t b) {
    char s[32];
    double g = b / 1e9;
    if (g >= 1000) snprintf(s, sizeof s, "%.2f TB", g / 1000);
    else if (g >= 10) snprintf(s, sizeof s, "%.0f GB", g);
    else snprintf(s, sizeof s, "%.1f GB", g);
    return s;
}
inline std::string duration(int64_t sec) {
    if (sec <= 0) return "";
    char s[32];
    snprintf(s, sizeof s, "%lld:%02lld", (long long)(sec / 3600), (long long)(sec % 3600 / 60));
    return s;
}
inline std::string pct(float v) { return std::to_string((int)std::lround(v)) + "%"; }
inline std::string cap(std::string s) {
    if (!s.empty()) s[0] = (char)toupper((unsigned char)s[0]);
    for (auto& c : s) if (c == '-' || c == '_') c = ' ';
    return s;
}
// durations in pop-up menus
inline std::string seconds(int n) { return trn("%1 second", "%1 seconds", n); }
inline std::string minutes(int n) { return trn("%1 minute", "%1 minutes", n); }
inline std::string hours(int n) { return trn("%1 hour", "%1 hours", n); }
inline std::string days(int n) { return trn("%1 day", "%1 days", n); }
// hostnamectl's chassis ("laptop") in words
inline std::string chassisName(const std::string& c) {
    static const std::map<std::string, const char*> names = {
        {"desktop", N_("Desktop Computer")}, {"laptop", N_("Laptop")}, {"convertible", N_("Convertible")},
        {"server", N_("Server")}, {"tablet", N_("Tablet")}, {"handset", N_("Handset")}, {"watch", N_("Watch")},
        {"embedded", N_("Embedded")}, {"vm", N_("Virtual Machine")}, {"container", N_("Container")}};
    auto it = names.find(c);
    return it != names.end() ? tr(it->second) : cap(c);
}
inline bool serviceActive(const char* unit) {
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
inline bool clock12() { return S::gsString(IFACE, "clock-format") == "12h"; }
inline std::string clockTime(const std::tm& t) { return i18n::strftime(clock12() ? "%-I:%M %p" : "%H:%M", t); }

// a GSettings switch row (dimmed when the key doesn't exist here)
inline Row gsToggle(const std::string& l, const char* schema, const char* key, bool invert = false,
                    std::string detail = "") {
    Row r = toggle(l, S::gsBool(schema, key) != invert, [schema, key, invert](bool v) {
        S::gsSetBool(schema, key, v != invert);
    },
                   std::move(detail));
    r.enabled = S::gsHas(schema, key);
    return r;
}
// pop-up over an enum/string key, with display names
inline Row gsEnum(const std::string& l, const char* schema, const char* key,
                  std::vector<std::pair<std::string, std::string>> vals) {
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
inline Row gsIntChoice(const std::string& l, const char* schema, const char* key,
                       std::vector<std::pair<int, std::string>> vals) {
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
inline const std::vector<Pane>& panes() {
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
inline const std::vector<Topic>& topics() {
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
        {"general", "boot", N_("Boot Manager"),
         N_("grub boot menu startup kernel parameters modules driver blacklist timeout default entry dual boot")},
        {"general", "zram", N_("Memory Compression"), N_("zram swap ram memory compressed swappiness zstd lz4")},
        {"general", "defaultapps", N_("Default Apps"),
         N_("default browser web email mail open with file types pictures music videos pdf text editor")},
        {"general", "language", N_("Language & Region"),
         N_("language thai english region format input sources keyboard layout")},
        {"general", "datetime", N_("Date & Time"), N_("clock time zone 24-hour date")},
        {"general", "sharing", N_("Sharing"),
         N_("file sharing remote login ssh screen sharing samba hostname nearby send files")},
        {"accessibility", "", nullptr, N_("reduce motion transparency zoom contrast larger text vision")},
        {"appearance", "", nullptr,
         N_("dark mode light mode accent color highlight theme glass transparency font fonts typeface")},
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

inline int paneIndex(const std::string& key) {
    for (size_t i = 0; i < panes().size(); i++)
        if (key == panes()[i].key) return (int)i;
    return -1;
}

// rescanned each time the Wallpaper pane opens, so pictures saved meanwhile show up
inline std::vector<std::string>& wallpapers() {
    static std::vector<std::string> w = S::wallpaperChoices();
    return w;
}
inline void rescanWallpapers() { wallpapers() = S::wallpaperChoices(); }

// settings://PANE[/SUB[/MORE]] (or settings:PANE/SUB): the words the app takes on its command line,
// e.g. settings://privacy/camera = privacy camera, settings://general/about = about
inline std::vector<std::string> linkWords(const std::vector<std::string>& args) {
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
        else if (p[i] == '%' && i + 2 < p.size() && isxdigit((unsigned char)p[i + 1]) &&
                 isxdigit((unsigned char)p[i + 2])) {
            w += (char)strtol(p.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else w += p[i];
    }
    flush();
    // general/about: About is one of General's pages
    if (out.size() > 1 && out[0] == "general") out.erase(out.begin());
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
        std::vector<MenuEntry> view = {{tr("Back"), "⌘[", 1, false, stack_.size() < 2},
                                       {tr("Forward"), "⌘]", 2, false, forward_.empty()},
                                       separator(), {tr("Search"), "⌘F", 3}, separator()};
        for (size_t i = 0; i < panes().size(); i++) {
            if (i && panes()[i].group != panes()[i - 1].group) view.push_back(separator());
            view.push_back({tr(panes()[i].name), "", 100 + (int)i});
        }
        return {{tr("Edit"), {{tr("Undo"), "⌘Z", 0, false, true}, {tr("Copy"), "⌘C", 0, false, true},
                              {tr("Paste"), "⌘V", 0, false, true}}},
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
        if (hit == "side" || hit.rfind("set:", 0) == 0)
            sideScroll_ = std::clamp(sideScroll_ + dy * 2.5f, 0.f, sideMax_);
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
        return again.size() < first.size() && first.compare(0, again.size(), again) == 0 ? " "
            : tr("The passwords don't match.");
    }
    // one line of text (the current value starts selected); check: why the answer won't do yet ("" = it will)
    void ask(std::string title, std::string msg, std::string ok, bool password,
             std::function<void(const std::string&)> done,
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
    Page memoryCompression();   // memory.cpp: ZRAM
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


} // namespace settings
