// velocity-files' window: the places, the open / save panel's request, and the Files class
#pragma once
#include "common.h"
#include "network.h"
#include "drives.h"
#include "ops.h"
#include "inuse.h"
#include "state.h"
#include "undo.h"
#include "sphere/app.h"
#include "sphere/appindex.h"
#include "sphere/sysinfo.h"

#include <gio/gio.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <deque>
#include <map>
#include <filesystem>
#include <set>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace sphere;
using namespace text;
using namespace finder;

namespace filesapp {

struct Place {
    std::string name, path;   // name: English (translated where it is drawn), unless raw
    const char* sym = "";
    int icon = 0;
    bool header = false;
    bool raw = false;         // a disk's own name: shown as it is
    bool eject = false;       // a mount that can be disconnected / ejected (its button in the sidebar)
    std::string drive;        // a drive not mounted yet (drives.h): clicking mounts it
    std::string label() const { return raw ? name : tr(name); }
};

// what the sidebar shows (all: every place, as Files' settings may hide some)
inline std::vector<Place> places(bool all = false) {
    std::string home = sysinfo::homeDir();
    auto& pf = filesPrefs();
    auto shown = [&](const char* key) { return all || pf.flag(std::string("sidebar.") + key); };
    std::vector<Place> p = {
        {N_("Favorites"), "", "", 0, true},
        {N_("Applications"), kAppsPlace, "list.bullet", 115},
        {N_("Desktop"), home + "/Desktop", "desktopcomputer", 112},
        {N_("Documents"), home + "/Documents", "document", 113},
        {N_("Downloads"), home + "/Downloads", "arrow.down.circle", 114},
        {N_("Pictures"), home + "/Pictures", "photo", 113},
        {N_("Music"), home + "/Music", "music.note", 113},
        {N_("Videos"), home + "/Videos", "film", 113},
        {N_("Home"), home, "house", 111},
        {N_("Locations"), "", "", 0, true},
        {N_("This Computer"), kComputerPlace, "display", 116},
        {"Velocity HD", "/", "internaldrive", 116, false, true},
    };
    // USB sticks, other partitions, phones...; then the servers' shares connected (SMB, NFS...: network.cpp)
    static GVolumeMonitor* vm = g_volume_monitor_get();
    GList* mounts = g_volume_monitor_get_mounts(vm);
    auto shares = net::mountedShares();
    auto isShare = [&](const std::string& path) {
        return std::any_of(shares.begin(), shares.end(), [&](const net::Mounted& m) { return m.path == path; });
    };
    for (GList* l = mounts; l; l = l->next) {
        GMount* m = G_MOUNT(l->data);
        if (g_mount_is_shadowed(m)) continue;
        GFile* root = g_mount_get_root(m);
        gchar* path = g_file_get_path(root);
        gchar* name = g_mount_get_name(m);
        if (path && std::string(path) != "/" && !isShare(path))
            p.push_back({name ? name : path, path, "externaldrive", 116, false, true, (bool)g_mount_can_unmount(m)});
        g_free(path);
        g_free(name);
        g_object_unref(root);
    }
    g_list_free_full(mounts, g_object_unref);
    for (auto& f : drives::fakeMounted()) p.push_back({f.name, f.path, "externaldrive", 116, false, true, true});
    // drives not mounted yet (an NTFS partition, a second disk): faded until clicked
    for (auto& d : drives::unmounted()) {
        Place pl{d.name.empty() ? trf("%1 Volume", humanBytes(d.size)) : d.name, "",
                 d.removable ? "externaldrive" : "internaldrive", 116,
                 false, true};
        pl.drive = d.id;
        p.push_back(pl);
    }
    for (auto& s : shares) p.push_back({s.name, s.path, "server.rack", 116, false, true, true});
    p.push_back({N_("Network"), kNetPlace, "network", 116});
    p.push_back({N_("Trash"), files::trashFiles(), "trash", 117});
    if (all) return p;
    // the places hidden in Settings ▸ Sidebar, and a heading with nothing left under it
    auto keyOf = [&](const Place& pl) -> const char* {
        if (pl.path == kAppsPlace) return "applications";
        if (pl.path == home + "/Desktop") return "desktop";
        if (pl.path == home + "/Documents") return "documents";
        if (pl.path == home + "/Downloads") return "downloads";
        if (pl.path == home + "/Pictures") return "pictures";
        if (pl.path == home + "/Music") return "music";
        if (pl.path == home + "/Videos") return "videos";
        if (pl.path == home) return "home";
        if (pl.path == kComputerPlace) return "computer";
        if (pl.path == "/") return "system";
        if (pl.path == kNetPlace) return "network";
        if (pl.path == files::trashFiles()) return "trash";
        if (pl.sym && !strcmp(pl.sym, "server.rack")) return "servers";
        return "disks";
    };
    std::vector<Place> out;
    for (auto& pl : p)
        if (pl.header || shown(keyOf(pl))) out.push_back(pl);
    std::vector<Place> tidy;
    for (size_t i = 0; i < out.size(); i++)
        if (!out[i].header || (i + 1 < out.size() && !out[i + 1].header)) tidy.push_back(out[i]);
    return tidy;
}

// This Computer: the system disk, the other disks (mounted, or not yet: "drive:<id>", mounted when opened),
// the servers' shares connected and the Network; disks with their size and free space, drawn as the kind
// of disk they are (NVMe, SSD, hard disk)
inline std::vector<FileEntry> computerItems() {
    std::vector<FileEntry> v;
    auto iconFor = [](const std::string& kind) {
        return kind == "nvme" ? "drive m2" : kind == "hdd" ? "drive hdd" : "drive ssd";
    };
    auto disk = [&](const std::string& name, const std::string& path, bool removable) {
        FileEntry fe;
        fe.name = name;
        fe.path = path;
        fe.dir = true;
        std::string kind = drives::diskKind(path);
        fe.type = path != "/" && (removable || kind == "usb") ? "x-sphere/removable" : "x-sphere/disk";
        fe.icon = iconFor(kind);
        std::error_code ec;
        auto sp = fs::space(path, ec);
        if (!ec && sp.capacity > 0) {
            fe.size = sp.capacity;
            fe.avail = (long long)sp.available;
        }
        v.push_back(fe);
    };
    disk("Velocity HD", "/", false);
    static GVolumeMonitor* vm = g_volume_monitor_get();
    GList* mounts = g_volume_monitor_get_mounts(vm);
    auto shares = net::mountedShares();
    auto isShare = [&](const std::string& path) {
        return std::any_of(shares.begin(), shares.end(), [&](const net::Mounted& m) { return m.path == path; });
    };
    for (GList* l = mounts; l; l = l->next) {
        GMount* m = G_MOUNT(l->data);
        if (g_mount_is_shadowed(m)) continue;
        GFile* root = g_mount_get_root(m);
        gchar* path = g_file_get_path(root);
        gchar* name = g_mount_get_name(m);
        if (path && std::string(path) != "/" && !isShare(path)) disk(name ? name : path, path, g_mount_can_eject(m));
        g_free(path);
        g_free(name);
        g_object_unref(root);
    }
    g_list_free_full(mounts, g_object_unref);
    for (auto& f : drives::fakeMounted()) disk(f.name, f.path, true);
    for (auto& d : drives::unmounted()) {
        FileEntry fe;
        fe.name = d.name.empty() ? trf("%1 Volume", humanBytes(d.size)) : d.name;
        fe.path = "drive:" + d.id;
        std::string kind = drives::fake() ? (d.removable ? "usb" : "hdd") : drives::diskKind(d.device);
        fe.type = d.removable || kind == "usb" ? "x-sphere/removable" : "x-sphere/disk";
        fe.icon = iconFor(kind);
        fe.size = d.size;
        v.push_back(fe);
    }
    for (auto& s : shares) {   // (no free space: asking a server can take a while)
        FileEntry fe;
        fe.name = s.name;
        fe.path = s.path;
        fe.dir = true;
        fe.type = "x-sphere/netdrive";
        fe.icon = "drive network";
        v.push_back(fe);
    }
    FileEntry net;
    net.name = tr("Network");
    net.path = kNetPlace;
    net.type = "x-sphere/network";
    net.icon = "network";
    v.push_back(net);
    return v;
}
inline bool notMounted(const FileEntry& e) { return e.path.rfind("drive:", 0) == 0; }

// ---- the open / save panel (velocity-files --choose ..., run by the file chooser portal)
struct Filter {
    std::string name;
    std::vector<std::pair<int, std::string>> pats;   // 0 = glob ("*.png"), 1 = MIME type ("image/png", "image/*")
};
struct Chooser {
    bool on = false, save = false, multiple = false, directory = false, answered = false;
    bool saveFiles = false;   // the portal's SaveFiles: a folder to save the app's files in
    std::string title, accept, folder, name;
    std::vector<Filter> filters;
    int filter = 0;
};
inline Chooser gChooser;
inline volatile sig_atomic_t gTerm = 0;   // SIGTERM: quit (tick() sees it)

enum Act {
    ActNewWindow = 1, ActNewTerminal, ActIcons, ActList, ActBack, ActForward, ActUp, ActHome, ActDesktop,
    ActDocuments, ActDownloads, ActApps, ActPictures, ActGoTrash, ActNewFolder, ActOpen, ActRename, ActDuplicate,
    ActTrash, ActPutBack, ActEmptyTrash, ActEmptyTrashNow, ActInfo, ActCut, ActCopy, ActPaste, ActSelectAll,
    ActHidden, ActSortName, ActSortDate, ActSortSize, ActSortKind, ActFind, ActTerminalHere, ActDismiss,
    ActQuickLook,
    ActChooseReplace,
    ActNetwork, ActConnect, ActComputer,
    ActColumns, ActGallery, ActCopyPath, ActDeleteNow, ActDeleteNowSure, ActMoveHere, ActLibrary, ActSearchHere,
    ActSearchHome, ActUndo, ActRedo, ActInvertSelection, ActSidebar,
    ActClashStop, ActClashSkip, ActClashKeepBoth, ActClashReplace,
    ActMakeAlias, ActShowOriginal, ActDeleteAlias, ActCompress, ActExpand, ActShareNearby,
    ActOpenWithOther,    // Open With ▸ Choose Another App… (velocity-openwith)
    ActQuestion = 120,   // + a server's question's choice
    ActFilter = 150,     // + index into the panel's filters
    ActOpenWith = 200,   // + index into openers_
};

// a path given relative to the folder Files was started in, as a whole path ("./a/../b/" -> "/home/me/b");
// places ("computer:") and whole paths are left as they are
inline std::string absolutePath(const std::string& p) {
    if (p.empty() || p[0] == '/' || p.find("://") != std::string::npos) return p;
    for (const std::string* place : {&kAppsPlace, &kNetPlace, &kComputerPlace})
        if (p.rfind(*place, 0) == 0) return p;
    std::error_code ec;
    std::string a = fs::absolute(p, ec).lexically_normal().string();
    if (ec || a.empty()) return p;
    while (a.size() > 1 && a.back() == '/') a.pop_back();
    return a;
}

// a name hidden unless Show Hidden Files is on: drawn faded when it shows
inline bool hiddenName(const FileEntry& e) { return !e.name.empty() && e.name[0] == '.' && e.app < 0; }

class Files : public FilesApp {
public:
    Files(int w, int h) : FilesApp(w, h) {}
    // what this window was (its folder, view, size... files/state.h), to open as it again
    void restoreFrom(const files::state::Window& w) {
        restore_ = w;
        restoring_ = true;
    }
    // after run(): this window's state stays to reopen, or goes (closed)
    void finish();
    // a new window starts as the last one closed did (view, sort, hidden files)
    void startLike(const files::state::Window& w) {
        view_ = w.view;
        sortKey_ = w.sort;
        sortDesc_ = w.desc;
        showHidden_ = w.hidden;
        setSidebar(w.sidebar, false);
    }
    // the sidebar shown or hidden (View ▸ Hide Sidebar, the button beside the window's lights)
    void setSidebar(bool on, bool animate) {
        sideShown_ = on;
        if (animate && !motion::reduceMotion()) sideTw_.go(on ? 1.f : 0.f, motion::kMove, motion::kQuick);
        else sideTw_.snap(on ? 1.f : 0.f);
        redraw();
    }

protected:
    // Files ▸ Settings… (⌘,): Files' own settings window
    void openSettings() override {
        withToken([](std::string token) { launch("files", {"--settings"}, token); });
    }

