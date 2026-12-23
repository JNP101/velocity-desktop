#pragma once
// Base class of a Velocity OS app: one client-side-decorated window (squircle
// corners, shadow in transparent margins, traffic lights, window
// frame), Yoga-built content, and the link to velocity-shell for the global
// menu bar, focus, notifications and settings.
#include "gfx/renderer.h"
#include "platform/wayland.h"
#include "sphere/i18n.h"
#include "sphere/textedit.h"
#include "sphere/ipc.h"
#include "sphere/settings.h"
#include "sphere/theme.h"
#include "text/text.h"
#include "ui/layout.h"
#include "sphere/motion.h"

#include <chrono>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sphere {

// ------------------------------------------------------------ app registry
struct AppDesc {
    const char* id;        // "files" -> binary velocity-files, app_id org.velocityos.files
    const char* name;
    int procIcon;          // procedural fallback icon (icon_fs.glsl)
    const char* iconFile;  // icon theme file
};
const std::vector<AppDesc>& knownApps();
const AppDesc* findApp(const std::string& id);
// Starts velocity-<id> (next to this executable, else from $PATH), detached.
// `token` is passed as XDG_ACTIVATION_TOKEN so the new window may take focus.
bool launch(const std::string& id, const std::vector<std::string>& args = {}, const std::string& token = "");

// ------------------------------------------------------------------- menus
struct MenuEntry {
    std::string label, shortcut;
    int action = 0;             // 0 = none
    bool separator = false, disabled = false;
    bool checked = false;       // ✓ in the left gutter (also sent over IPC)
    bool header = false;        // small grey section title (shell menus)
    // shell menus only (not sent over IPC): a round symbol badge on the left
    // (Wi-Fi networks: wifi.1 / wifi.2 / wifi by strength), blue when on,
    // and a small symbol on the right (lock.fill for secured networks)
    std::string icon, trailing;
    bool iconOn = false;
    bool busy = false;          // working on it (joining, connecting): a spinner in the badge, else on the right
    bool keepOpen = false;      // the menu stays open when it is clicked (and shows how it goes)
    // Option (⌥) items (not sent over IPC: the app resends its menus as ⌥ changes):
    // OptAlternate takes the place of the item before it while ⌥ is held; OptOnly is
    // there only while ⌥ is held.
    enum { OptNone, OptAlternate, OptOnly };
    int option = OptNone;
};
// `e` as an Option item (MenuEntry::OptAlternate / OptOnly)
inline MenuEntry optionItem(MenuEntry e, int how = MenuEntry::OptAlternate) { e.option = how; return e; }
// the items as they show with ⌥ held or not
std::vector<MenuEntry> withOption(const std::vector<MenuEntry>& items, bool alt);
struct Menu {
    std::string title;
    std::vector<MenuEntry> items;
};
inline MenuEntry separator() { return {"", "", 0, true}; }

// Encodes menus as IPC fields: title, then per item "label\x1fshortcut\x1faction\x1fflags".
Msg encodeMenus(const std::vector<Menu>& menus);
std::vector<Menu> decodeMenus(const Msg& m, size_t first);

// Actions handled by App itself (apps use ids below 1000).
enum BaseAction { ActAbout = 1000, ActSettings, ActHide, ActQuit, ActMinimize, ActZoom, ActClose, ActFullscreen };

