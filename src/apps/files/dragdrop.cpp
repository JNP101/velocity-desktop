// Files: drag and drop, and the selection band
#include "window.h"

namespace filesapp {

// ======================================================================= drag and drop
// Out: a press on an item that moves 5 px drags the selection, as text/uri-list (and the GNOME
// and plain-text forms other apps look for). In: a drag carrying file URIs lands on the folder under it,
// a sidebar place (the Trash: moved there), or else this window's folder. On the same disk it is a move,
// across disks a copy; Option (or Ctrl) held copies, Shift (or ⌘) moves (velocity-compositor tells us).

namespace {

bool sameDisk(const std::string& a, const std::string& b) {
    struct stat sa, sb;
    return stat(a.c_str(), &sa) == 0 && stat(b.c_str(), &sb) == 0 && sa.st_dev == sb.st_dev;
}

bool offers(const platform::DragOffer& o, const char* mime) {
    return std::find(o.mimes.begin(), o.mimes.end(), mime) != o.mimes.end();
}

// text/uri-list ("file:///a\r\nfile:///b\r\n", # comments) or x-special/gnome-copied-files
// ("copy\nfile:///a\nfile:///b"): the local paths in it
std::vector<std::string> pathsOf(const std::string& data) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < data.size()) {
        size_t end = data.find('\n', pos);
        if (end == std::string::npos) end = data.size();
        std::string line = data.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\0')) line.pop_back();
        if (line.empty() || line[0] == '#' || line.rfind("file:", 0) != 0) continue;
        if (gchar* f = g_filename_from_uri(line.c_str(), nullptr, nullptr)) {
            std::string p = f;
            g_free(f);
            while (p.size() > 1 && p.back() == '/') p.pop_back();
            if (std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
        }
    }
    return out;
}

} // namespace

void Files::drag(float x, float y) {
    if (band_.armed) {
        bandTo(x, y);
        return;
    }
    if (barDrag_) {
        float room = barTrack_.h - barKnobH_;
        if (room > 0) scrollTo((y - barGrab_ - barTrack_.y) / room * maxScroll_);
        return;
    }
    if (!press_.armed || std::hypot(x - press_.x, y - press_.y) < 5) return;
    press_.armed = false;
    if (renaming_ >= 0 || menu_.open || alert_.open || !sel_.count(press_.item)) return;
    beginDrag();
}

void Files::release() {
    if (barDrag_) {
        barDrag_ = false;
        barShownAt_ = now();
        animate();
    }
    if (press_.armed && press_.deferSelect && press_.item < (int)entries_.size()) selectOnly(press_.item);
    if (press_.armed && press_.toggleOff) {   // a ⌘-click that didn't drag: out of the selection
        sel_.erase(press_.item);
        if (lead_ == press_.item) anchor_ = lead_ = sel_.empty() ? -1 : *sel_.rbegin();
    }
    press_.armed = false;
    band_.armed = band_.on = false;
    redraw();
}

// the items a box (in the listing: scroll_ added) touches, from where the views lay them out
std::vector<int> Files::itemsIn(const Rect& b) const {
    std::vector<int> out;
    const Rect& A = areaRect_;
    for (size_t i = 0; i < entries_.size(); i++) {
        Rect it;
        if (view_ == ViewIcons) {   // 98 x 100 cells, 102 x 106 apart, from (14, 10) under the toolbar
            int c = (int)i % std::max(1, cols_), row = (int)i / std::max(1, cols_);
            it = {A.x + 14 + c * 102.f + 12, A.y + topPad_ + 10 + row * 106.f, 74, 96};   // the icon and its name
        } else {   // List: 24 high rows
            it = {A.x + 8, A.y + topPad_ + 4 + i * 24.f, A.w - 16, 24};
        }
        if (it.x < b.right() && b.x < it.right() && it.y < b.bottom() && b.y < it.bottom()) out.push_back((int)i);
    }
    return out;
}