    void started(const std::vector<std::string>& args) override {
        searchScope_ = filesPrefs().str("searchScope") == "home" ? 1 : 0;
        // what is cut fades in every Files window: the clipboard is a file they share
        refreshCut();
        if (int fd = files::clipWatch(); fd >= 0)
            watchFd(fd, [this, fd] {
                char buf[4096];
                while (read(fd, buf, sizeof buf) > 0) {}
                if (refreshCut()) redraw();
            });
        if (int fd = filesPrefs().watch(); fd >= 0)
            watchFd(fd, [this] {   // the settings changed (its window): the sidebar, the order, the search
                if (!filesPrefs().changed()) return;
                if (query_.text.empty()) searchScope_ = filesPrefs().str("searchScope") == "home" ? 1 : 0;
                reload();
                redraw();
            });
        // disks and shares come and go: the sidebar with them
        GVolumeMonitor* vm = g_volume_monitor_get();
        for (const char* sig : {"mount-added", "mount-removed", "mount-changed"})
            g_signal_connect(vm, sig, G_CALLBACK(+[](GVolumeMonitor*, GMount*, gpointer self) {
                                 auto* me = static_cast<Files*>(self);
                                 if (me->isComputer()) me->reload();
                                 me->redraw();
                             }),
                             this);
        std::string home = sysinfo::homeDir();
        std::string p = home;
        if (!args.empty()) p = args[0];
        else {   // Settings ▸ General: where new windows open
            std::string w = filesPrefs().str("newWindow");
            if (w == "desktop") p = home + "/Desktop";
            else if (w == "documents") p = home + "/Documents";
            else if (w == "downloads") p = home + "/Downloads";
            else if (w == "computer") p = "computer";
            else if (w == "applications") p = "applications";
            std::error_code ec;
            if (p[0] == '/' && !fs::is_directory(p, ec)) p = home;
        }
        if (gChooser.on) {
            std::error_code ec;
            p = !gChooser.folder.empty() && fs::is_directory(gChooser.folder, ec) ? gChooser.folder : home;
            nameEdit_.set(gChooser.name, 0, gChooser.name.size());
            {   // "photo.jpg": the name is selected without its extension
                size_t dot = gChooser.name.find_last_of('.');
                if (dot != std::string::npos && dot > 0) nameEdit_.set(gChooser.name, 0, dot);
            }
            navigate(p, false);
            return;
        }
        if (restoring_) {   // reopened as it was when Files quit
            const auto& w = restore_;
            view_ = w.view;
            sortKey_ = w.sort;
            sortDesc_ = w.desc;
            showHidden_ = w.hidden;
            setSidebar(w.sidebar, false);
            std::error_code ec;
            bool virt = w.path == kAppsPlace || w.path == kComputerPlace || w.path.rfind(kNetPlace, 0) == 0;
            navigate(virt || fs::is_directory(w.path, ec) ? w.path : home, false);
            for (auto& b : w.back) back_.push_back(b);
            for (auto& f : w.fwd) fwd_.push_back(f);
            selectNames(w.selected);
            scroll_ = w.scroll;   // (kept in range once the listing is laid out)
            revealPending_ = false;
            return;
        }
        if (p == "downloads") p = home + "/Downloads";
        else if (p == "trash") p = files::trashFiles();
        else if (p == "applications") p = kAppsPlace;
        else if (p == "network") p = kNetPlace;
        else if (p == "computer") p = kComputerPlace;
        else if (p.find("://") != std::string::npos && p.rfind("file://", 0) != 0) {   // smb://nas/share: connect
            navigate(kNetPlace, false);
            connectTo(p);
            return;
        }
        else if (p.rfind("file://", 0) == 0) {
            gchar* f = g_filename_from_uri(p.c_str(), nullptr, nullptr);
            p = f ? f : home;
            g_free(f);
        }
        p = absolutePath(p);   // "./poo1" (from a terminal): the folder it means, wherever things run from later
        std::error_code ec;
        if (p != kAppsPlace && p != kNetPlace && p != kComputerPlace && !fs::is_directory(p, ec)) {
            // a file: show it selected in its folder (with the other files given in the same folder:
            // "show in folder" for several, org.freedesktop.FileManager1 in the shell)
            std::string dir = files::parentOf(p);
            std::vector<std::string> sel = {files::baseName(p)};
            for (size_t i = 1; i < args.size(); i++) {
                std::string o = args[i];
                if (o.rfind("file://", 0) == 0) {
                    gchar* f = g_filename_from_uri(o.c_str(), nullptr, nullptr);
                    o = f ? f : "";
                    g_free(f);
                }
                o = absolutePath(o);
                if (!o.empty() && files::parentOf(o) == dir) sel.push_back(files::baseName(o));
            }
            navigate(dir, false);
            selectNames(sel);
            return;
        }
        navigate(p, false);
    }

