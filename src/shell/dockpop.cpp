// Dock popovers:
//  - the window picker: resting the pointer on an app's icon while the app has several windows opens
//    a glass list of them above the icon (the frontmost ticked, minimised ones marked); a click brings
//    that window forward. The Dock keeps its magnification while it is open, so the icon stays put
//    under the list while the pointer climbs to it.
//  - Downloads as a List stack (the "List" view): a click on Downloads zooms a list of the folder's
//    newest items out of the icon, rows following one after another; "Open in Files" at the foot.
#include "sphere/docicons.h"
#include "shell/shell.h"
#include "sphere/appindex.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>
#include <sys/stat.h>
#include <dirent.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>

namespace shell {

using namespace text;
using namespace sphere;

namespace {
Color ink() { return isDark() ? Color::white(0.92f) : Color::black(0.85f); }

constexpr float kWpRowH = 28, kWpHeadH = 26, kWpGap = 10;
constexpr float kDlRowH = 30, kDlIcon = 22, kDlW = 300;

// the Dock item an app's windows belong to: "dock:<pinned>", "dock:run:<app>", "dock:fapp:<app>"
bool appItem(const std::string& h) {
    return (h.size() > 5 && h.rfind("dock:", 0) == 0 && isdigit((unsigned char)h[5])) || h.rfind("dock:run:", 0) == 0 ||
           h.rfind("dock:fapp:", 0) == 0;
}

std::string downloadsDir() {
    const char* d = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    return d && *d ? d : sysinfo::homeDir() + "/Downloads";
}

// the content type a file name says (no reading)
std::string guessType(const std::string& name) {
    gboolean uncertain = FALSE;
    gchar* ct = g_content_type_guess(name.c_str(), nullptr, 0, &uncertain);
    std::string type = ct ? ct : "";
    g_free(ct);
    return type;
}

// the icon theme's file for a file name (by its type, guessed from the name: no reading)
std::string typeIcon(const std::string& name) {
    static std::map<std::string, std::string> cache;
    gboolean uncertain = FALSE;
    gchar* ct = g_content_type_guess(name.c_str(), nullptr, 0, &uncertain);
    std::string type = ct ? ct : "";
    g_free(ct);
    if (auto it = cache.find(type); it != cache.end()) return it->second;
    std::string found;
    if (GIcon* ic = g_content_type_get_icon(type.c_str())) {
        if (G_IS_THEMED_ICON(ic))
            for (const gchar* const* n = g_themed_icon_get_names(G_THEMED_ICON(ic)); n && *n && found.empty(); n++)
                found = apps::findIcon(*n);
        g_object_unref(ic);
    }
    return cache[type] = found;
}

bool isPicture(const std::string& name) {
    gboolean uncertain = FALSE;
    gchar* ct = g_content_type_guess(name.c_str(), nullptr, 0, &uncertain);
    bool pic = ct && g_str_has_prefix(ct, "image/") && !g_str_has_prefix(ct, "image/svg");
    g_free(ct);
    return pic;
}
}  // namespace

// ------------------------------------------------------------------ the window picker
std::vector<Shell::DockWin> Shell::dockWindows(const std::string& h) {
    std::vector<DockWin> out;
    std::string appId, foreign;
    if (h.size() > 5 && isdigit((unsigned char)h[5])) {
        size_t i = std::stoul(h.substr(5));
        if (i < dock_.size()) appId = dock_[i].appId;
    } else if (h.rfind("dock:run:", 0) == 0) appId = h.substr(9);
    else if (h.rfind("dock:fapp:", 0) == 0) foreign = h.substr(10);
    if (appId.empty() && foreign.empty()) return out;

    // the compositor's list of windows when it gives one (every window, minimised ones too)
    const std::string want = foreign.empty() ? "org.velocityos." + appId : foreign;
    for (auto& t : dpy_.toplevels()) {
        if (t.appId != want) continue;
        uint32_t id = t.id;
        out.push_back({t.title, t.activated, t.minimized, [this, id] {
                           dpy_.toplevelSetMinimized(id, false);
                           dpy_.toplevelActivate(id);
                       }});
    }
    if (!out.empty() || appId.empty()) return out;
    // else Velocity OS's own apps tell us theirs (one window each)
    for (Client* c : clientsOf(appId)) {
        int fd = c->fd;
        out.push_back({c->title.empty() ? tr(c->name) : c->title, c->focused, false, [this, fd, appId] {
                           platform::Surface* from = views_[single_ ? PWall : PDock].surf;
                           dpy_.activationToken(from, "org.velocityos." + appId, [this, fd](std::string token) {
                               for (auto& x : clients_)
                                   if (x.fd == fd) x.conn->send({"activate", token});
                           });
                       }});
    }
    return out;
}

void Shell::updateWindowPicker() {
    const float t = now();
    const bool blocked = menuOpen_ >= 0 || !dockMenuFor_.empty() || dockDragging_ || !dockPressHit_.empty() ||
        dlOpen_ ||
                         mcOpen_ || alert_.open || auth_.open;
    auto close = [&] {
        if (!wpFor_.empty()) redrawAll();
        wpFor_.clear();
        wpLeftAt_ = -1;
    };
    if (blocked) {
        wpCandidate_.clear();
        close();
        return;
    }
    const std::string& h = hover_;
    if (appItem(h) && dockWindows(h).size() >= 2) {
        wpLeftAt_ = -1;
        if (!wpFor_.empty()) {
            if (h != wpFor_) {   // already open: moving along the Dock moves it to the next app at once
                wpFor_ = wpShown_ = h;
                redrawAll();
            }
        } else if (wpCandidate_ != h) {
            wpCandidate_ = h;
            wpSince_ = t;
        } else if (t - wpSince_ >= 0.4f * motion::slow()) {
            wpFor_ = wpShown_ = h;
            wpCandidate_.clear();
            redrawAll();
        }
        return;
    }
    wpCandidate_.clear();
    if (wpFor_.empty()) return;
    bool onIt = h == wpFor_ || h.rfind("winpick:", 0) == 0 || wpRect_.contains(mx_, my_) ||
        wpBridge_.contains(mx_, my_);
    if (onIt) wpLeftAt_ = -1;
    else if (wpLeftAt_ < 0) wpLeftAt_ = t;
    else if (t - wpLeftAt_ > 0.3f) close();   // a moment's grace to cross over to it
}

void Shell::drawWindowPicker() {
    float e = tweenTo(wpTw_, !wpFor_.empty(), motion::kQuick, motion::kFast);
    if (!wpFor_.empty() || wpLeftAt_ >= 0) animating_ = true;   // the grace timer needs frames
    if (e <= 0.001f || wpShown_.empty()) {
        wpRect_ = wpBridge_ = {};
        return;
    }
    if (!wpFor_.empty()) wpWins_ = dockWindows(wpFor_);
    Rect icon = hitRect(wpShown_);
    if (icon.w <= 0 || wpWins_.empty()) return;
    auto lb = dockLabels_.find(wpShown_);
    const std::string app = lb != dockLabels_.end() ? lb->second : "";

    float tw = ts_.measure(Semibold, 12, app);
    for (auto& w : wpWins_)
        tw = std::max(tw, ts_.measure(Regular, 13, w.title) +
                      (w.minimized ? ts_.measure(Regular, 12, tr("Minimized")) + 16 : 0));
    const float W = std::clamp(tw + 18 + 2 * 10.5f + 2 * kMenuPad, 200.f, 380.f);
    const float H = 2 * kMenuPad + kWpHeadH + kWpRowH * wpWins_.size();
    float x = std::clamp(icon.cx() - W / 2, 8.f, W_ - W - 8);
    float y = icon.y - kWpGap - H + (1 - e) * 10;   // rises into place as it appears
    wpRect_ = {x, y, W, H};
    wpBridge_ = {icon.x, y + H, icon.w, icon.y - (y + H) + 4};

    gfx::Renderer& r = R();
    BlurFx fx{this, 1 - e};
    r.setOpacity(e);
    r.shadow(wpRect_.offset(0, 10), kMenuR, 30, Color::black(isDark() ? 0.40f : 0.2f));
    r.glass(wpRect_, kMenuR, menuGlass());
    popoverBorder(r, wpRect_, kMenuR);
    fx.r = wpRect_;
    fx.rad = kMenuR;
    auto& hits = cur_->hits;
    hits.push_back({"winpick:bg", wpRect_});
    ts_.drawIn(r, Semibold, 12, {x + kMenuPad + 10.5f, y + kMenuPad, W - 2 * kMenuPad - 21, kWpHeadH},
               ts_.ellipsize(Semibold, 12, app, W - 40),
               fg(0.50f), 0);
    for (size_t i = 0; i < wpWins_.size(); i++) {
        const DockWin& w = wpWins_[i];
        Rect row{x + kMenuPad, y + kMenuPad + kWpHeadH + kWpRowH * i, W - 2 * kMenuPad, kWpRowH};
        std::string id = "winpick:" + std::to_string(i);
        bool hot = hover_ == id;
        if (hot) r.rect(row, kMenuHiR, kMenuAccent);
        Color c = hot ? Color::white() : w.minimized ? fg(0.55f) : ink();
        if (w.active) symbol({row.x + 6, row.cy() - 5.5f, 11, 11}, "checkmark", c, 0);
        float tx = row.x + 22, right = row.right() - 10.5f;
        if (w.minimized) {
            float mw = ts_.measure(Regular, 12, tr("Minimized"));
            ts_.drawIn(r, Regular, 12, {right - mw, row.y, mw, row.h}, tr("Minimized"),
                       hot ? Color::white(0.85f) : fg(0.40f), 0);
            right -= mw + 12;
        }
        std::string title = w.title.empty() ? app : w.title;
        ts_.drawIn(r, Regular, 13, {tx, row.y, right - tx, row.h}, ts_.ellipsize(Regular, 13, title, right - tx), c, 0);
        hits.push_back({id, row});
    }
    r.setOpacity(1);
}

// ------------------------------------------------------------------ Downloads, as a list
void Shell::openDownloads() {
    dlItems_.clear();
    const std::string dir = downloadsDir();
    struct Item { DlEntry e; time_t added; };
    std::vector<Item> items;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* de = readdir(d)) {
            std::string name = de->d_name;
            if (name.empty() || name[0] == '.') continue;
            std::string path = dir + "/" + name;
            struct stat st{};
            if (stat(path.c_str(), &st) != 0) continue;
            DlEntry e{path, name, "", S_ISDIR(st.st_mode), false};
            struct stat ls{};
            e.link = lstat(path.c_str(), &ls) == 0 && S_ISLNK(ls.st_mode);
            if (!e.dir) {
                // an alias: the kind its original's name says ("notes" -> "notes.md")
                std::string kindName = name;
                if (e.link)
                    if (char* real = realpath(path.c_str(), nullptr)) {
                        const char* slash = strrchr(real, '/');
                        kindName = slash ? slash + 1 : real;
                        free(real);
                    }
                e.image = isPicture(kindName);
                e.theme = fileIcon(guessType(kindName));
                if (e.theme == "file") e.icon = typeIcon(kindName);   // nothing of the set's own: the icon theme's
            }
            // "Date Added": when it landed in the folder (a finished download
            // is renamed into place, which is a change of the inode)
            items.push_back({e, std::max(st.st_ctime, st.st_mtime)});
        }
        closedir(d);
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.added > b.added; });
    dlTotal_ = items.size();
    // as many as fit between the menu bar and the Dock
    Rect icon = hitRect("dock:downloads");
    float room = (icon.w > 0 ? icon.y : H_ - 120) - kMenuBarH - 40 - 2 * kMenuPad - 2 * kDlRowH;
    size_t fit = (size_t)std::clamp((int)(room / kDlRowH), 3, 14);
    for (size_t i = 0; i < items.size() && i < fit; i++) dlItems_.push_back(items[i].e);
    dlOpen_ = true;
    dlOpenedAt_ = motion::now();
    wpFor_.clear();
    wpCandidate_.clear();
    dockMenuFor_.clear();
    menuOpen_ = -1;
    ccOpen_ = false;
    ncOpen_ = false;
    redrawAll();
}

