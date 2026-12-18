// Files: what is done to files (open, rename, trash, paste, alias, Get Info, copies and moves, Undo) and the context
// menu
#include "window.h"

namespace filesapp {

// ======================================================================= copies and moves

void Files::startTransfer(const std::vector<std::string>& paths, const std::string& dest, bool move, const char* kind) {
    auto t = files::transfer(paths, dest, move);
    t->kind = kind;
    transfers_.push_back(t);
    shownT_[t.get()] = {now()};
    animate();
    redraw();
}

void Files::startArchive(std::shared_ptr<files::Transfer> t) {
    transfers_.push_back(t);
    shownT_[t.get()] = {now()};
    animate();
    redraw();
}

void Files::compressSelection() {
    if (isVirtual() || isTrash()) return;
    std::vector<std::string> paths;
    for (int i : sel_)
        if (i < (int)entries_.size() && entries_[i].app < 0 && !entries_[i].path.empty())
            paths.push_back(entries_[i].path);
    if (paths.empty()) return;
    std::sort(paths.begin(), paths.end());
    if (inUse(paths)) return;
    startArchive(files::compress(paths, files::parentOf(paths[0])));
}

void Files::shareNearby() {
    if (isVirtual() || isTrash()) return;
    std::vector<std::string> paths;
    for (int i : sel_)
        if (i < (int)entries_.size() && entries_[i].app < 0 && !entries_[i].path.empty())
            paths.push_back(entries_[i].path);
    if (paths.empty()) return;
    withToken([paths](std::string token) { launch("nearby", paths, token); });
}

void Files::expandSelection() {
    std::vector<std::string> archives;
    for (int i : sel_)
        if (i < (int)entries_.size() && files::isArchive(entries_[i].name) && !entries_[i].dir)
            archives.push_back(entries_[i].path);
    if (inUse(archives)) return;
    for (int i : sel_)
        if (i < (int)entries_.size() && files::isArchive(entries_[i].name) && !entries_[i].dir)
            startArchive(files::expand(entries_[i].path, files::parentOf(entries_[i].path)));
}

void Files::transferEnded(const std::shared_ptr<files::Transfer>& t) {
    shownT_.erase(t.get());
    if (clashing_ == t) {
        clashing_.reset();
        alert_.open = false;
    }
    {   // what it did (all of it, or as far as it got when stopped), for Undo
        std::lock_guard<std::mutex> l(t->m);
        files::undo::Step st{t->kind, {}, {}};
        for (auto& [from, to] : t->items) st.items.push_back({from, to, ""});
        for (auto& [path, at] : t->replaced) st.replaced.push_back({path, "", at});
        files::undo::push(st);
    }
    if (t->dest == cwd_) {
        reload();
        std::vector<std::string> names;
        for (auto& p : t->created) names.push_back(files::baseName(p));
        selectNames(names);
    } else if (t->move) {
        dirty_ = true;   // moved out of here (the file monitor says so too, a little later)
    }
    if (!t->error.empty())
        alert(t->kind == "expand" ? tr("The archive couldn't be expanded.") : t->kind == "compress"
              ? tr("The items couldn't be compressed.")
              : t->move ? tr("The items couldn't be moved.") : tr("The items couldn't be copied."), t->error);
    redraw();
}

// a copy waiting on a name already taken: its question, as the alert (one at a time)
void Files::askClash() {
    if (clashing_ || alert_.open) return;
    for (auto& t : transfers_) {
        std::lock_guard<std::mutex> l(t->m);
        if (!t->asking) continue;
        const files::Clash& c = t->clash;
        clashing_ = t;
        clashAll_ = false;
        std::string title = c.dstDir ? trf("A folder named “%1” already exists in this location.", c.name)
                                     : trf("An item named “%1” already exists in this location.", c.name);
        std::string msg;
        if (c.dstDir) msg = tr("Replacing it moves the folder that's there, and everything in it, to the Trash.");
        else {
            msg = t->move ? tr("Do you want to replace it with the one you're moving?")
                : tr("Do you want to replace it with the one you're copying?");
            if (!c.srcDir && c.srcTime != c.dstTime)
                msg += " " + (c.srcTime > c.dstTime ? trf("The one there is older (%1).", dateOf(c.dstTime))
                                                    : trf("The one there is newer (%1).", dateOf(c.dstTime)));
            msg += " " + tr("What's there goes to the Trash.");
        }
        alert(title, msg, {{N_("Stop"), ActClashStop}, {N_("Skip"), ActClashSkip}, {N_("Keep Both"), ActClashKeepBoth},
                           {N_("Replace"), ActClashReplace}});
        alert_.check = t->clashesLeft > 0 ? tr("Apply to All") : "";
        redraw();
        return;
    }
}

// a size or time as Files writes it: "2 minutes"
static std::string timeLeft(double s) {
    if (s < 5) return tr("A few seconds left");
    if (s < 60) return trn("About %1 second left", "About %1 seconds left", (long long)(std::ceil(s / 5) * 5));
    if (s < 3600) return trn("About %1 minute left", "About %1 minutes left", (long long)std::ceil(s / 60));
    return trn("About %1 hour left", "About %1 hours left", (long long)std::ceil(s / 3600));
}

float Files::copyProgress(const std::string& path) {
    if (path.empty()) return -1;
    for (auto& t : transfers_) {
        if (now() - shownT_[t.get()].since < 0.4f) continue;
        std::lock_guard<std::mutex> l(t->m);
        if (t->currentTo != path) continue;
        long long total = t->itemTotal;
        return total > 0 ? std::clamp((float)((double)(t->bytes - t->itemStart) / (double)total), 0.f, 1.f) : 0.f;
    }
    return -1;
}

// Copies and moves taking more than a moment: a row each over the status bar (what, how far, the time left),
// with Pause / Resume and Stop
void Files::buildTransfers(ui::Node& content) {
    auto& L = layout();
    auto& R = r();
    std::vector<std::shared_ptr<files::Transfer>> shown;
    for (auto& t : transfers_)
        if (now() - shownT_[t.get()].since > 0.4f) shown.push_back(t);
    if (shown.empty()) return;
    ui::Node& box = L.box().column().pad(14, 6).gap(2);
    box.onPaint([&R](const Rect& f) { R.rect({f.x, f.y, f.w, 1}, 0, kLine); });
    for (auto& t : shown) {
        TransferShown& ts_ = shownT_[t.get()];
        bool paused = t->paused;
        if (paused && ts_.pausedAt < 0) ts_.pausedAt = now();
        if (!paused && ts_.pausedAt >= 0) {
            ts_.pausedFor += now() - ts_.pausedAt;
            ts_.pausedAt = -1;
        }
        std::string cur;
        {
            std::lock_guard<std::mutex> l(t->m);
            cur = t->current;
        }
        std::string where = placeName(t->dest);
        std::string title = t->kind == "expand" ? trf("Expanding “%1”", cur)
                          : t->kind == "compress"
                              ? (t->count == 1 && !cur.empty() ? trf("Compressing “%1”", cur)
                                 : trf("Compressing %1 items", t->count))
                          : t->count == 1 && !cur.empty()
                                ? (t->move ? trf("Moving “%1” to “%2”", cur, where)
                                   : trf("Copying “%1” to “%2”", cur, where))
                                : (t->move ? trf("Moving %1 items to “%2”", t->count, where)
                                   : trf("Copying %1 items to “%2”", t->count, where));
        long long done = t->bytes, total = t->total;
        float frac = total > 0 ? (float)std::min(1.0, (double)done / total) : t->count ? (float)t->finished / t->count
            : 0;
        std::string detail;
        bool waiting;
        {
            std::lock_guard<std::mutex> l(t->m);
            waiting = t->asking;
        }
        if (t->preparing) detail = tr("Preparing…");
        else if (waiting) detail = tr("Waiting for your answer…");
        else {
            detail = total > 0 ? trf("%1 of %2", humanBytes((uintmax_t)done), humanBytes((uintmax_t)total))
                               : trf("%1 of %2 items", (int)t->finished, t->count);
            double active = now() - ts_.since - ts_.pausedFor - (paused ? now() - ts_.pausedAt : 0);
            if (paused) detail += " — " + tr("Paused");
            else if (total > 0 && done > 0 && active > 1.5)
                detail += " — " + timeLeft((total - done) / (done / active));
        }
        std::string key = std::to_string((uintptr_t)t.get());
        ui::Node& row = L.box().row().h(44).gap(10).align(YGAlignCenter);
        ui::Node& text = L.box().column().grow().shrink(1).gap(4);
        text.add(L.label(ts().ellipsize(Medium, 12, title, 520), Medium, 12, kInk));
        ui::Node& bar = L.box().h(5).wPct(100);
        bar.onPaint([&R, frac, paused](const Rect& f) {
            R.rect(f, 2.5f, fg(0.1f));
            if (frac > 0) R.rect({f.x, f.y, std::max(5.f, f.w * frac), f.h}, 2.5f, paused ? fg(0.35f) : kAccent);
        });
        text.add(bar);
        text.add(L.label(detail, Regular, 11, kInk2));
        row.add(text);
        auto button = [&](const std::string& hid, const char* sym, int fallback) {
            bool hot = hover() == hid;
            ui::Node& b = L.box().size(22, 22).hit(hid);
            b.onPaint([this, &R, hot, sym, fallback](const Rect& f) {
                if (hot) R.rect(f, 11, fg(0.1f));
                symbol(f.inset(5), sym, hot ? kInk : kInk2, fallback);
            });
            row.add(b);
        };
        if (!t->preparing) button("tpause:" + key, paused ? "play.fill" : "pause.fill", -1);
        button("tstop:" + key, "xmark.circle.fill", -1);
        box.add(row);
    }
    content.add(box);
}

// ======================================================================= Undo / Redo

void Files::undoRedo(bool redo) {
    if (renaming_ >= 0) return;
    std::string err;
    std::vector<std::string> paths;
    files::undo::Step step;
    if (files::undo::peek(redo, step)) {   // what it would move, rename or trash: not while in use
        std::vector<std::string> touched;
        struct stat st;
        for (auto& it : step.items)
            for (auto* p : {&it.a, &it.b, &it.c})
                if (!p->empty() && lstat(p->c_str(), &st) == 0) touched.push_back(*p);
        if (inUse(touched)) return;
    }
    if (!files::undo::perform(redo, err, paths)) return;
    reload();
    std::vector<std::string> here;
    for (auto& p : paths)
        if (files::parentOf(p) == cwd_) here.push_back(files::baseName(p));
    if (!here.empty()) selectNames(here);
    if (!err.empty()) alert(redo ? tr("The action couldn't be redone.") : tr("The action couldn't be undone."), err);
    redraw();
}

// ======================================================================= doing things

// a Velocity OS app installed beside this one, or on PATH
static bool haveSphereApp(const std::string& id) {
    std::string exe = "velocity-" + id;
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && access((self.parent_path() / exe).c_str(), X_OK) == 0) return true;
    const char* path = getenv("PATH");
    for (std::string dirs = path ? path : ""; !dirs.empty();) {
        size_t c = dirs.find(':');
        std::string d = dirs.substr(0, c);
        dirs = c == std::string::npos ? "" : dirs.substr(c + 1);
        if (!d.empty() && access((d + "/" + exe).c_str(), X_OK) == 0) return true;
    }
    return false;
}

