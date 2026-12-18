// Files: the menu bar's menus, keys and clicks
#include "window.h"

namespace filesapp {

// ======================================================================= menus, keys, clicks

std::vector<Menu> Files::menus() {
    auto sep = separator();
    size_t n = sel_.size();
    bool canFile = !isVirtual() && !isTrash();
    std::vector<std::string> clip;
    bool cut = false;
    bool canPaste = canFile && files::clipGet(clip, cut);
    auto item = [](std::string l, std::string k, int a, bool disabled = false, bool checked = false) {
        MenuEntry m{l, k, a, false, disabled};
        m.checked = checked;
        return m;
    };
    files::undo::Step undoStep, redoStep;
    bool canUndo = !gChooser.on && files::undo::peek(false, undoStep),
        canRedo = !gChooser.on && files::undo::peek(true, redoStep);
    std::string pasteLabel = !canPaste ? tr("Paste") : clip.size() == 1 ? tr("Paste Item")
        : trf("Paste %1 Items", clip.size());
    return {
        {tr("File"), {item(tr("New Window"), "⌘N", ActNewWindow), item(tr("New Folder"), "⇧⌘N", ActNewFolder, !canFile),
                  item(tr("Open"), "⌘O", ActOpen, n == 0),
                      item(tr("New Terminal at Folder"), "", ActTerminalHere, notFolder()), sep,
                  item(tr("Get Info"), "⌘I", ActInfo), item(tr("Quick Look"), "Space", ActQuickLook, n == 0),
                  item(tr("Rename"), "↩", ActRename, n != 1 || !canFile),
                  item(tr("Duplicate"), "⌘D", ActDuplicate, n == 0 || !canFile),
                  item(tr("Make Alias"), "⌘L", ActMakeAlias, n == 0 || !canFile || isVirtual()),
                  item(n > 1 ? trf("Compress %1 Items", n) : tr("Compress"), "", ActCompress,
                       n == 0 || !canFile || isVirtual()),
                  item(tr("Share Nearby…"), "", ActShareNearby, n == 0 || isVirtual() || isTrash()),
                  item(tr("Show Original"), "⌘R", ActShowOriginal, n != 1 || !entries_[*sel_.begin()].link), sep,
                  isTrash() ? item(tr("Put Back"), "", ActPutBack, n == 0)
                      : item(tr("Move to Trash"), "⌘⌫", ActTrash, n == 0 || !canFile),
                  optionItem(item(tr("Delete Immediately…"), "⌥⌘⌫", ActDeleteNow, n == 0 || isVirtual())),
                  item(tr("Empty Trash…"), "⇧⌘⌫", ActEmptyTrash, files::trashCount() == 0), sep,
                  item(tr("Close Window"), "⌘W", ActClose)}},
        {tr("Edit"), {item(canUndo ? files::undo::label(undoStep, false) : tr("Undo"), "⌘Z", ActUndo, !canUndo),
                  item(canRedo ? files::undo::label(redoStep, true) : tr("Redo"), "⇧⌘Z", ActRedo, !canRedo), sep,
                  item(tr("Cut"), "⌘X", ActCut, n == 0 || !canFile),
                      item(tr("Copy"), "⌘C", ActCopy, n == 0 || notFolder()),
                  optionItem(item(n == 1
                                  ? trf("Copy “%1” as Pathname",
                                        ts().ellipsize(Regular, 13, entries_[*sel_.begin()].name, 200))
                                         : tr("Copy as Pathname"), "⌥⌘C", ActCopyPath, isVirtual())),
                  item(pasteLabel, "⌘V", ActPaste, !canPaste),
                  optionItem(item(clip.size() == 1 ? tr("Move Item Here") : tr("Move Items Here"), "⌥⌘V", ActMoveHere,
                                  !canPaste)),
                  item(tr("Select All"), "⌘A", ActSelectAll),
                      item(tr("Invert Selection"), "⇧⌘I", ActInvertSelection, entries_.empty()),
                  sep, item(tr("Find"), "⌘F", ActFind)}},
        {trc("menu", "View"), {item(tr("as Icons"), "⌘1", ActIcons, false, view_ == ViewIcons),
                               item(tr("as List"), "⌘2", ActList, false, view_ == ViewList),
                  item(tr("as Columns"), "⌘3", ActColumns, false, view_ == ViewColumns),
                  item(tr("as Gallery"), "⌘4", ActGallery, false, view_ == ViewGallery), sep,
                  item(tr("Sort by Name"), "", ActSortName, false, sortKey_ == 0),
                  item(tr("Sort by Date Modified"), "", ActSortDate, false, sortKey_ == 1),
                  item(tr("Sort by Size"), "", ActSortSize, false, sortKey_ == 2),
                  item(tr("Sort by Kind"), "", ActSortKind, false, sortKey_ == 3), sep,
                  item(tr("Show Hidden Files"), "⇧⌘.", ActHidden, notFolder(), showHidden_), sep,
                  item(sideShown_ ? tr("Hide Sidebar") : tr("Show Sidebar"), "⌥⌘S", ActSidebar)}},
        {tr("Go"), {item(tr("Back"), "⌘[", ActBack, back_.empty()), item(tr("Forward"), "⌘]", ActForward, fwd_.empty()),
                item(tr("Enclosing Folder"), "⌘↑", ActUp, notFolder() || cwd_ == kNetPlace), sep,
                item(tr("Applications"), "⇧⌘A", ActApps), item(tr("Desktop"), "⇧⌘D", ActDesktop),
                item(tr("Documents"), "⇧⌘O", ActDocuments), item(tr("Downloads"), "⌥⌘L", ActDownloads),
                item(tr("Home"), "⇧⌘H", ActHome),
                    optionItem(item(tr("Library"), "⇧⌘L", ActLibrary), MenuEntry::OptOnly),
                item(tr("Pictures"), "", ActPictures), item(tr("Trash"), "", ActGoTrash), sep,
                item(tr("This Computer"), "⇧⌘C", ActComputer), item(tr("Network"), "⇧⌘K", ActNetwork),
                    item(tr("Connect to Server…"), "⌘K", ActConnect)}},
    };
}

void Files::action(int id) {
    std::string home = sysinfo::homeDir();
    menu_.open = false;
    if (id >= ActQuestion && id < ActQuestion + 20) {   // a server's question, answered
        auto q = std::move(question_);
        question_ = nullptr;
        if (q) q(id - ActQuestion);
        showConnecting();
        return;
    }
    if (id >= ActFilter && id < ActFilter + (int)gChooser.filters.size()) {
        gChooser.filter = id - ActFilter;
        redraw();
        return;
    }
    if (id >= ActClashStop && id <= ActClashReplace) {   // the answer to a name already taken
        static const int replies[] = {files::ReplyStop, files::ReplySkip, files::ReplyKeepBoth, files::ReplyReplace};
        if (clashing_) clashing_->answer(replies[id - ActClashStop], clashAll_);
        clashing_.reset();
        alert_.open = false;
        redraw();
        return;
    }
    if (id == ActChooseReplace) {
        answer({files::join(cwd_, nameEdit_.text)});
        return;
    }
    if (id >= ActOpenWith && id < ActOpenWith + (int)openers_.size()) {
        auto s = selectedPaths();
        if (s.size() == 1) {
            std::string path = s[0], app = openers_[id - ActOpenWith].id;
            withToken([this, path, app](std::string token) {
                std::string err = files::openWith(path, app, token);
                if (!err.empty()) alert(tr("The document couldn't be opened."), err);
            });
        }
        return;
    }
    if (id == ActOpenWithOther) {   // the app chooser
        auto s = selectedPaths();
        if (!s.empty())
            withToken([this, s](std::string token) {
                if (!apps::chooseApp(s, token, false)) alert(tr("The app chooser couldn't be opened."), "");
            });
        return;
    }
    switch (id) {
    case ActNewWindow: openApp("files", isApps() ? "applications" : isComputer() ? "computer" : cwd_); break;
    case ActNewTerminal: openApp("terminal"); break;
    case ActTerminalHere: {
        auto s = selection();
        std::string dir = s.size() == 1 && entries_[s[0]].dir ? entries_[s[0]].path : notFolder() ? home : cwd_;
        openApp("terminal", dir);
        break;
    }
    case ActIcons: setView(ViewIcons); break;
    case ActList: setView(ViewList); break;
    case ActColumns: setView(ViewColumns); break;
    case ActGallery: setView(ViewGallery); break;
    case ActBack: goBack(); break;
    case ActForward: goForward(); break;
    case ActUp:
        if (isNet()) {   // a server's shares: up to the Network
            if (cwd_ != kNetPlace) navigate(kNetPlace);
            break;
        }
        if (auto shares = net::mountedShares();
            std::any_of(shares.begin(), shares.end(), [&](const net::Mounted& m) { return m.path == cwd_; })) {
            // a share's top folder: up to its server's shares (SMB), else the Network
            std::string uri;
            for (auto& m : shares)
                if (m.path == cwd_) uri = m.uri;
            navigate(net::kindOf(uri) == "SMB" ? kNetPlace + "smb://" + net::hostOf(uri) + "/" : kNetPlace);
            break;
        }
        if (cwd_ == "/") {   // the system disk: up to This Computer
            navigate(kComputerPlace);
            selectNames({"Velocity HD"});
        } else if (!notFolder()) {
            std::string from = files::baseName(cwd_);
            navigate(files::parentOf(cwd_));
            selectNames({from});
        }
        break;
    case ActHome: navigate(home); break;
    case ActDesktop: navigate(home + "/Desktop"); break;
    case ActDocuments: navigate(home + "/Documents"); break;
    case ActDownloads: navigate(home + "/Downloads"); break;
    case ActPictures: navigate(home + "/Pictures"); break;
    case ActApps: navigate(kAppsPlace); break;
    case ActGoTrash: navigate(files::trashFiles()); break;
    case ActNetwork: navigate(kNetPlace); break;
    case ActComputer: navigate(kComputerPlace); break;
    case ActConnect: openConnect(); break;
    case ActNewFolder: newFolder(); break;
    case ActOpen: openSelection(); break;
    case ActRename:
        if (sel_.size() == 1) startRename(*sel_.begin());
        break;
    case ActDuplicate: duplicate(); break;
    case ActMakeAlias: makeAlias(); break;
    case ActCompress: compressSelection(); break;
    case ActShareNearby: shareNearby(); break;
    case ActExpand: expandSelection(); break;
    case ActShowOriginal: showOriginal(); break;
    case ActDeleteAlias:   // the broken alias asked: to the Trash (Undo puts it back)
        for (int i = 0; i < (int)entries_.size(); i++)
            if (entries_[i].path == brokenAlias_) {
                selectOnly(i);
                trashSelection();
                break;
            }
        break;
    case ActTrash: trashSelection(); break;
    case ActPutBack: putBack(); break;
    case ActEmptyTrash:
        if (!filesPrefs().flag("warnEmptyTrash")) {   // Settings ▸ Advanced: without asking
            if (files::trashCount()) action(ActEmptyTrashNow);
            break;
        }
        if (size_t n = files::trashCount())
            alert(trn("Are you sure you want to permanently erase the item in the Trash?",
                      "Are you sure you want to permanently erase the %1 items in the Trash?", (long long)n),
                  tr("You can't undo this action."), {{N_("Cancel"), 0}, {N_("Empty Trash"), ActEmptyTrashNow}});
        break;
    case ActEmptyTrashNow:
        if (std::string err = files::emptyTrash(); !err.empty()) alert(tr("Some items couldn't be erased."), err);
        reload();
        break;
    case ActCopyPath: {   // ⌥: the paths as text, one a line
        auto paths = selectedPaths();
        if (paths.empty() && !isVirtual()) paths.push_back(cwd_);
        std::string text;
        for (auto& p : paths) text += (text.empty() ? "" : "\n") + p;
        if (!text.empty()) copyText(text);
        break;
    }
    case ActMoveHere: {   // ⌥ Paste: moves what was copied, not a copy of it
        std::vector<std::string> paths;
        bool cut = false;
        if (isVirtual() || isTrash() || !files::clipGet(paths, cut)) break;
        if (inUse(paths)) break;
        startTransfer(paths, cwd_, true, "move");
        files::clipClear();
        break;
    }
    case ActDeleteNow: {   // ⌥ Move to Trash: gone for good, after asking
        if (isVirtual()) break;   // (This Computer's disks, Applications, the network: not files to delete)
        deleting_ = selectedPaths();
        if (deleting_.empty()) break;
        if (inUse(deleting_)) {
            deleting_.clear();
            break;
        }
        std::string what = deleting_.size() == 1
            ? trf("Are you sure you want to delete “%1”?", files::baseName(deleting_[0]))
                                                 : trf("Are you sure you want to delete these %1 items?",
                                                       deleting_.size());
        alert(what, deleting_.size() == 1 ? tr("This item will be deleted immediately. You can't undo this action.")
                                          : tr("These items will be deleted immediately. You can't undo this action."),
              {{N_("Cancel"), 0}, {N_("Delete"), ActDeleteNowSure}});
        break;
    }
    case ActDeleteNowSure: {
        if (inUse(deleting_)) {   // (opened while it asked)
            deleting_.clear();
            break;
        }
        std::string err;
        for (auto& p : deleting_) {
            std::error_code ec;
            fs::remove_all(p, ec);
            if (ec && err.empty()) err = files::baseName(p) + ": " + ec.message();
            // deleted from a Trash (<trash>/files/x): its note (<trash>/info/x.trashinfo) goes too
            fs::path fp(p);
            std::string trash = fp.parent_path().parent_path().filename().string();   // Trash, .Trash-1000, .Trash/1000
            bool inTrash = trash == "Trash" || trash.rfind(".Trash", 0) == 0 ||
                fp.parent_path().parent_path().parent_path().filename() == ".Trash";
            if (!ec && inTrash && fp.parent_path().filename() == "files")
                fs::remove(fp.parent_path().parent_path() / "info" / (fp.filename().string() + ".trashinfo"), ec);
        }
        deleting_.clear();
        if (!err.empty()) alert(tr("Some items couldn't be deleted."), err);
        reload();
        break;
    }
    case ActLibrary: navigate(home + "/.local/share"); break;   // ⌥ Go: where apps keep their files
    case ActInfo: getInfo(); break;
    case ActQuickLook: quickLook(); break;
    case ActCut: copySelection(true); break;
    case ActCopy: copySelection(false); break;
    case ActPaste: paste(); break;
    case ActSelectAll:
        sel_.clear();
        for (size_t i = 0; i < entries_.size(); i++) sel_.insert((int)i);
        break;
    case ActInvertSelection: {
        std::set<int> inv;
        for (size_t i = 0; i < entries_.size(); i++)
            if (!sel_.count((int)i)) inv.insert((int)i);
        sel_ = inv;
        anchor_ = lead_ = sel_.empty() ? -1 : *sel_.begin();
        break;
    }
    case ActUndo: undoRedo(false); break;
    case ActRedo: undoRedo(true); break;
    case ActSidebar: setSidebar(!sideShown_, true); break;
    case ActHidden:
        showHidden_ = !showHidden_;
        reload();
        break;
    case ActSortName: setSort(0); break;
    case ActSortDate: setSort(1); break;
    case ActSortSize: setSort(2); break;
    case ActSortKind: setSort(3); break;
    case ActFind:
        if (query_.text.empty()) searchScope_ = filesPrefs().str("searchScope") == "home" ? 1 : 0;
        searching_ = true;
        query_.set(query_.text, 0, query_.text.size());
        caretT0_ = now();
        break;
    }
    redraw();
}

bool Files::key(const platform::InputEvent& e) {
    bool cmd = e.ctrl || e.super;
    if (alert_.open) {
        if (e.keysym == XKB_KEY_Escape) {
            alert_.open = false;
            if (clashing_) action(ActClashStop);
            if (question_) {   // a server's question: cancelled
                auto q = std::move(question_);
                question_ = nullptr;
                q(-1);
                showConnecting();
            }
        }
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
            int act = alert_.buttons.empty() ? 0 : alert_.buttons.back().second;
            alert_.open = false;
            if (act) action(act);
        }
        redraw();
        return true;
    }
    if (menu_.open && e.keysym == XKB_KEY_Escape) {
        menu_.open = false;
        redraw();
        return true;
    }
    menu_.open = false;
    if (login_.open) {   // a server's login: Tab between the fields, Return connects
        if (e.keysym == XKB_KEY_Escape) answerLogin(false);
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) answerLogin(true);
        else if (e.keysym == XKB_KEY_Tab || e.keysym == XKB_KEY_ISO_Left_Tab) {
            int n = login_.req.askDomain ? 3 : 2;
            login_.field = (login_.field + (e.shift ? n - 1 : 1)) % n;
            if (TextEdit* t = loginField()) t->selectAll();
        } else if (TextEdit* t = loginField(); t && !login_.guest) textKey(*t, e, {}, login_.field == 1);
        caretT0_ = now();
        redraw();
        return true;
    }
    if (connect_.open) {
        if (e.keysym == XKB_KEY_Escape) connect_.open = false;
        else if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) submitConnect();
        else textKey(connect_.addr, e);
        caretT0_ = now();
        redraw();
        return true;
    }
    if (renaming_ >= 0) {
        if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter || e.keysym == XKB_KEY_Tab) commitRename();
        else if (e.keysym == XKB_KEY_Escape) renaming_ = -1;
        else textKey(edit_, e);
        caretT0_ = now();
        redraw();
        return true;
    }
    auto isLetter = [&](char c) {
        uint32_t k = e.latin ? e.latin : e.keysym;
        return k == (uint32_t)c || k == (uint32_t)(c - 32);
    };
    // the keys a text field takes even with ⌘: select all, the clipboard, deleting and moving by words
    bool textCmd = isLetter('a') || isLetter('c') || isLetter('x') || isLetter('v') || e.keysym == XKB_KEY_BackSpace ||
                   e.keysym == XKB_KEY_Left || e.keysym == XKB_KEY_Right;
    bool fieldKey = !cmd || textCmd;
    if (searching_ && fieldKey) {
        if (e.keysym == XKB_KEY_Escape) {
            searching_ = false;
            query_ = {};
            reload();
            return true;
        }
        if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter || e.keysym == XKB_KEY_Down) {
            searching_ = false;   // to the results, the query stays
            if (!entries_.empty() && sel_.empty()) selectOnly(0);
            redraw();
            return true;
        }
        if (textKey(query_, e, [this] { reload(); redraw(); })) {
            caretT0_ = now();
            redraw();
            return true;
        }
    }
    if (gChooser.on) {
        if (e.keysym == XKB_KEY_Escape) {
            answer({});
            return true;
        }
        if (e.keysym == XKB_KEY_Return || e.keysym == XKB_KEY_KP_Enter) {
            choose();
            redraw();
            return true;
        }
        // the Save As field has the keyboard (arrows still move in the list)
        if (gChooser.save && e.keysym != XKB_KEY_Up && e.keysym != XKB_KEY_Down &&
            !(cmd && !textCmd) && textKey(nameEdit_, e)) {
            caretT0_ = now();
            redraw();
            return true;
        }
    }
    if (cmd) {
        switch (e.keysym) {
        case XKB_KEY_n: if (gChooser.on) return true; action(ActNewWindow); return true;
        case XKB_KEY_N: action(ActNewFolder); return true;   // with shift
        case XKB_KEY_t: case XKB_KEY_T: action(ActNewTerminal); return true;
        case XKB_KEY_o: action(ActOpen); return true;
        case XKB_KEY_O: action(ActDocuments); return true;
        case XKB_KEY_Down: action(ActOpen); return true;
        case XKB_KEY_Up: action(ActUp); return true;
        case XKB_KEY_BackSpace: case XKB_KEY_Delete: action(e.alt ? ActDeleteNow : e.shift ? ActEmptyTrash : ActTrash);
            return true;
        case XKB_KEY_d: action(ActDuplicate); return true;
        case XKB_KEY_D: action(ActDesktop); return true;
        case XKB_KEY_c: case XKB_KEY_C: action(e.alt ? ActCopyPath : e.shift ? ActComputer : ActCopy); return true;
        case XKB_KEY_x: case XKB_KEY_X: action(ActCut); return true;
        case XKB_KEY_v: case XKB_KEY_V: action(e.alt ? ActMoveHere : ActPaste); return true;
        case XKB_KEY_a: action(ActSelectAll); return true;
        case XKB_KEY_A: action(ActApps); return true;
        case XKB_KEY_H: action(ActHome); return true;
        case XKB_KEY_i: action(ActInfo); return true;
        case XKB_KEY_I: action(e.shift ? ActInvertSelection : ActInfo); return true;
        case XKB_KEY_z: case XKB_KEY_Z:
            if (!gChooser.on) action(e.shift ? ActRedo : ActUndo);
            return true;
        case XKB_KEY_f: case XKB_KEY_F: action(ActFind); return true;
        case XKB_KEY_1: action(ActIcons); return true;
        case XKB_KEY_2: action(ActList); return true;
        case XKB_KEY_3: action(ActColumns); return true;
        case XKB_KEY_4: action(ActGallery); return true;
        case XKB_KEY_bracketleft: action(ActBack); return true;
        case XKB_KEY_bracketright: action(ActForward); return true;
        case XKB_KEY_period: case XKB_KEY_greater:
            if (e.shift) action(ActHidden);
            return true;
        case XKB_KEY_l: case XKB_KEY_L:
            if (e.alt) action(ActDownloads);
            else if (e.shift) action(ActLibrary);
            else action(ActMakeAlias);
            return true;
        case XKB_KEY_r: action(ActShowOriginal); return true;
        case XKB_KEY_k: action(ActConnect); return true;
        case XKB_KEY_K: action(ActNetwork); return true;
        }
        return false;
    }
    switch (e.keysym) {
    case XKB_KEY_Return: case XKB_KEY_KP_Enter:
        if (sel_.size() == 1) startRename(*sel_.begin());
        return true;
    case XKB_KEY_Up: moveSelection(0, -1, e.shift); redraw(); return true;
    case XKB_KEY_Down: moveSelection(0, 1, e.shift); redraw(); return true;
    case XKB_KEY_Left:
        if (view_ == ViewColumns && !isVirtual()) {   // up a column, the folder we were in selected
            auto chain = columnChain();
            if (!chain.empty()) {
                std::string was = files::baseName(cwd_);
                navigate(chain.back());
                selectNames({was});
                if (lead_ >= 0) ensureVisible(lead_);
            }
        } else {
            moveSelection(-1, 0, e.shift);
        }
        redraw();
        return true;
    case XKB_KEY_Right:
        if (view_ == ViewColumns) {   // into the folder selected, its first file selected
            if (sel_.size() == 1 && entries_[*sel_.begin()].dir && !isVirtual()) {
                navigate(entries_[*sel_.begin()].path);
                if (!entries_.empty()) selectOnly(0);
            }
        } else {
            moveSelection(1, 0, e.shift);
        }
        redraw();
        return true;
    case XKB_KEY_Home: if (!entries_.empty()) { selectOnly(0); ensureVisible(0); } redraw(); return true;
    case XKB_KEY_End:
        if (!entries_.empty()) {
            selectOnly((int)entries_.size() - 1);
            ensureVisible(lead_);
        }
        redraw();
        return true;
    case XKB_KEY_Escape:
        if (qlPid_ > 0) quickLookClose();
        else if (!cut_.empty()) {   // the cut called off: nothing to move, nothing faded
            files::clipClear();
            refreshCut();
        } else sel_.clear();
        redraw();
        return true;
    case XKB_KEY_space:
        if (typeAhead_.empty() || now() - typeAheadAt_ > 1.0f) {   // a space inside a typed name selects
            quickLook();
            return true;
        }
        break;
    case XKB_KEY_BackSpace: if (e.alt || e.shift) {} return true;
    case XKB_KEY_Delete:
    // Delete: to the Trash; Shift+Delete (and Delete in the Trash): gone for good, after asking
    case XKB_KEY_KP_Delete:
        if (gChooser.on) return true;   // (not in an Open / Save panel)
        action(e.shift || isTrash() ? ActDeleteNow : ActTrash);
        return true;
    }
    // type to select: the first name starting with what was typed in the last second
    if (e.utf32 >= 0x20 && e.utf32 != 0x7F) {
        if (now() - typeAheadAt_ > 1.0f) typeAhead_.clear();
        typeAheadAt_ = now();
        typeAhead_ += lower(utf8(e.utf32));
        for (size_t i = 0; i < entries_.size(); i++)
            if (lower(entries_[i].name).rfind(typeAhead_, 0) == 0) {
                selectOnly((int)i);
                ensureVisible((int)i);
                break;
            }
        redraw();
        return true;
    }
    return false;
}

