// velocity-files: Files, the file manager, as its own process/window.
//   velocity-files [PATH | downloads | trash | applications]
// Opens files in their default apps (and Open With), launches applications, keeps up with the folder
// on disk (GFileMonitor), and does what a file manager does to files: new folder, rename in place, duplicate,
// copy / cut / paste (between Files windows), Move to Trash, Put Back, Empty Trash, Get Info, and drag and
// drop (Wayland's text/uri-list): items out to other Files windows and apps, and files dropped onto a
// folder, a sidebar place, the Trash or the window's own folder. Copies and moves show their progress (Pause,
// Stop) and ask about names already taken; Undo / Redo take back what was done to files (undo.h), and the
// windows open when Files quits come back next time (state.h).
#include "window.h"

#include <fnmatch.h>

namespace filesapp {

// ======================================================================= folder

// one file as listed (its type, size, date)
static FileEntry entryOf(const fs::directory_entry& de, bool sniff) {
    std::error_code ec;
    FileEntry fe;
    fe.name = de.path().filename().string();
    fe.path = de.path().string();
    fe.dir = de.is_directory(ec);
    if (!fe.dir) {
        fe.size = de.file_size(ec);
        if (ec) fe.size = 0;
    }
    struct stat st;
    if (stat(fe.path.c_str(), &st) == 0) fe.mtime = st.st_mtime;
    fe.type = files::contentType(fe.path, fe.dir);
    std::error_code e2;
    if (de.is_symlink(e2)) readLink(fe);
    if (sniff && !fe.broken) sniffProgram(fe);
    return fe;
}

// a folder's files (names with `q` in them, lower case), unsorted
static std::vector<FileEntry> readDir(const std::string& dir, const std::string& q, bool hidden, size_t limit) {
    std::vector<FileEntry> out;
    std::error_code ec;
    for (auto it = fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::string name = it->path().filename().string();
        if (name.empty() || (name[0] == '.' && !hidden)) continue;
        if (!q.empty() && lower(name).find(q) == std::string::npos) continue;
        out.push_back(entryOf(*it, true));
        if (out.size() >= limit) break;
    }
    return out;
}

void Files::navigate(const std::string& path, bool pushHistory) {
    if (renaming_ >= 0) commitRename();
    if (pushHistory && !cwd_.empty() && cwd_ != path) {
        back_.push_back(cwd_);
        fwd_.clear();
    }
    cwd_ = path;
    sel_.clear();
    anchor_ = lead_ = -1;
    scroll_ = 0;
    searching_ = false;
    query_ = {};
    menu_.open = false;
    if (isNet()) {
        netItems_.clear();
        browseNet();
    }
    reload();
    watch();
    auto pl = places();
    side_ = -1;
    for (size_t i = 0; i < pl.size(); i++)
        if (!pl[i].header && pl[i].path == path) side_ = (int)i;
    updateTitle();
    redraw();
}

void Files::updateTitle() {
    if (gChooser.on) setTitle(!gChooser.title.empty() ? gChooser.title
                              : gChooser.saveFiles   ? tr("Choose a Folder")
                              : gChooser.save        ? tr("Save")
                                                     : tr("Open"));
    else setTitle(placeName(cwd_));
}

void Files::reload() {
    std::set<std::string> keep;
    for (int i : sel_)
        if (i < (int)entries_.size()) keep.insert(entryKey(entries_[i]));
    std::string leadKey = lead_ >= 0 && lead_ < (int)entries_.size() ? entryKey(entries_[lead_]) : "";
    entries_.clear();
    std::string q = lower(query_.text);
    if (isApps()) {
        const auto& all = apps::all();
        for (size_t i = 0; i < all.size(); i++) {
            FileEntry fe;
            fe.name = all[i].name;
            fe.app = (int)i;
            fe.type = "application/x-desktop";
            if (q.empty() || all[i].search.find(q) != std::string::npos) entries_.push_back(fe);
        }
        hasFree_ = false;
    } else if (isNet()) {
        for (auto& it : netItems_) {
            FileEntry fe;
            fe.name = it.name;
            fe.path = it.uri;
            fe.type = it.server ? "x-sphere/server" : "x-sphere/share";
            if (q.empty() || lower(it.name).find(q) != std::string::npos) entries_.push_back(fe);
        }
        hasFree_ = false;
    } else if (isComputer()) {
        for (auto& fe : computerItems())
            if (q.empty() || lower(fe.name).find(q) != std::string::npos) entries_.push_back(fe);
        hasFree_ = false;
    } else if (deepSearch()) {   // this folder and the ones in it (stepSearch fills it in)
        std::string root = searchScope_ ? sysinfo::homeDir() : cwd_;
        if (search_.root != root || search_.q != q || search_.hidden != showHidden_) {
            search_ = {};
            search_.root = root;
            search_.q = q;
            search_.hidden = showHidden_;
            search_.todo.push_back(root);
            search_.done = false;
            search_.shownAt = now();
            animate();
        }
        entries_ = search_.found;
        search_.shown = entries_.size();
        hasFree_ = false;
    } else {
        entries_ = readDir(cwd_, q, showHidden_, 5000);
        std::error_code ec;
        auto sp = fs::space(cwd_, ec);
        hasFree_ = !ec;
        freeBytes_ = ec ? 0 : sp.available;
    }
    if (!deepSearch()) search_ = {};
    if (!isComputer()) sortEntries(entries_);   // (This Computer: the system disk first, the Network last)
    sel_.clear();
    lead_ = -1;
    for (size_t i = 0; i < entries_.size(); i++) {
        if (keep.count(entryKey(entries_[i]))) sel_.insert((int)i);
        if (!leadKey.empty() && entryKey(entries_[i]) == leadKey) lead_ = (int)i;
    }
    if (renaming_ >= (int)entries_.size()) renaming_ = -1;
    lastReload_ = now();
    dirty_ = false;
    redraw();
}

void Files::sortEntries(std::vector<FileEntry>& v) const {
    auto byName = [](const FileEntry& a, const FileEntry& b) {
        return std::lexicographical_compare(a.name.begin(), a.name.end(), b.name.begin(), b.name.end(),
                                            [](char x, char y) {
                                                return tolower((unsigned char)x) < tolower((unsigned char)y);
                                            });
    };
    int key = sortKey_;
    // Settings ▸ Advanced: folders on top when sorted by name (0), always (1), never (2)
    std::string fot = filesPrefs().str("foldersOnTop");
    int foldersOnTop = fot == "always" ? 1 : fot == "never" ? 2 : 0;
    auto less = [&](const FileEntry& a, const FileEntry& b) {
        if (a.dir != b.dir && (foldersOnTop == 1 || (foldersOnTop == 0 && key == 0))) return a.dir;   // folders on top
        switch (key) {
        case 1: if (a.mtime != b.mtime) return a.mtime > b.mtime; break;   // newest first
        case 2: if (a.size != b.size) return a.size > b.size; break;       // largest first
        case 3: {
            std::string ka = a.dir ? " " : files::kindName(a.type), kb = b.dir ? " " : files::kindName(b.type);
            if (ka != kb) return ka < kb;
            break;
        }
        }
        return byName(a, b);
    };
    if (sortDesc_)   // (reversed, folders still first when they are kept on top)
        std::stable_sort(v.begin(), v.end(), [&](const FileEntry& a, const FileEntry& b) {
            if (a.dir != b.dir && (foldersOnTop == 1 || (foldersOnTop == 0 && key == 0))) return a.dir;
            return less(b, a);
        });
    else std::stable_sort(v.begin(), v.end(), less);
}

void Files::stepSearch() {
    if (search_.done || !deepSearch()) return;
    auto t0 = std::chrono::steady_clock::now();
    const size_t cap = 2000;
    while (!search_.todo.empty() && search_.found.size() < cap &&
           std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(6)) {
        std::string dir = std::move(search_.todo.front());
        search_.todo.pop_front();
        std::error_code ec;
        for (auto it = fs::directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::string name = it->path().filename().string();
            if (name.empty() || (name[0] == '.' && !search_.hidden)) continue;
            std::error_code e2;
            bool isDir = it->is_directory(e2) && !it->is_symlink(e2);   // links: not followed (loops)
            if (isDir) search_.todo.push_back(it->path().string());
            if (lower(name).find(search_.q) != std::string::npos) {
                search_.found.push_back(entryOf(*it, false));
                if (search_.found.size() >= cap) break;
            }
        }
    }
    if (search_.todo.empty() || search_.found.size() >= cap) search_.done = true;
    else animate();   // more next frame
    if (search_.found.size() != search_.shown && (search_.done || now() - search_.shownAt > 0.25f)) {
        search_.shownAt = now();
        reload();
    }
    if (search_.done) redraw();
}

void Files::setView(int v) {
    if (v == view_) return;
    view_ = v;
    scroll_ = 0;
    colRoot_.clear();
    if (lead_ >= 0) ensureVisible(lead_);
}

const std::vector<FileEntry>& Files::listing(const std::string& dir) {
    struct stat st;
    long long mt = stat(dir.c_str(), &st) == 0 ? (long long)st.st_mtime : 0;
    DirList& d = colCache_[dir];
    if (d.mtime != mt || d.hidden != showHidden_) {
        d.items = readDir(dir, "", showHidden_, 3000);
        d.mtime = mt;
        d.hidden = showHidden_;
        sortEntries(d.items);
    }
    if (colCache_.size() > 64) {   // only what is on screen matters
        std::map<std::string, DirList> keep;
        keep[dir] = std::move(d);
        colCache_.swap(keep);
        return colCache_[dir].items;
    }
    return d.items;
}

std::vector<std::string> Files::columnChain() {
    std::vector<std::string> chain;
    if (isVirtual() || isTrash() || deepSearch() || cwd_.empty() || cwd_[0] != '/') return chain;
    auto under = [](const std::string& p, const std::string& root) {
        return root == "/" ? p != "/" : p.size() > root.size() && p.compare(0, root.size(), root) == 0 &&
            p[root.size()] == '/';
    };
    if (colRoot_.empty() || (cwd_ != colRoot_ && !under(cwd_, colRoot_))) {
        // the nearest sidebar place above (Home, Documents, a disk), else /
        colRoot_ = "/";
        for (auto& p : places(true))
            if (!p.header && !p.path.empty() && p.path[0] == '/' && (p.path == cwd_ || under(cwd_, p.path)) &&
                p.path.size() > colRoot_.size())
                colRoot_ = p.path;
    }
    for (std::string p = cwd_; p != colRoot_ && p != "/" && !p.empty();) {
        p = files::parentOf(p);
        if (p.empty()) break;
        chain.insert(chain.begin(), p);
    }
    return chain;
}

void Files::columnClick(const std::vector<FileEntry>& items, const std::string& dir, int idx, bool dbl) {
    if (idx < 0 || idx >= (int)items.size()) return;
    FileEntry fe = items[idx];
    if (dir != cwd_) navigate(dir);
    selectNames({fe.name});
    if (lead_ >= 0) ensureVisible(lead_);
    if (dbl && !fe.dir) openSelection();
}

void Files::watch() {
    if (monitor_) {
        g_file_monitor_cancel(monitor_);
        g_object_unref(monitor_);
        monitor_ = nullptr;
    }
    if (isVirtual()) return;
    GFile* f = g_file_new_for_path(cwd_.c_str());
    monitor_ = g_file_monitor_directory(f, G_FILE_MONITOR_WATCH_MOVES, nullptr, nullptr);
    g_object_unref(f);
    if (monitor_)
        g_signal_connect(monitor_, "changed",
                         G_CALLBACK(+[](GFileMonitor*, GFile*, GFile*, GFileMonitorEvent, gpointer self) {
                             static_cast<Files*>(self)->dirty_ = true;
                         }),
                         this);
}

void Files::goBack() {
    if (back_.empty()) return;
    fwd_.push_back(cwd_);
    std::string p = back_.back();
    back_.pop_back();
    navigate(p, false);
}

void Files::goForward() {
    if (fwd_.empty()) return;
    back_.push_back(cwd_);
    std::string p = fwd_.back();
    fwd_.pop_back();
    navigate(p, false);
}

// ---- open / save panel ----------------------------------------------------------------------
bool Files::enabled(const FileEntry& e) const {
    if (!gChooser.on || e.dir) return true;   // folders can always be opened (to look inside)
    if (gChooser.directory || e.app >= 0) return false;
    if (gChooser.filters.empty() || gChooser.filter >= (int)gChooser.filters.size()) return true;
    for (auto& [kind, pat] : gChooser.filters[gChooser.filter].pats) {
        if (kind == 0) {
            // fnmatch, not g_pattern_match_simple: Chromium and others send case-blind globs like
            // "*.[bB][rR][uU][sS][hH]", and GLib's simple matcher takes the brackets literally
            if (pat == "*" || fnmatch(pat.c_str(), e.name.c_str(), FNM_CASEFOLD) == 0) return true;
        } else {
            if (pat.size() > 2 && pat.compare(pat.size() - 2, 2, "/*") == 0) {
                if (e.type.rfind(pat.substr(0, pat.size() - 1), 0) == 0) return true;
            } else if (g_content_type_is_a(e.type.c_str(), pat.c_str()) ||
                       g_content_type_is_mime_type(e.type.c_str(), pat.c_str())) {
                return true;
            }
        }
    }
    return false;
}

void Files::answer(const std::vector<std::string>& paths) {
    gChooser.answered = true;
    if (paths.empty()) printf("cancel\n");
    else {
        printf("ok\n");
        if (!gChooser.filters.empty()) printf("filter %d\n", gChooser.filter);
        for (auto& p : paths) {
            gchar* uri = g_filename_to_uri(p.c_str(), nullptr, nullptr);
            if (uri) printf("%s\n", uri);
            g_free(uri);
        }
    }
    fflush(stdout);
    quit();
}

void Files::choose() {
    if (notFolder() || (isTrash() && !gChooser.save)) return;
    if (gChooser.save) {
        std::string n = nameEdit_.text;
        if (std::string bad = files::checkName(n); !bad.empty()) {
            alert(trf("The name “%1” can't be used.", n), bad);
            return;
        }
        std::string to = files::join(cwd_, n);
        std::error_code ec;
        if (fs::is_directory(to, ec)) {   // typed a folder's name: go in
            navigate(to);
            return;
        }
        if (fs::exists(to, ec)) {
            alert(trf("“%1” already exists. Do you want to replace it?", n),
                  trf("A file with the same name already exists in “%1”. Replacing it will overwrite its current contents.", placeName(cwd_)),
                  {{N_("Cancel"), 0}, {N_("Replace"), ActChooseReplace}});
            return;
        }
        answer({to});
        return;
    }
    std::vector<std::string> picked;
    for (int i : sel_)
        if (i < (int)entries_.size() && enabled(entries_[i])) picked.push_back(entries_[i].path);
    if (gChooser.directory) {
        // a selected folder, else the one we're in
        std::vector<std::string> dirs;
        for (int i : sel_)
            if (i < (int)entries_.size() && entries_[i].dir) dirs.push_back(entries_[i].path);
        answer(dirs.empty() ? std::vector<std::string>{cwd_} : dirs);
        return;
    }
    if (picked.size() == 1 && entries_[*sel_.begin()].dir) {   // Open on a folder goes into it
        navigate(picked[0]);
        return;
    }
    std::vector<std::string> files;
    for (auto& p : picked) {
        std::error_code ec;
        if (!fs::is_directory(p, ec)) files.push_back(p);
    }
    if (files.empty()) return;
    if (!gChooser.multiple) files.resize(1);
    answer(files);
}

void Files::buildSaveBar(ui::Node& content) {
    auto& L = layout();
    auto& R = r();
    ui::Node& bar = L.box().row().h(44).align(YGAlignCenter).justify(YGJustifyCenter).gap(8);
    bar.onPaint([&R](const Rect& f) { R.rect({f.x + 8, f.bottom() - 1, f.w - 16, 1}, 0, kLine); });
    bar.add(L.label(tr("Save As:"), Medium, 13, kInk2));
    ui::Node& field = L.box().size(280, 24).hit("pk:name");
    bool active = !searching_ && renaming_ < 0;
    field.onPaint([this, active](const Rect& f) { drawTextField(nameEdit_, f, 13, 0, caretT0_, active); });
    bar.add(field);
    content.add(bar);
}

void Files::buildPanelBar(ui::Node& content) {
    auto& L = layout();
    auto& R = r();
    ui::Node& bar = L.box().row().h(52).padEdge(YGEdgeLeft, 14).padEdge(YGEdgeRight, 14).gap(10).align(YGAlignCenter);
    bar.onPaint([&R](const Rect& f) { R.rect({f.x, f.y, f.w, 1}, 0, kLine); });
    if (gChooser.filters.size() > 1) {   // which kind of file: a pop-up of the app's filters
        std::string nm = gChooser.filters[gChooser.filter].name;
        bool hot = hover() == "pk:filter";
        ui::Node& pop = L.box().row().h(24).pad(10, 0).gap(8).align(YGAlignCenter).hit("pk:filter");
        pop.onPaint([&R, hot](const Rect& f) { R.rect(f, 7, fg(hot ? 0.18f : 0.11f)); });
        pop.add(L.label(ts().ellipsize(Regular, 12.5f, nm, 220), Regular, 12.5f, kInk));
        ui::Node& ud = L.box().size(8, 12);
        ud.onPaint([this](const Rect& f) { symbol(f, "chevron.up.chevron.down", fg(0.7f), 104); });
        pop.add(ud);
        bar.add(pop);
    }
    bar.add(L.spacer());
    bool can;
    if (gChooser.save) can = !nameEdit_.text.empty() && !notFolder() && !isTrash();
    else if (gChooser.directory) can = !notFolder() && !isTrash();
    else {
        can = false;
        for (int i : sel_)
            if (i < (int)entries_.size() && enabled(entries_[i])) can = true;
    }
    auto button = [&](const std::string& label, const std::string& hid, bool primary, bool en) {
        bool hot = hover() == hid && en;
        float w = std::max(84.f, ts().measure(Medium, 13, label) + 30);
        ui::Node& b = L.box().size(w, 28).center().hit(en ? hid : "");
        b.onPaint([&R, primary, hot, en](const Rect& f) {
            Color c = primary && en ? (hot ? accentHot() : kAccent) : fg(!en ? 0.06f : hot ? 0.2f : 0.13f);
            R.rect(f, 14, c);
        });
        b.add(L.label(label, Medium, 13, !en ? fg(0.35f) : primary ? Color::white() : kInk));
        bar.add(b);
    };
    std::string ok = gChooser.saveFiles         ? tr("Save")
                     : !gChooser.accept.empty() ? gChooser.accept
                     : gChooser.save            ? tr("Save")
                     : gChooser.directory ? tr("Choose")
                                          : tr("Open");
    // strip GTK mnemonics ("_Open")
    ok.erase(std::remove(ok.begin(), ok.end(), '_'), ok.end());
    button(tr("Cancel"), "pk:cancel", false, true);
    button(ok, "pk:ok", true, can);
    content.add(bar);
}

// ---- Quick Look --------------------------------------------------------------------------
// Space opens the preview window; while it is open it follows the selection (Files writes
// "show PATH" lines to it) and its arrow keys move the selection here (it writes "key up|down|left|right").
void Files::quickLook() {
    if (qlPid_ > 0) {
        quickLookClose();
        return;
    }
    auto paths = selectedPaths();
    if (paths.empty()) return;
    int toQl[2], fromQl[2];
    if (pipe2(toQl, O_CLOEXEC) != 0) return;
    if (pipe2(fromQl, O_CLOEXEC) != 0) {
        close(toQl[0]);
        close(toQl[1]);
        return;
    }
    std::string path = paths[0];
    withToken([this, path, toQl, fromQl](std::string token) {
        char exe[4096];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n <= 0) return;
        exe[n] = 0;
        pid_t pid = fork();
        if (pid == 0) {
            dup2(toQl[0], 0);
            dup2(fromQl[1], 1);
            if (!token.empty()) setenv("XDG_ACTIVATION_TOKEN", token.c_str(), 1);
            execl(exe, exe, "--quicklook", "--follow", path.c_str(), (char*)nullptr);
            _exit(127);
        }
        close(toQl[0]);
        close(fromQl[1]);
        if (pid < 0) {
            close(toQl[1]);
            close(fromQl[0]);
            return;
        }
        qlPid_ = pid;
        qlPipe_ = toQl[1];
        qlShown_ = path;
        int rd = fromQl[0];
        fcntl(rd, F_SETFL, O_NONBLOCK);
        watchFd(rd, [this, rd] {
            static std::string buf;
            char b[512];
            ssize_t k;
            bool eof = false;
            while ((k = read(rd, b, sizeof b)) > 0) buf.append(b, k);
            if (k == 0) eof = true;
            for (size_t nl; (nl = buf.find('\n')) != std::string::npos;) {
                std::string line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                if (line == "key up") moveSelection(0, -1, false);
                else if (line == "key down") moveSelection(0, 1, false);
                else if (line == "key left") moveSelection(rowsView() ? 0 : -1, rowsView() ? -1 : 0, false);
                else if (line == "key right") moveSelection(rowsView() ? 0 : 1, rowsView() ? 1 : 0, false);
                quickLookFollow();
                redraw();
            }
            if (eof) {   // the preview closed
                unwatchFd(rd);
                close(rd);
                buf.clear();
                quickLookClose();
            }
        });
    });
}

