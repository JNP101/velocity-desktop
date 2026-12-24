// velocity-compositor: the Velocity OS Wayland compositor (wlroots 0.19, scene graph).
// Milestone 1/2 of docs/compositor-plan.md: windows, layer-shell for velocity-shell, input,
// the protocols the shell and tools use, and window frames (traffic lights) for apps that
// let the compositor draw their titlebar.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <chrono>
#include <functional>
#include <list>
#include <map>
#include <string>
#include <vector>
#include <unistd.h>
#include "wlr.h"

namespace sc {

// A wl_listener that runs a lambda; removed when it goes out of scope.
struct Hook {
    wl_listener l{};
    std::function<void(void*)> fn;
    Hook() {
        wl_list_init(&l.link);
        l.notify = [](wl_listener* l, void* d) { reinterpret_cast<Hook*>(l)->fn(d); };
    }
    Hook(const Hook&) = delete;
    Hook& operator=(const Hook&) = delete;
    ~Hook() { off(); }
    void on(wl_signal* s, std::function<void(void*)> f) {
        off();
        fn = std::move(f);
        wl_signal_add(s, &l);
    }
    // runs before the listeners already there (e.g. before wlr_scene hides a surface on unmap)
    void onFirst(wl_signal* s, std::function<void(void*)> f) {
        off();
        fn = std::move(f);
        wl_list_insert(&s->listener_list, &l.link);
    }
    void off() {
        wl_list_remove(&l.link);
        wl_list_init(&l.link);
    }
};

struct Server;
struct LockState;
struct View;
struct BlurSurf;
struct BlurGL;
struct Anim;
struct Overview;
struct Gestures;
struct Shot;
struct Recording;
struct FullBar;
struct Spaces;
struct ScreenChooser;
struct Lineup;
struct Tiling;
struct ZoomMenu;

// scene nodes point back at what they belong to (node->data)
enum class Kind { View, Layer, Deco, Unmanaged };
struct Tagged { Kind kind; };

struct Output {
    Server* s;
    wlr_output* out;
    wlr_scene_output* so = nullptr;
    wlr_box full{}, usable{};                // layout coordinates, as of the last arrangeLayers
    bool builtin = false;                    // a laptop panel (eDP / LVDS / DSI)
    // Screen mode Mirror (screenmode.cpp): on but out of the layout (no wl_output for clients, no windows),
    // its scene output over the main display's area, scaled to fit; the pointer drawn by mirrorCursor
    bool mirroring = false;
    wlr_output_cursor* mirrorCursor = nullptr;
    std::string mirrorCursorKey;             // the image it has
    // a screen that comes on: black over its desktop (under the windows) until its wallpaper is up,
    // then fading away (output.cpp tickScreenCovers)
    wlr_scene_rect* cover = nullptr;
    double coverAt = 0, coverFade = -1;      // when it came; when the fade starts (-1: still waiting)
    // started out of the boot splash: the splash's own picture (black, the logo where Plymouth drew it)
    // over everything until the wallpaper or the login screen is up, then fading away (output.cpp)
    wlr_scene_tree* boot = nullptr;
    wlr_scene_rect* bootBg = nullptr;
    wlr_scene_buffer* bootLogo = nullptr;
    double bootFade = -1;
    void bootCover();                        // makes it (once), or puts it where the screen is now
    Hook frame, requestState, destroy, soDestroy;
    bool active() const;                     // enabled and in the layout
    bool configure(bool enable);             // on (displays.conf's mode, scale, rotation) or off; not placed
    void place(bool hasPos, int x, int y);   // into the layout (and a scene output for it)
    Output(Server* s, wlr_output* o);
    ~Output();
};

struct LayerSurf : Tagged {
    Server* s;
    wlr_layer_surface_v1* ls;
    wlr_scene_layer_surface_v1* scene = nullptr;   // null: refused in the constructor (no screen for it)
    wlr_scene_tree* popups = nullptr;               // its popups, above every layer
    bool mapped = false;
    bool borrowed = false;      // the menu bar, lent to a full-screen window (deco.cpp FullBar)
    bool autoOutput = false;    // the client named no screen: it lives on the main display (and follows it)
    Hook map, unmap, commit, destroy, newPopup;
    LayerSurf(Server* s, wlr_layer_surface_v1* ls);
    ~LayerSurf();
};

// ~/.config/velocityos/displays.conf (System Settings > Displays, velocity-displays): one line per connector,
//   HDMI-A-1 mode=2560x1440@144 scale=1.25 transform=normal pos=1440,0 main=yes enabled=yes
struct DisplayPrefs {
    int w = 0, h = 0, hz = 0;
    double scale = 0;
    int transform = -1;
    bool hasPos = false;
    int x = 0, y = 0;
    bool enabled = true, main = false;
};

// ---- window frame (deco.cpp)
// Apps that draw their own titlebar buttons (Electron: Claude, ...) get the traffic lights drawn over
// theirs, from a rule: window-rules in ~/.config/velocityos or $PREFIX/share/velocityos.
struct CsdRule {
    std::string appId;
    std::vector<wlr_box> covers;             // window-local areas of the app's own buttons, painted over
    double lightX = 20, lightY = 14;         // first light's centre
    int sampleX = -1, sampleY = -1;          // the titlebar colour is read from the app's pixels here
    uint32_t bg = 0;
    bool hasBg = false;
};

struct Deco : Tagged {
    View* v = nullptr;
    wlr_scene_tree* tree = nullptr;          // shadow + titlebar, below the content
    wlr_scene_buffer* bar = nullptr;
    wlr_scene_buffer* shadow[8] = {};
    wlr_scene_tree* cornerTree = nullptr;
    wlr_scene_buffer* corner[2] = {};   // 0 = bottom-left, 1 = bottom-right (18x18 logical px)
    uint64_t cornerSig = 0;
    int w = 0, fh = 0;                       // drawn for this frame size / state
    bool active = false;
    bool barActive = false, shadowActive = false, shadowMax = false;
    int barHover = -2, barPressed = -2;
    int hover = -1, pressed = -1;            // traffic light under the pointer / held: 0 close 1 min 2 zoom
    float scale = 0;
    std::string title;
    // over an app's own buttons (rule set): drawn above the content
    const CsdRule* rule = nullptr;
    wlr_scene_tree* overTree = nullptr;
    wlr_scene_buffer* over = nullptr;
    uint32_t overBg = 0, overDrawnBg = 1;
    bool overDrawnActive = false;
    int overHover = -2, overPressed = -2;
    float overScale = 0;
    std::chrono::steady_clock::time_point lastSample{};
    void create(View* view);
    void raiseOver();                        // keep the overlay above the app's surface
    void update();                           // redraw if size / state / title changed
    void destroy();
    int buttonAt(double lx, double ly) const; // -1 or the light at that frame-local point
    bool lightCentre(int i, double* lx, double* ly) const;   // light i's centre, frame-local (false: none)
};

struct View : Tagged {
    Server* s;
    wlr_xdg_toplevel* xdg = nullptr;
    wlr_xwayland_surface* xw = nullptr;
    wlr_scene_tree* tree = nullptr;          // at the frame's top-left (titlebar included)
    wlr_scene_tree* content = nullptr;
    Deco deco;
    bool ssd = false;                        // the compositor draws the titlebar
    wlr_xdg_toplevel_decoration_v1* xdgDeco = nullptr;
    wlr_server_decoration* kdeDeco = nullptr; // KDE server-decoration (GTK 3 windows without a headerbar)
    int x = 0, y = 0;                        // frame top-left, layout coordinates
    bool mapped = false, maximized = false, fullscreen = false, minimized = false, placed = false;
    wlr_box restore{};                       // content box before zoom / full screen
    wlr_box preTile{};                       // content box before Move & Resize placed it (winmenu.cpp)
    bool tilePlaced = false;                 // ... and it is still where it was put
    wlr_foreign_toplevel_handle_v1* ftl = nullptr;
    Output* lastOutput = nullptr;
    Hook map, unmap, commit, destroy, reqMove, reqResize, reqMax, reqFull, reqMin, setTitle, setAppId,
        newPopup, decoMode, decoDestroy, kdeMode, kdeDestroy;
    Hook xAssociate, xDissociate, xConfigure, xActivate, xClose, xSetClass, xSetDecorations, xSetGeometry;
    Hook fActivate, fClose, fMin, fMax, fFull, fDestroy, fRect;
    // anim.cpp
    bool pendingOpen = false;                // mapped, hidden until its open animation starts
    double mappedAt = 0;
    wlr_box requested{};                     // last content box asked for (setContent)
    wlr_box icon{};                          // its Dock icon (foreign-toplevel set_rectangle), layout coords
    wlr_box outBox{};                        // the work area of the screen it was last on (rescue after unplug)
    std::string home;                        // the screen it was moved off when that went away (connector
                                             // name): it goes back when that screen comes back
    // spaces.cpp: the desktop it is on (allSpaces: on every one)
    int space = 0;
    bool allSpaces = false;
    bool onSpace() const;                    // on the desktop shown now
    bool shown() const { return mapped && !minimized && onSpace(); }
    // lineup.cpp: put aside in the line on the left (hidden; shown() still counts it: Mission Control,
    // Alt-Tab and focusing reach it, and bring it out)
    bool shelved = false;
    unsigned commits = 0;                    // its surface's commits so far (Lineup's live pictures)