void Files::click(const std::string& part, bool dbl) {
    if (part == "vscroll") {   // the knob: dragged from where it was taken; the track: a page that way
        float y = mouseY();
        if (y >= barKnobY_ && y <= barKnobY_ + barKnobH_) {
            barDrag_ = true;
            barGrab_ = y - barKnobY_;
        } else {
            scrollTo(scroll_ + (y < barKnobY_ ? -1 : 1) * std::max(40.f, areaH_ - 40));
        }
        barShownAt_ = now();
        return;
    }
    if (alert_.open) {
        if (part == "alert:check") {
            clashAll_ = !clashAll_;
        } else if (part.rfind("alert:", 0) == 0) {
            size_t i = std::stoul(part.substr(6));
            int act = i < alert_.buttons.size() ? alert_.buttons[i].second : 0;
            alert_.open = false;
            if (act) action(act);
        }
        redraw();
        return;
    }
    if (login_.open) {
        caretT0_ = now();
        auto field = [&](int f) {
            if (login_.guest) return;
            login_.field = f;
            if (TextEdit* t = loginField()) t->selectAll();
        };
        if (part == "ls:user") field(0);
        else if (part == "ls:pass") field(1);
        else if (part == "ls:domain") field(2);
        else if (part == "ls:guest") login_.guest = true;
        else if (part == "ls:reg") login_.guest = false;
        else if (part == "ls:save") login_.save = !login_.save;
        else if (part == "ls:cancel") answerLogin(false);
        else if (part == "ls:ok") answerLogin(true);
        else if (part.rfind("rclick:ls:", 0) == 0 && !login_.guest) {
            std::string w = part.substr(10);
            login_.field = w == "user" ? 0 : w == "pass" ? 1 : 2;
            if (TextEdit* t = loginField()) textMenu(*t, mouseX(), mouseY(), {}, login_.field == 1);
        }
        redraw();
        return;
    }
    if (connect_.open) {
        caretT0_ = now();
        if (part == "cs:cancel") connect_.open = false;
        else if (part == "cs:ok") submitConnect();
        else if (part == "rclick:cs:addr") textMenu(connect_.addr, mouseX(), mouseY());
        else if (part.rfind("cs:forget:", 0) == 0) {
            size_t i = std::stoul(part.substr(10));
            if (i < connect_.recent.size()) {
                net::forgetServer(connect_.recent[i]);
                connect_.recent = net::recentServers();
            }
        } else if (part.rfind("cs:recent:", 0) == 0) {
            size_t i = std::stoul(part.substr(10));
            if (i < connect_.recent.size()) {
                connect_.addr.set(connect_.recent[i], 0, connect_.recent[i].size());
                if (dbl) submitConnect();
            }
        }
        redraw();
        return;
    }
    if (menu_.open) {
        menu_.open = false;
        if (part.rfind("cm:", 0) == 0) {
            size_t i = std::stoul(part.substr(3));
            if (i < menu_.items.size() && !menu_.items[i].disabled && menu_.items[i].act) action(menu_.items[i].act);
        }
        redraw();
        if (part.rfind("rclick:", 0) != 0) return;
    }
    if (part == "rename") return;   // clicks inside the name field keep editing
    // the text fields' own menu: Cut, Copy, Paste, Select All
    auto queryChanged = [this] {
        caretT0_ = now();
        reload();
    };
    if (part == "rclick:rename" && renaming_ >= 0) {
        textMenu(edit_, mouseX(), mouseY());
        return;
    }
    if (part == "rclick:search" && (searching_ || !query_.text.empty())) {
        if (!searching_) {
            searching_ = true;
            caretT0_ = now();
        }
        textMenu(query_, mouseX(), mouseY(), queryChanged);
        return;
    }
    if (part == "rclick:pk:name" && gChooser.on && gChooser.save) {
        textMenu(nameEdit_, mouseX(), mouseY());
        return;
    }
    if (renaming_ >= 0) commitRename();
    if (part.rfind("rclick:", 0) == 0) {
        std::string what = part.substr(7);
        if (what.rfind("item:", 0) == 0) contextMenu(std::stoi(what.substr(5)), mouseX(), mouseY());
        else if (what == "grid" || what.rfind("sort:", 0) == 0 || what.empty()) contextMenu(-1, mouseX(), mouseY());
        return;
    }
    if (part != "search" && searching_ && query_.text.empty()) searching_ = false;
    if (part.rfind("eject:", 0) == 0) {
        auto pl = places();
        int i = std::stoi(part.substr(6));
        if (i >= 0 && i < (int)pl.size()) eject(pl[i].path);
    } else if (part.rfind("side:", 0) == 0) {
        auto pl = places();
        int i = std::stoi(part.substr(5));
        if (i >= 0 && i < (int)pl.size()) {
            if (!pl[i].drive.empty()) mountDrive(pl[i].drive);
            else navigate(pl[i].path);
        }
    } else if (part.rfind("item:", 0) == 0) {
        int i = std::stoi(part.substr(5));
        if (i >= (int)entries_.size()) return;
        // a press that moves far enough drags the selection (release() otherwise)
        press_ = {!dbl && !gChooser.on && !isNet() && !isComputer(), false, false, mouseX(), mouseY(), i};
        if (clickCmd()) {   // ⌘-click: add or remove one (removed on release: a ⌘-drag from it drags, a copy)
            if (sel_.count(i)) press_.toggleOff = true;
            else sel_.insert(i);
            anchor_ = lead_ = i;
        } else if (clickShift() && anchor_ >= 0) {   // shift-click: a range
            sel_.clear();
            for (int k = std::min(anchor_, i); k <= std::max(anchor_, i); k++) sel_.insert(k);
            lead_ = i;
        } else if (dbl) {
            if (!sel_.count(i)) selectOnly(i);
            if (!gChooser.on) openSelection();
            else if (entries_[i].dir) navigate(entries_[i].path);
            else if (enabled(entries_[i])) {
                if (gChooser.save) nameEdit_.set(entries_[i].name, 0, entries_[i].name.size());
                choose();
            }
        } else if (sel_.count(i) && sel_.size() > 1 && !gChooser.on) {
            // a press on a selection: it stays whole, to be dragged; a plain click picks this one (on release)
            press_.deferSelect = true;
            anchor_ = lead_ = i;
        } else {
            if (gChooser.on && !enabled(entries_[i])) return;
            selectOnly(i);
            if (gChooser.save && !entries_[i].dir) {   // picking a file fills in its name
                nameEdit_.set(entries_[i].name, 0, entries_[i].name.size());
                caretT0_ = now();
            }
        }
    } else if (part.rfind("col:", 0) == 0) {   // Columns: a folder on the way here
        size_t c = part.find(':', 4);
        size_t k = std::stoul(part.substr(4, c - 4));
        int j = std::stoi(part.substr(c + 1));
        auto chain = columnChain();
        if (k < chain.size()) {
            std::string dir = chain[k];
            auto items = listing(dir);   // a copy: navigating may drop the cache
            columnClick(items, dir, j, dbl);
        }
    } else if (part.rfind("colnext:", 0) == 0) {   // Columns: in the folder selected here
        int one = sel_.size() == 1 ? *sel_.begin() : -1;
        if (one >= 0 && one < (int)entries_.size() && entries_[one].dir) {
            std::string dir = entries_[one].path;
            auto items = listing(dir);
            columnClick(items, dir, std::stoi(part.substr(8)), dbl);
        }
    } else if (part == "scope:here" || part == "scope:home") {
        searchScope_ = part == "scope:home" ? 1 : 0;
        reload();
    } else if (part.rfind("sort:", 0) == 0) {
        setSort(std::stoi(part.substr(5)));
    } else if (part == "back") goBack();
    else if (part == "fwd") goForward();
    else if (part == "viewicons") setView(ViewIcons);
    else if (part == "viewlist") setView(ViewList);
    else if (part == "viewcolumns") setView(ViewColumns);
    else if (part == "viewgallery") setView(ViewGallery);
    else if (part == "more") contextMenu(-1, mouseX() - 180, mouseY() + 18);
    else if (part == "newfolder") newFolder();
    else if (part == "connect") openConnect();
    else if (part == "pk:cancel") answer({});
    else if (part == "pk:ok") choose();
    else if (part == "pk:name") caretT0_ = now();
    else if (part == "pk:filter") {
        menu_ = {};
        menu_.open = true;
        menu_.x = mouseX();
        menu_.y = mouseY() - 8;
        for (size_t k = 0; k < gChooser.filters.size(); k++)
            menu_.items.push_back({gChooser.filters[k].name, ActFilter + (int)k, false, false, false,
                                   (int)k == gChooser.filter});
    }
    else if (part.rfind("tpause:", 0) == 0 || part.rfind("tstop:", 0) == 0) {   // a copy's Pause / Resume and Stop
        bool stop = part[1] == 's';
        std::string key = part.substr(part.find(':') + 1);
        for (auto& t : transfers_)
            if (std::to_string((uintptr_t)t.get()) == key) {
                if (stop) t->cancel();
                else t->setPaused(!t->paused);
            }
    }
    else if (part == "trashsel") trashSelection();
    else if (part == "empty") action(ActEmptyTrash);
    else if (part == "sidebartoggle") action(ActSidebar);
    else if (part == "search") {
        if (!searching_) action(ActFind);
    } else if (part == "grid") {
        // empty space: drag a box round items to select them (⌘ / Shift: added to what is selected)
        bool add = clickCmd() || clickShift();
        if (!add) {
            sel_.clear();
            anchor_ = lead_ = -1;
        }
        bool canBand = (view_ == ViewIcons || view_ == ViewList) && !isNet() && (!gChooser.on || gChooser.multiple);
        if (canBand && !dbl) {
            band_ = {};
            band_.armed = true;
            band_.add = add;
            band_.x0 = band_.x1 = mouseX();
            band_.y0 = band_.y1 = mouseY() + scroll_;
            band_.base = sel_;
        }
    }
    redraw();
}

} // namespace filesapp
