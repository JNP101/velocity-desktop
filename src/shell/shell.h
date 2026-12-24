#pragma once
// velocity-shell: wallpaper, menu bar (global app menus), dock, Control
// Center and notifications. On compositors with wlr-layer-shell each part is
// its own layer surface (background / top / overlay); elsewhere the shell is
// one fullscreen window (testing under Weston kiosk, GNOME...).
// Apps are separate processes (velocity-files, -terminal, -settings) talking to
// the shell over IPC (sphere/ipc.h).
#include "gfx/renderer.h"
#include "platform/wayland.h"
#include "shell/appmenus.h"
#include "shell/cliphist.h"
#include "shell/privacy.h"
#include "shell/tray.h"
#include "sphere/app.h"
#include "sphere/appindex.h"
#include "sphere/firewall.h"
#include "sphere/ipc.h"
#include "sphere/motion.h"
#include "sphere/system.h"
#include "sphere/settings.h"
#include "sphere/theme.h"
#include "text/text.h"
#include "ui/layout.h"

#include <chrono>
#include <deque>
#include <ctime>
#include <functional>
#include <map>
#include <atomic>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

// GLib types (no gio include here)
struct _GDBusConnection;
struct _GVariant;
struct _GDBusMethodInvocation;

namespace shell {

// a detached child (reparented to init), like sphere::launch (spotlight.cpp)
void spawnDetached(const std::vector<std::string>& argv);
// why apps can't share the screen (no xdg-desktop-portal-wlr), "" when they can (screenshare.cpp)
std::string screenCastProblem();

using sphere::Menu;
using sphere::MenuEntry;

struct DockItem {
    std::string appId;      // "" = not part of Velocity OS yet
    const char* name;
    int icon;               // procedural fallback (icon_fs.glsl id)
    const char* file;       // icon theme file
};

// shell-handled menu actions (the Velocity menu, and the menus shown when no app is focused)
enum ShellAction {
    SAbout = 1, SSettings, SUnavailable, SLogOut, SNewFiles, SNewTerminal,
    SGoHome, SGoDesktop, SGoDocuments, SGoDownloads, SGoApps,
    SSoftwareUpdate, SForceQuit, SSleep, SRestart, SShutDown, SLock, SEmptyTrash, SQuitShell, SHelp,
    SMissionControl, SLaunchpad,
    // ⌥ items: the whole About in System Settings; restart, shut down, log out and empty the Trash without asking;
    // Go ▸ Library
    SSystemInfo, SRestartNow, SShutDownNow, SLogOutNow, SEmptyTrashNow, SGoLibrary,
    // Recovery (VELOCITY_RECOVERY=1): its window, its utilities
    SRecoveryShow, SStartupDisk, SDiskUtility, SLogs,
    SRecent0 = 100,
};

struct Note {
    std::string title, body, file;
    int icon = 0;
    time_t when = 0;
    uint64_t id = 0;
    std::string app;   // the sending app's name ("" for the shell's own)
    // what a click opens: a file; else the sending app (a Velocity OS app by its id, another by its desktop
    // entry), after its "default" action if it has one (org.freedesktop.Notifications: sender, id)
    std::string openFile, appId, desktopId, sender;
    uint32_t dbusId = 0;
    bool defaultAction = false;
    // Notification Center stacks notes with the same key (one app's) into a group
    std::string groupKey() const { return !app.empty() ? "app:" + app : "own:" + std::to_string(icon) + ":" + file; }
};

// text wrapped to maxW (words; a word longer than a line, or text without spaces such as Thai, by characters)
std::vector<std::string> wrapLines(text::TextSystem& ts, text::Font f, float size, const std::string& s, float maxW);
inline constexpr int kBatteryIcon = 109;     // notification icon: a battery at the level in its file ("battery:12")
inline constexpr int kRecordingIcon = 110;   // notification icon: a screen recording (its file: the video)
inline constexpr float kNoteLife = 4.0f;   // a banner's time on screen (seconds), unless hovered or opened up
struct Alert {
    bool open = false;
    std::string title, message, ok;
    bool destructive = false;
    std::function<void()> fn;
    // another app's dialog (ask-dialog: the GTK module, velocity-gtk-dialogs.c): its own buttons, the
    // answer (an index, -1 = closed) goes back to ownerFd
    std::vector<std::string> buttons;
    int def = -1, cancel = -1, ownerFd = -1;
    std::string icon, kind;   // the app's icon file; info | warning | question | error | other
};

// A password prompt (polkit "authentication required", sudo's askpass)
struct AuthPrompt {
    bool open = false;
    std::string title, message, user, password, error, icon;
    bool busy = false;        // checking the password
    float shake = -1;         // seconds since a wrong password, <0 = still
    std::function<void(const std::string&)> submit;
    std::function<void()> cancel;
    int ownerFd = -1;         // askpass: the asking connection (it going away closes the prompt)
};

// "Choose what to share": xdg-desktop-portal-wlr's chooser (velocity-shell --pick-screen) asks which
// screen (or window) an app may record (screenshare.cpp; drawn there too)
struct SharePicker {
    struct Source {
        std::string line;            // the chooser's line, printed back when picked ("Monitor: eDP-1 ...")
        std::string name, caption;   // "eDP-1", "Built-in Display"
        bool window = false;
    };
    bool open = false;
    std::vector<Source> sources;
    int sel = 0;
    std::string app, icon;           // who asks (the active app when the request came)
    int ownerFd = -1;                // the waiting --pick-screen connection
    std::string thumb;               // a capture of the screens, for the tiles
    bool thumbReady = false;
};

// "Allow … ?" (access.cpp): an app asking for the camera, microphone, location... (xdg-desktop-portal's
// Access dialog through velocity-shell --ask-access) or a disk that was plugged in
struct AccessAsk {
    std::string kind;                    // camera | microphone | location | screen | background | speaker |
                                         // notification | disk | "" (something else)
    std::string app, icon;               // who asks (a disk: its name) and its icon file
    std::string title, message, fine;    // the question, what for, the small print
    std::string allow = "Allow", deny = "Don't Allow";
    int ownerFd = -1;                    // --ask-access: the connection waiting for the answer
    void* volume = nullptr;              // a disk: its GVolume (a reference held)
    std::string key;                     // firewall: "EXE PORT/PROTO", what the answer is remembered by
    std::function<void(bool)> then;      // firewall: what the answer does
    float shownAt = -1;                  // when it came up (Allow doesn't take clicks right away)
};

// what is being shared, for the menu bar's indicator
struct Sharing {
    bool active = false;
    std::string app, icon, what;     // "Google Chrome", its icon, "Built-in Display"
    float checked = 0;
    float since = 0;                 // when it started (its stream takes a moment to run)
};

struct DockAnim {
    float scale = 1;        // animated magnification
    float bounce = -1;      // seconds since launch bounce started, <0 = idle
    bool bounceHold = false; // keep bouncing until the app's window appears
    float bounceEnd = 0;    // when the final settling bounce ends
};

// A connected app process.
struct Client {
    int fd = -1;
    std::unique_ptr<sphere::IpcConn> conn;
    std::string appId, name, title;
    int pid = 0;
    bool focused = false;
    uint64_t focusSeq = 0;
    std::vector<Menu> menus;
    std::string snapPath;   // Mission Control: the window's last picture
    float snapW = 0, snapH = 0;
    bool snapPending = false;
};

class Shell {
public:
    int run(int argc, char** argv);

private:
    enum Part { PWall, PBar, PDock, POverlay, PCount };
    struct View {
        platform::Surface* surf = nullptr;
        std::unique_ptr<gfx::Renderer> r;
        Rect rect;                         // on the screen
        std::vector<ui::Hit> hits;
        float lastFrame = 0;
        bool dumped = false;               // VELOCITY_DUMP_DIR
        std::vector<Rect> glass;           // blur region last sent (compositor blur)
        bool glassSent = false;
        bool animated = false;             // the last frame asked for another
    };
    Rect hitRect(const std::string& id) const;