void Files::openEntry(int i) {
    if (i < 0 || i >= (int)entries_.size()) return;
    FileEntry e = entries_[i];
    if (e.link && e.broken) {
        brokenAlias(e);
        return;
    }
    if (e.dir) {
        navigate(e.path);
        return;
    }
    if (notMounted(e)) {   // This Computer: a disk not mounted yet
        mountDrive(e.path.substr(6));
        return;
    }
    if (e.type == "x-sphere/network") {
        navigate(kNetPlace);
        return;
    }
    if (e.type == "x-sphere/server") {   // its shares
        navigate(kNetPlace + e.path);
        return;
    }
    if (e.type == "x-sphere/share") {
        connectTo(e.path);
        return;
    }
    if (e.app >= 0) {
        const auto& all = apps::all();
        if (e.app < (int)all.size()) {
            apps::App a = all[e.app];
            withToken([this, a](std::string token) {
                std::string err;
                if (!apps::launch(a, token, &err)) alert(trf("“%1” can't be opened.", a.name), err);
                else apps::noteLaunched(a.id);
            });
        }
        return;
    }
    if (isTrash()) {
        alert(trf("“%1” is in the Trash.", e.name),
              tr("To use this item, first drag it out of the Trash (or use Put Back)."));
        return;
    }
    if (e.program) {
        // a program: run in a Terminal window; one without its execute
        // permission (not chmod +x) is left alone
        if (e.exec) runProgram(e.path);
        return;
    }
    std::string path = e.path;
    // an archive: expanded next to itself
    if (files::isArchive(e.name) && files::archivesAvailable() && !isVirtual()) {
        if (inUse({path})) return;
        startArchive(files::expand(path, files::parentOf(path)));
        return;
    }
    bool picture = e.type.rfind("image/", 0) == 0 && e.type != "image/svg+xml";
    bool deb = e.type == "application/vnd.debian.binary-package" || e.type == "application/x-deb";
    bool desktopEntry = path.size() > 8 && path.compare(path.size() - 8, 8, ".desktop") == 0;
    std::string type = e.type;
    withToken([this, path, picture, deb, desktopEntry, type](std::string token) {
        // pictures open in Preview (Open With still offers the others) unless another app was chosen for
        // them, .deb packages in Package Installer
        if (picture && haveSphereApp("preview") && !apps::defaultChosen(type) && launch("preview", {path}, token))
            return;
        if (deb && haveSphereApp("packages") && launch("packages", {path}, token)) return;
        // a kind of file nothing opens, or several apps could and none was chosen: ask which (and whether
        // always), as the first time a kind of file is opened
        if (!desktopEntry && apps::shouldAsk(path) && apps::chooseApp({path}, token, true)) return;
        std::string err = files::open(path, token);
        if (!err.empty()) alert(trf("The document “%1” couldn't be opened.", files::baseName(path)), err);
    });
}