    wlr_surface* surface() const;
    std::string title() const;
    std::string appId() const;               // its app id, else its program's name (procName)
    std::string procName() const;            // the client process's name (/proc/<pid>/comm), read once
    mutable std::string procName_;
    mutable bool procNameRead_ = false;
    int titleH() const;                      // titlebar height (0 without one)
    wlr_box geo() const;                     // the content's own size (xdg window geometry)
    wlr_box contentBox() const;              // content in layout coordinates
    wlr_box frameBox() const;                // titlebar + content
    void moveTo(int nx, int ny);             // frame top-left
    void setContent(const wlr_box& b);       // ask for this content box (layout coordinates)
    void setActivated(bool on);
    void setMaximized(bool on, bool animate = true);
    void snapTile(const std::string& where);
    void setFullscreen(bool on, bool animate = true);
    void setMinimized(bool on);
    void close();
    void updateForeign();
    void updateOutput();
    // the foreign-toplevel output it is shown on: its screen while on the desktop shown, none while on
    // another (the shell's menu bars go by it: each screen's shows the app in front there)
    void syncForeignOutput();
    void place();
    void sync();                             // content position + frame after a commit
    void onMap();
    void onUnmap();
};

struct Unmanaged : Tagged {                  // X11 override-redirect windows (menus, tooltips)
    Server* s;
    wlr_xwayland_surface* xw;
    wlr_scene_tree* tree = nullptr;
    Hook associate, dissociate, map, unmap, configure, setGeometry, destroy;
    Unmanaged(Server* s, wlr_xwayland_surface* xw);
    ~Unmanaged();
};

struct Keyboard {
    Server* s;
    wlr_keyboard* kb;
    Hook modifiers, key, destroy;
    bool own = false;   // a real keyboard with the session's layouts (not a virtual one)
};

struct Binding {
    uint32_t mods = 0;
    xkb_keysym_t sym = 0;
    bool onRelease = false;
    std::string action, arg;
};

enum class CursorMode { Passthrough, Move, Resize, DecoButton };

struct Server {
    wl_display* dpy;
    wl_event_loop* loop;
    wlr_backend* backend;
    wlr_session* session = nullptr;
    // Ctrl+Alt+F1-F12 switch VTs; not when the text console is kept off the screen (main.cpp)
    bool vtSwitch = true;
    wlr_renderer* renderer = nullptr;
    wlr_allocator* allocator;
    wlr_compositor* compositor;
    wlr_scene* scene;
    wlr_scene_output_layout* sceneLayout;
    wlr_output_layout* layout;
    // stacking, bottom to top
    // (lScreenIn: screens that came on, fading in from black under the windows)
    wlr_scene_tree *lBackground, *lBottom, *lScreenIn, *lViews, *lAnim, *lOverview, *lTop, *lFull, *lFullBar, *lOverlay,
        *lPopups, *lUnmanaged, *lDrag, *lBoot;
    std::list<Output*> outputs;
    std::list<View*> views;                  // front = top
    std::list<LayerSurf*> layers;