void Files::quickLookFollow() {
    if (qlPid_ <= 0 || qlPipe_ < 0) return;
    auto paths = selectedPaths();
    if (paths.empty() || paths[0] == qlShown_) return;
    qlShown_ = paths[0];
    std::string line = "show " + qlShown_ + "\n";
    if (write(qlPipe_, line.data(), line.size()) < 0) quickLookClose();
}

void Files::quickLookClose() {
    if (qlPipe_ >= 0) close(qlPipe_);   // the preview sees EOF and closes itself
    qlPipe_ = -1;
    if (qlPid_ > 0) {
        kill(qlPid_, SIGTERM);
        waitpid(qlPid_, nullptr, 0);
    }
    qlPid_ = 0;
    qlShown_.clear();
}

void Files::tick() {
    if (gTerm) {
        quit();
        return;
    }
    if (band_.on) {   // the pointer held above or below the listing: it scrolls, the box grows with it
        float top = areaRect_.y + topPad_, bottom = areaRect_.bottom();
        float y = mouseY(), d = y < top + 12 ? y - (top + 12) : y > bottom - 12 ? y - (bottom - 12) : 0;
        if (d != 0) {
            float before = scroll_;
            scrollTo(scroll_ + std::clamp(d * 0.35f, -24.f, 24.f));
            if (scroll_ != before) bandTo(mouseX(), y);
        }
        animate();
    }
    if (now() - stateAt_ > 1.f && !gChooser.on) {   // this window's state, for reopening it (files/state.h)
        stateAt_ = now();
        files::state::write(snapshot());   // (written only when it changed)
    }
    quickLookFollow();
    stepSearch();
    while (g_main_context_iteration(nullptr, FALSE)) {}   // file monitor, volume monitor
    // the Network fills in as computers answer (Bonjour, WS-Discovery): read it again now and then
    if (cwd_ == kNetPlace && !netLoading_ && !login_.open && now() - netBrowsedAt_ > 8) browseNet();
    if (isComputer() && !band_.on && now() - lastReload_ > 3) reload();   // disks plugged in, free space
    if (r().takeDecoded()) redraw();                        // thumbnails
    if (dirty_ && renaming_ < 0 && now() - lastReload_ > 0.25f) reload();
    for (size_t k = 0; k < transfers_.size();) {
        auto t = transfers_[k];
        if (!t->done) {
            k++;
            continue;
        }
        transfers_.erase(transfers_.begin() + (long)k);
        transferEnded(t);
    }
    if (!transfers_.empty()) {
        askClash();
        animate();   // the progress moves
    }
    if (renaming_ >= 0 || searching_ || connect_.open || login_.open) {   // caret blink
        static bool phase = true;
        bool p = std::fmod(now() - caretT0_, 1.f) < 0.55f;
        if (p != phase) {
            phase = p;
            redraw();
        }
    }
}