void Shell::closeDownloads() {
    if (!dlOpen_) return;
    dlOpen_ = false;
    redrawAll();
}

void Shell::downloadsClick(const std::string& h) {
    if (h == "dl:bg") return;
    if (h == "dl:open") {
        closeDownloads();
        startApp("files", "downloads");
        return;
    }
    if (h.rfind("dl:", 0) == 0) {
        size_t i = std::stoul(h.substr(3));
        if (i >= dlItems_.size()) return;
        DlEntry e = dlItems_[i];
        closeDownloads();
        if (e.dir) startApp("files", e.path);
        else if (e.image && findApp("preview")) startApp("preview", e.path);
        else if (e.theme == "file package" && e.name.size() > 4 && e.name.compare(e.name.size() - 4, 4, ".deb") == 0)
            startApp("packages", e.path);   // Package Installer
        else spawnDetached({"gio", "open", e.path});
        return;
    }
    closeDownloads();   // anywhere else: away it goes (a click on Downloads itself only closes it)
}

void Shell::drawDownloads() {
    float e = tweenTo(dlTw_, dlOpen_, motion::kQuick * 1.4f, motion::kFast);
    if (e <= 0.001f) {
        dlRect_ = {};
        return;
    }
    Rect icon = hitRect("dock:downloads");
    if (icon.w <= 0) return;
    gfx::Renderer& r = R();
    if (r.takeDecoded()) animating_ = true;   // thumbnails arriving

    const bool empty = dlItems_.empty();
    const float H = 2 * kMenuPad + kDlRowH * (empty ? 1 : dlItems_.size()) + 11 + kDlRowH;
    const float W = kDlW;
    Rect full{std::clamp(icon.cx() - W / 2, 8.f, W_ - W - 8), icon.y - 12 - H, W, H};
    dlRect_ = full;

    // the zoom: from the icon to its place, on a spring when opening (a little overshoot), straight back
    // when closing. Its contents stay full size, uncovered by the growing panel.
    float k;
    if (dlOpen_) {
        float t = (float)(motion::now() - dlOpenedAt_) / motion::slow();
        k = motion::spring(std::max(0.f, t), 0.38f, 0.78f);
        if (t < 1.2f) animating_ = true;
    } else {
        k = motion::easeInOut(e);
    }
    auto mix = [&](float a, float b) { return a + (b - a) * k; };
    Rect from{icon.x, icon.y, icon.w, icon.h};
    Rect pr{mix(from.x, full.x), mix(from.y, full.y), std::max(1.f, mix(from.w, full.w)),
            std::max(1.f, mix(from.h, full.h))};
    float rad = mix(icon.w * 0.225f, kMenuR);
    float op = dlOpen_ ? std::min(1.f, k * 2.2f) : e;

    BlurFx fx{this, 1 - op};
    r.setOpacity(op);
    r.shadow(pr.offset(0, 10), rad, 30, Color::black(isDark() ? 0.40f : 0.2f));
    r.glass(pr, rad, menuGlass());
    popoverBorder(r, pr, rad);
    fx.r = pr;
    fx.rad = rad;
    auto& hits = cur_->hits;
    hits.push_back({"dl:bg", full});

    r.pushClip(pr);
    const float t0 = dlOpen_ ? (float)(motion::now() - dlOpenedAt_) / motion::slow() : 9.f;
    // the rows come in from the bottom (the end nearest the icon) upwards, 18 ms apart
    auto rowIn = [&](size_t fromBottom) {
        float d = std::clamp((t0 - 0.06f - fromBottom * 0.018f) / 0.22f, 0.f, 1.f);
        return motion::easeInOut(d);
    };
    const size_t n = empty ? 1 : dlItems_.size();
    float y = full.y + kMenuPad;
    for (size_t i = 0; i < n; i++, y += kDlRowH) {
        Rect row{full.x + kMenuPad, y, W - 2 * kMenuPad, kDlRowH};
        float a = rowIn(n - i + 1);
        if (a <= 0) {
            animating_ = true;
            continue;
        }
        if (a < 1) animating_ = true;
        Rect rr = row.offset(0, (1 - a) * 8);
        r.setOpacity(op * a);
        if (empty) {
            ts_.drawIn(r, Regular, 13, rr, tr("No Items"), fg(0.45f), 1);
            continue;
        }
        const DlEntry& it = dlItems_[i];
        std::string id = "dl:" + std::to_string(i);
        bool hot = hover_ == id && dlOpen_;
        if (hot) r.rect(rr, kMenuHiR, kMenuAccent);
        Rect ib{rr.x + 8, rr.cy() - kDlIcon / 2, kDlIcon, kDlIcon};
        bool drawn = false;
        if (it.image) {
            int px = (int)std::lround(kDlIcon * r.scale());
            if (gfx::Texture tx = r.loadImageAsync(it.path, px, px, true); tx && tx.w > 0) {
                float s = std::min(ib.w / tx.w, ib.h / tx.h);
                Rect p{ib.cx() - tx.w * s / 2, ib.cy() - tx.h * s / 2, tx.w * s, tx.h * s};
                r.rect(p.inset(-1), 2, Color::white(0.9f));
                r.image(p, tx.id, 0);
                drawn = true;
            }
        }
        if (!drawn) {
            if (it.dir) {   // the folder icon of Velocity's own set (as in Files), else the icon theme's
                static const std::string folder = apps::findIcon("folder");
                if (gfx::Texture t = icons_.themeIcon(r, "folder default", ib.w)) r.image(ib.inset(-1), t.id, 0);
                else if (!folder.empty()) appIcon(ib.inset(-2), 8, folder);
                else symbol(ib.inset(1), "folder.fill", Color::rgb(100, 178, 255), 105);
            } else if (gfx::Texture t; !it.theme.empty() && it.theme != "file" &&
                       (t = icons_.themeIcon(r, it.theme, ib.w))) {
                r.image(ib.inset(-1), t.id, 0);   // the icon set's document, archive or program
            } else if (!it.icon.empty()) {
                appIcon(ib.inset(-2), 8, it.icon);
            } else if (gfx::Texture t = icons_.themeIcon(r, "file", ib.w)) {
                r.image(ib.inset(-1), t.id, 0);   // the set's blank page
            } else {
                symbol(ib.inset(2), "document", hot ? Color::white() : fg(0.6f), 0);
            }
        }
        if (it.link)   // an alias: the arrow in the corner (drawn on the whole icon's square)
            if (gfx::Texture t = icons_.themeIcon(r, "emblem alias", ib.w)) r.image(ib.inset(-1), t.id, 0);
        float tx = ib.right() + 10, right = rr.right() - 10;
        if (it.dir) {
            symbol({right - 8, rr.cy() - 5, 7, 10}, "chevron.right", hot ? Color::white() : fg(0.45f), 0);
            right -= 16;
        }
        ts_.drawIn(r, Regular, 13, {tx, rr.y, right - tx, rr.h}, ts_.ellipsize(Regular, 13, it.name, right - tx),
                   hot ? Color::white() : ink(), 0);
        hits.push_back({id, row});
    }
    // the foot: a line, then Open in Files (with how many more there are)
    {
        float a = rowIn(0);
        r.setOpacity(op * a);
        r.rect({full.x + 16, y + 5, W - 32, 1}, 0, fg(0.12f));
        Rect row{full.x + kMenuPad, y + 11, W - 2 * kMenuPad, kDlRowH};
        row = row.offset(0, (1 - a) * 8);
        bool hot = hover_ == "dl:open" && dlOpen_;
        if (hot) r.rect(row, kMenuHiR, kMenuAccent);
        Color c = hot ? Color::white() : ink();
        float right = row.right() - 10;
        if (dlTotal_ > dlItems_.size()) {
            std::string more = trf("%1 more", std::to_string(dlTotal_ - dlItems_.size()));
            float mw = ts_.measure(Regular, 12, more);
            ts_.drawIn(r, Regular, 12, {right - mw, row.y, mw, row.h}, more, hot ? Color::white(0.85f) : fg(0.45f), 0);
            right -= mw + 10;
        }
        symbol({row.x + 10, row.cy() - 7, 16, 14}, "folder", c, 105);
        ts_.drawIn(r, Regular, 13, {row.x + 38, row.y, right - row.x - 38, row.h}, tr("Open in Files"), c, 0);
        hits.push_back({"dl:open", {row.x, y + 11, row.w, kDlRowH}});
    }
    r.popClip();
    r.setOpacity(1);
}