    wlr_xdg_shell* xdgShell;
    wlr_layer_shell_v1* layerShell;
    wlr_xdg_decoration_manager_v1* xdgDecoMgr;
    wlr_server_decoration_manager* kdeDecoMgr;
    wlr_foreign_toplevel_manager_v1* ftlMgr;
    wlr_xdg_activation_v1* activation;
    wlr_output_manager_v1* outputMgr;
    wlr_idle_notifier_v1* idle;
    wlr_idle_inhibit_manager_v1* idleInhibit;
    wlr_cursor_shape_manager_v1* cursorShape;
    wlr_gamma_control_manager_v1* gamma;
    int nightTemp = 6500;   // Night Shift colour temperature (6500 = off, 1700..6499 = warm)
    void setNightShift(int kelvin);
    void applyNightShift(Output* o);
    wlr_relative_pointer_manager_v1* relPointer;
    wlr_xwayland* xwayland = nullptr;

    wlr_seat* seat;
    wlr_cursor* cursor;
    wlr_xcursor_manager* xcursor;
    std::list<Keyboard*> keyboards;
    CursorMode mode = CursorMode::Passthrough;
    View* grabView = nullptr;
    double grabX = 0, grabY = 0;
    wlr_box grabBox{};
    uint32_t resizeEdges = 0;
    std::string cursorName;
    LayerSurf* layerFocus = nullptr;          // a layer surface that holds the keyboard
    View* focused = nullptr;
    bool superAlone = false;
    uint32_t lastClickMs = 0;
    uint32_t dblClickMs = 400;
    View* lastClickView = nullptr;
    std::string titlebarDblAction = "minimize";
    std::vector<Binding> bindings;
    bool dark = true;
    std::vector<CsdRule> csdRules;
    void loadRules();
    const CsdRule* ruleFor(const std::string& appId) const;

    Hook newOutput, newXdgToplevel, newXdgPopup, newLayer, newInput, newXdgDeco, outApply, outTest, layoutChange,
        reqActivate, reqCursor, reqSetSel, reqSetPrimary, reqStartDrag, startDrag, dragIconGone, cursorMotion,
            cursorMotionAbs,
        cursorButton, cursorAxis, cursorFrame, reqShape, newVKeyboard, newVPointer, setGamma, newInhibitor, xReady,
            xNewSurface, newKdeDeco;
    int inhibitors = 0;

