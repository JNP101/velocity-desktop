#pragma once
// What Files does to files: open, trash / put back, new folder, rename, copy and move
// (in the background), and a clipboard shared by every Files window.
#include <atomic>
#include <condition_variable>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace files {

// ---- names
std::string baseName(const std::string& path);
std::string parentOf(const std::string& path);
std::string join(const std::string& dir, const std::string& name);
// a name not taken in dir: "untitled folder", "untitled folder 2"... With copy, "x copy.txt", "x copy 2.txt"
std::string freeName(const std::string& dir, const std::string& name, bool copy);
// the rule for a new name: not empty, no '/', not "." / ".."
std::string checkName(const std::string& name);   // "" if fine, else why not

// ---- simple operations (return "" or the error)
std::string makeFolder(const std::string& dir, std::string* made);
std::string renameTo(const std::string& path, const std::string& newName, std::string* newPath);
// where: for each path moved, {path, where it is in the Trash now} ("" if that can't be found)
std::string trash(const std::vector<std::string>& paths,
                  std::vector<std::pair<std::string, std::string>>* where = nullptr);
std::string trashFiles();                   // ~/.local/share/Trash/files
bool inTrash(const std::string& path);
std::string trashOrigin(const std::string& trashed);   // where it came from, "" if unknown
std::string putBack(const std::string& trashed);
std::string emptyTrash();
size_t trashCount();

// ---- opening (token: xdg-activation, so the app may take focus)
std::string contentType(const std::string& path, bool dir);
std::string kindName(const std::string& contentType);   // "PNG image", "Folder"
std::string open(const std::string& path, const std::string& token);
struct Opener { std::string id, name; bool isDefault = false; };
std::vector<Opener> openers(const std::string& path);   // apps that can open it, default first
std::string openWith(const std::string& path, const std::string& appId, const std::string& token);
std::string iconFile(const std::string& contentType);  // the icon theme's file for it, "" if none

// moves one item to `to` (a rename, or a copy and delete across disks); "" or the error
std::string moveTo(const std::string& from, const std::string& to);

// ---- copy / move in the background
// A name already taken where an item goes: the copy waits for reply() (Replace puts what was there in the Trash).
enum Reply { ReplyNone, ReplyReplace, ReplyKeepBoth, ReplySkip, ReplyStop };
struct Clash {
    std::string name;
    bool srcDir = false, dstDir = false;
    long long srcSize = 0, dstSize = 0;   // files only
    time_t srcTime = 0, dstTime = 0;
};
struct Transfer {
    bool move = false;
    std::atomic<bool> done{false};
    std::atomic<bool> preparing{true};       // still adding up what there is to copy
    std::atomic<bool> paused{false}, cancelled{false};
    std::atomic<int> finished{0};   // items
    int count = 0;
    std::atomic<long long> bytes{0}, total{0};   // copied so far / to copy (renames on one disk count nothing)
    std::mutex m;
    std::condition_variable cv;
    std::string error;                       // first failure
    std::vector<std::string> created;        // the new paths (selected when it ends)
    std::string dest;
    std::string kind;                        // for Undo: "move", "copy", "duplicate"
    std::string current;                     // the item being copied now (under m)
    // ... where it goes (under m; "" between items): it shows its progress there
    std::string currentTo;
    std::atomic<long long> itemStart{0}, itemTotal{0};   // `bytes` when it began, its size
    // done: each item {where it was, where it is now}, and what Replace put in the Trash {path, in the Trash}
    std::vector<std::pair<std::string, std::string>> items, replaced;
    // a clash waiting for its answer (under m)
    bool asking = false;
    Clash clash;
    int reply = ReplyNone;
    int replyAll = ReplyNone;                // "Apply to All": the answer for the clashes after it
    int clashesLeft = 0;                     // items after this one (whether "Apply to All" is worth showing)

    void setPaused(bool p);
    void cancel();
    void answer(int r, bool all);
};
// Copies (or moves) into dir. Dropping into the folder an item already lives in duplicates it on copy.
std::shared_ptr<Transfer> transfer(const std::vector<std::string>& paths, const std::string& dir, bool move);
// (for the workers) bytes in src, a folder with all it holds; whether a and b are on one disk; waits
// while paused, false once stopped
long long sizeOf(const std::string& src, const std::atomic<bool>& cancelled);
bool sameDevice(const std::string& a, const std::string& b);
bool keepGoing(Transfer& t);

// ---- archives (archive.cpp, libarchive): expanding and compressing, as transfers (kind "expand" /
// "compress": the same progress row, Pause and Stop, Undo)
bool isArchive(const std::string& name);         // one Files expands when it is opened (.zip, .tar.gz, .7z, .rar...)
bool archivesAvailable();                         // libarchive could be loaded
// next to it: one item at its top goes there as it is, more go in a folder named after the archive
std::shared_ptr<Transfer> expand(const std::string& archive, const std::string& dir);
// into dir as "name.zip" (one item) or "Archive.zip"
std::shared_ptr<Transfer> compress(const std::vector<std::string>& paths, const std::string& dir);

// ---- clipboard (a file in $XDG_RUNTIME_DIR, shared by all Files windows)
void clipSet(const std::vector<std::string>& paths, bool cut);
bool clipGet(std::vector<std::string>& paths, bool& cut);
// when the clipboard last changed (0: it is empty), and an inotify fd that wakes on a change (-1: none)
long long clipStamp();
int clipWatch();
void clipClear();

} // namespace files