    std::vector<Menu> menus() override;
    void action(int id) override;
    void languageChanged() override {
        menu_.open = false;   // its items were made in the other language
        updateTitle();
    }
    bool key(const platform::InputEvent& e) override;
    void click(const std::string& part, bool dbl) override;
    void scroll(const std::string& hit, float dy) override {
        // the places, when they overflow
        if (hit == "sidebar" || hit.rfind("side:", 0) == 0 || hit.rfind("eject:", 0) == 0) {
            sideScroll_ = std::clamp(sideScroll_ + dy * 2.5f, 0.f, sideMax_);
            redraw();
            return;
        }
        scrollTo(scroll_ + dy * 2.5f);
    }
    void tick() override;
    void closing(Closing why) override;
    void build(ui::Node& root, bool focused) override;
    void drag(float x, float y) override;
    // the scroll bar's knob is dragged; a file moved sideways is dragged out
    bool touchScrolls(const std::string& hit, float dx, float dy) override {
        return hit != "vscroll" && App::touchScrolls(hit, dx, dy);
    }
    void release() override;
    platform::DropAnswer dragOver(const platform::DragOffer& o) override;
    void dragLeave() override;
    void drop(float x, float y, uint32_t action, const std::string& mime, const std::string& data) override;

private:
    // ---- folder
    void navigate(const std::string& path, bool pushHistory = true);
    void reload();   // read the folder again, keeping the selection
    void watch();
    void updateTitle();
    void goBack();
    void goForward();
    bool isApps() const { return cwd_ == kAppsPlace; }
    // the Network: "network:" (the computers found), "network:smb://host/" (a server's shares)
    bool isNet() const { return cwd_.rfind(kNetPlace, 0) == 0; }
    bool isComputer() const { return cwd_ == kComputerPlace; }
    bool isVirtual() const { return isApps() || isNet() || isComputer(); }
    bool notFolder() const { return isApps() || isComputer(); }   // lists things that aren't files
    bool isTrash() const { return cwd_ == files::trashFiles(); }

