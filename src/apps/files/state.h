#pragma once
// Files' windows over time: each open window keeps its state (folder, view, sort, size, history,
// selection) in $XDG_STATE_HOME/velocityos/files/w-<pid>. Quitting Files (or logging out) leaves those
// behind, and the next Files opened from the Dock reopens them all; closing a window forgets it (the last
// one closed is kept only as how new windows start: view, sort, size).
#include <string>
#include <vector>

namespace files::state {

struct Window {
    std::string path;
    int view = 1, sort = 0;   // view: icons, list, columns, gallery; sort: name, date, size, kind
    bool desc = false, hidden = false, sidebar = true;
    int w = 940, h = 560;
    float scroll = 0;
    std::vector<std::string> back, fwd, selected;
};

void write(const Window& w);        // this window's state (w-<pid>)
void forget();                      // this window closed: no state left
void keepAsLast(const Window& w);   // how new windows start
bool readLast(Window& w);
bool othersRunning();               // another Files window is open now
// The windows left by Files' last run (oldest first), each moved aside as "r-<n>" for take()
std::vector<std::string> restorable();
bool take(const std::string& id, Window& w);   // reads and removes one of those
void discard();
void quitOthers();                  // Quit Files: the other windows quit too (SIGTERM: they keep their state)                     // forgets them (a Files opened for a folder: no windows reopen)

} // namespace files::state