// ======================================================================= the window over time

files::state::Window Files::snapshot() const {
    files::state::Window w;
    w.path = cwd_;
    w.view = view_;
    w.sort = sortKey_;
    w.desc = sortDesc_;
    w.hidden = showHidden_;
    w.sidebar = sideShown_;
    Rect win = window();
    w.w = (int)win.w;
    w.h = (int)win.h;
    w.scroll = scroll_;
    size_t from = back_.size() > 20 ? back_.size() - 20 : 0;
    w.back.assign(back_.begin() + (long)from, back_.end());
    w.fwd = fwd_;
    for (int i : sel_)
        if (i < (int)entries_.size()) w.selected.push_back(entries_[i].name);
    return w;
}

void Files::closing(Closing why) {
    if (why == CloseWindow) closedByHand_ = true;
    if (why == QuitApp) files::state::quitOthers();   // Quit Files: every window goes (and reopens next time)
}

void Files::finish() {
    if (gChooser.on) return;
    quickLookClose();
    // copies still going stop with the window (what was done so far stays, and can be undone)
    for (auto& t : transfers_) t->cancel();
    for (auto& t : transfers_) {
        for (int k = 0; k < 300 && !t->done; k++) usleep(10000);
        if (!t->done) continue;
        std::lock_guard<std::mutex> l(t->m);
        files::undo::Step st{t->kind, {}, {}};
        for (auto& [from, to] : t->items) st.items.push_back({from, to, ""});
        for (auto& [path, at] : t->replaced) st.replaced.push_back({path, "", at});
        files::undo::push(st);
    }
    if (closedByHand_ && files::state::othersRunning()) {
        files::state::forget();
    } else if (closedByHand_) {   // the last window closed: none to reopen, but new ones start like it
        files::state::keepAsLast(snapshot());
        files::state::forget();
    } else {
        files::state::write(snapshot());   // quit: reopened next time
        files::state::keepAsLast(snapshot());
    }
}