    // blur.cpp: ext-background-effect-v1, a blurred copy of what is behind a surface
    std::list<BlurSurf*> blurs;
    std::vector<wl_resource*> blurManagers;   // bound managers: told when blur goes away (lite)
    bool blurForced = false;                  // VELOCITY_GRAPHICS=full: never turned off for speed
    float blurBudgetMs = 8;                   // VELOCITY_BLUR_BUDGET_MS: a frame's blur may cost this
    std::vector<float> blurCost;              // recent measured frames (ms)
    int blurFrames = 0;
    std::string gpuName, gpuDriver;           // GL_RENDERER, GL_VERSION
    // frames drawn back to back since (steady seconds): only those are timed. A GPU that idles at low
    // clocks (NVIDIA's PowerMizer, AMD, laptops) is slow for a lone frame - a clock tick on a still
    // desktop - and fast as soon as anything moves; the lone frames say nothing about smoothness.
    double blurRunStart = 0, blurLastFrame = 0;
    std::vector<wlr_texture*> tempTextures;
    BlurGL* blurGL = nullptr;
    float blurSigma = 14;                     // logical px
    float blurBaseSigma = -1;                 // as started (VELOCITY_BLUR_SIGMA); blurSigma is it * the glass's scale
    void setDark(bool d);                     // the control fifo's "appearance dark|light" (the shell, as it changes)
    void setBlurScale(float k);               // the control fifo's "blur-scale K" (the shell: Appearance's glass)
    float blurSaturation = 1.6f;
    void setupBlur();
    void updateBlur();
    void updateRoundedCorners();

    // anim.cpp: window animations on snapshots (wlr_scene cannot scale a live tree)
    std::list<Anim*> anims;
    void tickAnims();
    void animOpen(View* v);                  // from onMap: shown on the next frame, growing in
    void animClose(View* v);                 // from onUnmap, before the tree goes
    void animZoom(View* v, const wlr_box& fromFrame, const wlr_box& toFrame);
    // to another screen: a longer glide (above the Dock when it is full screen); from a screen that is
    // gone (nowhere to glide from), growing in where it lands
    void animScreenMove(View* v, const wlr_box& fromFrame, const wlr_box& toFrame, bool fromGone);
    void shiftAnims(View* v, int dx, int dy);   // its screen moved in the layout: its animation goes along
    // into / out of full screen: slower, above the menu bar, the desktop going dark behind it
    void animFullscreen(View* v, const wlr_box& fromFrame, const wlr_box& toFrame, bool on);
    void animMinimize(View* v, bool on);     // genie into / out of its Dock icon
    // the window as the Dock shows it while minimised: <minimizedDir>/<seq>-<app id>.png
    std::string minimizedDir;
    void saveMinimizedPicture(View* v);
    void endAnims(View* v, bool reveal);     // stop v's animations now
    bool animating(View* v) const;

    // the window's frame (titlebar + content, no shadow) as a new buffer at the screen's scale,
    // at most maxSide pixels a side (0: full size); null if it has nothing drawn
    wlr_buffer* framePicture(View* v, int maxSide, int* bw = nullptr, int* bh = nullptr);

    // deco.cpp: a full-screen window's menu bar and titlebar slide down while the pointer is at the
    // top edge of its screen; the titlebar's green light leaves full screen
    FullBar* fb = nullptr;
    bool fullBarMotion(Tagged* hit);         // true: the pointer is over that titlebar (used up)
    bool fullBarButton(bool press);          // true: the click was the titlebar's
    void tickFullBar();
    void fullBarForget(View* v);             // v left full screen, was hidden or went away
    void fullBarForget(LayerSurf* l);        // the borrowed menu bar went away

    // winmenu.cpp: the pointer resting on a window's green light shows a popover of where to put the
    // window (halves, quarters, fill, centre, side by side with the window behind it, full screen,
    // another screen). The lights the compositor draws say so themselves; Velocity OS apps draw their
    // own and say so on the control fifo ("zoom-hover PID X Y": the light's centre, window-local).
    ZoomMenu* zm = nullptr;
    void zoomMenuCancelPending();
    bool zoomMenuOpen() const;
    void zoomHover(View* v, double cx, double cy);   // the pointer came onto v's green light (layout coords)
    bool zoomMenuMotion();                   // true: the pointer is over the popover (used up)
    bool zoomMenuButton(bool press);         // true: the click was the popover's
    bool zoomMenuKey(xkb_keysym_t sym);      // Escape closes it
    void zoomMenuForget(View* v);
    void zoomMenuLine(const char* line);     // the control fifo's "zoom-hover PID X Y"
    void placeView(View* v, const std::string& where);   // left, right, top-left..., fill, center, restore

    // overview.cpp: Mission Control (every window side by side) and the window switcher (Alt-Tab)
    Overview* ov = nullptr;
    void missionControl(int want);           // -1 toggle, 0 leave, 1 enter
    void switcher(bool backward, bool held = false);   // Alt-Tab: show it, or step to the next / previous window
                                             // (held: a trackpad swipe keeps it up, not Alt; switcherDone picks)
    void switcherDone(bool apply);           // the held switcher: bring the picked window forward (or not)
    // three fingers up: Mission Control follows them (0..1), then opens the rest of the way or goes back
    bool missionFollowBegin();               // false: it was open already (or the switcher is)
    void missionFollow(float p);
    void missionFollowEnd(bool open);
    bool overviewKey(uint32_t mods, xkb_keysym_t sym, bool pressed);   // true: the key is used up
    void overviewModifiers(uint32_t mods);   // the switcher picks its window when Alt goes up
    bool overviewMotion();                   // true: the pointer is the overview's
    bool overviewButton(bool press);
    void tickOverview();
    void overviewForget(View* v);            // v unmapped or went away
    void overviewMapped(View* v);            // a new window: Mission Control steps aside
    void overviewScreensChanged();           // a screen came, went or moved: leave it