    // ---- selection
    std::vector<int> selection() const { return {sel_.begin(), sel_.end()}; }
    std::vector<std::string> selectedPaths() const;
    void selectOnly(int i);
    void selectNames(const std::vector<std::string>& names);
    void moveSelection(int dx, int dy, bool extend);
    void ensureVisible(int i);

    // ---- doing things
    void openEntry(int i);
    void runProgram(const std::string& path);
    void openSelection();
    void startRename(int i);
    void commitRename();
    void newFolder();
    void trashSelection();
    void putBack();
    void makeAlias();                         // a link to each selected item, here ("x alias")
    void showOriginal();                      // the selected alias's original, selected in its folder
    void brokenAlias(const FileEntry& e);     // "the original can't be found": Delete Alias / OK
    std::string brokenAlias_;                 // ... the alias that asked
    void copySelection(bool cut);
    void paste();
    void duplicate();
    void getInfo();
    // buttons: English (N_), translated where they are drawn
    void alert(const std::string& title, const std::string& msg,
               std::vector<std::pair<std::string, int>> buttons = {{N_("OK"), 0}});
    // true (and says which programs) if any of paths, or anything in them, is in use: then nothing is done to them
    bool inUse(const std::vector<std::string>& paths);
    void contextMenu(int item, float x, float y);
    void setSort(int k);