// ======================================================================= selection

std::vector<std::string> Files::selectedPaths() const {
    std::vector<std::string> out;
    for (int i : sel_)
        if (i < (int)entries_.size() && !entries_[i].path.empty()) out.push_back(entries_[i].path);
    return out;
}

void Files::selectOnly(int i) {
    sel_.clear();
    if (i >= 0 && i < (int)entries_.size()) sel_.insert(i);
    anchor_ = lead_ = i;
}

void Files::selectNames(const std::vector<std::string>& names) {
    sel_.clear();
    lead_ = -1;
    for (size_t i = 0; i < entries_.size(); i++)
        if (std::find(names.begin(), names.end(), entries_[i].name) != names.end()) {
            sel_.insert((int)i);
            if (lead_ < 0) lead_ = (int)i;
        }
    anchor_ = lead_;
    if (lead_ >= 0) ensureVisible(lead_);
    redraw();
}

void Files::moveSelection(int dx, int dy, bool extend) {
    int n = (int)entries_.size();
    if (!n) return;
    int step = rowsView() ? dy : view_ == ViewGallery ? (dx ? dx : dy) : dy * std::max(1, cols_) + dx;
    if (rowsView() && dx) return;
    int i = lead_ < 0 ? (step > 0 ? 0 : n - 1) : std::clamp(lead_ + step, 0, n - 1);
    if (extend && anchor_ >= 0) {
        sel_.clear();
        for (int k = std::min(anchor_, i); k <= std::max(anchor_, i); k++) sel_.insert(k);
        lead_ = i;
    } else {
        selectOnly(i);
    }
    ensureVisible(i);
}

