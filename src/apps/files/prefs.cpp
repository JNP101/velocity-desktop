// Files' own settings: velocity-files --settings (Files ▸ Settings…, ⌘,). What they are kept as
// (sphere/prefs.h: ~/.config/velocityos/apps/files.conf) and the window that changes them.
#include "apps/files/common.h"
#include "sphere/prefs.h"
#include "sphere/sysinfo.h"

using namespace sphere;

namespace finder {

AppPrefs& filesPrefs() {
    static AppPrefs p("files", {
        // where a new window opens: home, desktop, documents, downloads, computer, applications
        {"newWindow", "home"},
        {"restoreWindows", "1"},        // opened from the Dock: the windows open when Files quit come back
        {"searchScope", "folder"},      // a search looks in: folder (the one shown) or home
        {"foldersOnTop", "name"},       // folders before files: name (when sorted by name), always, never
        {"warnEmptyTrash", "1"},        // Empty Trash asks first
        {"sidebar.applications", "1"}, {"sidebar.desktop", "1"}, {"sidebar.documents", "1"},
        {"sidebar.downloads", "1"}, {"sidebar.pictures", "1"}, {"sidebar.music", "1"},
        {"sidebar.videos", "1"}, {"sidebar.home", "1"}, {"sidebar.computer", "1"},
        {"sidebar.system", "1"}, {"sidebar.disks", "1"}, {"sidebar.servers", "1"},
        {"sidebar.network", "1"}, {"sidebar.trash", "1"},
    });
    return p;
}

namespace {

class FilesSettings : public PrefsWindow {
public:
    FilesSettings() : PrefsWindow(*findApp("files"), filesPrefs()) {}

protected:
    std::vector<Pane> panes() override {
        Pane general{tr("General"), "gearshape", {}};
        general.groups.push_back({tr("Windows"), "",
                                  {popupRow(tr("New windows open"), "newWindow",
                                            {tr("Home"), tr("Desktop"), tr("Documents"), tr("Downloads"),
                                             tr("This Computer"), tr("Applications")},
                                            {"home", "desktop", "documents", "downloads", "computer", "applications"}),
                                   switchRow(tr("Reopen windows from last time"), "restoreWindows",
                                             tr("When Files opens from the Dock, the windows open when it quit come back."))}});
        general.groups.push_back({tr("Search"), "",
                                  {popupRow(tr("When searching, look in"), "searchScope",
                                            {tr("The Current Folder"), tr("Home")},
                                            {"folder", "home"})}});

        Pane side{tr("Sidebar"), "sidebar.left", {}};
        side.groups.push_back({tr("Favorites"), "",
                               {checkRow(tr("Applications"), "sidebar.applications", "list.bullet"),
                                checkRow(tr("Desktop"), "sidebar.desktop", "desktopcomputer"),
                                checkRow(tr("Documents"), "sidebar.documents", "document"),
                                checkRow(tr("Downloads"), "sidebar.downloads", "arrow.down.circle"),
                                checkRow(tr("Pictures"), "sidebar.pictures", "photo"),
                                checkRow(tr("Music"), "sidebar.music", "music.note"),
                                checkRow(tr("Videos"), "sidebar.videos", "film"),
                                checkRow(tr("Home"), "sidebar.home", "house")},
                               true});
        side.groups.push_back({tr("Locations"), tr("Hidden places can still be opened from the Go menu."),
                               {checkRow(tr("This Computer"), "sidebar.computer", "display"),
                                checkRow(tr("System Disk"), "sidebar.system", "internaldrive"),
                                checkRow(tr("Other Disks"), "sidebar.disks", "externaldrive"),
                                checkRow(tr("Servers"), "sidebar.servers", "server.rack"),
                                checkRow(tr("Network"), "sidebar.network", "network"),
                                checkRow(tr("Trash"), "sidebar.trash", "trash")},
                               true});

        Pane adv{tr("Advanced"), "switch.2", {}};
        adv.groups.push_back({tr("Sorting"), "",
                              {popupRow(tr("Keep folders on top"), "foldersOnTop",
                                        {tr("When Sorting by Name"), tr("Always"), tr("Never")},
                                        {"name", "always", "never"})}});
        adv.groups.push_back({tr("Trash"), "",
                              {switchRow(tr("Ask before emptying the Trash"), "warnEmptyTrash",
                                         tr("Emptying the Trash erases its items for good."))}});
        return {general, side, adv};
    }
};

} // namespace

int runSettings(int argc, char** argv) {
    if (PrefsWindow::alreadyOpen("files")) return 0;   // (the one open came forward)
    std::vector<char*> rest = {argv[0]};
    for (int i = 2; i < argc; i++) rest.push_back(argv[i]);
    FilesSettings w;
    return w.run((int)rest.size(), rest.data());
}

} // namespace finder