    // ---- Quick Look (its own window: velocity-files --quicklook, fed the selection through a pipe)
    void quickLook();
    void quickLookFollow();
    void quickLookClose();
    pid_t qlPid_ = 0;
    int qlPipe_ = -1;
    std::string qlShown_;
    void spawnInfo(const std::vector<std::string>& paths);

    // ---- drag and drop
    // a press on an item, that may become a drag. deferSelect: a plain click on a selection picks the one item
    // on release; toggleOff: a ⌘-click on a selected item takes it out on release (a ⌘-drag drags it, a copy)
    struct { bool armed = false, deferSelect = false, toggleOff = false; float x = 0, y = 0; int item = -1; } press_;
    std::vector<std::string> dragging_;   // what we are dragging out (until it lands)
    void beginDrag();
    void paintDragImage(const Rect& f, const std::vector<FileEntry>& shown, size_t n, bool thumbs);
    struct DropTarget {
        std::string dest;                 // "" = can't drop here
        bool trash = false;               // moves them to the Trash
        int item = -1, side = -1;         // the folder / sidebar place it goes into
        bool here = false;                // into this window's folder
    };
    DropTarget dropTarget(float x, float y);
    int dropItem_ = -1, dropSide_ = -1;   // highlighted while a drag is over them
    bool dropHere_ = false, dropFromUs_ = false;