// --------------------------------------------------------------------- App
class App {
public:
    explicit App(const AppDesc& desc, int width, int height);
    // smallest size the window may be resized to (also while it runs)
    void setMinSize(int w, int h);
    // the app sizes its own window (content size; gliding there unless reduce motion is on). Not while
    // it is zoomed or full screen.
    void resizeWindow(int w, int h, bool animated = true);
    virtual ~App() = default;
    int run(int argc, char** argv);

protected:
    // Builds the window content into `root` (sized to the window).
    virtual void build(ui::Node& root, bool focused) = 0;
    // Traffic lights: toolbar windows put them at (26, 26), title-bar-only
    // windows at (20, titleBarH / 2).
    virtual bool toolbarWindow() const { return true; }
    // The window's buttons (hits "close", "min", "zoom"): the traffic lights. A window of its own kind
    // (Quick Look: a close button alone) draws its own.
    virtual void trafficLights(ui::Node& root, bool focused);
    virtual float titleBarH() const { return 38; }
    // where a window's title starts: on the left, just after the traffic lights (as macOS 26 has it), not
    // centred in the bar
    float titleX() const;
    // false: a window of one size (no resize edges; the zoom button greyed, Zoom and Full Screen off)
    virtual bool resizable() const { return true; }
    virtual void started(const std::vector<std::string>& args) {}
    // full screen from the first frame (the arguments as started() gets them; it can leave full screen)
    virtual bool startsFullscreen(const std::vector<std::string>& args) const { return false; }
    virtual void click(const std::string& hit, bool dbl) {}
    virtual void drag(float x, float y) {}         // pointer motion with the button held
    virtual void release() {}
    virtual bool key(const platform::InputEvent& e) { return false; }
    virtual void scroll(const std::string& hit, float dy) {}
    // a finger moving (dx, dy) from what `hit` is: true scrolls (scroll()), false drags it (click() where it
    // went down, then drag()). The default: up and down scrolls, sideways drags (sliders); titlebars drag.
    virtual bool touchScrolls(const std::string& hit, float dx, float dy);
    virtual void tick() {}
    // Menus between the app menu and Window (File, Edit, View, Go...).
    virtual std::vector<Menu> menus() { return {}; }
    virtual void action(int id) {}
    virtual void settingsChanged() {}
    // "Settings…" in the app menu (⌘,): System Settings, unless the app has settings of its own
    // (sphere/prefs.h: it opens its settings window then)
    virtual void openSettings();
    // the window is about to go: CloseWindow (its close button, ⌘W, closed from the shell), QuitApp (Quit in
    // its menu, ⌘Q) or QuitTold (the shell quits it: the Dock's Quit, logging out). Not called when the
    // process is killed or the compositor goes away.
    enum Closing { CloseWindow, QuitApp, QuitTold };
    virtual void closing(Closing why) {}
    // ⌘W, ⌘Q, the close button: false keeps the window (it asks about unsaved changes first, say)
    virtual bool mayClose(Closing why) { return true; }
    // the user-interface language changed (sphere/i18n.h); settingsChanged() and a redraw follow.
    // Text built with tr() at draw time needs nothing here; text kept from before does.
    virtual void languageChanged() {}
    // a message from the shell the base class doesn't handle (replies to sendShell())
    virtual void shellOther(const Msg& m) {}
    // Ctrl+letter goes to key() as it is (a terminal's ^W, ^H, ^Q...), not as ⌘ shortcuts:
    // only Super is ⌘ then
    virtual bool wantsCtrlKeys() const { return false; }
    // every pointer event first (window coordinates); true = handled here (the window's own
    // buttons, title bar and resize edges never see it)
    virtual bool pointer(const platform::InputEvent& e) { return false; }
    // Drag and drop onto the window. dragOver: a drag is at (o.x, o.y) (window coordinates): what would a
    // drop there do? (no actions = not here). dragLeave: it went away (also right after a drop). drop: the
    // data in the mime type dragOver asked for, and the action the two sides settled on (DndCopy / DndMove).
    virtual platform::DropAnswer dragOver(const platform::DragOffer& o) { return {}; }
    virtual void dragLeave() {}
    virtual void drop(float x, float y, uint32_t action, const std::string& mime, const std::string& data) {}

    // helpers
    gfx::Renderer& r() { return r_; }
    text::TextSystem& ts() { return ts_; }
    ui::Layout& layout() { return layout_; }
    const Icons& icons() const { return icons_; }
    Settings& settings() { return settings_; }
    // after changing settings(): save and tell the shell
    void saveSettings();
    // light / dark as the settings say now (checked every second anyway): when it changed, the
    // window cross-fades from the old look to the new and settingsChanged() runs
    void followAppearance();
    const std::string& hover() const { return hover_; }
    bool focused() const;
    bool seeThrough() const { return seeThrough_; }
    float mouseX() const { return mx_; }
    float mouseY() const { return my_; }
    Rect window() const { return win_; }
    float now() const;
    void redraw();
    void animate() { animating_ = true; }
    bool optionHeld() const { return dpy_.altHeld(); }   // ⌥ is held: menus show their Option items
    // Something that comes and goes (a dialog, a sheet): a short fade in and out (fromZoom < 1
    // adds a zoom; text then moves by fractions of a pixel, so dialogs don't). `open` is whether
    // it should be there; build it while the result is `visible` (still drawn as it goes, so keep
    // its contents until then) and give its node to pop(), which also stops clicks while it goes.
    struct Presence { bool visible = false, open = false; float alpha = 0, zoom = 1; };
    Presence presence(const std::string& key, bool open, float fromZoom = 1.f);
    static ui::Node& pop(ui::Node& n, const Presence& p) { return n.fade(p.alpha).zoom(p.zoom).inert(!p.open); }
    // the spinning progress indicator in `f` (keeps the window animating)
    void spinner(const Rect& f, Color c);