    // surfaces
    bool setupLayers();
    bool setupSingle(int fw, int fh);
    void attach(Part p, platform::Surface* s);
    bool makeRenderer(View& v);
    void layoutViews();
    void renderPart(Part p);
    void redrawAll();
    void updateOverlay();
    bool overlayNeeded() const;
    float dockSurfaceH() const { return recovery_ ? 1.f : dockSurfaceHFor(settings_.num("dock.size")); }
    float dockSurfaceHFor(float tile) const;
    // the Dock's icon size as drawn: it glides to a new size (Settings' slider, dragging the divider)
    float dockTile() const { return dockTile_ > 0 ? dockTile_ : settings_.num("dock.size"); }
    float dockTile_ = -1;
    bool dockSurfaceBig_ = false;   // grown for the glide; back to its size once it's over
    // dragging a divider up or down resizes the Dock: the size it had when the drag began
    bool dockResizing_ = false;
    float dockResizeFrom_ = 0;
    void dockResizeTo(float tile);
    int dockExclusive() const;
    gfx::Renderer& R() { return *cur_->r; }
    bool wantSeeThrough(Part p) const;       // compositor blur behind this part's glass
    void graphicsChanged();                  // the compositor's blur came or went (lite graphics)

    // Several screens: the Dock and the main wallpaper are on the main display (layer surfaces that
    // name no screen: velocity-compositor keeps them on its main display); every other screen gets a
    // wallpaper and a menu bar of its own, keyed by its wl_output global. Menus, Control Center... open
    // on the screen whose menu bar was clicked (the "active" screen; 0 = the main display): the overlay
    // goes there, and while it draws or takes input W_ / H_ are that screen's size (OnScreen).
    struct ScreenWall {
        uint32_t global = 0;
        std::string name;
        std::string path;                  // its picture ("" = the built-in scene)
        platform::Surface* surf = nullptr;
        std::unique_ptr<gfx::Renderer> r;
        wl_output* output = nullptr;
        float lh = 0;                      // the screen's height (logical px)
        platform::Surface* barSurf = nullptr;   // its menu bar
        View bar;
        std::vector<Rect> barRects;        // its menu titles (menuBarRects_ while it is the active screen)
        bool barDark = false;              // its picture is bright under the bar: dark text
        std::string barDarkFor = "\x01";   // (the picture that was measured)
    };
    std::vector<std::unique_ptr<ScreenWall>> screenWalls_;
    void syncScreens();
    static bool brightUnderBar(const std::string& picture);
    void renderScreenWall(ScreenWall& w);
    void renderScreenBar(ScreenWall& w);
    void screenBarInput(ScreenWall& w, platform::InputEvent e);
    ScreenWall* screenOf(uint32_t global) const;
    void setActiveScreen(uint32_t global);
    void drawBarOf(uint32_t global, std::vector<Rect>& rects);   // drawMenuBar, its open menu shown where it is open
    uint32_t activeScreen_ = 0, pointerScreen_ = 0, overlayScreen_ = 0;
    std::vector<Rect> mainBarRects_;
    struct OnScreen {   // W_ / H_ are another screen's while this lives
        Shell* s;
        float w, h;
        OnScreen(Shell* sh, float W, float H) : s(sh), w(sh->W_), h(sh->H_) { s->W_ = W, s->H_ = H; }
        ~OnScreen() { s->W_ = w, s->H_ = h; }
    };