    // ---- network (network.cpp): Connect to Server, a server's login, the computers found
    void connectTo(const std::string& uri);          // mounts it and opens it (a server alone: its shares)
    void browseNet();                                 // reads this Network view's items
    void openConnect();                               // the Connect to Server sheet
    void submitConnect();
    void eject(const std::string& path);
    void mountDrive(const std::string& id);   // a drive from drives::unmounted(), then open it
    net::Handlers netHandlers();
    std::vector<net::Item> netItems_;
    bool netLoading_ = false;
    std::string netError_;
    int netGen_ = 0;                                  // a browse's answer for a view left since: dropped
    float netBrowsedAt_ = -100;
    std::string connecting_;                          // the server being connected ("" = none)
    struct {
        bool open = false;
        TextEdit addr;
        std::vector<std::string> recent;
        int hot = -1;
    } connect_;
    struct {
        bool open = false;
        net::Login req;
        std::function<void(const net::LoginAnswer&)> reply;
        TextEdit user, pass, domain;
        int field = 0;                                // 0 user, 1 password, 2 domain
        bool guest = false, save = false;
    } login_;
    std::function<void(int)> question_;               // a server's question waiting for its answer
    TextEdit* loginField();
    void answerLogin(bool ok);
    void buildConnect(ui::Node& root);
    void buildLogin(ui::Node& root);