    // spaces.cpp: desktops (workspaces). Each window is on one (or on all); one is shown at a time on
    // every screen. Switching slides the screens' windows sideways (pictures, clipped to their screen),
    // four fingers follow it, a capsule under the menu bar says which desktop it is. Names and the count
    // are kept in ~/.config/velocityos/spaces.conf; the shell reads $XDG_RUNTIME_DIR/velocity-compositor-
    // <socket>.spaces ("current count", then "name<TAB>windows" per desktop).
    int space = 0;                           // the desktop shown
    Spaces* sp = nullptr;
    std::string spacesFile;
    void setupSpaces();
    int spaceCount() const;
    std::string spaceName(int i) const;      // its name, or "Desktop N"
    int spaceWindows(int i) const;
    void switchSpace(int to, bool animate = true);
    void spaceStep(int dir);                 // -1 / +1: the one before / after (a bounce at the ends)
    int addSpace();                          // a new one at the end: its index
    void removeSpace(int i);                 // its windows go to the one before it
    void renameSpace(int i, const std::string& name);
    void moveSpace(int from, int to);        // reorder
    void moveToSpace(View* v, int to, bool follow);
    void showSpace();                        // the windows of the shown desktop, the others hidden (no slide)
    bool spaceFollowBegin();                 // four fingers sideways: the slide follows them
    void spaceFollow(double dx);
    void spaceFollowEnd(bool cancelled, double speed);
    void tickSpaces();
    void spacesSettle();                     // a slide ends now (Mission Control opens)
    void spacesForget(View* v);
    void spacesChanged();                    // count, names or windows changed: saved, published
    void spaceLine(const char* line);        // the control fifo's "space ..."
    // the desktop as it looks on screen o: wallpaper and its windows, dw x dh pixels
    wlr_buffer* spacePicture(int i, Output* o, int dw, int dh);

    // screenshot.cpp: Super-Shift-3 / 4 / 5 (screen, a portion or a window; the bar)
    Shot* shot = nullptr;
    void screenshot(const std::string& how);   // "screen", "area", "window", "" (the bar)
    bool shotKey(uint32_t mods, xkb_keysym_t sym, bool pressed);   // true: the key is used up
    bool shotMotion();                       // true: the pointer is the screenshot's
    bool shotButton(bool press);
    void shotForget(View* v);
    void shotScreensChanged();

    // record.cpp: screen recordings (the screenshot bar's Record, the control fifo's "record ...")
    Recording* rec = nullptr;
    void recordStart(const wlr_box& box, float scale);   // layout coordinates, pixels per point
    void recordStop();
    void recordLine(const char* line);       // "screen", "area X Y W H", "stop", "toggle"
    void recordScreensChanged();

    // screenmode.cpp: Super+P chooses how several screens are used: the main display only, mirrored,
    // extended (each its own part of the desktop) or the other screens only. Mirror is kept in
    // ~/.config/velocityos/screen-mode and applied again as screens come and go; the others are
    // displays.conf's enabled= (velocity-displays applies them at login too).
    enum class ScreenMode { MainOnly, Mirror, Extend, OthersOnly };
    bool mirrorOn = false;
    ScreenChooser* chooser = nullptr;
    wl_event_source* screenModeIdle = nullptr;
    void loadScreenMode();
    void screenModeChooser();                // Super+P: show it (again: the next choice)
    void setScreenMode(ScreenMode m);
    ScreenMode screenMode();                 // what the screens are doing now
    void screenModeSoon();                   // after this event: mirroring set up again (screens came / went)
    void syncMirrors();                      // the mirrors follow the main display's size and place
    void mirrorCursors();                    // the pointer on the mirrors
    Output* homeOutput();                    // the main display even while it is off (OthersOnly)
    bool chooserKey(uint32_t mods, xkb_keysym_t sym, bool pressed);   // true: the key is used up
    bool chooserMotion();
    bool chooserButton(bool press);
    void chooserScreenGone(Output* o);
    void screenModeLine(const char* line);   // the control fifo's "screen-mode [main|mirror|extend|others]"
    // the pointer's picture, for the mirrors: an xcursor name, or a client's surface (null: hidden)
    std::string cursorXName = "default";
    wlr_surface* cursorSurf = nullptr;
    int32_t cursorHotX = 0, cursorHotY = 0;
    Hook cursorSurfGone;
    void cursorImageSet(const char* shape, wlr_surface* surf, int32_t hx, int32_t hy);