    // drawing
    void drawMenuBar();
    void drawDock();
    void drawDynamicAtmosphere(gfx::Renderer& r, float w, float h);
    void drawDesktopWidgets(gfx::Renderer& r, float w, float h);
    void playSystemSound(const char* kind);
    void drawTooltip();
    void drawMenu();
    void drawNotification();
    // the volume / brightness keys: a glass capsule under the menu bar with the level, for a moment
    void drawLevelHud();
    void showLevelHud(int kind, float level, bool muted);
    void drawControlCenter();
    // Control Center's volume fill in the track t (v: the slider's 0..1). With volume above 100% allowed:
    // the range past 100% is faintly red, the fill white up to 100% and red past it, a notch at 100%
    void ccVolumeFill(gfx::Renderer& r, const Rect& t, float v, bool dark);
    // "150%" in red while the volume is past 100% ("" otherwise)
    std::string overVolumeText() const;
    void drawLaunchpad();
    // async: pictures not decoded yet are decoded on a thread, a plain tile meanwhile (Spotlight's
    // rows: a frame never waits for a file); Launchpad has them all at once
    void drawPadIcon(const Rect& f, const sphere::apps::App& a, bool async = false);
    // the icon picture at about px pixels: right now, or (async) once it is decoded
    gfx::Texture padPicture(const std::string& path, int px, bool async);
    float menuWidth(const std::vector<MenuEntry>& entries, float minW);
    void drawPopupMenu(const std::vector<MenuEntry>& entries, float x, float y, const std::string& prefix, float minW);
    void symbol(const Rect& box, const std::string& name, Color c, int fallback) {
        icons_.symbol(R(), box, name, c, fallback);
    }
    void symbolScaled(const Rect& box, const std::string& name, Color c, int fallback) {
        icons_.symbolScaled(R(), box, name, c, fallback);
    }
    void appIcon(const Rect& f, int procId, const std::string& file);
    // a file's icon in f (dockpop.cpp): a picture's thumbnail, the icon set's document of its kind, the
    // icon theme's, a folder; told by the name (nothing is read but a picture's pixels, on a thread)
    void drawFileIcon(const Rect& f, const std::string& path, bool dir);
    bool lineupIsOn() const;                 // velocity-compositor's Lineup (Control Center, Spotlight)
    bool lineupWant_ = false;
    double lineupWantAt_ = 0;
    // a picture's thumbnail in place of an icon (a screenshot's notification): fitted in f, rounded,
    // outlined; false while it is still being read (or isn't there)
    bool pictureThumb(const Rect& f, const std::string& path);
    gfx::Texture themeIcon(const std::string& file) { return icons_.themeIcon(R(), file); }

    // menus
    Client* activeClient();
    std::vector<Menu> menus();   // the menu bar's: barScreen_'s while a bar is drawn, else activeScreen_'s
    // Several screens: each menu bar shows the app in front on its screen. The screen with the focused
    // window (or the one focused last) shows the active app's menus; another screen the app of its
    // window in front (focused most recently there), else the desktop's. Clicking that screen's menu
    // bar brings its window forward.
    static constexpr uint32_t kNoScreen = UINT32_MAX;
    struct BarOwner {
        Client* c = nullptr;                              // a Velocity OS app's
        const platform::ForeignToplevel* ft = nullptr;    // another app's
        uint32_t window = 0;                              // the window in front there (not focused), 0 = none
    };
    BarOwner barOwner(uint32_t screen);
    uint32_t screenOfWindow(const platform::ForeignToplevel& t) const;   // kNoScreen: not shown
    const platform::ForeignToplevel* frontWindow(uint32_t screen) const;
    uint32_t focusScreen() const;
    std::map<uint32_t, uint64_t> windowFocusSeq_;   // when each window was focused last (toplevel id)
    uint64_t windowSeq_ = 0;
    uint32_t lastActivated_ = 0;
    uint32_t barScreen_ = kNoScreen;   // the screen whose menu bar is being drawn
    void menuAction(int menu, const MenuEntry& e);