void Files::bandTo(float x, float y) {
    band_.x1 = x;
    band_.y1 = y + scroll_;
    if (!band_.on && std::hypot(band_.x1 - band_.x0, band_.y1 - band_.y0) < 4) return;
    band_.on = true;
    Rect b{std::min(band_.x0, band_.x1), std::min(band_.y0, band_.y1), std::abs(band_.x1 - band_.x0),
           std::abs(band_.y1 - band_.y0)};
    sel_ = band_.base;
    auto in = itemsIn(b);
    for (int i : in) {
        // ⌘: the box flips what it covers; Shift and plain: adds
        if (band_.add && clickCmd() && band_.base.count(i)) sel_.erase(i);
        else sel_.insert(i);
    }
    if (!in.empty()) {
        lead_ = in.back();
        if (anchor_ < 0 || !band_.add) anchor_ = in.front();
    }
    animate();   // tick() scrolls while the pointer is held at the top or bottom edge
    redraw();
}

void Files::beginDrag() {
    auto paths = selectedPaths();
    if (paths.empty()) return;
    std::string uris, gnome = "copy", plain;
    for (auto& p : paths) {
        if (gchar* u = g_filename_to_uri(p.c_str(), nullptr, nullptr)) {
            uris += std::string(u) + "\r\n";
            gnome += "\n" + std::string(u);
            g_free(u);
        }
        plain += (plain.empty() ? "" : "\n") + p;
    }
    if (uris.empty()) return;
    // the item under the pointer on top, then (a few of) the others
    std::vector<FileEntry> shown;
    if (press_.item >= 0 && press_.item < (int)entries_.size()) shown.push_back(entries_[press_.item]);
    for (int i : sel_)
        if (i != press_.item && i < (int)entries_.size() && shown.size() < 3) shown.push_back(entries_[i]);
    size_t n = paths.size();
    bool thumbs = !isTrash();
    // out of the Trash things move (copies of trashed things aren't wanted)
    uint32_t actions = isTrash() ? platform::DndMove : platform::DndCopy | platform::DndMove;
    dragging_ = paths;
    bool ok = startDrag({{"text/uri-list", uris}, {"x-special/gnome-copied-files", gnome},
                         {"text/plain;charset=utf-8", plain}, {"text/plain", plain}},
                        actions, 132, 112, 66, 44,
                        [this, shown, n, thumbs](const Rect& f) { paintDragImage(f, shown, n, thumbs); },
                        [this](uint32_t action) {
                            dragging_.clear();
                            if (action == platform::DndMove) dirty_ = true;   // they left this folder
                            redraw();
                        });
    if (!ok) dragging_.clear();
}

// What follows the pointer: the icons (a small fanned stack for several), the name, and a count badge.
void Files::paintDragImage(const Rect& f, const std::vector<FileEntry>& shown, size_t n, bool thumbs) {
    auto& R = r();
    Rect ic{f.cx() - 32, f.y + 12, 64, 64};
    for (int k = (int)std::min<size_t>(shown.size(), 3) - 1; k >= 0; k--) {
        R.setOpacity(k ? 0.55f : 0.9f);
        drawIcon(shown[k], {ic.x + k * 7.f, ic.y - k * 4.f, 64, 64}, true, thumbs);
    }
    R.setOpacity(0.9f);
    if (!shown.empty()) {
        std::string name = ts().ellipsize(Regular, 12, shown[0].name, f.w - 14);
        float tw = ts().measure(Regular, 12, name);
        Rect lb{f.cx() - tw / 2 - 5, ic.bottom() + 6, tw + 10, 18};
        R.rect(lb, 5, kAccent);
        ts().drawIn(R, Regular, 12, lb, name, Color::white(), 1);
    }
    if (n > 1) {
        std::string c = std::to_string(n);
        float bw = std::max(20.f, ts().measure(Semibold, 11.5f, c) + 12);
        Rect b{std::min(ic.right() - 6, f.right() - bw - 1), f.y + 1, bw, 20};
        R.setOpacity(1);
        R.rect(b, 10, Color::rgb(255, 59, 48));
        ts().drawIn(R, Semibold, 11.5f, b, c, Color::white(), 1);
    }
    R.setOpacity(1);
}