    // lineup.cpp: Lineup, one app in the middle of each screen and the others' windows as live cards in a
    // line down the left edge, turned in perspective (a click brings that app forward, the cards fly).
    // Kept in ~/.config/velocityos/lineup.
    Lineup* lu = nullptr;
    void loadLineup();
    bool lineupOn() const;
    void setLineup(int want);                // -1 toggle, 0 off, 1 on
    void lineupSoon();                       // after this event: who is in front, who in the line
    void lineupArrange();
    void tickLineup();                       // each frame: the cards move, land and are drawn
    bool lineupMotion();                     // true: the pointer is over a picture of the line
    bool lineupButton(bool press);
    void lineupForget(View* v);
    void lineupScreenGone(Output* o);
    void lineupLine(const char* arg);        // the control fifo's "lineup [on|off|toggle]"
    // tiling.cpp (experimental): every window on every screen and desktop in a tile, side by side. Kept in
    // ~/.config/velocityos/tiling; not with Lineup.
    Tiling* tl = nullptr;
    void loadTiling();
    bool tilingOn() const;
    void setTiling(int want);                // -1 toggle, 0 off, 1 on
    void tilingLine(const char* arg);        // the control fifo's "tiling [on|off|toggle]"
    bool tileable(View* v) const;            // it would be tiled (shown, not zoomed, floated, a dialog...)
    bool tiled(View* v) const;               // ... and it is
    void tilingSoon();                       // after this event: the tiles again
    void tilingArrange(bool animate);
    bool tilingPlan(View* v, wlr_box* frame); // a window about to open: the tile it will get
    void tilingPlace(View* v);               // ... it opened
    void tilingForget(View* v);
    void tilingMoved(View* v);               // a tiled window dropped after a move: swapped with the one under it
    bool tilingResize(View* v);              // resizing a tiled window: the main window's share (true: handled)
    bool tilingAction(const std::string& a, View* v);   // tile-float, tile-main, snap-left / -right