    // apps
    void dockClick(const std::string& hit);
    void openDockMenu(const std::string& hit);
    void applyDockOrder();
    void saveDockOrder();
    void moveDockPin(int from, int to);
    enum DockHideMode { DockHideNever = 0, DockHideSmart = 1, DockHideAuto = 2 };
    int dockHideMode() const;
    bool dockCanHide() const { return dockHideMode() != DockHideNever; }
    void probeDockTouch();
    void openDesktopMenu(float x, float y);
    void startApp(const std::string& appId, const std::string& arg = "", const std::string& bounceId = "");
    // where an app is on disk, to show in Files: Velocity's own program (velocity-files), else its
    // desktop entry ("" if not found)
    std::string appFile(const std::string& appId);
    void activateApp(const std::string& appId);
    void toggleDockToplevels(const std::vector<platform::ForeignToplevel>& wins);
    void toggleDockApp(const std::string& appId);
    void toggleDockForeign(const std::string& appId);
    std::vector<Client*> clientsOf(const std::string& appId);
    // Force Quit Applications (velocity-forcequit, forcequit.cpp): the open apps as an "apps" message (key, name,
    // icon file, procedural icon per app), and forcing one to quit by its key
    sphere::Msg forceQuitList();
    void forceQuit(const std::string& key);
    void openForceQuit();
    void openAbout();   // About This Computer (velocity-about), or it comes forward
    // returns the note's id (the Note in history_: findNote)
    uint64_t notify(const std::string& title, const std::string& body, int icon, const std::string& file,
                    const std::string& app = "");
    Note* findNote(uint64_t id);
    void openNote(uint64_t id);   // a banner or a Notification Center card clicked: what it is about
    uint64_t bannerNote_ = 0;     // the one the banner shows
    // battery notifications: low (20%), very low (10%), critical (5%) once each while on battery, and fully
    // charged once per charge (after it had run down to 80% or less)
    void checkBattery();
    // VPN: connect / disconnect one (one that needs a password: System Settings asks), and say when one drops
    void vpnSwitch(const std::string& path, bool on);
    void checkVpns();
    std::map<std::string, int> vpnState_;   // path -> 0 down, 1 connecting, 2 up (last seen)
    int batteryWarned_ = 101;     // the lowest level warned about since the last time it was plugged in
    int batteryLowest_ = 101;     // the lowest it has been since it was last full
    bool batteryFullSaid_ = false, batteryChecked_ = false;
    float batteryPolledAt_ = -100;
    bool noteShowing() const;
    void noteClick(const std::string& hit);   // the banner's and Notification Center's buttons
    void settingsChanged(Client* from);
    // light / dark (theme.h): color-scheme kept as the choice says (Auto's hour), and when the look
    // changes the shell's surfaces cross-fade, velocity-compositor and GTK apps are told
    void followAppearance();
    void sendAppearance();
    bool themeFade(gfx::Renderer& r);   // draws the old look over this frame while it fades; true: again
    float themeFadeT0_ = -1, appearanceChecked_ = 0;
    float wifiMenuPoll_ = 0;              // the Wi-Fi menu, open while it scans: shown again (tick)
    bool wifiMenuScanning_ = false;
    std::string autoWrote_;             // the color-scheme Auto wrote last (another value: set elsewhere)
    void sendPointerPrefs();
    void sendWindowPrefs();
    // the Appearance glass's blur strength, to velocity-compositor // the trackpad's, the mouse's settings and the
    // gestures, to velocity-compositor
    void sendGlassBlur();
    void sendNightShift();
    void sendHotCorners();
    void sendIdlePrefs();
    std::string lastIdleCmd_;
    int lastNightTemp_ = -1;

    // top bar (topbar.cpp)
    std::vector<MenuEntry> sphereMenu() const;
    std::vector<Menu> desktopMenus() const;
    void shellAction(int action);
    void statusClick(const std::string& hit);
    void openStatusMenu(const std::string& hit, bool fromRefresh = false);
    std::string pendingRefresh_;
    float pendingRefreshAt_ = -1.f;
    float lastNetRef_ = -100.f, lastBtRef_ = -100.f, lastPwrRef_ = -100.f, lastMediaRef_ = -100.f;
    void drawNotificationCenter();
    void showAlert(const std::string& title, const std::string& message, const std::string& ok, bool destructive,
                   std::function<void()> fn);
    void alertClick(const std::string& hit);
    void drawAlert();
    // password prompts (auth.cpp; drawn in topbar.cpp)
    void showAuth(AuthPrompt p);
    void closeAuth();
    void authKey(const platform::InputEvent& e);
    void authClick(const std::string& hit);
    void authFailed(const std::string& error);
    void drawAuth();
    void startPolkitAgent();
    // locking the screen (lock.cpp)
    void lockScreen();
    void startLockWatch();
    bool hasLoginSession_ = false;
    void askpass(Client& c, const std::string& prompt);
    static int askpassClient(const std::string& prompt);   // velocity-shell --askpass
    // screen sharing (screenshare.cpp)
    static int pickScreenClient();                         // velocity-shell --pick-screen (stdin: the sources)
    void pickScreen(Client& c, const std::vector<std::string>& lines);
    void closeSharePicker(bool share);
    void shareClick(const std::string& hit);
    void shareKey(const platform::InputEvent& e);
    void drawSharePicker();
    void sharingState(const std::string& state);           // velocity-shell --send sharing start|stop
    void stopSharing();
    void checkSharing();
    SharePicker share_;
    // permission dialogs (access.cpp)
    static int askAccessClient(int argc, char** argv, int i);   // velocity-shell --ask-access ...
    void askAccess(Client& c, const sphere::Msg& m);
    void pushAsk(AccessAsk a);
    void answerAsk(bool allow);
    void dropAsks(int fd);
    void accessClick(const std::string& hit);
    void accessKey(const platform::InputEvent& e);
    void drawAccess();
    void startDiskWatch();
    void diskAdded(void* volume);
    void diskRemoved(void* volume);
    void mountDisk(void* volume);
    static AccessAsk diskAsk(const std::string& name, const std::string& drive);
    // the firewall: an app of this user's that starts accepting connections on a port the firewall
    // keeps closed is asked about (Allow opens the port: ufw, through sphere::fw); every few seconds
    void checkFirewall();
    void firewallAsks(std::vector<sphere::fw::Listener> fresh);
    float fwChecked_ = 0;
    bool fwReading_ = false;
    std::set<uint64_t> fwSeen_;   // listening sockets already looked at (inodes)
    std::deque<AccessAsk> asks_;
    std::unique_ptr<AccessAsk> askLast_;   // what the dialog showed, while it fades out
    float askAppear_ = 0;
    sphere::motion::Tween askTw_;
    Sharing sharing_;
    std::string sharePending_[3];                          // app, icon, what: picked, not started yet
    // is the portal's stream still running (PipeWire, pw-dump on a thread): 1 yes, 0 no, 2 can't tell,
    // -1 still asking. An app that stops sharing without ending its session (Discord) leaves the
    // stream idle: the indicator goes, and comes back if the stream runs again
    std::shared_ptr<std::atomic<int>> shareProbe_;
    int shareIdle_ = 0;
    float shareCheckAt_ = 0;
    Sharing sharePaused_;
    float shareAppear_ = 0;
    sphere::motion::Tween shareTw_;
    std::shared_ptr<std::atomic<bool>> shareThumbDone_;