    // ---- drawing
    void buildMenu(ui::Node& root);
    void buildAlert(ui::Node& root);
    void showConnecting();
    Presence alertShown_, connectShown_, loginShown_;   // they fade and zoom in and out

    std::string cwd_;
    std::vector<std::string> back_, fwd_;
    std::vector<FileEntry> entries_;
    std::set<int> sel_;
    int anchor_ = -1, lead_ = -1;
    int side_ = -1;
    float scroll_ = 0, maxScroll_ = 0, areaH_ = 0, topPad_ = 0;
    bool revealPending_ = false;   // ensureVisible() before the first layout: done once the listing has a size
    float sideScroll_ = 0, sideMax_ = 0;   // the sidebar, when its places don't fit
    bool sideShown_ = true;
    motion::Tween sideTw_{1.f, 1.f};       // the sidebar sliding away and back
    // the overlay scroll bar: shown while scrolling (and when the pointer comes near), dragged by its
    // knob, a click on its track pages
    float barShownAt_ = -10, barGrab_ = 0, barKnobY_ = 0, barKnobH_ = 0;
    Rect barTrack_{};
    bool barDrag_ = false;
    void scrollTo(float s) {
        scroll_ = std::clamp(s, 0.f, maxScroll_);
        barShownAt_ = now();
        animate();
        redraw();
    }
    int cols_ = 1;
    // the views: icons, list, columns (the folders on the way here side by side), gallery (a big preview over a strip)
    enum View { ViewIcons, ViewList, ViewColumns, ViewGallery };
    int view_ = ViewList;
    bool showHidden_ = false;
    bool rowsView() const { return view_ == ViewList || view_ == ViewColumns; }   // one file a row: ↑↓ move
    void setView(int v);
    using NameField = std::function<ui::Node&(int i, float fontSize, float w, int align)>;
    ui::Node& buildColumns(bool focused, const NameField& nameField, ui::Node*& scrollee);
    ui::Node& buildGallery(bool focused, ui::Node*& scrollee);
    // Columns: the folders from colRoot_ down to here, each listed (cached by the folder's mtime)
    std::string colRoot_;
    struct DirList { long long mtime = -1; bool hidden = false; std::vector<FileEntry> items; };
    std::map<std::string, DirList> colCache_;
    const std::vector<FileEntry>& listing(const std::string& dir);
    std::vector<std::string> columnChain();   // colRoot_ ... the folder holding cwd_ (oldest first)
    void columnClick(const std::vector<FileEntry>& items, const std::string& dir, int idx, bool dbl);
    float areaW_ = 0;
    // Search: in this folder and the ones in it (or all of Home), a few folders a frame
    struct Search {
        std::string root, q;
        bool hidden = false, done = true;
        std::deque<std::string> todo;   // folders still to look in (nearest first)
        std::vector<FileEntry> found;
        size_t shown = 0;
        float shownAt = 0;
    } search_;
    int searchScope_ = 0;   // 0: this folder, 1: Home
    std::vector<std::string> deleting_;   // Delete Immediately: waiting for the user to say yes
    bool deepSearch() const { return !query_.text.empty() && !isVirtual() && !isTrash(); }
    void stepSearch();
    void sortEntries(std::vector<FileEntry>& v) const;
    // open / save panel
    TextEdit nameEdit_;
    bool enabled(const FileEntry& e) const;   // the panel can choose it (filters, folders only...)
    void choose();                            // Open / Save pressed
    void answer(const std::vector<std::string>& paths);   // print the result and close
    void buildPanelBar(ui::Node& content);
    void buildSaveBar(ui::Node& content);
    int sortKey_ = 0;   // name, date, size, kind
    bool sortDesc_ = false;
    uintmax_t freeBytes_ = 0;
    bool hasFree_ = false;