Files::DropTarget Files::dropTarget(float x, float y) {
    DropTarget t;
    if (gChooser.on || alert_.open || menu_.open) return t;
    std::string h = hitAt(x, y);
    auto dragged = [&](const std::string& p) {
        return std::find(dragging_.begin(), dragging_.end(), p) != dragging_.end();
    };
    if (h.rfind("side:", 0) == 0) {
        auto pl = places();
        int i = std::stoi(h.substr(5));
        if (i < 0 || i >= (int)pl.size() || pl[i].header || pl[i].path.empty() || pl[i].path == kAppsPlace ||
            pl[i].path == kNetPlace || pl[i].path == kComputerPlace ||
            dragged(pl[i].path))   // (empty: a drive not mounted)
            return t;
        t.side = i;
        t.dest = pl[i].path;
        t.trash = pl[i].path == files::trashFiles();
        return t;
    }
    if (h.rfind("item:", 0) == 0) {
        int i = std::stoi(h.substr(5));
        if (i >= 0 && i < (int)entries_.size() && entries_[i].dir && !entries_[i].path.empty() && !isTrash()) {
            if (dragged(entries_[i].path)) return t;   // not into itself
            t.item = i;
            t.dest = entries_[i].path;
            return t;
        }
    }
    // anywhere else in the window: this folder
    if (notFolder() || cwd_.empty()) return t;
    t.dest = cwd_;
    t.trash = isTrash();
    t.here = true;
    return t;
}

platform::DropAnswer Files::dragOver(const platform::DragOffer& o) {
    bool uris = offers(o, "text/uri-list"), gnome = offers(o, "x-special/gnome-copied-files");
    DropTarget t = (uris || gnome) ? dropTarget(o.x, o.y) : DropTarget{};
    // ours, into the folder they are already in: nothing to do
    if (!t.dest.empty() && o.fromUs && !dragging_.empty() &&
        std::all_of(dragging_.begin(), dragging_.end(), [&](const std::string& p) {
            return files::parentOf(p) == t.dest;
        }))
        t = {};
    // things only the source may copy don't go to the Trash
    if (t.trash && !(o.sourceActions & platform::DndMove)) t = {};
    dropItem_ = t.item;
    dropSide_ = t.side;
    dropHere_ = t.here && !t.dest.empty();
    dropFromUs_ = o.fromUs;
    if (t.dest.empty()) return {};
    platform::DropAnswer a;
    a.mime = uris ? "text/uri-list" : "x-special/gnome-copied-files";
    if (t.trash) {
        a.actions = a.preferred = platform::DndMove;
    } else {
        a.actions = platform::DndCopy | platform::DndMove;
        // the rule: a move on the same disk, a copy onto another (known now only for our own drags;
        // other sources' items are checked at the drop)
        a.preferred = o.fromUs && !dragging_.empty() && !sameDisk(dragging_[0], t.dest) ? platform::DndCopy
            : platform::DndMove;
    }
    return a;
}

void Files::dragLeave() {
    dropItem_ = dropSide_ = -1;
    dropHere_ = false;
}

void Files::drop(float x, float y, uint32_t action, const std::string&, const std::string& data) {
    DropTarget t = dropTarget(x, y);
    dragLeave();
    std::vector<std::string> paths = pathsOf(data);
    if (t.dest.empty() || paths.empty()) return;
    if (t.trash) {
        std::vector<std::string> go;
        for (auto& p : paths)
            if (!files::inTrash(p)) go.push_back(p);
        if (go.empty()) return;
        if (inUse(go)) return;
        std::vector<std::pair<std::string, std::string>> where;
        std::string e = files::trash(go, &where);
        files::undo::Step st{"trash", {}, {}};
        for (auto& [p, at] : where) st.items.push_back({"", p, at});
        files::undo::push(st);
        if (!e.empty()) alert(tr("The items couldn't be moved to the Trash."), e);
        dirty_ = true;
        return;
    }
    bool move = action == platform::DndMove;
    // another app's items, from another disk: copied (ours were settled while dragging)
    if (move && !dropFromUs_ && !sameDisk(paths[0], t.dest)) move = false;
    // a folder can't go into itself (transfer() says so too, but only after starting)
    for (auto& p : paths)
        if (t.dest == p || t.dest.rfind(p + "/", 0) == 0) {
            alert(move ? trf("“%1” can't be moved into itself.", files::baseName(p))
                       : trf("“%1” can't be copied into itself.", files::baseName(p)), "");
            return;
        }
    if (inUse(paths)) return;
    startTransfer(paths, t.dest, move, move ? "move" : "copy");
    redraw();
}

} // namespace filesapp