void Shell::drawFileIcon(const Rect& ib, const std::string& path, bool dir) {
    auto& r = R();
    struct Kind { bool image = false; std::string theme, icon; };
    static std::map<std::string, Kind> kinds;   // by name: what the name says it is
    if (!dir) {
        std::string name = path.substr(path.rfind('/') + 1);
        auto it = kinds.find(name);
        if (it == kinds.end()) {
            Kind k;
            k.image = isPicture(name);
            k.theme = fileIcon(guessType(name));
            if (k.theme == "file") k.icon = typeIcon(name);
            if (kinds.size() > 2000) kinds.clear();
            it = kinds.emplace(name, k).first;
        }
        const Kind& k = it->second;
        if (k.image) {
            int px = (int)std::lround(ib.w * r.scale() * 1.5f);
            if (r.takeDecoded()) animating_ = true;
            gfx::Texture tx = r.loadImageAsync(path, px, px, true);
            if (tx && tx.w > 0) {
                float s = std::min(ib.w / tx.w, ib.h / tx.h);
                Rect p{ib.cx() - tx.w * s / 2, ib.cy() - tx.h * s / 2, tx.w * s, tx.h * s};
                r.shadow(p.offset(0, 1), 3, 3, Color::black(0.25f));
                r.rect(p.inset(-1.5f), 3, Color::white(0.95f));
                r.image(p, tx.id, 2);
                return;
            }
            if (r.decoding()) animating_ = true;
        }
        if (gfx::Texture t; !k.theme.empty() && k.theme != "file" && (t = icons_.themeIcon(r, k.theme, ib.w))) {
            r.image(ib.inset(-1), t.id, 0);
        } else if (!k.icon.empty()) {
            appIcon(ib.inset(-2), 8, k.icon);
        } else if (gfx::Texture t = icons_.themeIcon(r, "file", ib.w)) {
            r.image(ib.inset(-1), t.id, 0);
        } else {
            symbol(ib.inset(2), "document", fg(0.6f), 0);
        }
        return;
    }
    static const std::string folder = apps::findIcon("folder");
    if (gfx::Texture t = icons_.themeIcon(r, "folder default", ib.w)) r.image(ib.inset(-1), t.id, 0);
    else if (!folder.empty()) appIcon(ib.inset(-2), 8, folder);
    else symbol(ib.inset(1), "folder.fill", Color::rgb(100, 178, 255), 105);
}

}  // namespace shell