// Runs a program in a new Terminal window, in its own folder; the window stays when it ends
// ("[Process completed]"), so what it printed can be read.
void Files::runProgram(const std::string& given) {
    const std::string path = absolutePath(given);   // Terminal starts in its folder: a relative path would miss
    auto quote = [](const std::string& v) {
        std::string q = "'";
        for (char c : v) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
        return q + "'";
    };
    std::string done = "[" + tr("Process completed") + "]";
    // the tab is named after the program (a window title escape), not after what runs at the moment
    std::string cmd = "printf '\\033]0;%s\\007' " + quote(files::baseName(path)) + "; " + quote(path) +
                      "; printf '\\n\\033[2m%s\\033[0m\\n' " + quote(done) +
                      "; stty -echo 2>/dev/null; exec sleep 2147483647";
    std::string dir = files::parentOf(path);
    withToken([this, dir, cmd](std::string token) {
        if (!launch("terminal", {dir, "-e", cmd}, token)) alert(tr("Terminal couldn't be opened."), "");
    });
}

void Files::openSelection() {
    auto s = selection();
    if (s.size() == 1) {
        openEntry(s[0]);
        return;
    }
    for (int i : s)   // several: files open, folders get their own windows
        if (entries_[i].dir) openApp("files", entries_[i].path);
        else openEntry(i);
}