    // other apps' windows (wlr-foreign-toplevel) and their menus (appmenus.cpp)
    AppMenus appMenus_;
    Tray tray_;                                     // other apps' tray icons (tray.cpp)
    MediaWatch privacy_;                            // who uses the microphone and the camera (privacy.cpp)
    void openTrayMenu(const std::string& hit);
    std::vector<std::function<void()>> foreignFns_;   // actions of the open foreign menu
    uint32_t foreignActive_ = 0;                        // the active non-Velocity OS window, 0 = none
    std::string foreignApp_;
    void toplevelsChanged();
    const platform::ForeignToplevel* activeForeign() const;
    std::vector<std::string> foreignApps() const;       // app ids with windows, first seen first
    std::vector<platform::ForeignToplevel> foreignForPin(const std::string& pinAppId) const;
    void activateForeignApp(const std::string& appId);
    void activateForeignForPin(const std::string& pinAppId);

    // org.freedesktop.Notifications (notifyd.cpp)
    void startNotificationServer();
    void notificationCall(::_GDBusConnection* bus, const char* method, ::_GVariant* p, ::_GDBusMethodInvocation* inv);
    ::_GDBusConnection* notifyBus_ = nullptr;
    // org.freedesktop.FileManager1: "show in folder" from other apps opens Files (filemanager.cpp)
    void startFileManagerService();
    void fileManagerCall(const char* method, ::_GVariant* p);
    uint32_t noteSeq_ = 0, noteId_ = 0;

    // mission control (missioncontrol.cpp)
    void openMissionControl();
    void closeMissionControl(int activateFd = -1);
    void drawMissionControl();
    void missionClick(const std::string& hit);
    void snapshotReady(Client& c, const sphere::Msg& m);

public:
    // the clipboard's history, Super+V (cliphist.h; the panel: clipboard.cpp)
    void drawClipboard();
    void openClipboard();
    void closeClipboard();
    void clipboardClick(const std::string& hit);
    void clipboardKey(const platform::InputEvent& e);
    void clipboardScroll(float dy);
    bool cbOpen_ = false;
    sphere::motion::Tween cbAppear_;
    int cbSel_ = 0;
    float cbScroll_ = 0, cbMaxScroll_ = 0, cbViewH_ = 0;
    std::vector<float> cbRowTop_, cbRowH_;
    Rect cbPanel_;

    // Spotlight (spotlight.cpp)
    struct SpResult {
        enum Kind { App, File, Folder, Setting, Action, Calc, Clip };
        int kind;
        std::string title, sub, icon, arg;
        int app = -1;
    };
private:
    void drawSpotlight();
    void openSpotlight();
    void closeSpotlight();
    void indexFiles();
    std::vector<SpResult> spotlightResults() const;
    void spotlightOpen(const SpResult& r);
    void spotlightMode(int m);
    void spotlightClick(const std::string& hit);
    void spotlightScroll(float dy);
    void spotlightKey(const platform::InputEvent& e);
    bool spOpen_ = false, spCaretOn_ = false;
    // the loudest the volume goes: 200% when Settings > Sound allows more than 100%
    float maxVolume() const { return settings_.flag("sound.overamplify") ? 2.f : 1.f; }
    std::string spQuery_, spClip_;
    bool spAll_ = false;   // the whole query is selected (⌘A)
    int spSel_ = 0, spMode_ = -1;
    float spScroll_ = 0, spMaxScroll_ = 0, spClipH_ = 0, spCaretT0_ = 0, spIndexed_ = -1;
    sphere::motion::Tween spAppear_, spDrop_[4], spDropHot_[4], spPanelH_, spPanelGap_;
    std::map<int, float> spRowTop_;
    std::vector<std::string> spFiles_;
    std::vector<SpResult> spShown_;
    // the file index is built on a thread (a cold disk took the first frames); it lands in spFiles_
    std::shared_ptr<std::atomic<bool>> spIndexDone_;
    std::shared_ptr<std::vector<std::string>> spIndexOut_;
    int spFilesGen_ = 0;
    void takeFileIndex();
    // the results for the query as it is (drawn every frame, worked out when something changed)
    mutable std::string spCacheKey_;
    mutable std::vector<SpResult> spCache_;
    std::vector<SpResult> computeSpotlightResults() const;

    // launchpad (launchpad.cpp)
    void launchApp(const sphere::apps::App& a);
    void openLaunchpad();
    void closeLaunchpad();
    std::vector<std::pair<std::string, std::vector<int>>> launchpadSections() const;
    std::vector<int> launchpadVisible() const;
    void launchFromPad(int idx);
    void launchpadClick(const std::string& hit);
    void launchpadScroll(float dy);
    void launchpadKey(const platform::InputEvent& e);