    // An app's own alert (sphere/dialog.cpp): a glass card with the title and the message, left-aligned,
    // what `extra` adds under them (a checkbox, say), and the buttons as pills: side by side and equal
    // while two fit (the default on the right), else stacked, the default on top and Cancel last.
    // The caller puts the card where it goes (over its dimmed window) and handles the buttons' hits.
    struct AlertButton {
        std::string label, hit;
        bool primary = false, cancel = false, enabled = true, destructive = false;
    };
    ui::Node& alertCard(const std::string& title, const std::string& msg, std::vector<AlertButton> buttons,
                        const std::function<void(ui::Node& card, float inner)>& extra = {}, float width = 280);

    // ---- dialogs (sphere/dialog.cpp): a card over the dimmed window, one at a time. While it is up it takes
    // the keys and clicks (the window's own buttons still work); a new one takes the place of the one up.
    //
    // Progress: a task's title, what it is doing now (detail) and a bar: fraction 0..1, or < 0 while how far
    // is unknown (a stripe goes back and forth). With onCancel there is a Cancel button (Escape too): it calls
    // onCancel, says "Stopping…" and the dialog stays until closeProgress() (the task may need a moment).
    void showProgress(const std::string& title, const std::string& detail = "", float fraction = -1,
                      std::function<void()> onCancel = {});
    void setProgress(float fraction);
    void setProgressDetail(const std::string& detail);
    void closeProgress();
    bool progressShown() const;
    // Text input: a title, a message and a one-line field (`initial`, selected), Cancel and `ok`.
    // check(text): "" when it will do, else why not (shown under the field; OK waits; only spaces: OK waits
    // and nothing is said, as for a password typed again that isn't finished yet). error: shown under the
    // field to begin with (asked again after a wrong answer). done(text) on OK or Return (the dialog has
    // closed: done may open another); cancelled() on Cancel or Escape. secure: a password (dots, no copying).
    struct TextQuestion {
        std::string title, message, initial, placeholder, ok, error;
        bool secure = false;
        std::function<std::string(const std::string&)> check;
        std::function<void(const std::string&)> done;
        std::function<void()> cancelled;
    };
    void askText(TextQuestion q);
    bool dialogOpen() const { return dlg_.open; }
    void quit();
    // full screen (Setup Assistant) or not
    void setFullscreen(bool on) { if (surf_ && surf_->fullscreen() != on) surf_->toggleFullscreen(); }
    void setTitle(const std::string& t);
    void notify(const std::string& title, const std::string& body);
    // a message to the shell (false: not connected)
    bool sendShell(const Msg& m);
    void openApp(const std::string& id, const std::string& arg = "");
    // brings this window forward with an xdg-activation token (one the shell or another process gave)
    void activateWith(const std::string& token);
    // an xdg-activation token for the latest input (so what it launches may take focus); "" if none
    void withToken(std::function<void(std::string)> done);
    // call `cb` (on the UI thread) whenever fd is readable
    void watchFd(int fd, std::function<void()> cb);
    void unwatchFd(int fd);
    // the clipboard (text)
    void copyText(const std::string& s);
    void pasteText(std::function<void(std::string)> done);
    void setPointerCursor(const char* name);   // "text", "default", "pointer"...
    // One-line text fields (sphere/textedit.h). textKey: the editing keys plus ⌘A / ⌘C / ⌘X / ⌘V on `t`
    // (true if it took the key); changed() runs after the text changed (a paste: once the clipboard's text
    // has come). `t` must outlive that (an app member). secure: a password (nothing is copied out of it).
    bool textKey(TextEdit& t, const platform::InputEvent& e, std::function<void()> changed = {}, bool secure = false);
    // the right-click menu for the field `t` at (x, y) (window coordinates): Cut, Copy, Paste, Delete, Select All.
    // multiline: a text of many lines (Notepad), where Paste keeps the line breaks
    void textMenu(TextEdit& t, float x, float y, std::function<void()> changed = {}, bool secure = false,
                  bool multiline = false);
    bool textMenuOpen() const { return tm_.open; }
    void closeTextMenu() { tm_.open = false; }
    // draws the field `t` in `f`: the box, the focus ring, the selection and the caret (blinking from t0)
    // when active. align 1 = centred. secure: dots instead of the text
    void drawTextField(const TextEdit& t, const Rect& f, float size, int align, float t0, bool active,
                       bool secure = false);
    // Drags `data` (mime type -> bytes) out of the window; call from drag(), while the button is held.
    // The pointer carries a w x h picture of it, held at (hotX, hotY): paint draws it into the box it gets
    // (window coordinates, on a transparent background); none if paint is empty. done gets what the
    // target did (DndCopy / DndMove), DndNone if it was dropped nowhere. No release() follows.
    bool startDrag(std::vector<std::pair<std::string, std::string>> data, uint32_t actions, float w, float h,
                   float hotX,
                   float hotY, const std::function<void(const Rect&)>& paint, std::function<void(uint32_t)> done);
    bool dragging() const { return dpy_.dragging(); }
    std::string hitAt(float x, float y) const;   // the hit id under (x, y) in the last frame
    // modifiers of the latest pointer button press (shift-click, ⌘-click)
    bool clickShift() const { return clickShift_; }
    bool clickCmd() const { return clickCmd_; }
    void symbol(const Rect& box, const std::string& name, Color c, int fallback) {
        icons_.symbol(r_, box, name, c, fallback);
    }
    gfx::Texture themeIcon(const std::string& file) { return icons_.themeIcon(r_, file); }
    const AppDesc& desc() const { return desc_; }
    // what the app menu, the Window menu and the window's buttons do (BaseAction)
    void baseAction(int id);

private:
    void render();
    void input(const platform::InputEvent& e);
    uint32_t edgeAt(float x, float y) const;
    void connectShell();
    void shellMessage(const Msg& m);
    void syncShell();
    void loadScript(const std::string& s);
    void buildTextMenu(ui::Node& root);
    void textMenuAction(int a);
    // the dialog (showProgress, askText)
    struct {
        enum Kind { Progress, Text } kind = Progress;
        bool open = false;
        std::string title, detail;
        float fraction = -1;
        std::function<void()> onCancel;
        bool stopping = false;
        TextQuestion q;
        TextEdit field;
        float caretT0 = 0;
        bool blink = true;
    } dlg_;
    Rect dlgField_;   // where the text field was drawn (a click puts the caret there)
    void buildDialog(ui::Node& root, const Presence& p);
    bool dialogInput(const platform::InputEvent& e);   // true: the dialog took it
    void dialogOk();
    void dialogCancel();
    std::string dialogProblem() const;                 // the text dialog's: why OK waits ("" = it can go)
    void dialogBlink();
    struct {
        bool open = false, secure = false, multiline = false;
        float x = 0, y = 0;
        TextEdit* t = nullptr;
        std::function<void()> changed;
    } tm_;

