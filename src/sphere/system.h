#pragma once
// What System Settings and Control Center read and change on the real
// machine, through the standard Linux services:
//   Wi-Fi, network       NetworkManager (D-Bus)
//   Bluetooth            BlueZ (D-Bus)
//   Battery, power mode  UPower, power-profiles-daemon (D-Bus)
//   Brightness           sysfs backlight, written through logind SetBrightness
//   Displays             Mutter DisplayConfig (read), GNOME night light
//   Sound                PulseAudio protocol (PipeWire's pipewire-pulse); the outputs the hardware
//                        has come from ALSA (cards, PCMs, jacks, the monitor's name from its ELD)
//   Date & time, locale, hostname   systemd timedated / localed / hostnamed
//   Users                AccountsService
//   Appearance, keyboard, mouse, trackpad, lock screen, privacy...
//                        GSettings (org.gnome.desktop.*), the desktop-wide
//                        settings store every GNOME-compatible compositor reads
//   Login items          XDG autostart (~/.config/autostart)
//   Printers             CUPS (lpstat)
// Reads come from a cache filled by refresh() (the UI is redrawn every frame
// and must not hit D-Bus each time); changes are sent at once and refresh
// the cache. Slow operations (joining a network, pairing) are asynchronous:
// their callbacks run from pump(), which the app calls every tick.
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sphere::sys {

using Done = std::function<void(bool ok, const std::string& error)>;

void pump();                 // run pending async callbacks
void refresh();              // re-read everything into the cache
void refreshAudio();         // just the sound state (cheap, for sliders)
// one area each (refresh() = all of them)
void refreshNetwork();
void refreshBluetooth();
void refreshPower();
void refreshMachine();
// just what the menu bar and Control Center show (Wi-Fi on + SSID, Bluetooth
// on, volume): a handful of quick D-Bus reads, fine to call every few seconds
void refreshStatus();

// ---------------------------------------------------------------- Wi-Fi
struct WifiNet { std::string ssid; int strength = 0; bool secure = false, known = false, active = false; };
struct Wifi {
    bool present = false, enabled = false, connecting = false;
    std::string current, device;   // SSID, interface
    std::vector<WifiNet> nets;     // strongest first, one entry per SSID
};
const Wifi& wifi();
// the three-tier Wi-Fi symbol for a signal strength (0-100): wifi.1, wifi.2, wifi (full)
inline const char* wifiSymbol(int strength) { return strength >= 67 ? "wifi" : strength >= 34 ? "wifi.2" : "wifi.1"; }
void setWifiEnabled(bool on);
// asks NetworkManager to look for networks again (a scan takes a few seconds)
void wifiScan();
// a scan asked for is still going (NetworkManager's LastScan hasn't moved; at most 15 s): for a
// spinner by the network list. Seen when the network state is read again (refreshNetwork)
bool wifiScanning();
// known network: activates its profile; else creates one (password for WPA)
void wifiConnect(const std::string& ssid, const std::string& password, Done done);
void wifiDisconnect();
void wifiForget(const std::string& ssid);
// The network Wi-Fi is on, in detail (the menu bar's Wi-Fi menu with ⌥ held): read when asked, not kept.
// ok = false when Wi-Fi isn't connected.
struct WifiDetails {
    bool ok = false;
    std::string ip, router, bssid, security;   // security: "WPA2 Personal", "WPA3 Personal", "None"...
    int frequency = 0, channel = 0;            // MHz; its channel number
    int strength = 0;                          // 0-100
    int txRate = 0;                            // Mb/s, the last one sent at
};
WifiDetails wifiDetails();

// -------------------------------------------------------------- network
struct NetDev {
    std::string iface, kind, state, ip4, mac, connection;
    bool connected = false;
};
const std::vector<NetDev>& netDevices();
bool networkingEnabled();
void setNetworkingEnabled(bool on);

// ------------------------------------------------------------------ VPN
// NetworkManager's VPN connections: WireGuard (built in) and its VPN plugins (OpenVPN, PPTP, L2TP,
// OpenConnect, vpnc, strongSwan...: /usr/lib/NetworkManager/VPN/*.name). Read with refreshNetwork();
// refreshStatus() keeps `active` / `connecting` current.
struct Vpn {
    std::string path, uuid, name;   // the saved connection
    std::string kind;               // "WireGuard", "OpenVPN"... (English, a product name)
    std::string server, user;       // gateway / endpoint, user name ("" if none)
    bool active = false, connecting = false;
    bool needsPassword = false;     // asks for one when it connects and none is saved
};
const std::vector<Vpn>& vpns();
// "openvpn", "org.freedesktop.NetworkManager.openvpn", "OpenVPN"
struct VpnPlugin { std::string name, service, label; };
std::vector<VpnPlugin> vpnPlugins();                         // installed ones
void vpnConnect(const std::string& path, Done done);
void vpnDisconnect(const std::string& path, Done done);
void vpnDelete(const std::string& path, Done done);
// imports a configuration file (WireGuard .conf, OpenVPN .ovpn, or any plugin's format); done(ok, error or the
// new connection's uuid)
void vpnImport(const std::string& file, Done done);
// keeps the user name and password in the connection (so that connecting asks nothing)
void vpnSetPassword(const std::string& uuid, const std::string& user, const std::string& password, Done done);
// WireGuard from its settings (as in a wg .conf): name, [Interface] PrivateKey / Address / DNS, [Peer]
// PublicKey / Endpoint / AllowedIPs / PresharedKey
struct WireGuardConf { std::string name, privateKey, address, dns, publicKey, endpoint, allowedIps, presharedKey; };
void vpnAddWireGuard(const WireGuardConf& c, Done done);
std::string wireguardGenerateKey();   // a new private key (`wg genkey`), "" without wireguard-tools
std::string wireguardPublicKey(const std::string& privateKey);   // `wg pubkey`, "" if it can't
// the plugins' common case, server + user + password (PPTP, L2TP with an optional IPsec shared secret, SSTP,
// Fortinet): kept by NetworkManager, not autoconnecting
struct VpnSettings { std::string plugin, name, server, user, password, sharedSecret; };
void vpnAdd(const VpnSettings& c, Done done);
// the VPN plugins whose connections vpnAdd makes (installed ones only)
inline bool vpnSimplePlugin(const std::string& p) {
    return p == "pptp" || p == "l2tp" || p == "sstp" || p == "fortisslvpn";
}   // a new private key (`wg genkey`), "" without wireguard-tools

// ------------------------------------------------------------ Bluetooth
struct BtDev {
    std::string path, name, icon, address;
    bool paired = false, connected = false, busy = false;
    int battery = -1;
};
struct Bluetooth {
    bool present = false, powered = false, discovering = false;
    std::string alias;
    std::vector<BtDev> devices;    // paired first
};
const Bluetooth& bluetooth();
void setBluetoothPowered(bool on);
void setBluetoothDiscovering(bool on);
void btConnect(const std::string& path, bool connect, Done done);
void btPair(const std::string& path, Done done);
void btRemove(const std::string& path);

// ---------------------------------------------------------------- power
struct Power {
    bool hasBattery = false, charging = false, onAC = true, full = false;
    float percent = 0, health = -1;        // health = capacity %, -1 unknown
    int64_t secondsLeft = 0;               // to empty (discharging) or to full
    int cycles = -1;
    std::string profile;                   // power-saver | balanced | performance
    std::vector<std::string> profiles;
};
const Power& power();
void setPowerProfile(const std::string& p);
// The battery's history, as UPower keeps it (GetHistory on the laptop battery, about a week of it):
// a sample whenever the value changed, oldest first. kind "charge" is the level in percent, "rate"
// the energy rate in watts. State is UPower's: 1 charging, 2 discharging, 3 empty, 4 full.
// Read at most once a minute per kind and span. With VELOCITY_FAKE_BATTERY a made-up week that ends
// at the fake level (headless tests, screenshots).
struct PowerSample {
    int64_t time = 0;
    float value = 0;
    int state = 0;
};
std::vector<PowerSample> powerHistory(const std::string& kind, uint32_t seconds);

// ------------------------------------------------------------- displays
bool hasBacklight();
float brightness();                        // 0..1, -1 without a backlight
void setBrightness(float v);               // via logind (no root needed)
struct DisplayMode {
    std::string id;                        // Mutter mode id, e.g. "2880x1800@120.001"
    int width = 0, height = 0;
    double refresh = 0, preferredScale = 1;
    std::vector<double> scales;            // supported by this mode
    bool current = false, preferred = false, variable = false;   // variable = VRR
};
struct Monitor {
    std::string connector, vendor, product, serial, mode;
    int width = 0, height = 0;             // current mode
    double refresh = 0, scale = 1;
    int x = 0, y = 0;
    unsigned transform = 0;                // 0 normal, 1 90°, 2 180°, 3 270° (counter-clockwise)
    bool builtin = false, primary = false, active = false;
    std::vector<DisplayMode> modes;
};
const std::vector<Monitor>& monitors();
void refreshMonitors();
// Changing monitors goes through Mutter (org.gnome.Mutter.DisplayConfig).
// Mutter, or the Velocity OS session (Weston), where changes are saved and apply at the next login.
bool canConfigureDisplays();
bool displaysApplyAtLogin();   // Velocity OS on Weston: saved, used at the next login
bool displaysLive();           // Velocity OS on velocity-compositor: applied right away (velocity-displays)

// ---- graphics (System Settings > Displays > Graphics). velocity-compositor publishes what it runs as
// ($XDG_RUNTIME_DIR/velocity-compositor-<socket>.graphics) and takes "graphics auto|full|lite|measure" at once;
// the choice is kept in ~/.config/velocityos/session.conf (VELOCITY_GRAPHICS, WLR_RENDERER) for the next login.
struct GraphicsInfo {
    bool known = false;            // velocity-compositor runs this session (another compositor: no)
    std::string mode;              // full | lite
    std::string want;              // auto | full | lite
    std::string why;               // lite: the reason
    std::string gpu, driver;       // GL_RENDERER, GL_VERSION
    std::string renderer;          // gles2 | vulkan | pixman (what wlroots draws with now)
    float blurMs = 0, budgetMs = 8;
};
GraphicsInfo graphicsInfo();
bool setGraphicsMode(const std::string& want);
bool setNightShift(int kelvin);    // auto | full | lite: now and at login
bool measureGraphicsAgain();                       // forget "too slow" and measure again (Automatic)
std::string sessionConf(const std::string& key);   // ~/.config/velocityos/session.conf's KEY=value ("" = unset)
bool setSessionConf(const std::string& key, const std::string& value);   // "" removes the line
struct DisplayChange {
    std::string connector;
    std::string mode;                      // "" = keep
    double scale = 0;                      // 0 = keep (snapped to a supported scale)
    int transform = -1;                    // -1 = keep
    bool makePrimary = false;
};
// The screens' arrangement: Monitor::x / y are the top-left in the layout. A monitor takes
// layoutWidth x layoutHeight there: logical px (the mode / scale, turned), or the mode's pixels when
// Mutter lays screens out in physical px.
int layoutWidth(const Monitor& m);
int layoutHeight(const Monitor& m);
struct DisplayPos {
    std::string connector;
    int x = 0, y = 0;
};
// Moves the active screens to these places (every active one should be given; the layout is shifted
// so its top-left is 0,0). Velocity OS session: saved as pos= in displays.conf (velocity-displays applies
// it now on velocity-compositor); GNOME: Mutter, which asks the user to keep it.
bool arrangeDisplays(const std::vector<DisplayPos>& pos, std::string* error = nullptr);
// verify = ask Mutter whether it would work without applying anything.
// Otherwise the change is applied persistently; GNOME Shell then asks the
// user to keep it and reverts by itself after 20 s.
bool applyDisplay(const DisplayChange& c, bool verify, std::string* error = nullptr);

// ---------------------------------------------------------------- sound
struct AudioDev {
    std::string name, description;
    bool isDefault = false;
    int alsaCard = -1, alsaDevice = -1;    // the ALSA PCM it plays on, when it is one
    std::string alsaPath;                  // or the PCM it was opened with ("hw:CARD=x,DEV=3")
};
// A playback device as ALSA sees it: every card's PCMs (speakers / headphones, each HDMI and
// DisplayPort output, USB interfaces), whether or not the sound server has opened it.
// The same for capture (Audio::alsaIn): the built-in microphones (DMIC), the mic / headset jack,
// USB interfaces; there `sink` is the sound server's source.
struct AlsaOutput {
    int card = -1, device = -1;
    std::string pcm;                       // "hw:CARD=sofhdadsp,DEV=3"
    std::string name;                      // "Speakers", "Headphones", "HDMI 1", "Scarlett 2i2 USB"
    std::string detail;                    // the monitor on an HDMI port ("DELL U2720Q"), the card
    enum Kind { Speaker, Headphones, Hdmi, Usb, Other, BuiltInMic, MicJack } kind = Other;
    bool capture = false;                  // an input (Audio::alsaIn)
    bool plugged = true;                   // something is connected (HDMI: a monitor with audio; the mic jack)
    std::string sink;                      // the sound server's sink for it, "" = not opened
    bool active = false;                   // the default output plays on it
};
struct Audio {
    bool ok = false;
    float volume = 0, inputVolume = 0;     // default sink / source, 0..1 (1 = 100 %)
    bool muted = false, inputMuted = false;
    std::vector<AudioDev> outputs, inputs;
    std::vector<AlsaOutput> alsa;          // read even without a sound server
    std::vector<AlsaOutput> alsaIn;        // the same for inputs
};
using AlsaInput = AlsaOutput;
const Audio& audio();
void setVolume(float v);
void setMuted(bool m);
void setInputVolume(float v);
void setInputMuted(bool m);
void setDefaultOutput(const std::string& name);
// Play on this ALSA output: its sink if the sound server has one, else the server opens the PCM
// (module-alsa-sink, "sphere_alsa_<card>_<dev>"), which becomes the default; the outputs opened
// that way for earlier picks are closed again (so a DAW can have the device)
bool setAlsaOutput(const AlsaOutput& o, std::string* error = nullptr);
// the output to come back to after the sound server restarted ("" = none): reopened when it is
// not open and the default output is the server's dummy one
void restoreAlsaOutput(const std::string& pcm);
// the card's hardware controls on the way to `o` to 0 dB and on (done by refreshAudio for the ALSA
// outputs Velocity OS opened itself); the dB gained. dry: print what it would do, change nothing
float alsaHardwareGain(const AlsaOutput& o, bool dry);
void setDefaultInput(const std::string& name);
// Record from this ALSA input: its source if the server has one, else the server opens the PCM
// (module-alsa-source, "sphere_alsa_in_<card>_<dev>"), which becomes the default input; the
// inputs opened that way for earlier picks are closed again
bool setAlsaInput(const AlsaInput& i, std::string* error = nullptr);
// like restoreAlsaOutput, for the input picked last
void restoreAlsaInput(const std::string& pcm);

// ------------------------------------------------- date, locale, machine
struct Machine {
    std::string hostname, prettyName, chassis, os, vendor, model, kernel;
    std::string timezone, locale, keymap;
    bool ntp = false, canNtp = false;
};
const Machine& machine();
void setNtp(bool on);
void setTimezone(const std::string& tz);
std::vector<std::string> timezones();
void setHostname(const std::string& name, Done done);   // asks polkit

// ------------------------------------- system services (systemd), administrator rights (polkit)
// Unlocking = polkit's CheckAuthorization for `action`, letting the session's agent ask for an administrator's
// password (interactive). For auth_admin_keep actions (systemd's) polkit then lets this process do it for a
// few minutes without asking again. Not interactive: only whether it may right now.
void authorize(const std::string& action, bool interactive, std::function<void(bool ok)> done);
void revokeAuthorizations();   // lock again: forget the kept authorizations of this session
struct Service {
    std::string unit;                       // the one installed of the names asked for ("sshd.service")
    bool installed = false, active = false, enabled = false;
    std::vector<std::string> sockets;       // its socket units (Ubuntu's ssh.socket), turned off with it
};
// the state of each service; each by its possible unit names (Arch's sshd.service, Debian's ssh.service)
std::vector<Service> services(const std::vector<std::vector<std::string>>& names);
// on: enable and start it (at boot as well); off: stop and disable it and its sockets. Asks polkit.
void setService(const Service& s, bool on, Done done);

// ---------------------------------------------------------------- users
struct User {
    std::string login, name, icon;
    bool admin = false, current = false;
    uint64_t uid = 0;
    std::string path;                     // AccountsService's object
    std::string home, shell;
    bool locked = false;                  // may not log in
    bool autoLogin = false;
    int passwordMode = 0;                 // 0 a password, 1 set at the next login, 2 none
    int64_t lastLogin = 0;                // unix time, 0 = never
};
const std::vector<User>& users();
void refreshUsers();
// User management (System Settings > Users & Groups) through AccountsService; changing other users asks
// polkit for an administrator (org.freedesktop.accounts.user-administration). VELOCITY_FAKE_USERS=1: made up
// users, changed in memory only (tests).
bool usersManageable();               // AccountsService is there
extern const char* const kUserAdminAction;
// a valid account name ("" = fine, else why not): lowercase letters, digits, - and _, not taken
std::string checkLogin(const std::string& login);
std::string suggestLogin(const std::string& fullName);
void createUser(const std::string& login, const std::string& fullName, bool admin, const std::string& password,
                Done done);
void deleteUser(const User& u, bool removeHome, Done done);
void setUserName(const User& u, const std::string& fullName, Done done);
void setUserAdmin(const User& u, bool admin, Done done);
void setUserPassword(const User& u, const std::string& password, Done done);   // an administrator's reset
void setUserLocked(const User& u, bool locked, Done done);
void setUserAutoLogin(const User& u, bool on, Done done);
void setUserIcon(const User& u, const std::string& file, Done done);
// your own password: `passwd` (checks the current one; no administrator needed)
void changeOwnPassword(const std::string& current, const std::string& fresh, Done done);
std::vector<std::string> userGroups(const User& u);   // the groups it is in (/etc/group)

// -------------------------------------------------------------- storage
struct Volume { std::string mount, device, fs; uint64_t total = 0, free = 0; };
const std::vector<Volume>& volumes();

// ---------------------------------------------------------- login items
struct LoginItem { std::string id, name, exec; bool enabled = true; };
const std::vector<LoginItem>& loginItems();
void setLoginItemEnabled(const std::string& id, bool on);

// ------------------------------------------------------------- printers
struct Printer { std::string name, state; bool isDefault = false; };
const std::vector<Printer>& printers();
// asks CUPS (lpstat), which can take a second: not part of refresh(); when the printers are shown
void refreshPrinters();
void setDefaultPrinter(const std::string& name);

// ------------------------------------------------- notifications, input
// apps that have sent notifications (GNOME's per-app list) and their switch
std::vector<std::string> notificationApps();
std::string appDisplayName(const std::string& id);   // from its .desktop file
bool notificationsEnabled(const std::string& app);
void setNotificationsEnabled(const std::string& app, bool on);
// keyboard layouts, e.g. {"xkb","us"}, {"xkb","th"}
std::vector<std::pair<std::string, std::string>> inputSources();

// ------------------------------------------------------------ wallpaper
// the desktop-wide picture (org.gnome.desktop.background, light and dark)
void setWallpaper(const std::string& path);
// pictures to offer: Velocity OS's own (share/velocityos/wallpapers, CC-licensed), ~/Pictures/Wallpapers (all),
// ~/Pictures (top level), a local wallpapers/, /usr/share/backgrounds
std::vector<std::string> wallpaperChoices();
bool isPicture(const std::string& path);   // by extension: jpg jpeg png webp bmp gif tif tiff avif heic

// The desktop's file chooser (xdg-desktop-portal FileChooser.OpenFile). `done` runs from pump() with the
// chosen local paths (empty when cancelled); false if there is no portal. mimeTypes: e.g. {"image/*"}.
bool pickFiles(const std::string& title, const std::vector<std::string>& mimeTypes, const std::string& folder,
               bool multiple, std::function<void(std::vector<std::string>)> done);
// FileChooser.SaveFile: where to save, `name` suggested, in `folder` to begin with. `done` runs from pump() with
// the chosen path ("" when cancelled); the chooser has asked about replacing a file there already.
bool saveFile(const std::string& title, const std::string& name, const std::string& folder,
              std::function<void(std::string)> done);

// ------------------------------------------------------------ GSettings
// Missing schemas/keys read as `def` and ignore writes (not every desktop
// ships every schema).
bool gsHas(const char* schema, const char* key);
bool gsBool(const char* schema, const char* key, bool def = false);
// fn runs when a key of the schema changes, here or in another process (System Settings): from pump()
void gsWatch(const char* schema, std::function<void()> fn);
void gsSetBool(const char* schema, const char* key, bool v);
int gsInt(const char* schema, const char* key, int def = 0);          // i or u
void gsSetInt(const char* schema, const char* key, int v);
double gsDouble(const char* schema, const char* key, double def = 0);
void gsSetDouble(const char* schema, const char* key, double v);
std::string gsString(const char* schema, const char* key, const std::string& def = "");  // s or enum
void gsSetString(const char* schema, const char* key, const std::string& v);
void gsReset(const char* schema, const char* key);   // back to the schema's default
// whether the person (or an app) set the key: false while it has the schema's (or the distribution's) default
bool gsUserSet(const char* schema, const char* key);
std::vector<std::string> gsChoices(const char* schema, const char* key);    // enum values

// -------------------------------------------------------------- session
enum class SessionAction { Sleep, Restart, ShutDown, LogOut, Lock };
// GNOME's session manager (org.gnome.SessionManager) asks for confirmation
// itself for Restart / Shut Down / Log Out; without it the request goes
// straight to logind, so callers confirm first.
bool hasSessionManager();
void sessionAction(SessionAction a, Done done = nullptr);

// ----------------------------------------------------------------- trash
size_t trashCount();
size_t emptyTrash();            // returns how many items were removed

}  // namespace sphere::sys