    // main.cpp
    void spawn(const std::string& cmd);
    // graphics: "full" (GLES2 + blur) or "lite" (GLES2 over EGL, or whatever wlroots could start,
    // no backdrop blur, no motion blur), for GPUs that can't keep up. VELOCITY_GRAPHICS=auto|full|lite;
    // auto probes the GPU at start and watches what blur costs (blur.cpp). Clients learn it from
    // VELOCITY_GRAPHICS in their environment (started after the probe) and, when it changes while they run,
    // from ext-background-effect's capabilities going to none.
    bool lite = false;
    std::string liteWhy;
    std::string graphicsWant = "auto";       // auto | full | lite (VELOCITY_GRAPHICS, System Settings)
    std::string hardwareWhy;                 // auto would be lite for this reason ("" = it measures)
    void chooseGraphics();
    // at run time too: blur off, clients told; measured: remembered for the next login (graphics-lite)
    void goLite(const std::string& why, bool measured = true);
    bool goFull();                           // blur on again (GLES2 renderer only), clients told
    bool initBlurGL();
    // src (w x h, all of it) blurred with a Gaussian of sigma src pixels, into a new w x h buffer
    // (the glass's shaders); nullptr without them
    wlr_buffer* blurredCopy(wlr_buffer* src, int w, int h, float sigma, float saturation = 1.f);
    // "graphics auto|full|lite|measure" on the control fifo (System Settings > Displays): at once
    void setGraphics(const std::string& want);
    // $XDG_RUNTIME_DIR/velocity-compositor-<socket>.graphics, for System Settings: mode, choice, why,
    // GPU, driver, renderer, the blur's median cost
    std::string graphicsFile;
    void publishGraphics();
    // output.cpp: several screens. The main display holds the menu bar and the Dock (layer surfaces
    // that name no screen); windows of a screen that goes away or is turned off move to it.
    void setupOutputs();
    void arrangeLayers(Output* o);
    void arrangeAll();
    void updateOutputConfig();
    void outputsChanged();                   // after the layout changed: windows follow / are rescued
    Output* outputAt(double lx, double ly);
    Output* primaryOutput();                 // the screen under the pointer (new windows open there)
    Output* mainOutput();                    // the main display (displays.conf main=yes, else built-in, else first)
    Output* outputNear(Output* from, int dir);   // dir 0 left, 1 right, 2 up, 3 down, 4 next (cycles)
    void moveToOutput(View* v, Output* to);
    void tickScreenCovers();                 // each frame: screens that came on fade in from black
    // Plymouth was still up when the compositor started (it lets go of the display for us, its picture
    // stays): the screens start as it left them and the pointer stays hidden until the desktop is there
    bool bootHandoff = false;
    double bootSince = 0;
    void bootHandoffDone();
    void windowsHomeSoon();                  // once the layout has settled: windows back onto their screens
    wl_event_source* homeIdle = nullptr;
    std::map<std::string, DisplayPrefs> displayPrefs;
    std::string mainName;                    // connector of the main display ("" = automatic)
    void loadDisplayPrefs();
    float maxScale();
    // lock.cpp: ext-session-lock-v1. While locked, an opaque cover over every screen (lLock, over all the
    // other layers) with the lock client's surfaces on it, which alone get the keyboard and the pointer
    bool locked = false;
    wlr_scene_tree* lLock = nullptr;
    struct LockState* lockState = nullptr;
    void setupLock();
    void setupSecurity();   // security.cpp: sandboxed apps don't see the privileged protocols
    bool lockOwns(wlr_surface* surf) const;   // one of the lock client's surfaces (or a subsurface of one)
    void lockCovers();                       // after the screens changed
    void lockFocus();
    void lockMotion(uint32_t timeMs);
    void lockStartClient();                  // the lock client went away while locked: start it again
    // view.cpp
    void setupShell();
    void focusView(View* v, bool raise = true);
    void focusTop();
    void focusLayer(LayerSurf* l);
    View* viewFor(wlr_surface* surface);
    void cycle(bool backward);
    // input.cpp
    void setupInput();
    void loadBindings(const std::string& path);
    // overAll: only what works over everything
    bool runBinding(uint32_t mods, xkb_keysym_t sym, bool release, bool overAll = false);
    // keyboard layouts: $XDG_RUNTIME_DIR/velocity-compositor-<socket>.layout says which is active
    // (first line its index, then one "code<TAB>name" line per layout); writing "layout N" or
    // "layout next" to the .ctl FIFO next to it switches (the menu bar's input menu)
    std::string layoutFile, ctlPath;
    int ctlFd = -1, layoutShown = -1;
    void setupControl(const char* socket);   // also sets minimizedDir (emptied)
    void layoutChanged(wlr_keyboard* from);
    void publishLayout(int group);
    void setLayout(int index);   // -1: the next one
    // System Settings changed the layouts: "keymap <layouts>\t<variants>\t<options>" (XKB's comma lists)
    void setKeymap(const std::string& layouts, const std::string& variants, const std::string& options);
    // "key ctrl+shift+z" on the FIFO: that shortcut, typed into the focused window (the menu bar's
    // Edit / View menus for apps that do not export their own)
    void sendShortcut(const std::string& combo);
    // org_kde_kwin_appmenu (appmenu.cpp): apps' dbusmenu addresses, for the shell
    std::string appmenuFile;
    void setupAppmenu();
    void setupCapture();                     // screen sharing: screens drawn upright, windows (capture.cpp)
    void captureMapped(View* v);             // a window to list for sharing (ext-foreign-toplevel-list)
    void captureRetitled(View* v);
    void captureUnmapped(View* v);           // its listing and any sharing of it end
    void runAction(const std::string& action, const std::string& arg);
    void processMotion(uint32_t timeMs);
    // ---- touch screens (input.cpp). Apps that bind wl_touch get the touches; the compositor's own
    // controls (titlebars, window edges, Mission Control, the screenshot bar) and apps without touch get the
    // pointer, moved under the finger and clicked. One finger drives the pointer; more go to touch apps only.
    struct TouchPt {
        int32_t id = 0;
        double lx = 0, ly = 0;   // where it is (layout)
        double ox = 0, oy = 0;   // its surface's origin (layout), as of the touch down
        wlr_surface* surf = nullptr;
        bool emulated = false;   // the pointer's button
    };
    std::vector<TouchPt> touches;
    int32_t touchGrabId = -1;    // the touch moving / resizing a window (an app asked): drives the pointer
    int32_t touchDragId = -1;    // the touch carrying a drag and drop
    int touchDevices = 0;
    bool cursorHidden = false;   // a finger is in use: no arrow until the mouse moves
    void showCursorAgain();
    std::vector<std::unique_ptr<Hook>> touchGone;
    Hook touchDownH, touchUpH, touchMotionH, touchCancelH, touchFrameH;
    // Tablet / Stylus (tablet-v2)
    wlr_tablet_manager_v2* tabletMgr = nullptr;
    wlr_tablet_v2_tablet* tabletV2 = nullptr;
    wlr_tablet_v2_tablet_tool* tabletToolV2 = nullptr;
    wlr_surface* tabletSurf = nullptr;
    bool tabletEmulatedDown = false;
    Hook tabletAxisH, tabletProxH, tabletTipH, tabletBtnH;
    // Auto On-Screen Keyboard (text-input-v3)
    wlr_text_input_manager_v3* textInputMgr = nullptr;
    Hook newTextInputH;
    struct TextInputItem {
        wlr_text_input_v3* ti = nullptr;
        Hook enable, disable, destroy;
    };
    std::vector<std::unique_ptr<TextInputItem>> textInputs;
    bool hasRealKeyboard = false;
    void textInputFocus(wlr_surface* surf);
    void updateOsk(bool want);
    // Hot Corners (0=TL, 1=TR, 2=BL, 3=BR)
    std::string hotCorner[4] = {"", "", "", ""};
    int hotCornerArmed = -1;
    wl_event_source* hotCornerTimer = nullptr;
    void setHotCorners(const char* args);
    void checkHotCorners(double lx, double ly);
    void fireHotCorner(int corner);
    // Native idle screen-off, auto-lock, and auto-sleep
    int idleScreenSec = 0, idleSleepSec = 0;
    bool idleLock = false, screenBlanked = false, sleepFired = false;
    double lastActivity = 0;
    int savedBacklight = -1;
    wl_event_source* idleTimer = nullptr;
    wlr_scene_rect* blankCurtain = nullptr;
    float blankAlpha = 0.f;
    float blankTarget = 0.f;
    float blankFadeFrom = 0.f;
    double blankFadeT0 = -1.0;
    bool blankOffDone = false;
    double blankOffAt = -1.0;
    bool blankPendingSleep = false;
    double wakeAt = -10.0;
    time_t lastWallSec = 0;
    void setIdlePrefs(const char* args);
    void noteActivity();
    void checkIdle();
    void startBlankFade(bool blank, bool thenSleep = false);
    void tickIdleFade();
    // Media key hold-to-repeat & VolUp+VolDown tablet screenshot chord
    wl_event_source* keyRepeatTimer = nullptr;
    uint32_t repeatKeycode = 0;
    std::string repeatAction, repeatArg;
    bool volUpHeld = false, volDownHeld = false;
    void stopKeyRepeat();
    // Green Button Tile Popover
    void openTileMenu(View* v, int bx, int by);
    void closeTileMenu();
    bool tileMenuMotion();
    bool tileMenuButton(bool press);
    bool tileMenuOpen() const;
    // Touch long-press right-click & 3-finger swipe
    wl_event_source* touchLongTimer = nullptr;
    double touchDownX = 0, touchDownY = 0;
    bool lastInputTouch = false;
    bool touchLongFired = false;
    double touch3StartX = 0, touch3StartY = 0;
    bool touch3Fired = false;
    void touchDown(int32_t id, double lx, double ly, uint32_t timeMs);
    void touchMotion(int32_t id, double lx, double ly, uint32_t timeMs);
    void touchUp(int32_t id, uint32_t timeMs);
    void touchCancel(int32_t id, uint32_t timeMs);