void Files::startRename(int i) {
    if (i < 0 || i >= (int)entries_.size() || notFolder() || isTrash()) return;
    selectOnly(i);
    renaming_ = i;
    const std::string& n = entries_[i].name;
    // the name without its extension is selected
    size_t dot = n.find_last_of('.');
    size_t end = !entries_[i].dir && dot != std::string::npos && dot > 0 ? dot : n.size();
    edit_.set(n, 0, end);
    caretT0_ = now();
    ensureVisible(i);
    redraw();
}

void Files::commitRename() {
    int i = renaming_;
    renaming_ = -1;
    if (i < 0 || i >= (int)entries_.size()) return;
    std::string to = edit_.text;
    if (to == entries_[i].name) return;
    if (inUse({entries_[i].path})) return;
    std::string newPath;
    std::string err = files::renameTo(entries_[i].path, to, &newPath);
    if (!err.empty()) {
        alert(trf("“%1” can't be renamed.", entries_[i].name), err);
        return;
    }
    if (newPath != entries_[i].path) files::undo::push({"rename", {{entries_[i].path, newPath, ""}}, {}});
    reload();
    selectNames({to});
}

void Files::newFolder() {
    if (notFolder() || isTrash()) return;
    std::string made;
    std::string err = files::makeFolder(cwd_, &made);
    if (!err.empty()) {
        alert(tr("The folder couldn't be created."), err);
        return;
    }
    files::undo::push({"newfolder", {{"", made, ""}}, {}});
    reload();
    for (size_t i = 0; i < entries_.size(); i++)
        if (entries_[i].path == made) startRename((int)i);
}

