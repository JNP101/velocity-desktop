#pragma once
// Velocity OS look: dark palette, glass materials, metrics and the
// small painters shared by the shell and the apps; icon-theme lookup.
#include "gfx/renderer.h"
#include "text/text.h"
#include <map>
#include <string>

namespace sphere {

class Settings;

// ---- palette
// Light or dark appearance: org.gnome.desktop.interface color-scheme ("prefer-dark" dark,
// "prefer-light" light, anything else as Auto has it now); VELOCITY_APPEARANCE=light|dark
// overrides it. The colours below are set by setDark() (App does it at start and when the
// setting changes, cross-fading from the old look).
// kAccent and kMenuAccent follow the accent colour chosen in Appearance (applyGlass sets them).
// Velocity's own accent, the default: an indigo blue, a little deeper for the menus' white text.
inline const Color kVelocityAccent = Color::rgb(82, 94, 245);
inline const Color kVelocityMenuAccent = Color::rgb(70, 80, 228);
inline Color kAccent = kVelocityAccent;                      // controls, selection
inline Color kMenuAccent = kVelocityMenuAccent;              // menu highlight
inline Color kInk = Color{0.96f, 0.96f, 0.97f, 1};            // text
inline Color kInk2 = Color::white(0.50f);                     // secondary text
inline Color kLine = Color::white(0.10f);                     // separators
inline Color kHover = Color::white(0.08f);                    // hover / selection fill
inline Color kContent = Color{0.118f, 0.118f, 0.125f, 1};     // window content
inline Color kGrouped = Color{0.118f, 0.118f, 0.125f, 1};     // Settings page behind the grouped boxes
inline Color kCard = Color::white(0.045f);                    // a grouped box
inline Color kField = Color::rgb(28, 28, 30);                 // text field
inline Color kRaised = Color::rgb(46, 46, 50);                // opaque sheet / panel fallback

bool isDark();
void setDark(bool dark);
// the appearance the settings ask for (gsettings / VELOCITY_APPEARANCE)
bool wantDark();

// The appearance chosen in System Settings > Appearance (and Control Center, Setup Assistant):
// settings.conf "appearance = light | dark | auto". Auto is light by day and dark from 19:00 to 07:00.
// color-scheme always holds what it comes to now ("prefer-light" / "prefer-dark"), so that every app
// agrees: ours, GTK / libadwaita, Qt, browsers (through the settings portal); the shell keeps it so
// as Auto's hour comes round. Unset: what color-scheme says ("default" = Auto).
enum Appearance { AppearLight, AppearDark, AppearAuto };
int appearance(const Settings& s);
// sets the choice and color-scheme; the caller saves the settings (the shell and the apps follow)
void setAppearance(Settings& s, int a);
// Auto: whether it is dark now (the local time)
bool autoDarkNow();
// what color-scheme should say for this choice now
const char* colorSchemeFor(int a);
// foreground at an opacity: white over dark, black (a little lighter) over light.
// For neutral fills, lines and text; content on the accent or on coloured tiles
// stays Color::white().
Color fg(float a);

// ---- metrics
// Window corner: 26 px continuous (squircle) curve, the
// toolbar-window radius.
constexpr float kWinR = 26;
// sidebar: a solid pane flush with the window's left edge (sidebarPanel); what is in it sits 8 px in.
constexpr float kSideInset = 8;
// Menus: 18 px corners, highlight 6 px in and concentric (18 - 6 = 12).
constexpr float kMenuR = 18, kMenuPad = 6, kMenuHiR = kMenuR - kMenuPad;
// Alerts: 26 px corners around 30 px pill buttons (15 px ends), 20 px in from the edge
constexpr float kAlertR = 26, kAlertBtnH = 30;
// Titles (a window's, a page's, an alert's): Inter's display cut, bold, which sets them tighter
// than the text around them
constexpr text::Font kTitleFont = text::Display;
// Menu bar: 34 px (as on Macs with a notch); its items are centred in it.
constexpr float kMenuBarH = 34;

// ---- materials
gfx::GlassStyle menuGlass();     // dark frosted popover
gfx::GlassStyle liquidGlass();   // lens glass (dock, capsules)
// lens glass for controls over app content (toolbar capsules, buttons, pop-ups)
gfx::GlassStyle controlGlass(bool hot = false);

// ---- the person's glass (System Settings > Appearance, settings.conf):
//   glass.style      0 clear, 1 standard, 2 realistic (strong lens, colour fringes, bright edges), 3 frosted
//   glass.opacity    0..1, 0.5 as the style has it: less (clearer) or more (milkier)
//   glass.accent     the glass leans to the accent colour
//   glass.edges      edge light on glass
enum GlassLook { GlassClear, GlassStandard, GlassRealistic, GlassFrosted };
gfx::GlassTuning glassTuningFor(int style, float opacity, bool accent, bool edges);
// reads the settings and sets the renderer's glass (gfx::setGlassTuning) and the accent colours
// (kAccent, kMenuAccent); the App and the shell call it at start and when the settings change
void applyGlass(const Settings& s);
// what the compositor's backdrop blur (behind windows' sidebars, menus) is scaled by for this glass
float glassBlurScale(const Settings& s);
// the accent colour: Velocity's own while settings.conf "accent" is unset or "velocity" and GNOME's
// accent-color says "blue" (the nearest of its names, for libadwaita apps; the session sets it while it
// has the distribution's default) or still has that default; else the one accent-color names
Color accentColor();
// whether the accent is Velocity's own now
bool velocityAccent();
bool autoAccent();
Color wallpaperAccent(const std::string& path);
std::string nearestGnomeAccent(Color c);
// a control in the accent colour under the pointer: a little lighter
Color accentHot();
// accent-coloured text and symbols on a window or sidebar: lifted a little in the dark, to stay readable
Color accentInk();

// ---- painters
// thin dark outline + inner light hairline used by popovers
void popoverBorder(gfx::Renderer& r, const Rect& f, float rad);
// glass toolbar capsule: a lens over what was drawn before the last
// r.captureBackdrop() (call it once before the toolbar), with a floating shadow.
void capsule(gfx::Renderer& r, const Rect& f, bool hot = false);
// Menu, pop-up, alert or sheet inside a window: frosted glass over the
// window's own content (captures the backdrop itself), shadow and border.
void popoverGlass(gfx::Renderer& r, const Rect& f, float rad);
// glass rounded control (buttons, pop-ups, fields) of any radius. It refracts the last
// r.captureBackdrop() of this frame (it captures itself if there is none yet): capture once, after
// the surface under the controls is drawn, for them to show it (popoverGlass does it for what is
// inside a popover or sheet)
void glassControl(gfx::Renderer& r, const Rect& f, float radius, bool hot = false);
// scroll edge: content scrolling under a floating toolbar fades into
// the window's colour. f is the toolbar band (top of the window: its top-right
// corner is the window's); `floor` is how much of `bg` stays at the bottom. roundLeft: the band
// starts at the window's left edge (no sidebar), so its top-left corner is the window's too.
void scrollEdge(gfx::Renderer& r, const Rect& f, Color bg, float floor = 0, bool roundLeft = false);
// switch
void toggleSwitch(gfx::Renderer& r, const Rect& f, bool on);
// sidebar pane: f is the panel laid out kSideInset inside the sidebar's column; the pane fills the
// column, flush with the window's edges. With compositor blur (`seeThrough`) the blurred desktop
// shows faintly through it; otherwise it is solid.
void sidebarPanel(gfx::Renderer& r, const Rect& f, bool focused, bool seeThrough);
// window outline: dark contour outside the corner, light rim inside
void windowFrame(gfx::Renderer& r, const Rect& f, bool focused);
// around: only outside the window (drawn again over it, in its corners: App::render)
void windowShadow(gfx::Renderer& r, const Rect& f, bool focused, bool around = false);

float easeOut(float t);
// spinning progress indicator: 12 spokes, the bright one stepping round once a
// second (t: seconds, any clock). c: the spokes' colour (fg(0.9) on a window).
void spinner(gfx::Renderer& r, const Rect& f, Color c, double t);
// an arc going round inside f (around a round control that is busy: joining a network, connecting)
void ringSpinner(gfx::Renderer& r, const Rect& f, Color c, double t, float width = 2.5f);
// how far something has got: a track ring with the done part over it, from 12 o'clock
void progressRing(gfx::Renderer& r, const Rect& f, float frac, Color c, Color track, float width = 2.5f);
// the Wi-Fi symbol while it looks for or joins a network: its tiers light up in turn
inline const char* wifiSearchingSymbol(double t) {
    static const char* tiers[3] = {"wifi.1", "wifi.2", "wifi"};
    return tiers[(int)(t / 0.38) % 3];
}

// ---- icons: Velocity OS Symbols (data/symbols, our own SVGs) and our app icons (data/appicons)
class Icons {
public:
    Icons() : symDir_(findSymbols()) {}
    // $VELOCITY_SYMBOLS, ./data/symbols, <exe>/../data/symbols or <exe>/../share/velocityos/symbols
    static std::string findSymbols();
    const std::string& symbolDir() const { return symDir_; }

    // px: the size it will be drawn at, if known (picks the simplified "-small" variant of our own icons)
    gfx::Texture themeIcon(gfx::Renderer& r, const std::string& file, float px = 0) const;
    // the file themeIcon would load ("" when there is none; looked up once per variant)
    std::string themeIconFile(const std::string& file, float px = 0) const;
    // Monochrome symbol fitted into box: Velocity OS Symbols <name>.svg, else procedural glyph `fallback`.
    void symbol(gfx::Renderer& r, const Rect& box, const std::string& name, Color c, int fallback) const;
    // the same for a box whose size changes every frame (the Dock's magnification): decoded at a few
    // sizes only and scaled to fit, instead of decoded anew at each size
    void symbolScaled(gfx::Renderer& r, const Rect& box, const std::string& name, Color c, int fallback) const;
    // App icon from the theme, else procedural tile `procId`.
    void appIcon(gfx::Renderer& r, const Rect& f, int procId, const std::string& file) const;

private:
    std::string symDir_;
    mutable std::map<std::string, std::string> themeFiles_;   // themeIconFile's answers
};

} // namespace sphere