void Files::ensureVisible(int i) {
    if (areaH_ <= 0) {   // not laid out yet ("Show in Folder" when the window opens)
        revealPending_ = true;
        return;
    }
    float top, h;
    if (view_ == ViewGallery) {   // the strip scrolls sideways
        float left = 14 + i * 80.f, w = areaW_ > 0 ? areaW_ : 600;
        if (left < scroll_ + 14) scroll_ = left - 14;
        else if (left + 72 > scroll_ + w - 14) scroll_ = left + 72 - w + 14;
        scroll_ = std::max(0.f, scroll_);
        return;
    }
    if (view_ == ViewColumns) {
        top = 4 + i * 22.f;
        h = 22;
    } else if (view_ == ViewList) {
        top = 4 + i * 24.f;
        h = 24;
    } else {
        top = 10 + (i / std::max(1, cols_)) * 106.f;
        h = 100;
    }
    if (top < scroll_) scroll_ = top - 4;
    else if (top + h > scroll_ + areaH_) scroll_ = top + h - areaH_ + 4;
    scroll_ = std::max(0.f, scroll_);
}

} // namespace filesapp

using namespace filesapp;

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--quicklook")) return finder::runQuickLook(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--info")) return finder::runInfo(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--portal")) return finder::runPortal(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--settings")) return finder::runSettings(argc, argv);
    std::vector<char*> rest = {argv[0]};
    if (argc > 2 && !strcmp(argv[1], "--choose")) {
        // velocity-files --choose open|save [--multiple] [--directory] [--save-files] [--title T] [--accept L]
        //              [--folder DIR]
        //              [--name N] [--filter "Name<TAB>0<TAB>*.png<TAB>1<TAB>image/png"]... [--current-filter I]
        gChooser.on = true;
        gChooser.save = !strcmp(argv[2], "save");
        for (int i = 3; i < argc; i++) {
            auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
            std::string a = argv[i];
            if (a == "--multiple") gChooser.multiple = true;
            else if (a == "--directory") gChooser.directory = true;
            else if (a == "--save-files") gChooser.saveFiles = true;
            else if (a == "--title") gChooser.title = next();
            else if (a == "--accept") gChooser.accept = next();
            else if (a == "--folder") gChooser.folder = next();
            else if (a == "--name") gChooser.name = next();
            else if (a == "--current-filter") gChooser.filter = atoi(next().c_str());
            else if (a == "--filter") {
                std::string spec = next();
                std::vector<std::string> parts;
                for (size_t p = 0;;) {
                    size_t t = spec.find('\t', p);
                    parts.push_back(spec.substr(p, t == std::string::npos ? std::string::npos : t - p));
                    if (t == std::string::npos) break;
                    p = t + 1;
                }
                Filter f;
                f.name = parts.empty() ? "" : parts[0];
                for (size_t k = 1; k + 1 < parts.size(); k += 2)
                    f.pats.push_back({atoi(parts[k].c_str()), parts[k + 1]});
                gChooser.filters.push_back(f);
            } else rest.push_back(argv[i]);
        }
        if (gChooser.filter >= (int)gChooser.filters.size()) gChooser.filter = 0;
        argv = rest.data();
        argc = (int)rest.size();
    }
    signal(SIGPIPE, SIG_IGN);   // the Quick Look window may close while we write to it
    // Files' windows over time (files/state.h): opened from the Dock with no Files window open, the windows
    // open when Files last quit come back (this one is the first, the others their own processes)
    files::state::Window was, last;
    bool restore = false, haveLast = false;
    if (!gChooser.on) {
        if (argc > 2 && !strcmp(argv[1], "--restore")) {
            restore = files::state::take(argv[2], was);
            rest = {argv[0]};
            for (int i = 3; i < argc; i++) rest.push_back(argv[i]);
            argv = rest.data();
            argc = (int)rest.size();
        } else if (!files::state::othersRunning()) {
            if (argc == 1 && !finder::filesPrefs().flag("restoreWindows")) {
                files::state::discard();   // Settings ▸ General: windows from last time don't come back
            } else if (argc == 1) {
                auto ids = files::state::restorable();
                if (!ids.empty()) restore = files::state::take(ids[0], was);
                for (size_t k = 1; k < ids.size(); k++) launch("files", {"--restore", ids[k]});
            } else {
                files::state::discard();   // opened for a folder: no windows come back
            }
        }
        if (!restore) haveLast = files::state::readLast(last);
    }
    int w = restore ? was.w : haveLast ? last.w : 940, h = restore ? was.h : haveLast ? last.h : 560;
    Files app(w, h);
    if (restore) app.restoreFrom(was);
    else if (haveLast) app.startLike(last);
    // asked to go (another window's Quit, logging out): as a quit, so this window reopens next time
    signal(SIGTERM, [](int) { gTerm = 1; });
    int rc = app.run(argc, argv);
    app.finish();
    if (gChooser.on && !gChooser.answered) {   // closed with the red button: cancelled
        printf("cancel\n");
        fflush(stdout);
    }
    return rc;
}