    // ipc
    void acceptClients();
    void clientMessage(Client& c, const sphere::Msg& m);
    void dropClient(int fd);

    // input
    void onInput(const platform::InputEvent& e);
    void surfaceInput(Part p, platform::InputEvent e);
    void setSlider(int idx, float x);
    std::string hitAt(float x, float y) const;
    void tick();
    float now() const;
    void loadScript(const std::string& s);

    platform::Display dpy_;
    ClipHistory clips_;   // (after dpy_: destroyed first, while its Wayland connection is still open)
    text::TextSystem ts_;
    std::unique_ptr<ui::Layout> layout_;
    sphere::Icons icons_;
    sphere::Settings settings_;
    sphere::IpcServer server_;
    std::vector<Client> clients_;
    uint64_t focusSeq_ = 0;

    View views_[PCount];
    View* cur_ = nullptr;
    bool single_ = false;
    // Velocity OS Recovery (VELOCITY_RECOVERY=1, os/debian/recovery): no Dock, no Launchpad or Spotlight; the
    // Velocity menu has Startup Disk, Restart and Shut Down, the menu bar the Recovery's utilities
    bool recovery_ = getenv("VELOCITY_RECOVERY") != nullptr;
    // after the login screen (VELOCITY_LOGIN_INTRO=1, from velocity-greeter): the desktop fades in from the
    // black the login screen faded to, the wallpaper sharpens, the menu bar drops in and the Dock rises
    bool intro_ = false;
    float introT0_ = -1;             // its first frame (-1: not drawn yet)
    float introAt(float delay, float dur) const;   // 0..1 (eased) of one part of it, 1 when there is none
    void introWallpaper(gfx::Renderer& r, float W, float H);
    float W_ = 0, H_ = 0;
    int scale_ = 1;
    std::string wallpaper_;         // the main display's picture (also what the bar's and Dock's glass samples)
    bool wallpaperFixed_ = false;
    WallFit wallFit_ = WallFit::Fill;
    std::string wallSig_;           // what was last applied: pictures, fit and where the screens are
    const platform::OutputInfo* mainOutput() const;   // the screen the main wallpaper is on
    Rect spanBox(const platform::OutputInfo* o) const;   // the whole desktop, in that screen's coordinates
    void applyWallFit(gfx::Renderer& r, const platform::OutputInfo* o) const;
    bool barDark_ = false;          // a bright wallpaper under the menu bar: dark text
    void measureBarBackdrop();   // --wallpaper given: don't follow the desktop config
    float wallpaperChecked_ = 0;
    void refreshWallpaper(bool startup);
    bool doNotDisturb() const;
    void ccToggle(const std::string& what);
    float statusChecked_ = -10;
    // what we asked for and wait on: the Wi-Fi network being joined (since when), the Bluetooth
    // devices connecting or disconnecting. The bar's icon and the menus show it until it's done.
    std::string wifiJoining_;
    float wifiJoinAt_ = 0;
    std::set<std::string> btBusy_;
    bool wifiBusy() const { return !wifiJoining_.empty(); }
    void joinWifi(const std::string& ssid);
    void checkWifiJoin();
    // the menu bar's battery: read when the kernel says something changed (a charger in or out), and
    // every few seconds for the level; not on every frame (each read can ask the embedded controller)
    int batPct_ = -1;
    bool batChg_ = false;
    bool batSaver_ = false;   // Low Power Mode, as last read (a change redraws the menu bar)
    float batReadAt_ = -100;
    // a screen recording (velocity-compositor's record.cpp): the stop button and its time in the menu bar
    bool recording_ = false;
    float recordingAt_ = 0;
    int recordingShown_ = -1;   // the seconds drawn
    bool readBattery();   // true: it changed
    // a charger plugged in / out (now()): the bolt springs in and a light sweeps the charge, or it shrinks away
    float batPlugAt_ = -100, batUnplugAt_ = -100;
    float notchAppear_ = 0.f;      // 0..1 morph in/out of top bezel
    float notchW_ = 160.f;         // animated width
    float notchBounceAt_ = -10.f;  // tactile click bounce timestamp
    float notchLastT_ = -1.f;      // dt tracking
    int notchMode_ = 0;            // last active mode for smooth exit morph
    bool notchOpen_ = false;       // expanded Dynamic Island card open
    float notchExp_ = 0.f;         // 0..1 smooth expand/collapse animation
    float notchAppearV_ = 0.f;     // 2nd-order spring velocity for bezel morph
    float notchExpV_ = 0.f;        // 2nd-order spring velocity for card expand
    float notchExpLastT_ = -1.f;   // dt tracking for overlay spring
    void drawNotchOverlay();       // expanded card drawn on POverlay
    // the battery drawn at its level, in `f` (the terminal included); inside: the percentage in it
    void drawBattery(const Rect& f, int pct, bool chg, Color ink, Color charge, bool inside, bool dark);
    float blur_ = 1;