void Files::trashSelection() {
    auto paths = selectedPaths();
    if (paths.empty() || notFolder()) return;
    if (isTrash()) return;
    if (inUse(paths)) return;
    std::vector<std::pair<std::string, std::string>> where;
    std::string err = files::trash(paths, &where);
    files::undo::Step st{"trash", {}, {}};
    for (auto& [p, at] : where) st.items.push_back({"", p, at});
    files::undo::push(st);
    if (!err.empty()) alert(tr("The items couldn't be moved to the Trash."), err);
    sel_.clear();
    reload();
}

void Files::putBack() {
    std::string err;
    if (inUse(selectedPaths())) return;
    files::undo::Step st{"putback", {}, {}};
    for (auto& p : selectedPaths()) {
        std::string to = files::trashOrigin(p);
        if (std::string e = files::putBack(p); !e.empty()) {
            if (err.empty()) err = e;
        } else st.items.push_back({"", to, ""});
    }
    files::undo::push(st);
    if (!err.empty()) alert(tr("The item couldn't be put back."), err);
    reload();
}

void Files::copySelection(bool cut) {
    auto paths = selectedPaths();
    if (paths.empty()) return;
    if (inUse(paths)) return;
    files::clipSet(paths, cut);
    refreshCut();   // cut: they fade at once (copied: what was cut before is whole again)
    redraw();
}

void Files::paste() {
    std::vector<std::string> paths;
    bool cut = false;
    if (notFolder() || isTrash() || !files::clipGet(paths, cut)) return;
    if (inUse(paths)) return;   // (opened since it was cut or copied: it stays on the clipboard)
    startTransfer(paths, cwd_, cut, cut ? "move" : "copy");
    if (cut) files::clipClear();   // moved: nothing left to paste
    refreshCut();
    redraw();
}

bool Files::refreshCut() {
    long long stamp = files::clipStamp();
    if (stamp == clipStamp_) return false;
    clipStamp_ = stamp;
    std::vector<std::string> paths;
    bool cut = false;
    std::set<std::string> now;
    if (files::clipGet(paths, cut) && cut) now.insert(paths.begin(), paths.end());
    if (now == cut_) return false;
    cut_ = std::move(now);
    return true;
}

void Files::duplicate() {
    auto paths = selectedPaths();
    if (paths.empty() || notFolder() || isTrash()) return;
    if (inUse(paths)) return;
    startTransfer(paths, cwd_, false, "duplicate");
}

void Files::makeAlias() {
    auto paths = selectedPaths();
    if (paths.empty() || isVirtual() || isTrash()) return;
    files::undo::Step step{"alias", {}, {}};
    std::vector<std::string> made;
    std::string err;
    for (auto& p : paths) {
        // the alias points at the original's whole path, so it still works moved elsewhere
        std::string name = files::freeName(cwd_, trf("%1 alias", files::baseName(p)), false);
        std::string to = files::join(cwd_, name);
        if (symlink(p.c_str(), to.c_str()) != 0) {
            err = trf("“%1”: %2", files::baseName(p), strerror(errno));
            continue;
        }
        step.items.push_back({p, to, ""});
        made.push_back(name);
    }
    files::undo::push(step);
    reload();
    if (!made.empty()) selectNames(made);
    if (!err.empty()) alert(tr("The alias couldn't be made."), err);
}

void Files::showOriginal() {
    auto s = selection();
    if (s.size() != 1 || !entries_[s[0]].link) return;
    FileEntry e = entries_[s[0]];
    if (e.broken) {
        brokenAlias(e);
        return;
    }
    std::string orig = originalOf(e.path);
    if (orig.empty()) return;
    navigate(files::parentOf(orig));
    selectNames({files::baseName(orig)});
}