    // gesture.cpp: the trackpad's gestures (three fingers and more: Mission Control, the switcher,
    // Launchpad; fewer: the app's) and the pointers' settings (libinput: tap, scrolling, speed...)
    Gestures* gest = nullptr;
    wlr_pointer_gestures_v1* pointerGestures = nullptr;
    void setupGestures();                    // after setupInput (the cursor's events)
    void addPointer(wlr_input_device* dev);  // a mouse or trackpad came: its settings, kept for later changes
    void setPointerPrefs(const char* line);  // the control fifo's "pointer k=v ..." (from the shell)
    void gestureLine(const char* line);      // tests: the control fifo's "gesture ..."
    void gestureSwipeBegin(uint32_t t, uint32_t fingers);
    void gestureSwipeUpdate(uint32_t t, uint32_t fingers, double dx, double dy);
    void gestureSwipeEnd(uint32_t t, bool cancelled);
    void gesturePinchBegin(uint32_t t, uint32_t fingers);
    void gesturePinchUpdate(uint32_t t, double dx, double dy, double scale, double rotation);
    void gesturePinchEnd(uint32_t t, bool cancelled);
    // an app's move / resize from a touch (serial): the touch drives the pointer from now on (true)
    bool touchGrab(wlr_surface* origin, uint32_t serial);
    void beginMove(View* v);
    void beginResize(View* v, uint32_t edges);
    void setCursor(const char* name);
    void pointerRefocus();
    // the same, once the current event is done: a surface appeared or went under a still pointer (a
    // menu's overlay closing) - without it the next click went to the surface that was there before
    void pointerRefocusSoon();
    wl_event_source* refocusIdle = nullptr;
    void dragModifiers(uint32_t mods);   // Option / Shift during a drag: copy or move
    // A layer surface clicked without the keyboard (the Dock): its client is told the modifiers too
    // (wl_keyboard.modifiers, no enter), at the click and as they change after it, so a right-click with
    // ⌥ held opens the Dock's menu with its Option items. Until a click elsewhere.
    wl_client* modsHint = nullptr;
    wl_listener modsHintGone{};
    void hintModifiers(wl_client* to);   // to: the client clicked (nullptr: stop)
    void sendModsHint();
    wlr_scene_tree* dragIcon = nullptr;  // the drag icon on lDrag, while there is one
};

// lite graphics (no motion blur either); set by Server::goLite
extern bool gLiteGraphics;

// scene helpers
struct SceneItem {
    wlr_scene_node* n;
    int x, y, w, h;                          // layout coordinates
};
// blur.cpp: what the scene draws, bottom to top, up to `stop` (rootEvenIfHidden: walk a disabled root)
bool sceneWalk(wlr_scene_node* n, int ox, int oy, wlr_scene_node* stop, std::vector<SceneItem>& out,
               bool rootEvenIfHidden = false);
void sceneRender(Server* s, wlr_render_pass* pass, const std::vector<SceneItem>& items, int ox, int oy, float kx,
                 float ky);
// blur.cpp: leaves the backdrop-blur nodes out of `items` (a picture of a window: the blur there is
// for where the window is now, a still once it moves); the shown ones go to `glass` if given
void withoutBlur(std::vector<SceneItem>& items, std::vector<SceneItem>* glass = nullptr);
bool isBlurNode(wlr_scene_node* n);
// a cached texture of this buffer (sceneRender's) goes now, and with it its lock on the buffer
void forgetTexture(wlr_buffer* buf);
void dropTempTextures(Server* s);           // after the pass that used sceneRender was submitted
const wlr_drm_format* argbFormat(Server* s);
Tagged* tagAt(Server* s, double lx, double ly, wlr_surface** surface, double* sx, double* sy, wlr_scene_node** node);

} // namespace sc
