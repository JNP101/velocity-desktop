// Launchpad: not a full-screen grid but a milky glass panel in the middle of
// the screen (640 wide, 14 % from the top, corners of 30): a search field on top, then sections (Suggestions and one
// per
// category), each a row of five icons with "Show More". Typing filters; Enter
// opens the first result. The apps are the installed .desktop entries
// (sphere/appindex.h) plus Velocity OS's own.
#include "shell/shell.h"
#include "sphere/appindex.h"

#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <cmath>

namespace shell {

using namespace text;
using namespace sphere;

namespace {
constexpr float kPanelW = 640, kHead = 56, kPad = 26, kIcon = 62, kRow = 102, kSec = 34, kRadius = 30;
constexpr int kCols = 5;

std::string utf8(uint32_t cp) {
    std::string s;
    if (cp < 0x80) s += (char)cp;
    else if (cp < 0x800) { s += (char)(0xC0 | (cp >> 6)); s += (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        s += (char)(0xE0 | (cp >> 12)); s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F));
    } else {
        s += (char)(0xF0 | (cp >> 18)); s += (char)(0x80 | ((cp >> 12) & 0x3F));
        s += (char)(0x80 | ((cp >> 6) & 0x3F)); s += (char)(0x80 | (cp & 0x3F));
    }
    return s;
}

void popUtf8(std::string& s) {
    while (!s.empty()) {
        unsigned char c = (unsigned char)s.back();
        s.pop_back();
        if ((c & 0xC0) != 0x80) break;
    }
}

std::string lowerAscii(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// q starts a word of hay (Spotlight-like: "te" finds Text Editor, not Discord)
bool wordPrefix(const std::string& hay, const std::string& q) {
    for (size_t p = hay.find(q); p != std::string::npos; p = hay.find(q, p + 1))
        if (p == 0 || !isalnum((unsigned char)hay[p - 1]) || (unsigned char)hay[p - 1] >= 0x80) return true;
    return false;
}
} // namespace

// ------------------------------------------------------------- open / close
void Shell::openLaunchpad() {
    if (apps::changedOnDisk()) apps::rescan();
    (void)apps::all();
    lpOpen_ = true;
    lpQuery_.clear();
    lpAll_ = false;
    lpScroll_ = 0;
    lpMore_.clear();
    lpSel_ = 0;
    lpCaretT0_ = now();
    menuOpen_ = -1;
    dockMenuFor_.clear();
    ccOpen_ = false;
    updateOverlay();
    if (View& o = views_[POverlay]; o.surf) o.surf->setKeyboardInteractivity(1);
    redrawAll();
}

void Shell::closeLaunchpad() {
    if (!lpOpen_) return;
    lpOpen_ = false;
    if (View& o = views_[POverlay]; o.surf) o.surf->setKeyboardInteractivity(0);
    redrawAll();
}

// The sections: {title, indices into apps::all()}.
std::vector<std::pair<std::string, std::vector<int>>> Shell::launchpadSections() const {
    const auto& all = apps::all();
    std::vector<std::pair<std::string, std::vector<int>>> out;
    if (!lpQuery_.empty()) {
        // names that start with the query first, then words that do, then anywhere; the English name, the
        // name shown (Thai) and `search` (which has the Thai names too) all match
        std::string q = lowerAscii(lpQuery_);
        std::vector<std::pair<int, int>> hits;
        auto rankOf = [&](const std::string& n) {
            return n.rfind(q, 0) == 0 ? 0 : wordPrefix(n, q) ? 1 : q.size() >= 3 && n.find(q) != std::string::npos ? 2
                : -1;
        };
        for (int i = 0; i < (int)all.size(); i++) {
            int rank = rankOf(lowerAscii(all[i].name));
            if (const std::string& shown = all[i].displayName(); shown != all[i].name) {
                int r2 = rankOf(lowerAscii(shown));
                if (r2 >= 0 && (rank < 0 || r2 < rank)) rank = r2;
            }
            if (rank < 0 && wordPrefix(all[i].search, q)) rank = 3;
            if (rank >= 0) hits.push_back({rank, i});
        }
        std::stable_sort(hits.begin(), hits.end(), [](auto& a, auto& b) { return a.first < b.first; });
        std::vector<int> v;
        for (auto& h : hits) v.push_back(h.second);
        out.push_back({tr("Results"), v});
        return out;
    }
    std::vector<int> sugg;   // recently opened, else Velocity OS's own apps
    for (const auto& id : apps::recent())
        for (int i = 0; i < (int)all.size(); i++)
            if (all[i].id == id && (int)sugg.size() < kCols) sugg.push_back(i);
    for (int i = 0; i < (int)all.size() && (int)sugg.size() < kCols; i++)
        if (all[i].sphere && std::find(sugg.begin(), sugg.end(), i) == sugg.end()) sugg.push_back(i);
    // the titles are made each frame (drawLaunchpad), so they follow the language
    if (!sugg.empty()) out.push_back({tr("Suggestions"), sugg});
    for (int c = apps::Productivity; c < apps::CategoryCount; c++) {
        std::vector<int> v;
        for (int i = 0; i < (int)all.size(); i++)
            if (all[i].category == c) v.push_back(i);
        if (!v.empty()) out.push_back({tr(apps::categoryName(c)), v});
    }
    return out;
}

// ------------------------------------------------------------------ drawing
gfx::Texture Shell::padPicture(const std::string& path, int px, bool async) {
    if (!async) return R().loadImage(path, px, px, true);
    if (R().takeDecoded()) animating_ = true;   // (it arrives on a later frame)
    gfx::Texture t = R().loadImageAsync(path, px, px, true);
    if (!t && R().decoding()) animating_ = true;
    return t;
}

void Shell::drawPadIcon(const Rect& f, const apps::App& a, bool async) {
    if (a.id == "sphere:mission-control") {   // drawn: the windows-overview glyph on a blue tile
        Rect tile = f.inset(f.w * 0.06f);
        float rad = tile.w * 0.225f;
        R().shadow(tile.offset(0, 1.5f), rad, 4, Color::black(0.30f));
        R().rectGradient(tile, rad, Color::rgb(64, 156, 255), Color::rgb(18, 92, 214));
        R().rim(tile, rad, 0.8f, Color::white(0.22f), 1.0f, 0.35f);
        symbol(tile.inset(tile.w * 0.2f), "rectangle.3.group", Color::white(), 112);
        return;
    }
    if (!a.themeFile.empty()) {
        Rect tf = f.inset(-f.w * 0.06f);   // the tile: ~88 % of the cell
        if (!async) {
            if (gfx::Texture t = themeIcon(a.themeFile)) {
                R().image(tf, t.id, 0);
                return;
            }
        } else if (std::string p = icons_.themeIconFile(a.themeFile); !p.empty()) {
            int want = (int)std::lround(tf.w * R().scale()), px = 16;
            while (px < want && px < 1024) px = px % 3 == 0 ? px * 4 / 3 : px * 3 / 2;
            if (gfx::Texture t = padPicture(p, px, true); t && t.w > 0) R().image(tf, t.id, 0);
            else R().rect(f.inset(f.w * 0.06f), f.w * 0.2f, fg(0.10f));   // on its way
            return;
        }
    }
    if (a.sphere)   // our own apps: their drawn tile
        if (const AppDesc* d = findApp(a.sphereAppId)) {
            appIcon(f, d->procIcon, "");   // the tile is 88 % of the box, as the theme icons
            return;
        }
    // an icon that isn't a tile of its own sits on a plain tile
    // (the dark tile of the dark appearance)
    Rect tile = f.inset(f.w * 0.06f);
    float rad = tile.w * 0.225f;
    R().shadow(tile.offset(0, 1.5f), rad, 4, Color::black(0.30f));
    if (!a.iconPath.empty()) {
        R().rectGradient(tile, rad, Color::rgb(64, 64, 68), Color::rgb(40, 40, 44));
        R().rim(tile, rad, 0.8f, Color::white(0.16f), 1.0f, 0.35f);
        Rect in = tile.inset(tile.w * 0.15f);
        // a few sizes only (Launchpad zooms in and out): see Shell::appIcon
        int want = (int)std::lround(in.w * R().scale()), px = 16;
        while (px < want && px < 1024) px = px % 3 == 0 ? px * 4 / 3 : px * 3 / 2;
        gfx::Texture t = padPicture(a.iconPath, px, async);
        if (async && !t && R().decoding()) return;   // on its way: the tile alone for now
        if (t && t.w > 0) {
            float s = std::min(in.w / t.w, in.h / t.h);
            float w = t.w * s, h = t.h * s;
            R().image({in.cx() - w / 2, in.cy() - h / 2, w, h}, t.id, 0);
            return;
        }
    }
    static const Color kTop[] = {
        Color::rgb(38, 132, 250), Color::rgb(92, 90, 230), Color::rgb(184, 84, 240),
        Color::rgb(252, 76, 115), Color::rgb(255, 158, 30), Color::rgb(46, 204, 112),
        Color::rgb(46, 194, 224),
    };
    static const Color kBot[] = {
        Color::rgb(10, 76, 204), Color::rgb(54, 48, 174), Color::rgb(125, 36, 184),
        Color::rgb(198, 30, 72), Color::rgb(218, 86, 10), Color::rgb(18, 142, 68),
        Color::rgb(10, 132, 174),
    };
    uint32_t h = 2166136261u;
    for (unsigned char c : a.name) h = (h ^ (uint32_t)tolower(c)) * 16777619u;
    int pi = (int)(h % 7);
    R().rectGradient(tile, rad, kTop[pi], kBot[pi]);
    R().rim(tile, rad, 0.9f, Color::white(0.32f), 1.0f, 0.25f);
    std::string mono;
    for (size_t i = 0; i < a.name.size() && mono.size() < 2; i++) {
        if (isalnum((unsigned char)a.name[i]) && (i == 0 || !isalnum((unsigned char)a.name[i - 1])))
            mono += (char)toupper((unsigned char)a.name[i]);
    }
    if (mono.empty()) mono = "A";
    ts_.drawIn(R(), Bold, tile.w * (mono.size() == 1 ? 0.46f : 0.38f), tile, mono, Color::white(0.96f), 1);
}

void Shell::drawLaunchpad() {
    lpAppear_ = tweenTo(lpTw_, lpOpen_, motion::kQuick, motion::kFast);
    if (lpAppear_ <= 0) return;
    float e = lpAppear_;
    BlurFx fx{this, 1 - e};   // blurs in as it appears, out as it goes
    const auto& all = apps::all();
    auto secs = launchpadSections();

    // content height first: the panel follows it, up to 72 % of the screen
    float contentH = 6;
    for (size_t si = 0; si < secs.size(); si++) {
        int n = (int)secs[si].second.size();
        bool more = lpMore_.count((int)si) || !lpQuery_.empty();
        int shown = more ? n : std::min(n, kCols);
        int rows = std::max(1, (shown + kCols - 1) / kCols);
        contentH += kSec + rows * kRow + 8;
    }
    if (secs.empty() || (secs.size() == 1 && secs[0].second.empty())) contentH = 6 + 60;
    contentH += 6;
    float maxH = H_ * 0.72f;
    float h = std::clamp(kHead + contentH, kHead + 120.f, maxH);
    Rect P{std::round((W_ - kPanelW) / 2), std::round(H_ * 0.14f + (1 - e) * 10), kPanelW, h};
    lpPanel_ = P;
    float clipH = h - kHead - 1 - 8;
    lpMaxScroll_ = std::max(0.f, contentH - clipH);
    lpScroll_ = std::clamp(lpScroll_, 0.f, lpMaxScroll_);

    auto& hits = cur_->hits;
    // clicks outside close it; the Dock stays usable underneath
    {
        Rect d = dockRect_;
        if (d.w > 0) {
            hits.push_back({"lp:bg", {0, 0, W_, d.y}});
            hits.push_back({"lp:bg", {0, d.y, d.x, H_ - d.y}});
            hits.push_back({"lp:bg", {d.x + d.w, d.y, W_ - d.x - d.w, H_ - d.y}});
        } else {
            hits.push_back({"lp:bg", {0, 0, W_, H_}});
        }
    }
    hits.push_back({"lp:panel", P});
    hits.push_back({"lp:field", {P.x + 54, P.y, P.w - 54 - 22, kHead}});

    R().setOpacity(e);
    R().shadow(P.offset(0, 18), kRadius, 40, Color::black(0.45f));
    gfx::GlassStyle g = menuGlass();
    g.tintAmount = 0.80f;
    R().glass(P, kRadius, g);
    fx.r = P;
    fx.rad = kRadius;
    R().rect(P, kRadius, Color{0.13f, 0.13f, 0.15f, 0.35f});   // the milky body
    popoverBorder(R(), P, kRadius);

    // search field
    const Color text = Color::white(0.92f), text2 = Color::white(0.45f), line = Color::white(0.10f);
    symbol({P.x + 22, P.y + kHead / 2 - 10, 20, 20}, "square.grid.2x2", text2, 112);
    Rect fr{P.x + 54, P.y, P.w - 54 - 22, kHead};
    float tw = 0;
    if (lpQuery_.empty()) {
        ts_.drawIn(R(), Regular, 22, fr, tr("Apps"), text2, 0);
    } else {
        std::string q = ts_.ellipsize(Regular, 22, lpQuery_, fr.w - 6);
        tw = ts_.measure(Regular, 22, q);
        if (lpAll_) R().rect({fr.x - 1, P.y + kHead / 2 - 15, tw + 2, 30}, 4, kAccent.alpha(0.45f));   // selected (⌘A)
        ts_.drawIn(R(), Regular, 22, fr, q, text, 0);
    }
    if (lpOpen_ && !(lpAll_ && !lpQuery_.empty()) && std::fmod(now() - lpCaretT0_, 1.06f) < 0.53f)
        R().rect({fr.x + tw + 1, P.y + kHead / 2 - 13, 2, 26}, 1, Color::rgb(10, 115, 237));
    R().rect({P.x + kPad, P.y + kHead - 0.5f, P.w - 2 * kPad, 1}, 0, line);

    // sections (scrolling, clipped to the panel)
    Rect clip{P.x, P.y + kHead + 1, P.w, clipH};
    R().pushClip(clip);
    float y = clip.y + 6 - lpScroll_, cell = (kPanelW - 2 * kPad) / kCols;
    int flat = 0;   // keyboard selection counts across the visible icons
    for (size_t si = 0; si < secs.size(); si++) {
        const auto& [title, list] = secs[si];
        if (si > 0) R().rect({P.x + kPad, y - 0.5f, P.w - 2 * kPad, 1}, 0, line);
        ts_.drawIn(R(), Bold, 13, {P.x + kPad, y, P.w - 2 * kPad - 140, kSec}, title, text, 0);
        bool more = lpMore_.count((int)si) > 0;
        if ((int)list.size() > kCols && lpQuery_.empty()) {
            Rect mr{P.x + P.w - kPad - 120, y, 120, kSec};
            ts_.drawIn(R(), Semibold, 13, mr, more ? tr("Show Less") : tr("Show More"),
                       hover_ == "lp:more:" + std::to_string(si) ? text : text2, 2);
            Rect hr = mr.intersect(clip);
            if (hr.w > 0 && hr.h > 0) hits.push_back({"lp:more:" + std::to_string(si), hr});
        }
        y += kSec;
        int n = (more || !lpQuery_.empty()) ? (int)list.size() : std::min<int>((int)list.size(), kCols);
        for (int k = 0; k < n; k++, flat++) {
            if (k > 0 && k % kCols == 0) y += kRow;
            if (y > clip.y + clip.h || y + kRow < clip.y) continue;   // off screen
            const apps::App& a = all[list[k]];
            float cx = P.x + kPad + cell * (k % kCols + 0.5f);
            Rect ir{cx - kIcon / 2, y + 4, kIcon, kIcon};
            std::string id = "lp:app:" + std::to_string(list[k]);
            bool sel = !lpQuery_.empty() && flat == lpSel_;
            if (sel || hover_ == id)
                R().rect({cx - cell / 2 + 6, y - 2, cell - 12, kRow - 6}, 14, Color::white(sel ? 0.14f : 0.07f));
            drawPadIcon(ir, a);
            ts_.drawIn(R(), Regular, 12, {cx - cell / 2 + 6, y + kIcon + 10, cell - 12, 18},
                       ts_.ellipsize(Regular, 12, a.displayName(), cell - 12), text, 1);
            Rect hr = Rect{cx - cell / 2 + 6, y, cell - 12, kRow - 6}.intersect(clip);
            if (hr.w > 0 && hr.h > 0) hits.push_back({id, hr});
        }
        y += kRow + 8;
    }
    if (secs.empty() || (secs.size() == 1 && secs[0].second.empty()))
        ts_.drawIn(R(), Semibold, 13, {P.x, clip.y + 10, P.w, 40}, tr("No Results"), text2, 1);
    R().popClip();

    // overlay scroll indicator while there is more to see
    if (lpMaxScroll_ > 0) {
        float th = std::max(30.f, clip.h * clip.h / (clip.h + lpMaxScroll_));
        float ty = clip.y + 4 + (clip.h - 8 - th) * (lpScroll_ / lpMaxScroll_);
        R().rect({P.x + P.w - 9, ty, 4, th}, 2, Color::white(0.28f));
    }
    R().setOpacity(1);
}

// -------------------------------------------------------------------- input
void Shell::launchFromPad(int idx) {
    const auto& all = apps::all();
    if (idx < 0 || idx >= (int)all.size()) return;
    apps::App a = all[idx];
    closeLaunchpad();
    launchApp(a);
}

void Shell::launchApp(const apps::App& src) {
    apps::App a = src;
    if (a.id == "sphere:mission-control") {
        apps::noteLaunched(a.id);
        openMissionControl();
        return;
    }
    if (a.sphere) {
        apps::noteLaunched(a.id);
        if (!clientsOf(a.sphereAppId).empty()) activateApp(a.sphereAppId);
        else startApp(a.sphereAppId);
        return;
    }
    platform::Surface* from = views_[single_ ? PWall : PDock].surf;
    std::string appId = a.id.size() > 8 ? a.id.substr(0, a.id.size() - 8) : a.id;
    dpy_.activationToken(from, appId, [this, a](std::string token) {
        std::string err;
        if (!apps::launch(a, token, &err))
            notify(a.displayName(), err.empty() ? tr("Couldn't open the application.") : err, 11, "");
    });
}

void Shell::launchpadClick(const std::string& h) {
    if (h.rfind("lp:app:", 0) == 0) {
        launchFromPad(std::stoi(h.substr(7)));
    } else if (h.rfind("lp:more:", 0) == 0) {
        int s = std::stoi(h.substr(8));
        if (!lpMore_.erase(s)) lpMore_.insert(s);
    } else if (h == "lp:field") {
        lpAll_ = false;   // a click in the field puts the caret back at the end
    } else if (h != "lp:panel") {
        closeLaunchpad();
    }
}

void Shell::launchpadScroll(float dy) {
    lpScroll_ = std::clamp(lpScroll_ + dy * 2.5f, 0.f, lpMaxScroll_);
}

// The visible result list in order (for Enter and the arrow keys).
std::vector<int> Shell::launchpadVisible() const {
    std::vector<int> out;
    auto secs = launchpadSections();
    for (size_t si = 0; si < secs.size(); si++) {
        const auto& list = secs[si].second;
        int n = (lpMore_.count((int)si) || !lpQuery_.empty()) ? (int)list.size()
            : std::min<int>((int)list.size(), kCols);
        for (int k = 0; k < n; k++) out.push_back(list[k]);
    }
    return out;
}

void Shell::launchpadKey(const platform::InputEvent& e) {
    lpCaretT0_ = now();
    if (searchFieldKey(lpQuery_, lpAll_, e, [this] { lpSel_ = 0; lpScroll_ = 0; })) return;
    switch (e.keysym) {
    case XKB_KEY_Escape:
        if (!lpQuery_.empty()) { lpQuery_.clear(); lpSel_ = 0; lpScroll_ = 0; }
        else closeLaunchpad();
        return;
    case XKB_KEY_BackSpace:
        if (e.ctrl || e.alt) lpQuery_.clear();
        else popUtf8(lpQuery_);
        lpSel_ = 0;
        lpScroll_ = 0;
        return;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter: {
        if (lpQuery_.empty()) return;
        auto v = launchpadVisible();
        if (lpSel_ >= 0 && lpSel_ < (int)v.size()) launchFromPad(v[lpSel_]);
        return;
    }
    case XKB_KEY_Left: case XKB_KEY_Right: case XKB_KEY_Up: case XKB_KEY_Down: {
        if (lpQuery_.empty()) return;
        int n = (int)launchpadVisible().size();
        if (n == 0) return;
        int d = e.keysym == XKB_KEY_Left ? -1 : e.keysym == XKB_KEY_Right ? 1 : e.keysym == XKB_KEY_Up ? -kCols : kCols;
        lpSel_ = std::clamp(lpSel_ + d, 0, n - 1);
        // keep the selected row in view
        float rowTop = 6 + kSec + (lpSel_ / kCols) * kRow, clipH = lpPanel_.h - kHead - 9;
        if (rowTop < lpScroll_) lpScroll_ = rowTop - 6;
        else if (rowTop + kRow > lpScroll_ + clipH) lpScroll_ = rowTop + kRow - clipH;
        lpScroll_ = std::clamp(lpScroll_, 0.f, lpMaxScroll_);
        return;
    }
    default:
        break;
    }
    if (e.utf32 >= 0x20 && e.utf32 != 0x7F && !e.ctrl && !e.super) {
        lpQuery_ += utf8(e.utf32);
        lpSel_ = 0;
        lpScroll_ = 0;
    }
}

} // namespace shell