    AppDesc desc_;
    int initW_, initH_;
    int minW_ = 420, minH_ = 260;
    struct { float x0 = 0, y0 = 0, x1 = 0, y1 = 0, t0 = -1; } resizing_;   // resizeWindow's glide
    platform::Display dpy_;
    platform::Surface* surf_ = nullptr;
    gfx::Renderer r_;
    text::TextSystem ts_;
    ui::Layout layout_;
    Icons icons_;
    Settings settings_;
    IpcConn shell_;
    std::string sentMenus_, title_;
    bool titleIsName_ = true;   // the title is the app's name (so it follows the language)
    bool sentFocus_ = false, helloSent_ = false;
    float lastAppearance_ = 0, lastConnectTry_ = -10;
    float themeFadeT0_ = -1;   // followAppearance(): the cross-fade's start (-1: none)

    Rect win_;
    std::vector<ui::Hit> hits_, lastHits_;
    std::string hover_, pressHit_, lastClickId_;
    float lastClickTime_ = -10;
    float mx_ = -1, my_ = -1;
    bool zoomHover_ = false;   // the pointer is on the green light (velocity-compositor was told)
    bool buttonDown_ = false, animating_ = false, seeThrough_ = false;
    bool clickShift_ = false, clickCmd_ = false;
    struct Shown { bool open = false, started = false; motion::Tween tw; };
    std::unordered_map<std::string, Shown> shown_;
    std::chrono::steady_clock::time_point t0_ = std::chrono::steady_clock::now();

    // headless testing
    std::string shotPath_;
    std::string snapPath_;      // Mission Control asked for a picture of the window
    int shotFrames_ = -1, frameCount_ = 0;
    bool shotOnDesktop_ = true;
    std::vector<platform::InputEvent> script_;
};

} // namespace sphere