    std::vector<DockItem> dock_;
    std::string hover_;
    bool pointerDown_ = false;
    float mx_ = -1, my_ = -1;
    Part pointerPart_ = PWall;
    int menuOpen_ = -1;
    float menuOpenAt_ = -10.f;
    std::string menuAnimKey_;
    std::vector<Menu> openMenus_;          // snapshot while a menu is open
    int menuClientFd_ = -1;                // whose menus they are (-1 = shell)
    std::vector<Rect> menuBarRects_;
    Rect dockRect_;
    std::unordered_map<std::string, DockAnim> dockAnim_;
    std::unordered_map<std::string, std::string> dockLabels_;
    std::unordered_map<std::string, Rect> dockIcons_;         // app id -> icon rect on the dock surface
    std::unordered_map<uint32_t, Rect> iconRectsSent_;        // toplevel id -> what the compositor knows
    void sendDockIconRects();
    // minimised windows: a tile each between Downloads and the Trash, in the order they went,
    // showing the picture the compositor saved as they went (unless dock.minimizeToApp)
    struct MinWin { uint32_t id = 0; std::string app, pic; };
    std::vector<MinWin> minWins_;
    std::unordered_map<uint32_t, Rect> minTiles_;   // toplevel id -> its tile on the dock surface
    Rect nextMinTile_;                              // where the next one's tile appears (the genie's target)
    void syncMinimized();
    std::string claimMinPicture(const std::string& app);
    void dropMinPicture(const std::string& path);
    bool trashFull_ = false;
    float trashChecked_ = -10;
    std::string dockMenuFor_;
    bool dockMenuAlt_ = false;   // a Dock menu built with ⌥ (Alt) held: its Option items (rebuilt as ⌥ changes)
    bool menuAlt_ = false;       // the menu bar's open menu shows its Option items (⌥ held)
    float dockMenuX_ = 0, dockMenuY_ = 0;
    std::vector<MenuEntry> dockMenu_;
    std::vector<std::function<void()>> dockMenuFns_;
    bool mouseInDock_ = false;
    float dockHoverX_ = 0;
    // Dock behaviour
    float dockHide_ = 0, dockHideTarget_ = 0, dockLastInside_ = -10;   // auto-hide slide (0 shown .. 1 hidden)
    bool dockTouched_ = false;                                         // Smart Hide: a window touches the Dock
    float dockSmartX_ = 0, dockSmartW_ = 0;                            // unhidden Dock span, for Smart Hide probe
    float smartProbeAt_ = -10;
    std::vector<unsigned char> wallBand_;                              // bottom wallpaper RGBA band for Smart Hide diff
    int wallBandW_ = 0, wallBandH_ = 0, wallBandPy0_ = 0;
    std::vector<Rect> dockPinRects_;                                  // icon frames, for drag reordering
    std::string dockPressHit_;
    float dockPressX_ = 0, dockPressY_ = 0;
    bool dockDragging_ = false;
    int dockDragPin_ = -1;
    std::string dockTipFor_;
    float dockTipAt_ = -1;

    // Dock popovers (dockpop.cpp)
    // the window picker: resting on an app's icon while it has several windows lists them above it
    struct DockWin { std::string title; bool active = false, minimized = false; std::function<void()> pick; };
    std::vector<DockWin> dockWindows(const std::string& hit);
    std::string wpFor_;                  // the Dock item whose picker is open ("" = none)
    std::string wpShown_;                // the one drawn (stays while it fades out)
    std::string wpCandidate_;            // resting on an item with several windows, since wpSince_
    float wpSince_ = 0, wpLeftAt_ = -1;  // the pointer left the icon and the picker at (-1: it is on them)
    Rect wpRect_, wpBridge_;             // the picker, and the gap between it and the icon (screen)
    std::vector<DockWin> wpWins_;
    sphere::motion::Tween wpTw_;
    void updateWindowPicker();
    void drawWindowPicker();
    // Downloads as a List stack: newest first, zooming out of the icon
    // theme: the icon set's file for its kind ("file pdf", "archive"); icon: the icon theme's, else
    struct DlEntry {
        std::string path, name, icon;
        bool dir = false, image = false;
        std::string theme;
        bool link = false;
    };
    bool dlOpen_ = false;
    std::vector<DlEntry> dlItems_;
    size_t dlTotal_ = 0;
    Rect dlRect_;
    sphere::motion::Tween dlTw_;
    double dlOpenedAt_ = 0;
    void openDownloads();
    void closeDownloads();
    void drawDownloads();
    void downloadsClick(const std::string& h);

    bool ccOpen_ = false;
    float ccAppear_ = 0;
    // Now Playing (media.cpp): the MPRIS player shown in Control Center
    struct Media {
        bool have = false, playing = false, canNext = false, canPrev = false, canPlay = true;
        std::string bus, title, artist, art, app, desktop, icon;   // art: a local picture file ("" = none)
        int sources = 0;                                          // players with something to show
        float checkAt = -1;                                       // look again then (after a button)
    } ccMedia_;
    std::string mediaLastPlaying_;   // the player that played last: it wins when several are paused
    float mediaPollAt_ = 0;
    bool refreshMedia();             // true if what is shown changed
    void mediaControl(const char* method);
    int ccDrag_ = -1;
    Rect ccSlider_[2];
    // Control Center's detail view ("sound": the outputs, from ALSA), "" = the grid
    std::string ccDetail_;
    std::string ccDetailShown_;   // the view (grid "" / a detail) drawn last, and since when (its entrance)
    double ccDetailAt_ = -10;
    std::vector<std::function<void()>> ccOutFns_, ccInFns_;   // the output / input rows' picks
    void pickAlsaOutput(const sphere::sys::AlsaOutput& o);
    void pickAlsaInput(const sphere::sys::AlsaInput& i);
    bool audioRestored_ = false;
    bool screenCastChecked_ = false;