    int renaming_ = -1;
    TextEdit edit_;
    bool searching_ = false;
    TextEdit query_;
    std::string typeAhead_;
    float typeAheadAt_ = -10;
    float caretT0_ = 0;

    // option: MenuEntry::OptAlternate (takes the place of the item before it while ⌥ is held) / OptOnly
    // sym: its symbol (data/symbols) on the left; app: an app's icon there instead (Open With: index into apps::all())
    struct CItem { std::string label; int act = 0; bool disabled = false, sep = false, header = false,
                  checked = false; int option = 0;
                   std::string sym; int app = -1; };
    struct { bool open = false; float x = 0, y = 0; std::vector<CItem> items; } menu_;
    // check: a checkbox over the buttons ("Apply to All"), "" for none
    struct { bool open = false; std::string title,
            msg; std::vector<std::pair<std::string, int>> buttons; std::string check; } alert_;
    std::vector<files::Opener> openers_;
    std::string openersFor_;

    std::vector<std::shared_ptr<files::Transfer>> transfers_;   // copies / moves going on
    // copies and moves, as they show: shown after a moment (quick ones never), their paused time left out
    struct TransferShown { float since = 0, pausedAt = -1, pausedFor = 0; };
    std::map<const files::Transfer*, TransferShown> shownT_;
    void startTransfer(const std::vector<std::string>& paths, const std::string& dest, bool move, const char* kind);
    void startArchive(std::shared_ptr<files::Transfer> t);   // an expand / compress (archive.cpp), shown as a copy is
    void compressSelection();
    void shareNearby();   // the selection, to a computer close by (velocity-nearby)
    void expandSelection();
    void transferEnded(const std::shared_ptr<files::Transfer>& t);
    void buildTransfers(ui::Node& content);
    // a file being copied here: how far it has got (0-1), else -1 (copies of a moment don't show)
    float copyProgress(const std::string& path);
    std::shared_ptr<files::Transfer> clashing_;   // its question is the alert now
    bool clashAll_ = false;                       // the alert's "Apply to All"
    void askClash();

    // ---- Undo / Redo (files/undo.h: shared by every Files window)
    void undoRedo(bool redo);

    // ---- drag a box round items to select them (Icons and List); ⌘ / Shift add to what was selected
    struct {
        bool armed = false, on = false, add = false;
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;   // y: in the listing (scroll_ added)
        std::set<int> base;                      // selected when it started
    } band_;
    Rect areaRect_{};
    void bandTo(float x, float y);
    std::vector<int> itemsIn(const Rect& r) const;   // r: in the listing (scroll_ added)

    // ---- the window over time (files/state.h)
    files::state::Window restore_;
    bool restoring_ = false;
    bool closedByHand_ = false;   // its close button / ⌘W: forgotten (quitting keeps it to reopen)
    float stateAt_ = -10;
    files::state::Window snapshot() const;
    GFileMonitor* monitor_ = nullptr;
    // what was cut (in any Files window) and not pasted yet: drawn faded, as hidden files are
    std::set<std::string> cut_;
    long long clipStamp_ = -1;
    bool refreshCut();   // true if it changed
    bool faded(const FileEntry& e) const { return hiddenName(e) || (!e.path.empty() && cut_.count(e.path)); }
    bool dirty_ = false;
    float lastReload_ = 0;
};


// What tells entries apart (rows' animation keys, the selection kept over a reload): the path; an app's
// desktop id (two apps may share a name: GNOME's Calculator and ours); else the name
inline std::string entryKey(const FileEntry& e) {
    if (e.app >= 0 && e.app < (int)apps::all().size()) return "app:" + apps::all()[e.app].id;
    return e.path.empty() ? e.name : e.path;
}

} // namespace filesapp