void Files::brokenAlias(const FileEntry& e) {
    brokenAlias_ = e.path;
    alert(trf("The alias “%1” can't be opened because the original item can't be found.", e.name),
          trf("It points to %1, which isn't there now: it was moved, renamed or deleted, or is on a disk that isn't connected.",
              e.target),
          {{N_("Delete Alias"), ActDeleteAlias}, {N_("OK"), 0}});
}

void Files::spawnInfo(const std::vector<std::string>& paths) {
    // one Info window per item (each its own process)
    for (auto& p : paths) {
        std::string path = p;
        withToken([path](std::string token) { launch("files", {"--info", path}, token); });
    }
}

void Files::getInfo() {
    auto s = selection();
    {
        std::vector<std::string> paths = selectedPaths();
        if (s.empty() && !notFolder()) paths = {cwd_};
        if (!paths.empty()) {
            spawnInfo(paths);
            return;
        }
    }
    const FileEntry* e = s.empty() ? nullptr : &entries_[s[0]];
    std::string name;
    std::vector<std::string> lines;
    if (!e) {   // the folder itself
        name = placeName(cwd_);
        lines.push_back(trf("Kind: %1", tr("Folder")));
        lines.push_back(trf("Contains: %1", trn("%1 item", "%1 items", (long long)entries_.size())));
        lines.push_back(trf("Where: %1", tilde(cwd_)));
        if (hasFree_) lines.push_back(trf("Available: %1", humanBytes(freeBytes_)));
    } else if (e->app >= 0) {
        const auto& a = apps::all()[e->app];
        name = a.name;
        lines.push_back(trf("Kind: %1", tr("Application")));
        lines.push_back(trf("ID: %1", a.id));
        if (!a.comment.empty()) lines.push_back(a.comment);
    } else {
        name = e->name;
        lines.push_back(trf("Kind: %1", kindOf(*e)));
        if (e->dir) {
            std::error_code ec;
            size_t n = 0;
            for (auto it = fs::directory_iterator(e->path, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
                n++;
            lines.push_back(trf("Contains: %1", trn("%1 item", "%1 items", (long long)n)));
        } else {
            lines.push_back(trf("Size: %1",
                                humanBytes(e->size) + " (" + trn("%1 byte", "%1 bytes", (long long)e->size) + ")"));
        }
        lines.push_back(trf("Where: %1", tilde(files::parentOf(e->path))));
        if (isTrash()) {
            std::string o = files::trashOrigin(e->path);
            if (!o.empty()) lines.push_back(trf("Originally in: %1", tilde(files::parentOf(o))));
        }
        lines.push_back(trf("Modified: %1", dateOf(e->mtime)));
        if (s.size() > 1) lines.push_back(trf("(and %1 more selected)", s.size() - 1));
    }
    std::string msg;
    for (auto& l : lines) msg += (msg.empty() ? "" : "\n") + l;
    alert(name, msg);
}

bool Files::inUse(const std::vector<std::string>& paths) {
    if (paths.empty()) return false;
    std::vector<pid_t> except;
    if (qlPid_ > 0) except.push_back(qlPid_);   // our own Quick Look
    auto uses = files::whoUses(paths, except);
    if (uses.empty()) return false;
    std::set<std::string> items;
    for (auto& u : uses) items.insert(u.item);
    std::string title = items.size() == 1 ? trf("“%1” is in use.", files::baseName(*items.begin()))
                      : paths.size() == items.size() ? trf("These %1 items are in use.", items.size())
                                                      : trf("%1 of these items are in use.", items.size());
    // a line for each: who, what (inside a folder: the way to it), and the process to find it by
    std::string msg;
    const size_t most = 6;
    for (size_t i = 0; i < uses.size() && i < most; i++) {
        const auto& u = uses[i];
        std::string what = files::baseName(u.item) + u.file.substr(u.item.size());
        std::string line;
        switch (u.how) {
        case files::Use::Open: line = trf("%1 has “%2” open (process %3).", u.program, what, u.pid); break;
        case files::Use::WorkingIn: line = trf("%1 is working in “%2” (process %3).", u.program, what, u.pid); break;
        case files::Use::Running: line = trf("%1 is running from “%2” (process %3).", u.program, what, u.pid); break;
        case files::Use::Locked: line = trf("%1 has “%2” open.", u.program, what); break;
        }
        msg += "• " + line + "\n";
    }
    if (uses.size() > most) msg += trf("…and %1 more.", uses.size() - most) + "\n";
    msg += "\n" +
        tr("Nothing was changed. Close it in the program that is using it (or quit the program), then try again.");
    alert(title, msg);
    return true;
}

void Files::alert(const std::string& title, const std::string& msg, std::vector<std::pair<std::string, int>> buttons) {
    alert_ = {true, title, msg, std::move(buttons), ""};
    menu_.open = false;
    redraw();
}

void Files::setSort(int k) {
    if (sortKey_ == k) sortDesc_ = !sortDesc_;
    else {
        sortKey_ = k;
        sortDesc_ = false;
    }
    reload();
}

void Files::contextMenu(int item, float x, float y) {
    if (renaming_ >= 0) commitRename();
    menu_ = {};
    menu_.open = true;
    menu_.x = x;
    menu_.y = y;
    auto& it = menu_.items;
    auto sep = [&] { it.push_back({"", 0, false, true}); };
    auto sym = [&](const char* s) { it.back().sym = s; };   // the item just added gets this symbol
    std::vector<std::string> clip;
    bool cut = false;
    bool canPaste = files::clipGet(clip, cut) && !notFolder() && !isTrash();
    std::string pasteLabel = clip.size() == 1 ? tr("Paste Item") : trf("Paste %1 Items", clip.size());
    if (item >= 0) {
        if (!sel_.count(item)) selectOnly(item);
        const FileEntry& e = entries_[item];
        size_t n = sel_.size();
        std::string shortName = ts().ellipsize(Regular, 13, e.name, 220);   // long names
        it.push_back({tr("Open"), ActOpen, isTrash()});
        sym("arrow.up.forward.app");
        openers_.clear();
        if (n == 1 && !e.dir && e.app < 0 && !isTrash()) {
            openers_ = files::openers(e.path);
            it.push_back({tr("Open With"), 0, false, false, true});
            const auto& all = apps::all();
            for (size_t k = 0; k < openers_.size(); k++) {
                it.push_back({openers_[k].isDefault ? trf("%1 (default)", openers_[k].name) : openers_[k].name,
                              ActOpenWith + (int)k});
                for (size_t a = 0; a < all.size(); a++)   // its icon
                    if (all[a].id == openers_[k].id) it.back().app = (int)a;
                if (it.back().app < 0) sym("app");
            }
            // the app chooser: any app, and whether it opens this kind of file from now on
            it.push_back({tr("Choose Another App…"), ActOpenWithOther});
            sym("ellipsis.circle");
        }
        // a terminal in the folder (a file: the folder it is in)
        bool termHere = !isTrash() && e.app < 0 && !isNet() && !notMounted(e) && e.type != "x-sphere/network" &&
                        (!e.path.empty() && e.path[0] == '/');
        if (termHere && n == 1) {
            it.push_back({tr("Open in Terminal"), ActTerminalHere});
            sym("terminal");
        }
        sep();
        if (isTrash()) it.push_back({tr("Put Back"), ActPutBack}), sym("trash.restore");
        else if (e.app < 0 && !isComputer()) it.push_back({tr("Move to Trash"), ActTrash}), sym("trash");
        if (e.app < 0 && !isNet() && !isComputer())
            it.push_back({tr("Delete Immediately…"), ActDeleteNow, false, false, false, false,
                                                  isTrash() ? (int)MenuEntry::OptOnly : (int)MenuEntry::OptAlternate}),
                                                  sym("xmark.circle");
        sep();
        it.push_back({tr("Get Info"), ActInfo});
        sym("info.circle");
        if (e.app < 0 && !isComputer()) {
            it.push_back({n == 1 ? trf("Quick Look “%1”", shortName) : trf("Quick Look %1 Items", n), ActQuickLook});
            sym("eye");
        }
        if (e.app < 0 && !isTrash() && !isComputer()) {
            it.push_back({tr("Rename"), ActRename, n != 1});
            sym("pencil");
            it.push_back({tr("Duplicate"), ActDuplicate});
            sym("plus.square.on.square");
            if (!isNet() && files::archivesAvailable()) {
                bool allArchives = std::all_of(sel_.begin(), sel_.end(), [&](int i) {
                    return i < (int)entries_.size() && !entries_[i].dir && files::isArchive(entries_[i].name);
                });
                if (allArchives) {
                    it.push_back({n == 1 ? trf("Expand “%1”", shortName) : trf("Expand %1 Archives", n), ActExpand});
                    sym("archivebox.arrow.up");
                }
                it.push_back({n == 1 ? trf("Compress “%1”", shortName) : trf("Compress %1 Items", n), ActCompress});
                sym("archivebox");
            }
            if (!isNet()) {
                it.push_back({tr("Share Nearby…"), ActShareNearby});
                sym("dot.radiowaves.left.and.right");
            }
            if (!isNet()) {
                it.push_back({tr("Make Alias"), ActMakeAlias});
                sym("link");
            }
            if (n == 1 && e.link) {
                it.push_back({tr("Show Original"), ActShowOriginal});
                sym("magnifyingglass");
            }
            sep();
            it.push_back({n == 1 ? trf("Copy “%1”", shortName) : trf("Copy %1 Items", n), ActCopy});
            sym("doc.on.doc");
            it.push_back({n == 1 ? trf("Copy “%1” as Pathname", shortName) : tr("Copy as Pathname"), ActCopyPath, false,
                          false, false, false,
                          MenuEntry::OptAlternate});
            sym("link");
            it.push_back({n == 1 ? trf("Cut “%1”", shortName) : trf("Cut %1 Items", n), ActCut});
            sym("scissors");
        }
    } else {
        sel_.clear();
        if (!notFolder() && !isTrash()) it.push_back({tr("New Folder"), ActNewFolder}), sym("folder.badge.plus");
        if (isTrash()) it.push_back({tr("Empty Trash"), ActEmptyTrash, entries_.empty()}), sym("trash");
        if (!notFolder() && !isNet() && !isTrash())
            it.push_back({tr("Open in Terminal"), ActTerminalHere}), sym("terminal");
        sep();
        it.push_back({tr("Get Info"), ActInfo});
        sym("info.circle");
        sep();
        it.push_back({canPaste ? pasteLabel : tr("Paste"), ActPaste, !canPaste});
        sym("doc.on.clipboard");
        it.push_back({clip.size() == 1 ? tr("Move Item Here") : tr("Move Items Here"), ActMoveHere, !canPaste, false,
                      false, false,
                      MenuEntry::OptAlternate});
        sym("arrow.move");
        sep();
        it.push_back({tr("as Icons"), ActIcons, false, false, false, view_ == ViewIcons});
        sym("square.grid.2x2");
        it.push_back({tr("as List"), ActList, false, false, false, view_ == ViewList});
        sym("list.bullet");
        it.push_back({tr("as Columns"), ActColumns, false, false, false, view_ == ViewColumns});
        sym("rectangle.split.3x1");
        it.push_back({tr("as Gallery"), ActGallery, false, false, false, view_ == ViewGallery});
        sym("rectangle.grid.1x2");
        it.push_back({tr("Sort By"), 0, false, false, true});
        it.push_back({tr("Name"), ActSortName, false, false, false, sortKey_ == 0});
        it.push_back({tr("Date Modified"), ActSortDate, false, false, false, sortKey_ == 1});
        it.push_back({tr("Size"), ActSortSize, false, false, false, sortKey_ == 2});
        it.push_back({tr("Kind"), ActSortKind, false, false, false, sortKey_ == 3});
        sep();
        it.push_back({tr("Show Hidden Files"), ActHidden, notFolder(), false, false, showHidden_});
        sym(showHidden_ ? "eye.slash" : "eye");
    }
    // no separators at the ends or twice in a row
    std::vector<CItem> clean;
    for (auto& c : it) {
        if (c.sep && (clean.empty() || clean.back().sep)) continue;
        clean.push_back(c);
    }
    while (!clean.empty() && clean.back().sep) clean.pop_back();
    it = clean;
    redraw();
}

} // namespace filesapp