    bool ncOpen_ = false;
    float ncAppear_ = 0;
    std::vector<Note> history_;
    uint64_t noteUid_ = 0;
    std::set<uint64_t> ncMore_;          // Notification Center: notes opened up to their whole text
    std::set<std::string> ncGroupsOpen_; // groups shown one card each (the rest are stacked)
    // Notification Center motion: where each card is drawn (gliding to its place), how far it has faded in,
    // where it was last frame, and the cards on their way out (✕, Clear)
    std::unordered_map<std::string, float> ncY_, ncFade_;
    std::unordered_map<std::string, Rect> ncLast_;
    struct NcGhost { Note n; Rect r; float t0; std::string stack; size_t count; };
    std::vector<NcGhost> ncGhosts_;
    void ncLeave(const std::function<bool(const Note&)>& which);
    Alert alert_;
    std::deque<Alert> alertQueue_;   // waiting their turn (an app's dialog while another is up)
    void askDialog(Client& c, const sphere::Msg& m);
    void answerDialog(int index);
    void nextAlert();
    float alertAppear_ = 0;
    AuthPrompt auth_;
    float authAppear_ = 0;
    struct PolkitAgent;
    std::shared_ptr<PolkitAgent> polkit_;

    bool mcOpen_ = false;
    float mcAppear_ = 0;
    uint64_t snapSeq_ = 0;

    // panels appear / go on wall-clock tweens (motion.h): easeInOut in, easeIn out
    // keyboard layouts (velocity-compositor publishes them): code ("us", "th") and name
    std::vector<std::pair<std::string, std::string>> inputLayouts_;
    int inputLayout_ = -1;
    float layoutChecked_ = -10;
    long long layoutStamp_ = -1;
    void refreshInputLayouts();
    // the compositor's desktops ($XDG_RUNTIME_DIR/velocity-compositor-<socket>.spaces, spaces.cpp):
    // the menu bar shows which one is shown once there are two or more
    struct DesktopInfo {
        std::string name;
        int windows = 0;
    };
    std::vector<DesktopInfo> desktops_;
    int desktop_ = 0;
    bool desktopAll_ = false;   // the window in front is on every desktop
    long long desktopsStamp_ = -1;
    void refreshDesktops();
    void setInputLayout(int index);
    std::string layoutBadge(int index) const;
    // the input source switcher: a glass card in the middle of the screen with every layout, the
    // accent sliding from the one that was on to the one now on; held a moment, then gone
    struct { float at = -10; int from = -1, to = -1; } layoutHud_;
    static constexpr float kLayoutHudHold = 1.1f, kLayoutHudOut = 0.3f;
    void showLayoutHud(int from, int to);
    void drawLayoutHud();
    float flashTime_ = -10;   // screenshot flash
    // kind 0 sound, 1 display
    struct { float at = -10, openAt = -10; int kind = 0; float level = 0, shown = -1; bool muted = false; } hud_;
    static constexpr float kHudHold = 1.5f;
    sphere::motion::Tween ccTw_, lpTw_, mcTw_, ncTw_, alertTw_, authTw_;
    float tweenTo(sphere::motion::Tween& tw, bool open, float durIn, float durOut) {
        tw.go(open ? 1.f : 0.f, durIn, durOut);
        if (tw.running()) animating_ = true;
        return tw.value();
    }
    // blurs a panel's pixels by `amount` when it goes out of scope (set r once the panel is laid out)
    struct BlurFx {
        Shell* s;
        float amount;
        Rect r{};
        float rad = 0;
        ~BlurFx() {
            if (amount > 0.01f && r.w > 0) s->R().blurShape(r, rad, amount * 0.85f);
        }
    };
    bool lpOpen_ = false;
    float lpAppear_ = 0, lpScroll_ = 0, lpMaxScroll_ = 0, lpCaretT0_ = 0;
    bool lpAll_ = false;   // the whole query is selected (⌘A)
    // Spotlight's and Launchpad's search fields (typing goes on at the end): ⌘A / ⌘C / ⌘X / ⌘V and typing
    // over a selected query; true if it took `e`. changed() runs after the text changed (a paste: when it comes)
    bool searchFieldKey(std::string& q, bool& all, const platform::InputEvent& e, std::function<void()> changed);
    // their right-click menu: Cut, Copy, Paste, Select All
    void openFieldMenu(std::string& q, bool& all, float x, float y, std::function<void()> changed);
    bool lpCaretOn_ = false;
    std::string lpQuery_;
    std::set<int> lpMore_;
    int lpSel_ = 0;
    Rect lpPanel_;

    std::string noteTitle_, noteBody_, noteFile_;
    int noteIcon_ = 0;
    bool noteClipPic_ = false;   // the banner's picture: the clipboard's newest (a screenshot copied, not saved)
    float noteTime_ = -100;
    Rect noteRect_;
    bool noteExpanded_ = false, noteClosing_ = false;   // the banner opened up / going after its ✕
    sphere::motion::Tween noteExpTw_;

    std::string clockText_, lastClickId_;
    float lastClickTime_ = -10, lastFrame_ = 0, frameDt_ = 0.016f;
    bool animating_ = false;
    std::chrono::steady_clock::time_point t0_ = std::chrono::steady_clock::now();

    // headless testing
    std::string shotPath_;
    int shotFrames_ = -1, frameCount_ = 0;
    bool wallpaperOnly_ = false;
    std::vector<platform::InputEvent> script_;
};

// other apps' windows (menubar.cpp): one of Velocity OS's own apps; the Dock pin an app's window goes with
bool isSphereToplevel(const platform::ForeignToplevel& t);
std::string pinnedAliasForForeign(const std::string& appId);

} // namespace shell
