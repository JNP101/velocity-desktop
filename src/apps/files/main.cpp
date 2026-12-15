// velocity-files: Files, the file manager, as its own process/window.
//   velocity-files [PATH | downloads | trash | applications]
// Opens files in their default apps (and Open With), launches applications, keeps up with the folder
// on disk (GFileMonitor), and does what a file manager does to files: new folder, rename in place, duplicate,
// copy / cut / paste (between Files windows), Move to Trash, Put Back, Empty Trash, Get Info, and drag and
// drop (Wayland's text/uri-list): items out to other Files windows and apps, and files dropped onto a
// folder, a sidebar place, the Trash or the window's own folder. Copies and moves show their progress (Pause,
// Stop) and ask about names already taken; Undo / Redo take back what was done to files (undo.h), and the
// windows open when Files quits come back next time (state.h).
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

namespace {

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
std::vector<Place> places(bool all = false) {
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
        Place pl{d.name.empty() ? trf("%1 Volume", humanBytes(d.size)) : d.name, "", d.removable ? "externaldrive" : "internaldrive", 116,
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
std::vector<FileEntry> computerItems() {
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
bool notMounted(const FileEntry& e) { return e.path.rfind("drive:", 0) == 0; }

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
Chooser gChooser;
volatile sig_atomic_t gTerm = 0;   // SIGTERM: quit (tick() sees it)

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
    ActQuestion = 120,   // + a server's question's choice
    ActFilter = 150,     // + index into the panel's filters
    ActOpenWith = 200,   // + index into openers_
};

// a path given relative to the folder Files was started in, as a whole path ("./a/../b/" -> "/home/me/b");
// places ("computer:") and whole paths are left as they are
static std::string absolutePath(const std::string& p) {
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
static bool hiddenName(const FileEntry& e) { return !e.name.empty() && e.name[0] == '.' && e.app < 0; }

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
        if (hit == "sidebar" || hit.rfind("side:", 0) == 0 || hit.rfind("eject:", 0) == 0) {   // the places, when they overflow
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
    void alert(const std::string& title, const std::string& msg, std::vector<std::pair<std::string, int>> buttons = {{N_("OK"), 0}});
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
    struct CItem { std::string label; int act = 0; bool disabled = false, sep = false, header = false, checked = false; int option = 0;
                   std::string sym; int app = -1; };
    struct { bool open = false; float x = 0, y = 0; std::vector<CItem> items; } menu_;
    // check: a checkbox over the buttons ("Apply to All"), "" for none
    struct { bool open = false; std::string title, msg; std::vector<std::pair<std::string, int>> buttons; std::string check; } alert_;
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

// What tells entries apart (rows' animation keys, the selection kept over a reload): the path; an app's
// desktop id (two apps may share a name: GNOME's Calculator and ours); else the name
static std::string entryKey(const FileEntry& e) {
    if (e.app >= 0 && e.app < (int)apps::all().size()) return "app:" + apps::all()[e.app].id;
    return e.path.empty() ? e.name : e.path;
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
                                            [](char x, char y) { return tolower((unsigned char)x) < tolower((unsigned char)y); });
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
        return root == "/" ? p != "/" : p.size() > root.size() && p.compare(0, root.size(), root) == 0 && p[root.size()] == '/';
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
            if (pat == "*" || g_pattern_match_simple(lower(pat).c_str(), lower(e.name).c_str())) return true;
        } else {
            if (pat.size() > 2 && pat.compare(pat.size() - 2, 2, "/*") == 0) {
                if (e.type.rfind(pat.substr(0, pat.size() - 1), 0) == 0) return true;
            } else if (g_content_type_is_a(e.type.c_str(), pat.c_str()) || g_content_type_is_mime_type(e.type.c_str(), pat.c_str())) {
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
            Color c = primary && en ? (hot ? Color::rgb(30, 120, 255) : kAccent) : fg(!en ? 0.06f : hot ? 0.2f : 0.13f);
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
        if (i < (int)entries_.size() && entries_[i].app < 0 && !entries_[i].path.empty()) paths.push_back(entries_[i].path);
    if (paths.empty()) return;
    std::sort(paths.begin(), paths.end());
    if (inUse(paths)) return;
    startArchive(files::compress(paths, files::parentOf(paths[0])));
}

void Files::shareNearby() {
    if (isVirtual() || isTrash()) return;
    std::vector<std::string> paths;
    for (int i : sel_)
        if (i < (int)entries_.size() && entries_[i].app < 0 && !entries_[i].path.empty()) paths.push_back(entries_[i].path);
    if (paths.empty()) return;
    withToken([paths](std::string token) { launch("nearby", paths, token); });
}

void Files::expandSelection() {
    std::vector<std::string> archives;
    for (int i : sel_)
        if (i < (int)entries_.size() && files::isArchive(entries_[i].name) && !entries_[i].dir) archives.push_back(entries_[i].path);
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
        alert(t->kind == "expand" ? tr("The archive couldn't be expanded.") : t->kind == "compress" ? tr("The items couldn't be compressed.")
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
            msg = t->move ? tr("Do you want to replace it with the one you're moving?") : tr("Do you want to replace it with the one you're copying?");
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
                          : t->kind == "compress" ? (t->count == 1 && !cur.empty() ? trf("Compressing “%1”", cur) : trf("Compressing %1 items", t->count))
                          : t->count == 1 && !cur.empty()
                                ? (t->move ? trf("Moving “%1” to “%2”", cur, where) : trf("Copying “%1” to “%2”", cur, where))
                                : (t->move ? trf("Moving %1 items to “%2”", t->count, where) : trf("Copying %1 items to “%2”", t->count, where));
        long long done = t->bytes, total = t->total;
        float frac = total > 0 ? (float)std::min(1.0, (double)done / total) : t->count ? (float)t->finished / t->count : 0;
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
            else if (total > 0 && done > 0 && active > 1.5) detail += " — " + timeLeft((total - done) / (done / active));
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
        alert(trf("“%1” is in the Trash.", e.name), tr("To use this item, first drag it out of the Trash (or use Put Back)."));
        return;
    }
    if (e.program) {
        // a program: run in a Terminal window; one without its execute
        // permission (not chmod +x) is left alone
        if (e.exec) runProgram(e.path);
        return;
    }
    std::string path = e.path;
    if (files::isArchive(e.name) && files::archivesAvailable() && !isVirtual()) {   // an archive: expanded next to itself
        if (inUse({path})) return;
        startArchive(files::expand(path, files::parentOf(path)));
        return;
    }
    bool picture = e.type.rfind("image/", 0) == 0 && e.type != "image/svg+xml";
    bool deb = e.type == "application/vnd.debian.binary-package" || e.type == "application/x-deb";
    withToken([this, path, picture, deb](std::string token) {
        // pictures open in Preview (Open With still offers the others), .deb packages in Package Installer
        if (picture && haveSphereApp("preview") && launch("preview", {path}, token)) return;
        if (deb && haveSphereApp("packages") && launch("packages", {path}, token)) return;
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
            for (auto it = fs::directory_iterator(e->path, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) n++;
            lines.push_back(trf("Contains: %1", trn("%1 item", "%1 items", (long long)n)));
        } else {
            lines.push_back(trf("Size: %1", humanBytes(e->size) + " (" + trn("%1 byte", "%1 bytes", (long long)e->size) + ")"));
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
    msg += "\n" + tr("Nothing was changed. Close it in the program that is using it (or quit the program), then try again.");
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
            if (!openers_.empty()) {
                it.push_back({tr("Open With"), 0, false, false, true});
                const auto& all = apps::all();
                for (size_t k = 0; k < openers_.size(); k++) {
                    it.push_back({openers_[k].isDefault ? trf("%1 (default)", openers_[k].name) : openers_[k].name, ActOpenWith + (int)k});
                    for (size_t a = 0; a < all.size(); a++)   // its icon
                        if (all[a].id == openers_[k].id) it.back().app = (int)a;
                    if (it.back().app < 0) sym("app");
                }
            }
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
        if (e.app < 0 && !isNet() && !isComputer()) it.push_back({tr("Delete Immediately…"), ActDeleteNow, false, false, false, false,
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
            it.push_back({n == 1 ? trf("Copy “%1” as Pathname", shortName) : tr("Copy as Pathname"), ActCopyPath, false, false, false, false,
                          MenuEntry::OptAlternate});
            sym("link");
            it.push_back({n == 1 ? trf("Cut “%1”", shortName) : trf("Cut %1 Items", n), ActCut});
            sym("scissors");
        }
    } else {
        sel_.clear();
        if (!notFolder() && !isTrash()) it.push_back({tr("New Folder"), ActNewFolder}), sym("folder.badge.plus");
        if (isTrash()) it.push_back({tr("Empty Trash"), ActEmptyTrash, entries_.empty()}), sym("trash");
        if (!notFolder() && !isNet() && !isTrash()) it.push_back({tr("Open in Terminal"), ActTerminalHere}), sym("terminal");
        sep();
        it.push_back({tr("Get Info"), ActInfo});
        sym("info.circle");
        sep();
        it.push_back({canPaste ? pasteLabel : tr("Paste"), ActPaste, !canPaste});
        sym("doc.on.clipboard");
        it.push_back({clip.size() == 1 ? tr("Move Item Here") : tr("Move Items Here"), ActMoveHere, !canPaste, false, false, false,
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
    bool canUndo = !gChooser.on && files::undo::peek(false, undoStep), canRedo = !gChooser.on && files::undo::peek(true, redoStep);
    std::string pasteLabel = !canPaste ? tr("Paste") : clip.size() == 1 ? tr("Paste Item") : trf("Paste %1 Items", clip.size());
    return {
        {tr("File"), {item(tr("New Window"), "⌘N", ActNewWindow), item(tr("New Folder"), "⇧⌘N", ActNewFolder, !canFile),
                  item(tr("Open"), "⌘O", ActOpen, n == 0), item(tr("New Terminal at Folder"), "", ActTerminalHere, notFolder()), sep,
                  item(tr("Get Info"), "⌘I", ActInfo), item(tr("Quick Look"), "Space", ActQuickLook, n == 0),
                  item(tr("Rename"), "↩", ActRename, n != 1 || !canFile),
                  item(tr("Duplicate"), "⌘D", ActDuplicate, n == 0 || !canFile),
                  item(tr("Make Alias"), "⌘L", ActMakeAlias, n == 0 || !canFile || isVirtual()),
                  item(n > 1 ? trf("Compress %1 Items", n) : tr("Compress"), "", ActCompress, n == 0 || !canFile || isVirtual()),
                  item(tr("Share Nearby…"), "", ActShareNearby, n == 0 || isVirtual() || isTrash()),
                  item(tr("Show Original"), "⌘R", ActShowOriginal, n != 1 || !entries_[*sel_.begin()].link), sep,
                  isTrash() ? item(tr("Put Back"), "", ActPutBack, n == 0) : item(tr("Move to Trash"), "⌘⌫", ActTrash, n == 0 || !canFile),
                  optionItem(item(tr("Delete Immediately…"), "⌥⌘⌫", ActDeleteNow, n == 0 || isVirtual())),
                  item(tr("Empty Trash…"), "⇧⌘⌫", ActEmptyTrash, files::trashCount() == 0), sep,
                  item(tr("Close Window"), "⌘W", ActClose)}},
        {tr("Edit"), {item(canUndo ? files::undo::label(undoStep, false) : tr("Undo"), "⌘Z", ActUndo, !canUndo),
                  item(canRedo ? files::undo::label(redoStep, true) : tr("Redo"), "⇧⌘Z", ActRedo, !canRedo), sep,
                  item(tr("Cut"), "⌘X", ActCut, n == 0 || !canFile), item(tr("Copy"), "⌘C", ActCopy, n == 0 || notFolder()),
                  optionItem(item(n == 1 ? trf("Copy “%1” as Pathname", ts().ellipsize(Regular, 13, entries_[*sel_.begin()].name, 200))
                                         : tr("Copy as Pathname"), "⌥⌘C", ActCopyPath, isVirtual())),
                  item(pasteLabel, "⌘V", ActPaste, !canPaste),
                  optionItem(item(clip.size() == 1 ? tr("Move Item Here") : tr("Move Items Here"), "⌥⌘V", ActMoveHere, !canPaste)),
                  item(tr("Select All"), "⌘A", ActSelectAll), item(tr("Invert Selection"), "⇧⌘I", ActInvertSelection, entries_.empty()),
                  sep, item(tr("Find"), "⌘F", ActFind)}},
        {trc("menu", "View"), {item(tr("as Icons"), "⌘1", ActIcons, false, view_ == ViewIcons), item(tr("as List"), "⌘2", ActList, false, view_ == ViewList),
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
                item(tr("Home"), "⇧⌘H", ActHome), optionItem(item(tr("Library"), "⇧⌘L", ActLibrary), MenuEntry::OptOnly),
                item(tr("Pictures"), "", ActPictures), item(tr("Trash"), "", ActGoTrash), sep,
                item(tr("This Computer"), "⇧⌘C", ActComputer), item(tr("Network"), "⇧⌘K", ActNetwork), item(tr("Connect to Server…"), "⌘K", ActConnect)}},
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
        std::string what = deleting_.size() == 1 ? trf("Are you sure you want to delete “%1”?", files::baseName(deleting_[0]))
                                                 : trf("Are you sure you want to delete these %1 items?", deleting_.size());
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
            bool inTrash = trash == "Trash" || trash.rfind(".Trash", 0) == 0 || fp.parent_path().parent_path().parent_path().filename() == ".Trash";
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
    auto isLetter = [&](char c) { uint32_t k = e.latin ? e.latin : e.keysym; return k == (uint32_t)c || k == (uint32_t)(c - 32); };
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
        case XKB_KEY_BackSpace: case XKB_KEY_Delete: action(e.alt ? ActDeleteNow : e.shift ? ActEmptyTrash : ActTrash); return true;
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
    case XKB_KEY_KP_Delete:   // Delete: to the Trash; Shift+Delete (and Delete in the Trash): gone for good, after asking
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
            menu_.items.push_back({gChooser.filters[k].name, ActFilter + (int)k, false, false, false, (int)k == gChooser.filter});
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
    auto dragged = [&](const std::string& p) { return std::find(dragging_.begin(), dragging_.end(), p) != dragging_.end(); };
    if (h.rfind("side:", 0) == 0) {
        auto pl = places();
        int i = std::stoi(h.substr(5));
        if (i < 0 || i >= (int)pl.size() || pl[i].header || pl[i].path.empty() || pl[i].path == kAppsPlace || pl[i].path == kNetPlace || pl[i].path == kComputerPlace ||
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
        std::all_of(dragging_.begin(), dragging_.end(), [&](const std::string& p) { return files::parentOf(p) == t.dest; }))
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
        a.preferred = o.fromUs && !dragging_.empty() && !sameDisk(dragging_[0], t.dest) ? platform::DndCopy : platform::DndMove;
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

// ======================================================================= drawing

void Files::build(ui::Node& root, bool focused) {
    auto& L = layout();
    auto& R = r();
    const float toolbarH = 52, kSideFull = 214;
    // the sidebar slides out to the left when hidden; the files take its place
    const float sideW = std::round(kSideFull * sideTw_.value());
    if (sideTw_.running()) animate();
    const Rect W = window();
    root.row().onPaint([&R](const Rect& f) { R.rect(f, kWinR, kContent); });
    // drag strip across the whole top edge (below the buttons)
    root.add(L.box().absolute(0, 0).size(W.w, toolbarH).hit("title"));

    // ---- sidebar: floating panel inset from the window edge
    ui::Node& sideOuter = L.box().w(kSideFull).shrink(0).margin(YGEdgeLeft, sideW - kSideFull).pad(kSideInset);
    if (sideW < 1) sideOuter.fade(0);
    // shrinks to the window (the places scroll inside it), never past its bottom edge
    ui::Node& sidePanel = L.box().column().grow().shrink(1).padEdge(YGEdgeTop, toolbarH - kSideInset);
    bool see = seeThrough();
    sidePanel.onPaint([&R, focused, see](const Rect& f) { sidebarPanel(R, f, focused, see); });
    // the places scroll when they don't fit (many drives), under the window's buttons
    ui::Node& sideView = L.box().column().grow().shrink(1).clip().hit("sidebar");
    auto pl = places();
    sideScroll_ = std::min(sideScroll_, sideMax_);
    ui::Node& side = L.box().column().shift(0, -std::round(sideScroll_)).padEdge(YGEdgeBottom, 8);
    side.key("sidebar", 0);   // places that come (a disk, a share) fade in, the rest make room
    side.padEdge(YGEdgeLeft, 6).padEdge(YGEdgeRight, 6);
    for (size_t i = 0; i < pl.size(); i++) {
        const Place& p = pl[i];
        if (p.header) {
            ui::Node& hd = L.box().h(19).padEdge(YGEdgeLeft, 8).justify(YGJustifyCenter).margin(YGEdgeTop, i ? 13 : 2);
            hd.key("h:" + p.label());
            hd.add(L.label(p.label(), Semibold, 11, fg(0.38f)));
            side.add(hd);
            continue;
        }
        std::string hid = "side:" + std::to_string(i);
        bool sel = p.path == cwd_, hot = hover() == hid, target = dropSide_ == (int)i;
        ui::Node& row = L.box().row().h(28).pad(6, 0).gap(8).align(YGAlignCenter).hit(hid);
        row.key("p:" + p.path + "|" + p.drive + "|" + p.label());
        row.onPaint([&R, sel, hot, target](const Rect& f) {
            Rect r = f.inset(0, 1);
            if (target) R.rectBorder(r, 9, Color{kAccent.r, kAccent.g, kAccent.b, 0.2f}, 2.f, kAccent);
            else if (sel) R.rect(r, 9, fg(0.09f));
            else if (hot) R.rect(r, 9, kHover);
        });
        ui::Node& ic = L.box().size(18, 18);
        int icon = p.icon;
        std::string sym = p.sym;
        bool unmounted = !p.drive.empty(), busy = unmounted && drives::mounting(p.drive);
        ic.onPaint([this, icon, sym](const Rect& f) { symbol(f.inset(1.5f, 2), sym, accentInk(), icon); });
        if (unmounted) ic.fade(0.45f);   // not mounted: click to mount
        row.add(ic);
        row.add(L.label(ts().ellipsize(Regular, 13, p.label(), sideW - 2 * kSideInset - 12 - 12 - 18 - 8 - (p.eject ? 22 : 0)),
                        Regular, 13, sel ? accentInk() : unmounted ? fg(0.45f) : kInk).shrink(1).grow());
        if (busy) {   // mounting
            ui::Node& sp = L.box().size(14, 14).margin(YGEdgeRight, 4);
            sp.onPaint([this](const Rect& f) { spinner(f, fg(0.55f)); });
            row.add(sp);
        }
        if (p.eject) {   // disconnect a share, eject a disk
            std::string eid = "eject:" + std::to_string(i);
            bool ehot = hover() == eid;
            ui::Node& ej = L.box().size(20, 20).center().hit(eid);
            ej.onPaint([this, &R, ehot](const Rect& f) {
                if (ehot) R.rect(f, 10, fg(0.10f));
                symbol(f.inset(5, 5.5f), "eject.fill", fg(ehot ? 0.75f : 0.45f), 0);
            });
            row.add(ej);
        }
        side.add(row);
    }
    sideView.add(side);
    sideView.onPaintAfter([this, &side](const Rect& f) {   // how far the places scroll, as laid out
        sideMax_ = std::max(0.f, side.frame.h - f.h);
        if (sideScroll_ > sideMax_) {
            sideScroll_ = sideMax_;
            redraw();
        }
    });
    sidePanel.add(sideView);
    sideOuter.add(sidePanel);
    root.add(sideOuter);

    // ---- content pane: the files fill it to the top and scroll under a
    // floating glass toolbar; the bars under the toolbar
    // (Save As, Trash, list columns) float with it
    ui::Node& content = L.box().column().grow().shrink(1);
    const float headH = 28;
    bool saveBar = gChooser.on && gChooser.save;
    bool scopeBar = deepSearch();
    topPad_ = toolbarH + (saveBar ? 44 : 0) + (isTrash() ? 34 : 0) + (scopeBar ? 34 : 0) + (view_ == ViewList ? headH : 0);
    ui::Node& stack = L.box().grow().shrink(1);
    ui::Node& overlay = L.box().absolute(0, 0).wPct(100).h(topPad_).column();
    // the fade runs a little past the toolbar (over the margin above the first row)
    const float fadeTail = 8;
    {
        float band = topPad_;
        bool bars = band > toolbarH;
        bool roundLeft = sideW < kSideInset;   // no sidebar: the window's top-left corner is the band's too
        overlay.onPaint([&R, bars, fadeTail, roundLeft](const Rect& f) {
            // content under the toolbar fades into the window; under the bars
            // it stays faint so their labels read
            scrollEdge(R, {f.x, f.y, f.w, f.h + (bars ? 0 : fadeTail)}, kContent, bars ? 0.9f : 0, roundLeft);
            if (bars) R.rect({f.x + 8, f.bottom() - 1, f.w - 16, 1}, 0, kLine);
            R.captureBackdrop();   // the capsules refract the files under them
        });
    }
    std::string title = placeName(cwd_);
    // (clear of the lights and the sidebar button while the sidebar is away)
    ui::Node& tb = L.box().row().h(toolbarH).padEdge(YGEdgeLeft, std::max(6.f, 84 + 44 + 10 - sideW)).padEdge(YGEdgeRight, 12)
                       .gap(10).align(YGAlignCenter).hit("title");
    struct Btn { std::string part; int glyph; std::string sym; };
    auto capsuleOf = [&](std::vector<Btn> btns, std::vector<bool> enabled, int on = -1) {
        ui::Node& c = L.box().row().h(36).pad(3, 0).align(YGAlignCenter);
        c.onPaint([&R](const Rect& f) { capsule(R, f); });
        for (size_t i = 0; i < btns.size(); i++) {
            std::string hid = btns[i].part;
            int glyph = btns[i].glyph;
            std::string sym = btns[i].sym;
            bool en = enabled[i], sel = (int)i == on;
            bool hot = hover() == hid && en;
            ui::Node& b = L.box().size(38, 30).center().hit(en ? hid : "");
            b.onPaint([this, &R, glyph, sym, en, hot, sel](const Rect& f) {
                if (sel) R.rect(f, 15, fg(0.16f));
                else if (hot) R.rect(f, 15, fg(0.09f));
                symbol(f.inset(11, 8), sym, fg(en ? 0.92f : 0.30f), glyph);
            });
            c.add(b);
        }
        tb.add(c);
    };
    bool canFile = !isVirtual() && !isTrash();
    capsuleOf({{"back", 107, "chevron.left"}, {"fwd", 108, "chevron.right"}}, {!back_.empty(), !fwd_.empty()});
    tb.add(L.label(title, kTitleFont, 15, kInk).shrink(1).margin(YGEdgeLeft, 2));
    tb.add(L.spacer());
    capsuleOf({{"viewicons", 109, "square.grid.2x2"}, {"viewlist", 110, "list.bullet"}, {"viewcolumns", -1, "rectangle.split.3x1"},
               {"viewgallery", -1, "rectangle.grid.1x2.gallery"}},
              {true, true, true, true}, view_);
    capsuleOf({{"newfolder", 105, "folder.badge.plus"}, {"trashsel", 127, "trash"}, {"more", 129, "ellipsis.circle"}},
              {canFile, canFile && !sel_.empty(), true});
    if (searching_ || !query_.text.empty()) {
        // the search field: filters this folder as you type
        ui::Node& sf = L.box().row().size(200, 36).pad(10, 0).gap(6).align(YGAlignCenter).hit("search");
        bool active = searching_;
        sf.onPaint([this, &R, active](const Rect& f) {
            capsule(R, f);
            if (active) R.rectBorder(f.inset(-1.5f), 19.5f, Color::black(0), 2.f, Color{kAccent.r, kAccent.g, kAccent.b, 0.7f});
            symbol({f.x + 10, f.cy() - 6.5f, 13, 13}, "magnifyingglass", fg(0.6f), 103);
        });
        sf.add(L.box().w(16));
        std::string shown = query_.text.empty() ? tr("Search") : query_.text;
        ui::Node& q = L.label(shown, Regular, 13, query_.text.empty() ? fg(0.35f) : kInk).grow().shrink(1);
        if (active)
            q.onPaintAfter([this, &R](const Rect& f) {
                float x0 = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.a()));
                float x1 = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.b()));
                if (x1 > x0) R.rect({x0, f.cy() - 8, x1 - x0, 16}, 2, Color{kAccent.r, kAccent.g, kAccent.b, 0.45f});
                float xc = f.x + ts().measure(Regular, 13, query_.text.substr(0, query_.caret));
                if (x1 <= x0 && std::fmod(now() - caretT0_, 1.f) < 0.55f) R.rect({xc, f.cy() - 8, 1.5f, 16}, 0, kInk);
            });
        sf.add(q);
        tb.add(sf);
    } else {
        bool hot = hover() == "search";
        ui::Node& search = L.box().size(36, 36).center().hit("search");
        search.onPaint([this, &R, hot](const Rect& f) {
            capsule(R, f, hot);
            symbol(f.inset(10.5f), "magnifyingglass", fg(0.92f), 103);
        });
        tb.add(search);
    }
    overlay.add(tb);
    if (saveBar) buildSaveBar(overlay);

    // ---- Trash: the Empty bar
    if (isTrash()) {
        ui::Node& bar = L.box().row().h(34).pad(14, 0).align(YGAlignCenter);
        bar.add(L.label(tr("Trash"), Semibold, 12.5f, kInk2).grow());
        bool any = !entries_.empty(), hot = hover() == "empty";
        ui::Node& b = L.box().row().h(26).pad(14, 0).center().hit(any ? "empty" : "");
        b.onPaint([&R, hot, any](const Rect& f) {
            if (any) glassControl(R, f, f.h / 2, hot);
            else R.rect(f, f.h / 2, fg(0.05f));
        });
        b.add(L.label(tr("Empty"), Medium, 12.5f, any ? kInk : fg(0.3f)));
        bar.add(b);
        overlay.add(bar);
    }

    // ---- searching: where (this folder and the ones in it, or all of Home), and how it goes
    if (scopeBar) {
        ui::Node& bar = L.box().row().h(34).pad(14, 0).gap(6).align(YGAlignCenter);
        bar.add(L.label(tr("Search:"), Semibold, 12.5f, kInk2).margin(YGEdgeRight, 4));
        bool atHome = cwd_ == sysinfo::homeDir();
        auto chip = [&](const std::string& label, const std::string& hid, bool on) {
            bool hot = hover() == hid;
            ui::Node& c = L.box().row().h(24).pad(11, 0).center().hit(hid);
            c.onPaint([&R, on, hot](const Rect& f) {
                if (on) R.rect(f, f.h / 2, fg(0.13f));
                else if (hot) R.rect(f, f.h / 2, fg(0.07f));
            });
            c.add(L.label(ts().ellipsize(on ? Semibold : Regular, 12.5f, label, 220), on ? Semibold : Regular, 12.5f, kInk));
            bar.add(c);
        };
        chip(trf("“%1”", placeName(cwd_)), "scope:here", searchScope_ == 0 || atHome);
        if (!atHome) chip(tr("Home"), "scope:home", searchScope_ == 1);
        bar.add(L.spacer());
        if (!search_.done) {
            ui::Node& sp = L.box().size(13, 13);
            sp.onPaint([this](const Rect& f) { spinner(f, fg(0.55f)); });
            bar.add(sp);
            bar.add(L.label(tr("Searching…"), Regular, 12, kInk2));
        } else if (search_.found.size() >= 2000) {
            bar.add(L.label(tr("Showing the first 2,000"), Regular, 12, kInk2));
        }
        overlay.add(bar);
    }

    // ---- file area (scrolls)
    ui::Node& area = L.box().absolute(0, 0).wPct(100).hPct(100).clip().hit("grid");
    ui::Node* inner;
    const float colDate = 170, colSize = 78, colKind = 130;
    auto nameField = [&](int i, float fontSize, float w, int align) -> ui::Node& {
        // the rename field, in place of the name
        ui::Node& box = L.box().w(w).h(fontSize + 8).hit("rename");
        box.onPaint([this, &R, fontSize, align](const Rect& f) {
            R.rect(f.inset(-2, 0), 4, kField);
            R.rectBorder(f.inset(-2, 0), 4, Color::black(0), 2.f, kAccent);
            float tw = ts().measure(Regular, fontSize, edit_.text);
            float x = align == 1 ? f.cx() - tw / 2 : f.x + 3;
            float x0 = x + ts().measure(Regular, fontSize, edit_.text.substr(0, edit_.a()));
            float x1 = x + ts().measure(Regular, fontSize, edit_.text.substr(0, edit_.b()));
            if (x1 > x0) R.rect({x0, f.y + 3, x1 - x0, f.h - 6}, 2, Color{kAccent.r, kAccent.g, kAccent.b, 0.55f});
            ts().drawIn(R, Regular, fontSize, {x, f.y, tw + 4, f.h}, edit_.text, kInk, 0);
            float xc = x + ts().measure(Regular, fontSize, edit_.text.substr(0, edit_.caret));
            if (std::fmod(now() - caretT0_, 1.f) < 0.55f) R.rect({xc, f.y + 3, 1.5f, f.h - 6}, 0, kInk);
        });
        (void)i;
        return box;
    };
    ui::Node* scrollee = nullptr;   // what scroll_ moves (its height against the area's)
    if (view_ == ViewIcons) {
        inner = &L.box().row().wrap().pad(14, 10).padEdge(YGEdgeTop, topPad_ + 10).gap(4, 6).align(YGAlignFlexStart).alignContent(YGAlignFlexStart);
        for (size_t i = 0; i < entries_.size(); i++) {
            const FileEntry fe = entries_[i];
            bool sel = sel_.count((int)i) > 0;
            ui::Node& cell = L.box().column().size(98, 100).align(YGAlignCenter).hit("item:" + std::to_string(i));
            cell.key(entryKey(fe));   // new files fade in; sorting and deleting glide
            ui::Node& ic = L.box().size(64, 64);
            bool target = dropItem_ == (int)i;
            bool trash = isTrash();
            bool hid = faded(fe);
            const float copying = copyProgress(fe.path);
            ic.onPaint([this, &R, sel, target, fe, trash, hid, copying](const Rect& f) {   // a copy: it may slide out after it went
                if (target) R.rectBorder(f.inset(-4), 10, Color{kAccent.r, kAccent.g, kAccent.b, 0.22f}, 2.f, kAccent);
                else if (sel) R.rect(f.inset(-3), 9, fg(0.12f));
                if (copying >= 0) {   // still arriving: faded, with a bar of how far it has got across its foot
                    float op = r().opacity();
                    r().setOpacity(op * 0.5f);
                    drawIcon(fe, f, true, false);
                    r().setOpacity(op);
                    Rect bar{f.x + 6, f.bottom() - 9, f.w - 12, 6};
                    R.shadow(bar.offset(0, 1), 3, 3, Color::black(0.25f));
                    R.rect(bar, 3, isDark() ? Color{0.22f, 0.22f, 0.24f, 1} : Color{0.86f, 0.86f, 0.88f, 1});
                    R.rect({bar.x, bar.y, std::max(bar.h, bar.w * copying), bar.h}, 3, kAccent);
                } else if (hid) {   // hidden (a dot file), or cut: faded
                    float op = r().opacity();
                    r().setOpacity(op * 0.45f);
                    drawIcon(fe, f, true, !trash);
                    r().setOpacity(op);
                } else {
                    drawIcon(fe, f, true, !trash);
                }
            });
            cell.add(ic);
            if ((int)i == renaming_) {
                cell.add(nameField((int)i, 12, 96, 1).margin(YGEdgeTop, 4));
            } else {
                std::string name = ts().ellipsize(Regular, 12, fe.name, 92);
                float tw = ts().measure(Regular, 12, name);
                ui::Node& lbl = L.label(name, Regular, 12, sel ? Color::white() : !enabled(fe) ? fg(0.3f) : hid || notMounted(fe) || copying >= 0 ? fg(0.42f) : kInk, 1)
                                    .w(tw + 10).h(18).margin(YGEdgeTop, 5);
                lbl.onPaint([&R, sel](const Rect& f) { if (sel) R.rect(f, 5, kAccent); });
                cell.add(lbl);
            }
            if (fe.avail >= 0 && fe.size > 0) {   // This Computer: how full the disk is
                float used = 1.f - (float)((double)fe.avail / (double)fe.size);
                ui::Node& bar = L.box().size(64, 4).margin(YGEdgeTop, 3);
                bar.onPaint([&R, used](const Rect& f) {
                    R.rect(f, 2, fg(0.12f));
                    Color c = used > 0.9f ? Color::rgb(255, 69, 58) : kAccent;
                    R.rect({f.x, f.y, std::max(f.h, f.w * std::clamp(used, 0.f, 1.f)), f.h}, 2, c);
                });
                cell.add(bar);
            }
            inner->add(cell);
        }
    } else if (view_ == ViewList) {
        inner = &L.box().column().pad(8, 0).padEdge(YGEdgeTop, topPad_ + 4).padEdge(YGEdgeBottom, 4);
        for (size_t i = 0; i < entries_.size(); i++) {
            const FileEntry fe = entries_[i];
            bool sel = sel_.count((int)i) > 0;
            ui::Node& row = L.box().row().h(24).pad(10, 0).gap(8).align(YGAlignCenter).hit("item:" + std::to_string(i));
            row.key(entryKey(fe));
            bool odd = i % 2;
            bool on = focused;
            bool target = dropItem_ == (int)i;
            row.onPaint([&R, sel, odd, on, target](const Rect& f) {
                if (sel) R.rect(f, 6, on ? kAccent : fg(0.16f));
                else if (odd) R.rect(f, 6, fg(0.035f));
                if (target) R.rectBorder(f, 6, Color{kAccent.r, kAccent.g, kAccent.b, sel ? 0.f : 0.18f}, 2.f, sel ? Color::white(0.9f) : kAccent);
            });
            ui::Node& ic = L.box().size(17, 17);
            bool trash = isTrash(), hid = faded(fe);
            ic.onPaint([this, fe, trash](const Rect& f) { drawIcon(fe, f, false, !trash); });
            const float copying = copyProgress(fe.path);
            if (hid || copying >= 0) ic.fade(0.45f);   // hidden, cut, or still arriving: faded
            row.add(ic);
            Color c2 = sel && on ? Color::white(0.85f) : kInk2;
            if ((int)i == renaming_) row.add(nameField((int)i, 13, 0, 0).grow().shrink(1));
            else row.add(L.label(fe.name, Regular, 13, sel && on ? Color::white() : !enabled(fe) ? fg(0.3f) : hid || notMounted(fe) || copying >= 0 ? fg(0.42f) : kInk).grow().shrink(1));
            if (copying >= 0) {   // still arriving: how far, as a ring after its name
                ui::Node& pr = L.box().size(14, 14);
                Color pc = sel && on ? Color::white() : kAccent;
                pc.a = 1;
                pr.onPaint([&R, copying, pc](const Rect& f) { progressRing(R, f, copying, pc, fg(0.16f), 2.5f); });
                row.add(pr);
            }
            std::string kind = kindOf(fe);
            std::string date = fe.app >= 0 ? "--" : dateOf(fe.mtime);
            std::string size = fe.size && fe.type.rfind("x-sphere/", 0) == 0 && fe.type != "x-sphere/share" ? humanBytes(fe.size)
                               : fe.dir || fe.broken || fe.app >= 0 || fe.type.rfind("x-sphere/", 0) == 0 ? "--" : humanBytes(fe.size);
            row.add(L.label(ts().ellipsize(Regular, 12, date, colDate), Regular, 12, c2).w(colDate));
            row.add(L.label(ts().ellipsize(Regular, 12, size, colSize), Regular, 12, c2, 2).w(colSize));
            row.add(L.label(ts().ellipsize(Regular, 12, kind, colKind), Regular, 12, c2).w(colKind).margin(YGEdgeLeft, 14));
            inner->add(row);
        }
    } else if (view_ == ViewColumns) {
        inner = &buildColumns(focused, nameField, scrollee);
    } else {
        inner = &buildGallery(focused, scrollee);
    }
    if (!scrollee) {
        scrollee = inner;
        inner->relative(0, -scroll_);
        // what is listed is known per folder, view and search: only files added or removed there slide
        inner->key((view_ == ViewIcons ? "icons:" : "list:") + cwd_ + "?" + query_.text, 0);
    }
    area.add(*inner);
    if (entries_.empty() && isNet() && query_.text.empty()) {
        // the Network: still looking, nothing found, or the server said no; Connect to Server either way
        ui::Node& empty = L.box().absolute(0, 0).wPct(100).hPct(100).padEdge(YGEdgeTop, topPad_).column().center().gap(6);
        bool server = cwd_ != kNetPlace;
        std::string msg = netLoading_ ? (server ? tr("Looking for shared folders…") : tr("Looking for computers…"))
                        : !netError_.empty() ? tr("Couldn't list what this server shares")
                        : server ? tr("No shared folders") : tr("No computers found");
        if (netLoading_) {   // a spinner while it looks
            ui::Node& sp = L.box().size(20, 20).margin(YGEdgeBottom, 6);
            sp.onPaint([this](const Rect& f) { spinner(f, fg(0.55f)); });
            empty.add(sp);
        }
        empty.add(L.label(msg, Medium, 13, fg(0.45f)));
        std::string sub = !netError_.empty() ? netError_
                        : server ? tr("Connect to a share by its address instead.")
                                 : tr("Computers and NAS that share files on this network show here (SMB, Bonjour, WS-Discovery).");
        if (!netLoading_)
            for (auto& l : wrapText(Regular, 12, sub, 360)) empty.add(L.label(l, Regular, 12, fg(0.35f), 1).h(16));
        if (!netLoading_) {
            bool hot = hover() == "connect";
            ui::Node& b = L.box().row().h(28).pad(16, 0).center().hit("connect").margin(YGEdgeTop, 8);
            b.onPaint([&R, hot](const Rect& f) { glassControl(R, f, f.h / 2, hot); });
            b.add(L.label(tr("Connect to Server…"), Medium, 13, kInk));
            empty.add(b);
        }
        area.add(empty);
    } else if (entries_.empty()) {
        ui::Node& empty = L.box().absolute(0, 0).wPct(100).hPct(100).padEdge(YGEdgeTop, topPad_).center();
        std::string msg = !query_.text.empty() ? tr("No Results") : isTrash() ? tr("The Trash is empty") : tr("This folder is empty");
        empty.add(L.label(msg, Medium, 13, fg(0.35f)));
        area.add(empty);
    }
    area.onPaintAfter([this, scrollee, &R](const Rect& f) {
        areaW_ = f.w;
        areaRect_ = f;
        if (view_ == ViewGallery) maxScroll_ = std::max(0.f, 28 + entries_.size() * 80.f - 8 - f.w);   // the strip, sideways
        else if (view_ == ViewColumns) maxScroll_ = std::max(0.f, scrollee->frame.h - (f.h - topPad_));
        else maxScroll_ = std::max(0.f, scrollee->frame.h - f.h);
        scroll_ = std::clamp(scroll_, 0.f, maxScroll_);
        areaH_ = f.h - topPad_;   // what is not under the toolbar
        cols_ = std::max(1, (int)((f.w - 28 + 4) / 102));
        if (revealPending_ && areaH_ > 0) {
            revealPending_ = false;
            if (lead_ >= 0) {
                ensureVisible(lead_);
                scroll_ = std::clamp(scroll_, 0.f, maxScroll_);
                redraw();
            }
        }
        if (dropHere_)   // a drag from elsewhere would land in this folder
            r().rectBorder({f.x + 4, f.y + topPad_ + 2, f.w - 8, f.h - topPad_ - 6}, 10, Color::black(0), 3.f,
                           Color{kAccent.r, kAccent.g, kAccent.b, 0.8f});
    });
    if (maxScroll_ > 0 && (view_ == ViewIcons || view_ == ViewList)) {   // the scroll bar, over the right edge (only when there is something to scroll)
        ui::Node& bar = L.box().floating().pin(YGEdgeRight, 0).pin(YGEdgeTop, topPad_ + 2).pin(YGEdgeBottom, 2).w(16).hit("vscroll");
        bar.onPaint([this, &R](const Rect& f) {
            barTrack_ = f.inset(0, 3);
            float total = areaH_ + maxScroll_;
            barKnobH_ = std::max(28.f, barTrack_.h * areaH_ / std::max(1.f, total));
            barKnobY_ = barTrack_.y + (barTrack_.h - barKnobH_) * (maxScroll_ > 0 ? scroll_ / maxScroll_ : 0);
            bool hot = hover() == "vscroll" || barDrag_;
            bool near = mouseX() >= f.x - 24 && mouseX() <= f.right() + 2 && mouseY() >= f.y && mouseY() <= f.bottom();
            float since = now() - barShownAt_;
            float a = hot || near ? 1.f : since < 0.9f ? 1.f : std::max(0.f, 1 - (since - 0.9f) / 0.3f);
            if (a > 0 && !hot && !near) animate();   // fading out
            if (a <= 0) return;
            float w = hot ? 9 : 6;
            if (hot) R.rect({f.x + 1, barTrack_.y, f.w - 2, barTrack_.h}, 7, fg(0.06f * a));   // the track
            R.rect({f.right() - w - 3.5f, barKnobY_, w, barKnobH_}, w / 2, fg((hot ? 0.48f : 0.36f) * a));
        });
        area.add(bar);
    }
    if (view_ == ViewList) {
        ui::Node& head = L.box().row().h(headH).padEdge(YGEdgeLeft, 18).padEdge(YGEdgeRight, 18).gap(8).align(YGAlignCenter);
        head.add(L.box().w(17));
        auto col = [&](const std::string& name, int k, float w, int align) {
            bool on = sortKey_ == k;
            ui::Node& c = L.box().row().h(28).align(YGAlignCenter).gap(4).hit("sort:" + std::to_string(k));
            if (w > 0) c.w(w);
            else c.grow().shrink(1);
            if (align == 2) c.justify(YGJustifyFlexEnd);
            c.add(L.label(w > 0 ? ts().ellipsize(on ? Semibold : Medium, 11.5f, name, w - (on ? 13 : 0)) : name,
                          on ? Semibold : Medium, 11.5f, on ? kInk : kInk2));
            if (on) {
                ui::Node& ch = L.box().size(9, 9);
                bool desc = sortDesc_;
                ch.onPaint([this, desc](const Rect& f) { symbol(f, desc ? "chevron.up" : "chevron.down", kInk2, desc ? 104 : 102); });
                c.add(ch);
            }
            return &c;
        };
        head.add(*col(tr("Name"), 0, 0, 0));
        head.add(*col(tr("Date Modified"), 1, colDate, 0));
        head.add(*col(tr("Size"), 2, colSize, 2));
        head.add(col(tr("Kind"), 3, colKind, 0)->margin(YGEdgeLeft, 14));
        overlay.add(head);
    }
    stack.add(area);
    stack.add(overlay);
    content.add(stack);

    ui::Node& status = L.box().row().h(26).center();
    status.onPaint([&R](const Rect& f) { R.rect({f.x, f.y, f.w, 1}, 0, kLine); });
    std::string st;
    bool rows = std::any_of(transfers_.begin(), transfers_.end(),
                            [&](const std::shared_ptr<files::Transfer>& t) { return now() - shownT_[t.get()].since > 0.4f; });
    if (!transfers_.empty() && !rows) {
        int n = 0;
        bool move = true;
        for (auto& t : transfers_) {
            n += t->count;
            move = move && t->move;
        }
        st = move ? trn("Moving %1 item…", "Moving %1 items…", n) : trn("Copying %1 item…", "Copying %1 items…", n);
        if (transfers_.size() == 1 && transfers_[0]->kind == "expand") st = tr("Expanding…");
        if (transfers_.size() == 1 && transfers_[0]->kind == "compress") st = tr("Compressing…");
    } else {
        long long n = (long long)entries_.size();
        std::string avail = humanBytes(freeBytes_);
        if (sel_.empty()) st = hasFree_ ? trnf(N_("%1 item, %2 available"), N_("%1 items, %2 available"), n, avail)
                                        : trn("%1 item", "%1 items", n);
        else st = hasFree_ ? trf("%1 of %2 selected, %3 available", sel_.size(), n, avail) : trf("%1 of %2 selected", sel_.size(), n);
        if (isComputer() && sel_.size() == 1 && entries_[*sel_.begin()].avail >= 0) {
            const FileEntry& e = entries_[*sel_.begin()];
            st = trf("“%1”: %2 available of %3", e.name, humanBytes(e.avail), humanBytes(e.size));
        }
    }
    if (deepSearch() && transfers_.empty() && sel_.size() == 1) {   // where the result is
        const FileEntry& e = entries_[*sel_.begin()];
        st = tilde(files::parentOf(e.path));
    }
    if (!connecting_.empty()) st = trf("Connecting to “%1”…", net::hostOf(connecting_));
    if (!connecting_.empty() || (!transfers_.empty() && !rows)) {   // busy: a small spinner before the words
        ui::Node& sp = L.box().size(12, 12).margin(YGEdgeRight, 6);
        sp.onPaint([this](const Rect& f) { spinner(f, fg(0.6f)); });
        status.row().align(YGAlignCenter).justify(YGJustifyCenter);
        status.add(sp);
    }
    status.add(L.label(st, Regular, 11.5f, kInk2));
    if (gChooser.on) buildPanelBar(content);
    else {
        buildTransfers(content);
        content.add(status);
    }
    root.add(content);

    if (band_.on) {   // the selection box, over the items (and clipped to where they are)
        ui::Node& box = L.box().absolute(0, 0).size(W.w, W.h);
        box.onPaint([this, &R](const Rect&) {
            const Rect& f = areaRect_;
            float top = f.y + topPad_;
            float y0 = std::max(std::min(band_.y0, band_.y1) - scroll_, top - 2), y1 = std::max(band_.y0, band_.y1) - scroll_;
            Rect b{std::min(band_.x0, band_.x1), y0, std::abs(band_.x1 - band_.x0), std::max(0.f, y1 - y0)};
            R.pushClip({f.x, top, f.w, f.bottom() - top});
            // grey, so it shows over selected (blue) items too
            R.rect(b, 3, fg(0.1f));
            R.rectBorder(b, 3, Color::black(0), 1.f, fg(0.38f));
            R.popClip();
        });
        root.add(box);
    }
    // the sidebar button, beside the window's lights (over the sidebar when it shows; on top of
    // the sidebar and the toolbar, under sheets and alerts)
    {
        bool hot = hover() == "sidebartoggle";
        ui::Node& b = L.box().absolute(84, (toolbarH - 36) / 2).size(44, 36).center().hit("sidebartoggle");
        b.onPaint([this, &R, hot](const Rect& f) {
            capsule(R, f, hot);
            symbol(f.inset(13, 10.5f), "sidebar.left", fg(0.92f), 0);
        });
        root.add(b);
    }

    if ((connectShown_ = presence("connect", connect_.open)).visible) buildConnect(root);
    if ((loginShown_ = presence("login", login_.open)).visible) buildLogin(root);
    if (menu_.open) buildMenu(root);   // menus: no animation
    if ((alertShown_ = presence("alert", alert_.open)).visible) buildAlert(root);
}

// ---- Columns: the folders on the way here side by side, this one, then what its selection holds
ui::Node& Files::buildColumns(bool focused, const NameField& nameField, ui::Node*& scrollee) {
    auto& L = layout();
    auto& R = r();
    const float colW = 230, rowH = 22;
    bool trash = isTrash();
    ui::Node& inner = L.box().absolute(0, 0).wPct(100).hPct(100).row().padEdge(YGEdgeTop, topPad_);
    std::vector<std::string> chain = columnChain();
    int one = sel_.size() == 1 ? *sel_.begin() : -1;
    const FileEntry* pick = one >= 0 && one < (int)entries_.size() ? &entries_[one] : nullptr;
    bool nextDir = pick && pick->dir && !pick->path.empty() && pick->path[0] == '/' && !isVirtual();
    bool nextFile = pick && !pick->dir;
    float viewH = std::max(100.f, areaH_ > 0 ? areaH_ : 400.f);
    int fit = std::max(1, (int)((areaW_ > 0 ? areaW_ : 900) / colW));
    int extra = nextDir || nextFile ? 1 : 0;
    int nAnc = std::min((int)chain.size(), std::max(0, fit - 1 - extra));   // the oldest go when they don't fit
    auto column = [&](float w) -> ui::Node& {
        ui::Node& c = L.box().column().w(w).hPct(100).shrink(0).clip();
        c.onPaint([&R](const Rect& f) { R.rect({f.right() - 1, f.y + 4, 1, f.h - 8}, 0, kLine); });
        return c;
    };
    // a row of a folder that is not this one (no selection of its own: the folder open to its right is grey)
    auto plainRow = [&](const FileEntry& fe, bool open, const std::string& hid) -> ui::Node& {
        ui::Node& row = L.box().row().h(rowH).pad(8, 0).gap(6).align(YGAlignCenter).hit(hid);
        row.onPaint([&R, open](const Rect& f) { if (open) R.rect(f, 6, fg(0.12f)); });
        bool hidden = faded(fe);
        ui::Node& ic = L.box().size(16, 16);
        ic.onPaint([this, fe, trash](const Rect& f) { drawIcon(fe, f, false, !trash); });
        if (hidden) ic.fade(0.45f);
        row.add(ic);
        row.add(L.label(fe.name, Regular, 13, hidden ? fg(0.42f) : kInk).grow().shrink(1));
        if (fe.dir) {
            ui::Node& ch = L.box().size(8, 10);
            ch.onPaint([this](const Rect& f) { symbol(f, "chevron.right", fg(0.4f), 108); });
            row.add(ch);
        }
        return row;
    };
    for (size_t k = chain.size() - nAnc; k < chain.size(); k++) {
        const auto& items = listing(chain[k]);
        std::string next = k + 1 < chain.size() ? chain[k + 1] : cwd_;
        ui::Node& col = column(colW);
        ui::Node& list = L.box().column().pad(6, 4);
        int hi = -1;
        for (size_t j = 0; j < items.size(); j++)
            if (items[j].path == next) hi = (int)j;
        list.relative(0, -std::max(0.f, (hi + 1) * rowH + 8 - viewH));   // the open folder stays in sight
        for (size_t j = 0; j < items.size(); j++)
            list.add(plainRow(items[j], (int)j == hi, "col:" + std::to_string(k) + ":" + std::to_string(j)));
        col.add(list);
        inner.add(col);
    }
    // this folder: selection, renaming, dragging as in the list
    ui::Node& cur = column(colW);
    ui::Node& list = L.box().column().pad(6, 4).padEdge(YGEdgeBottom, 8);
    list.relative(0, -scroll_);
    list.key("columns:" + cwd_ + "?" + query_.text, 0);
    for (size_t i = 0; i < entries_.size(); i++) {
        const FileEntry fe = entries_[i];
        bool sel = sel_.count((int)i) > 0, on = focused, target = dropItem_ == (int)i;
        ui::Node& row = L.box().row().h(rowH).pad(8, 0).gap(6).align(YGAlignCenter).hit("item:" + std::to_string(i));
        row.key(entryKey(fe));
        row.onPaint([&R, sel, on, target](const Rect& f) {
            if (sel) R.rect(f, 6, on ? kAccent : fg(0.16f));
            if (target) R.rectBorder(f, 6, Color{kAccent.r, kAccent.g, kAccent.b, sel ? 0.f : 0.18f}, 2.f, sel ? Color::white(0.9f) : kAccent);
        });
        bool hidden = faded(fe);
        ui::Node& ic = L.box().size(16, 16);
        ic.onPaint([this, fe, trash](const Rect& f) { drawIcon(fe, f, false, !trash); });
        if (hidden) ic.fade(0.45f);
        row.add(ic);
        if ((int)i == renaming_) row.add(nameField((int)i, 13, 0, 0).grow().shrink(1));
        else row.add(L.label(fe.name, Regular, 13, sel && on ? Color::white() : !enabled(fe) ? fg(0.3f) : hidden ? fg(0.42f) : kInk)
                         .grow().shrink(1));
        if (fe.dir) {
            ui::Node& ch = L.box().size(8, 10);
            bool white = sel && on;
            ch.onPaint([this, white](const Rect& f) { symbol(f, "chevron.right", white ? Color::white(0.9f) : fg(0.4f), 108); });
            row.add(ch);
        }
        list.add(row);
    }
    cur.add(list);
    inner.add(cur);
    scrollee = &list;
    // what the selection holds: a folder's files, or a file's preview
    if (nextDir) {
        const auto& items = listing(pick->path);
        ui::Node& col = column(colW);
        ui::Node& nl = L.box().column().pad(6, 4);
        for (size_t j = 0; j < items.size(); j++) nl.add(plainRow(items[j], false, "colnext:" + std::to_string(j)));
        if (items.empty()) nl.add(L.label(tr("Empty folder"), Regular, 12, fg(0.35f), 1).h(30));
        col.add(nl);
        inner.add(col);
    } else if (nextFile) {
        const FileEntry fe = *pick;
        ui::Node& col = L.box().column().grow().shrink(1).hPct(100).align(YGAlignCenter).pad(18, 18).gap(3);
        float side = std::clamp((areaW_ - (nAnc + 1) * colW) - 60, 96.f, 260.f);
        ui::Node& pic = L.box().size(side, side).margin(YGEdgeBottom, 10);
        pic.onPaint([this, fe, trash](const Rect& f) { drawIcon(fe, f, true, !trash); });
        col.add(pic);
        for (auto& l : wrapText(Semibold, 13, fe.name, std::max(120.f, side + 40)))
            col.add(L.label(l, Semibold, 13, kInk, 1).h(17));
        std::string kind = kindOf(fe);
        std::string size = fe.avail >= 0 ? " — " + trf("%1 available of %2", humanBytes(fe.avail), humanBytes(fe.size))
                           : fe.app >= 0 || fe.type.rfind("x-sphere/", 0) == 0 ? "" : " — " + humanBytes(fe.size);
        col.add(L.label(kind + size, Regular, 12, kInk2, 1).h(16).margin(YGEdgeTop, 2));
        if (fe.mtime) col.add(L.label(trf("Modified %1", dateOf(fe.mtime)), Regular, 12, kInk2, 1).h(16));
        inner.add(col);
    }
    return inner;
}

// ---- Gallery: the selected file big, the folder's files in a strip under it
ui::Node& Files::buildGallery(bool focused, ui::Node*& scrollee) {
    auto& L = layout();
    auto& R = r();
    bool trash = isTrash();
    ui::Node& inner = L.box().absolute(0, 0).wPct(100).hPct(100).column().padEdge(YGEdgeTop, topPad_);
    int cur = lead_ >= 0 && lead_ < (int)entries_.size() ? lead_ : !sel_.empty() ? *sel_.begin() : entries_.empty() ? -1 : 0;
    ui::Node& stage = L.box().column().grow().shrink(1).align(YGAlignCenter).pad(24, 14).gap(3);
    if (cur >= 0) {
        const FileEntry fe = entries_[cur];
        ui::Node& pic = L.box().grow().shrink(1).alignSelf(YGAlignStretch).margin(YGEdgeBottom, 8);
        bool hidden = faded(fe);
        pic.onPaint([this, fe, trash](const Rect& f) {
            float s = std::min({f.w, f.h, 520.f});
            drawIcon(fe, {std::round(f.cx() - s / 2), std::round(f.cy() - s / 2), s, s}, true, !trash);
        });
        if (hidden) pic.fade(0.45f);
        stage.add(pic);
        stage.add(L.label(fe.name, Semibold, 15, kInk, 1).h(20).alignSelf(YGAlignStretch));
        std::string kind = kindOf(fe);
        std::string size = fe.avail >= 0 ? " — " + trf("%1 available of %2", humanBytes(fe.avail), humanBytes(fe.size))
                           : fe.dir || fe.app >= 0 || fe.type.rfind("x-sphere/", 0) == 0 ? "" : " — " + humanBytes(fe.size);
        std::string date = fe.mtime ? " — " + dateOf(fe.mtime) : "";
        stage.add(L.label(kind + size + date, Regular, 12, kInk2, 1).h(16).alignSelf(YGAlignStretch));
    }
    inner.add(stage);
    ui::Node& band = L.box().h(96).clip().shrink(0);
    band.onPaint([&R](const Rect& f) { R.rect({f.x + 8, f.y, f.w - 16, 1}, 0, kLine); });
    ui::Node& strip = L.box().row().h(96).pad(14, 12).gap(8).align(YGAlignCenter);
    strip.relative(-scroll_, 0);
    strip.key("gallery:" + cwd_ + "?" + query_.text, 0);
    for (size_t i = 0; i < entries_.size(); i++) {
        const FileEntry fe = entries_[i];
        bool sel = sel_.count((int)i) > 0, on = focused, target = dropItem_ == (int)i;
        ui::Node& cell = L.box().size(72, 72).shrink(0).hit("item:" + std::to_string(i));
        cell.key(entryKey(fe));
        bool hidden = faded(fe);
        cell.onPaint([this, &R, fe, sel, on, target, trash, hidden](const Rect& f) {
            if (sel) R.rectBorder(f, 10, Color{kAccent.r, kAccent.g, kAccent.b, on ? 0.18f : 0.f}, 2.5f, on ? kAccent : fg(0.3f));
            else if (target) R.rectBorder(f, 10, Color{kAccent.r, kAccent.g, kAccent.b, 0.18f}, 2.f, kAccent);
            float op = R.opacity();
            if (hidden) R.setOpacity(op * 0.45f);
            drawIcon(fe, f.inset(7), true, !trash);
            if (hidden) R.setOpacity(op);
        });
        strip.add(cell);
    }
    band.add(strip);
    inner.add(band);
    scrollee = &strip;
    return inner;
}

void Files::buildMenu(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    root.add(L.box().absolute(0, 0).size(W.w, W.h).hit("dismiss"));
    const float itemH = 22, sepH = 11;
    // what shows: ⌥ held swaps in the Option items (OptAlternate) and adds the OptOnly ones
    bool alt = optionHeld();
    std::vector<size_t> shown;
    for (size_t i = 0; i < menu_.items.size(); i++) {
        int o = menu_.items[i].option;
        if (o == MenuEntry::OptOnly) {
            if (alt) shown.push_back(i);
        } else if (o == MenuEntry::OptAlternate) {
            if (alt && !shown.empty()) shown.back() = i;
        } else {
            shown.push_back(i);
        }
    }
    float w = 0, h = 12;
    for (auto& c : menu_.items)   // all of them: the menu keeps its width as ⌥ comes and goes
        if (!c.sep) w = std::max(w, ts().measure(c.header ? Semibold : Regular, c.header ? 11 : 13, c.label));
    for (size_t i : shown) h += menu_.items[i].sep ? sepH : itemH;
    bool icons = std::any_of(menu_.items.begin(), menu_.items.end(), [](const CItem& c) { return !c.sym.empty() || c.app >= 0; });
    w = std::max(w + 52 + (icons ? 24 : 0), 180.f);
    float x = std::clamp(menu_.x - W.x, 8.f, W.w - w - 8);
    float y = menu_.y - W.y;
    if (y + h > W.h - 8) y = std::max(8.f, y - h);   // opens upwards near the bottom
    ui::Node& menu = L.box().absolute(x, y).size(w, h).column().pad(6);
    menu.onPaint([&R](const Rect& f) {
        popoverGlass(R, f, kMenuR);
    });
    for (size_t i : shown) {
        const CItem& c = menu_.items[i];
        if (c.sep) {
            ui::Node& s = L.box().h(sepH);
            s.onPaint([&R](const Rect& f) { R.rect({f.x + 10, f.cy(), f.w - 20, 1}, 0, fg(0.12f)); });
            menu.add(s);
            continue;
        }
        std::string hid = c.header || c.disabled ? "" : "cm:" + std::to_string(i);
        bool hot = !hid.empty() && hover() == hid;
        bool checked = c.checked;
        ui::Node& it = L.box().row().h(itemH).align(YGAlignCenter).hit(hid.empty() ? "dismiss" : hid);
        it.onPaint([this, &R, hot, checked](const Rect& f) {
            if (hot) R.rect(f, kMenuHiR, kMenuAccent);
            if (checked) symbol({f.x + 7, f.cy() - 5.5f, 12, 11}, "checkmark", hot ? Color::white() : kInk, 0);
        });
        it.add(L.box().w(24));
        Color col = c.header ? fg(0.45f) : c.disabled ? fg(0.3f) : hot ? Color::white() : kInk;
        if (icons && !c.header) {   // the icon column (a header starts in it: what follows is under it)
            ui::Node& ic = L.box().size(16, 16).margin(YGEdgeRight, 8);
            if (c.app >= 0) {
                FileEntry fe;
                fe.app = c.app;
                ic.onPaint([this, fe, &R, dis = c.disabled](const Rect& f) {
                    float op = R.opacity();
                    if (dis) R.setOpacity(op * 0.4f);
                    drawIcon(fe, f.inset(-1), false);
                    R.setOpacity(op);
                });
            } else if (!c.sym.empty()) {
                std::string s = c.sym;
                Color ink = c.disabled ? fg(0.3f) : hot ? Color::white() : fg(0.7f);
                ic.onPaint([this, s, ink](const Rect& f) { symbol(f.inset(1), s, ink, 0); });
            }
            it.add(ic);
        }
        it.add(L.label(c.label, c.header ? Semibold : Regular, c.header ? 11 : 13, col));
        menu.add(it);
    }
    root.add(menu);
}

// ======================================================================= network
net::Handlers Files::netHandlers() {
    net::Handlers h;
    h.login = [this](const net::Login& l, std::function<void(const net::LoginAnswer&)> reply) {
        closeProgress();   // the server asks: the login card instead of "Connecting…" for now
        login_.open = true;
        login_.req = l;
        login_.reply = std::move(reply);
        std::string user = l.user.empty() ? g_get_user_name() : l.user;
        login_.user.set(user, 0, user.size());
        login_.pass.clear();
        login_.domain.set(l.domain, 0, l.domain.size());
        login_.field = l.askUser && l.user.empty() ? 0 : 1;
        login_.guest = false;
        login_.save = false;
        caretT0_ = now();
        redraw();
    };
    h.question = [this](const std::string& msg, const std::vector<std::string>& choices, std::function<void(int)> reply) {
        closeProgress();
        question_ = std::move(reply);
        std::vector<std::pair<std::string, int>> b;
        for (size_t i = 0; i < choices.size() && i < 20; i++) b.push_back({choices[i], ActQuestion + (int)i});
        size_t nl = msg.find('\n');
        alert(msg.substr(0, nl), nl == std::string::npos ? "" : msg.substr(nl + 1), b);
    };
    return h;
}

TextEdit* Files::loginField() {
    switch (login_.field) {
    case 0: return login_.req.askUser ? &login_.user : nullptr;
    case 1: return &login_.pass;
    default: return login_.req.askDomain ? &login_.domain : nullptr;
    }
}

void Files::answerLogin(bool ok) {
    net::LoginAnswer a;
    a.ok = ok;
    a.anonymous = login_.guest;
    a.save = login_.save;
    a.user = login_.user.text;
    a.password = login_.pass.text;
    a.domain = login_.domain.text;
    login_.open = false;
    login_.pass.clear();   // not kept in the window
    auto reply = std::move(login_.reply);
    login_.reply = nullptr;
    if (reply) reply(a);
    showConnecting();
    redraw();
}

// "Connecting to …" over the window while a server is being mounted (not while it asks something)
void Files::showConnecting() {
    if (connecting_.empty() || login_.open || question_ || progressShown()) return;
    showProgress(trf("Connecting to “%1”…", net::hostOf(connecting_)), connecting_);
}

void Files::connectTo(const std::string& uri) {
    if (net::isServerOnly(uri)) {   // smb://nas: what it shares
        net::rememberServer(uri);
        navigate(kNetPlace + uri + (uri.back() == '/' ? "" : "/"));
        return;
    }
    connecting_ = uri;
    showConnecting();
    net::mount(uri, netHandlers(), [this, uri](bool ok, const std::string& r) {
        connecting_.clear();
        closeProgress();
        login_.open = false;
        if (ok) {
            net::rememberServer(uri);
            navigate(r);
        } else if (!r.empty()) {   // "" = the login was cancelled
            alert(trf("There was a problem connecting to the server “%1”.", net::hostOf(uri)), r);
        }
        redraw();
    });
}

void Files::browseNet() {
    int gen = ++netGen_;
    std::string uri = cwd_ == kNetPlace ? "network:///" : cwd_.substr(kNetPlace.size());
    netLoading_ = netItems_.empty();   // a refresh of what is shown: quietly
    netError_.clear();
    netBrowsedAt_ = now();
    net::browse(uri, netHandlers(), [this, gen](bool ok, const std::string& err, std::vector<net::Item> items) {
        if (gen != netGen_) return;   // the window went somewhere else
        netLoading_ = false;
        netBrowsedAt_ = now();
        netItems_ = ok ? std::move(items) : std::vector<net::Item>{};
        netError_ = ok ? "" : err.empty() ? tr("The login was cancelled.") : err;
        login_.open = false;
        reload();
        redraw();
    });
}

void Files::openConnect() {
    connect_.open = true;
    connect_.recent = net::recentServers();
    std::string first = connect_.recent.empty() ? "smb://" : connect_.recent.front();
    connect_.addr.set(first, connect_.recent.empty() ? first.size() : 0, first.size());
    connect_.hot = -1;
    caretT0_ = now();
    redraw();
}

void Files::submitConnect() {
    std::string err;
    std::string uri = net::toUri(connect_.addr.text, &err);
    if (uri.empty()) {
        alert(tr("Can't connect to that address"), err);
        return;
    }
    connect_.open = false;
    connectTo(uri);
}

void Files::mountDrive(const std::string& id) {
    const drives::Drive* d = nullptr;
    for (auto& x : drives::unmounted())
        if (x.id == id) d = &x;
    if (!d) return;
    std::string name = d->name.empty() ? trf("%1 Volume", humanBytes(d->size)) : d->name;
    drives::mount(*d, [this, name](bool ok, const std::string& path, bool readOnly, const std::string& err) {
        if (!ok) {
            alert(trf("“%1” couldn't be opened.", name), err);
            return;
        }
        navigate(path);
        if (readOnly)
            alert(trf("“%1” is read-only", name),
                  tr("Windows didn't shut down fully (it was hibernated, or Fast Startup is on), so this drive was opened "
                     "read-only. Shut Windows down fully to change files on it."));
        redraw();
    });
    redraw();
}

void Files::eject(const std::string& path) {
    if (drives::fakeUnmount(path)) {   // VELOCITY_FAKE_DRIVES
        if (cwd_ == path || cwd_.rfind(path + "/", 0) == 0) navigate(sysinfo::homeDir());
        redraw();
        return;
    }
    bool share = net::isNetworkPath(path);
    if (cwd_ == path || cwd_.rfind(path + "/", 0) == 0) navigate(share ? kNetPlace : sysinfo::homeDir());
    std::string name = placeName(path);
    net::unmount(path, [this, share, name](bool ok, const std::string& err) {
        if (!ok) alert(share ? trf("“%1” couldn't be disconnected.", name) : trf("“%1” couldn't be ejected.", name), err);
        redraw();
    });
}

void Files::buildConnect(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("cs:dim").fade(connectShown_.alpha).inert(!connectShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    ui::Node& card = L.box().column().w(440).pad(20, 18).gap(8);
    card.zoom(connectShown_.zoom);
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    card.add(L.label(tr("Connect to Server"), Bold, 13.5f, kInk).h(18));
    ui::Node& field = L.box().h(28).hit("cs:addr");
    field.onPaint([this](const Rect& f) { drawTextField(connect_.addr, f, 13, 0, caretT0_, true); });
    card.add(field);
    for (auto& l : wrapText(Regular, 11.5f, tr("SMB, NFS, AFP, SFTP, FTP or WebDAV, such as smb://nas.local/share, "
                                                 "nfs://server/export or sftp://user@host"), 400))
        card.add(L.label(l, Regular, 11.5f, fg(0.5f)).h(15));
    if (!connect_.recent.empty()) {
        card.add(L.label(tr("Recent Servers"), Semibold, 11.5f, fg(0.5f)).h(16).margin(YGEdgeTop, 6));
        ui::Node& list = L.box().column();
        list.onPaint([&R](const Rect& f) { R.rect(f, 8, fg(0.05f)); });
        for (size_t i = 0; i < connect_.recent.size() && i < 6; i++) {
            std::string id = "cs:recent:" + std::to_string(i), fid = "cs:forget:" + std::to_string(i);
            const std::string& u = connect_.recent[i];
            bool sel = connect_.addr.text == u, hot = hover() == id || hover() == fid;
            ui::Node& row = L.box().row().h(26).pad(10, 0).gap(8).align(YGAlignCenter).hit(id);
            row.onPaint([&R, sel, hot](const Rect& f) {
                if (sel) R.rect(f.inset(2, 1), 6, Color{kAccent.r, kAccent.g, kAccent.b, 0.22f});
                else if (hot) R.rect(f.inset(2, 1), 6, kHover);
            });
            ui::Node& ic = L.box().size(14, 14);
            ic.onPaint([this](const Rect& f) { symbol(f, "server.rack", fg(0.55f), 0); });
            row.add(ic);
            row.add(L.label(ts().ellipsize(Regular, 12.5f, u, 300), Regular, 12.5f, kInk).grow().shrink(1));
            row.add(L.label(net::kindOf(u), Regular, 11, fg(0.45f)));
            bool fhot = hover() == fid;
            ui::Node& x = L.box().size(16, 16).center().hit(fid);
            x.onPaint([this, &R, fhot, hot](const Rect& f) {
                if (fhot) R.rect(f, 8, fg(0.12f));
                if (hot) symbol(f.inset(4.5f), "xmark", fg(0.55f), 0);
            });
            row.add(x);
            list.add(row);
        }
        card.add(list);
    }
    ui::Node& btns = L.box().row().gap(8).justify(YGJustifyFlexEnd).margin(YGEdgeTop, 10);
    auto button = [&](const std::string& id, const std::string& label, bool def) {
        bool hot = hover() == id;
        ui::Node& b = L.box().h(26).pad(16, 0).center().hit(id);
        b.onPaint([&R, def, hot](const Rect& f) {
            R.rect(f, 8, def ? (hot ? Color::rgb(30, 120, 255) : kAccent) : fg(hot ? 0.22f : 0.14f));
        });
        b.add(L.label(label, Medium, 13, def ? Color::white() : kInk));
        btns.add(b);
    };
    button("cs:cancel", tr("Cancel"), false);
    button("cs:ok", tr("Connect"), true);
    card.add(btns);
    dim.add(card);
    root.add(dim);
}

void Files::buildLogin(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    const net::Login& q = login_.req;
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("ls:dim").fade(loginShown_.alpha).inert(!loginShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    ui::Node& card = L.box().column().w(400).pad(20, 18).gap(8);
    card.zoom(loginShown_.zoom);
    card.onPaint([&R](const Rect& f) { popoverGlass(R, f, 22); });
    ui::Node& head = L.box().row().gap(12).align(YGAlignCenter);
    ui::Node& ic = L.box().size(36, 36);
    ic.onPaint([this](const Rect& f) { symbol(f, "server.rack", fg(0.6f), 0); });
    head.add(ic);
    ui::Node& txt = L.box().column().grow().shrink(1);
    txt.add(L.label(tr("Enter your name and password"), Bold, 13.5f, kInk).h(18));
    for (auto& l : wrapText(Regular, 12, q.message, 300)) txt.add(L.label(l, Regular, 12, fg(0.7f)).h(16));
    head.add(txt);
    card.add(head);
    if (q.anonymous) {   // Guest or a registered user
        ui::Node& who = L.box().row().gap(16).margin(YGEdgeTop, 4).padEdge(YGEdgeLeft, 48);
        auto radio = [&](const std::string& id, const std::string& label, bool on) {
            ui::Node& r = L.box().row().gap(6).align(YGAlignCenter).hit(id);
            ui::Node& dot = L.box().size(14, 14);
            dot.onPaint([&R, on](const Rect& f) {
                R.rect(f, 7, on ? kAccent : fg(0.12f));
                if (on) R.rect(f.inset(4.5f), 2.5f, Color::white());
            });
            r.add(dot);
            r.add(L.label(label, Regular, 13, kInk));
            who.add(r);
        };
        radio("ls:guest", tr("Guest"), login_.guest);
        radio("ls:reg", tr("Registered User"), !login_.guest);
        card.add(who);
    }
    auto field = [&](int idx, const std::string& id, const std::string& label, TextEdit& t, bool secure) {
        ui::Node& row = L.box().row().h(28).gap(8).align(YGAlignCenter);
        row.add(L.label(label, Regular, 13, login_.guest ? fg(0.35f) : kInk, 2).w(110));
        ui::Node& f = L.box().h(26).grow().hit(id);
        bool active = login_.field == idx && !login_.guest;
        bool off = login_.guest;
        f.onPaint([this, &R, &t, active, secure, off](const Rect& r) {
            drawTextField(t, r, 13, 0, caretT0_, active, secure);
            if (off) R.rect(r, 6, Color{kContent.r, kContent.g, kContent.b, 0.55f});
        });
        row.add(f);
        card.add(row);
    };
    if (q.askUser) field(0, "ls:user", tr("Name:"), login_.user, false);
    if (q.askPassword) field(1, "ls:pass", tr("Password:"), login_.pass, true);
    if (q.askDomain) field(2, "ls:domain", tr("Domain:"), login_.domain, false);
    if (q.canSave && !login_.guest) {
        bool on = login_.save;
        ui::Node& c = L.box().row().gap(6).align(YGAlignCenter).hit("ls:save").padEdge(YGEdgeLeft, 118);
        ui::Node& box = L.box().size(14, 14);
        box.onPaint([this, &R, on](const Rect& f) {
            R.rect(f, 4, on ? kAccent : fg(0.12f));
            if (on) symbol(f.inset(3), "checkmark", Color::white(), 0);
        });
        c.add(box);
        c.add(L.label(tr("Remember this password"), Regular, 12.5f, kInk));
        card.add(c);
    }
    ui::Node& btns = L.box().row().gap(8).justify(YGJustifyFlexEnd).margin(YGEdgeTop, 10);
    auto button = [&](const std::string& id, const std::string& label, bool def) {
        bool hot = hover() == id;
        ui::Node& b = L.box().h(26).pad(16, 0).center().hit(id);
        b.onPaint([&R, def, hot](const Rect& f) {
            R.rect(f, 8, def ? (hot ? Color::rgb(30, 120, 255) : kAccent) : fg(hot ? 0.22f : 0.14f));
        });
        b.add(L.label(label, Medium, 13, def ? Color::white() : kInk));
        btns.add(b);
    };
    button("ls:cancel", tr("Cancel"), false);
    button("ls:ok", tr("Connect"), true);
    card.add(btns);
    dim.add(card);
    root.add(dim);
}

void Files::buildAlert(ui::Node& root) {
    auto& L = layout();
    auto& R = r();
    const Rect W = window();
    ui::Node& dim = L.box().absolute(0, 0).size(W.w, W.h).center().hit("dismiss-alert").fade(alertShown_.alpha).inert(!alertShown_.open);
    dim.onPaint([&R](const Rect& f) { R.rect(f, kWinR, Color::black(0.25f)); });
    // wide enough for its buttons (a copy's question has four)
    float bw = 0;
    for (auto& b : alert_.buttons) bw += ts().measure(Medium, 13, tr(b.first)) + 32 + 8;
    float cw = std::max(340.f, bw + 40);
    ui::Node& card = L.box().column().w(cw).pad(20, 18).gap(6);
    card.zoom(alertShown_.zoom);
    card.onPaint([&R](const Rect& f) {
        popoverGlass(R, f, 22);
    });
    // wrap the text by hand: labels are one line
    auto wrap = [&](const std::string& t, Font f, float size, float maxW) { return wrapText(f, size, t, maxW); };
    for (auto& l : wrap(alert_.title, Bold, 13.5f, cw - 40)) card.add(L.label(l, Bold, 13.5f, kInk).h(18));
    card.add(L.box().h(2));
    for (auto& l : wrap(alert_.msg, Regular, 12, cw - 40)) card.add(L.label(l, Regular, 12, fg(0.75f)).h(16));
    if (!alert_.check.empty()) {
        bool on = clashAll_, hot = hover() == "alert:check";
        ui::Node& row = L.box().row().h(22).gap(7).align(YGAlignCenter).margin(YGEdgeTop, 10).hit("alert:check");
        ui::Node& box = L.box().size(15, 15);
        box.onPaint([this, &R, on, hot](const Rect& f) {
            if (on) {
                R.rect(f, 4, kAccent);
                symbol(f.inset(3), "checkmark", Color::white(), -1);
            } else {
                R.rectBorder(f, 4, fg(hot ? 0.1f : 0.04f), 1.f, fg(0.35f));
            }
        });
        row.add(box);
        row.add(L.label(alert_.check, Regular, 12, kInk));
        card.add(row);
    }
    ui::Node& btns = L.box().row().gap(8).justify(YGJustifyFlexEnd).margin(YGEdgeTop, 12);
    for (size_t i = 0; i < alert_.buttons.size(); i++) {
        std::string hid = "alert:" + std::to_string(i);
        bool def = i + 1 == alert_.buttons.size(), hot = hover() == hid;
        ui::Node& b = L.box().h(26).pad(16, 0).center().hit(hid);
        b.onPaint([&R, def, hot](const Rect& f) {
            R.rect(f, 8, def ? (hot ? Color::rgb(30, 120, 255) : kAccent) : fg(hot ? 0.22f : 0.14f));
        });
        b.add(L.label(tr(alert_.buttons[i].first), Medium, 13, def ? Color::white() : kInk));
        btns.add(b);
    }
    card.add(btns);
    dim.add(card);
    root.add(dim);
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--quicklook")) return finder::runQuickLook(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--info")) return finder::runInfo(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--portal")) return finder::runPortal(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--settings")) return finder::runSettings(argc, argv);
    std::vector<char*> rest = {argv[0]};
    if (argc > 2 && !strcmp(argv[1], "--choose")) {
        // velocity-files --choose open|save [--multiple] [--directory] [--save-files] [--title T] [--accept L] [--folder DIR]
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
                for (size_t k = 1; k + 1 < parts.size(); k += 2) f.pats.push_back({atoi(parts[k].c_str()), parts[k + 1]});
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
