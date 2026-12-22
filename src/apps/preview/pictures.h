#pragma once
// Preview's pictures: which files are pictures, what they are (Get Info), and decoding them on
// background threads at the size the window needs, upright (EXIF orientation applied).
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace preview {

// a format gdk-pixbuf can read (judged by the name: no file is opened)
bool isPicture(const std::string& path);
// the pictures in `path`'s folder (or in the folder `path` itself), in Files' order (by name, numbers by value)
std::vector<std::string> picturesIn(const std::string& folderOrFile);
std::string baseName(const std::string& path);
std::string parentOf(const std::string& path);

// What Get Info shows; read from the file's header, never decoded.
struct Facts {
    bool ok = false;
    int w = 0, h = 0;          // as stored (EXIF orientation not applied)
    long long size = 0, mtime = 0;
    std::string type;          // MIME type
};
Facts facts(const std::string& path);
std::string kindName(const std::string& mime);   // "JPEG image", in GLib's language
std::string humanBytes(long long b);             // "2.4 MB" (as Files)
std::string dateOf(long long t);                 // "Today at 11:12", "Dec 3, 2026 at 16:03"

// A decoded picture: premultiplied RGBA, rows bottom-up (as gfx::Renderer's image shader samples them).
struct Pixels {
    int w = 0, h = 0;
    bool alpha = false;   // has see-through parts (no shadow behind it, then)
    std::vector<uint8_t> px;
};

struct AnimFrame {
    std::shared_ptr<Pixels> pixels;
    int delayMs = 100;
};

// Decodes on two background threads, newest request first (what was just asked for is what shows).
// fd() becomes readable when results wait; take() them on the UI thread.
class Decoder {
public:
    struct Result {
        std::string path;
        int tag = 0;               // the caller's: which slot it is for (thumbnail, view)
        float scale = 0;           // of the full-size picture
        int fullW = 0, fullH = 0;  // full size, upright
        bool scalable = false;     // vector (SVG): any scale is sharp
        bool failed = false;
        std::shared_ptr<Pixels> pixels;
        std::vector<AnimFrame> frames;
    };
    Decoder();
    ~Decoder();
    int fd() const { return efd_; }
    // `scale` of the full-size picture (up to 1, more for vector formats), its long side at most `maxSide` px
    void request(const std::string& path, int tag, float scale, int maxSide);
    bool pending(const std::string& path, int tag) const;
    std::vector<Result> take();

private:
    struct Job { std::string path; int tag; float scale; int maxSide; };
    struct Shared {
        std::mutex m;
        std::condition_variable cv;
        std::deque<Job> queue;
        std::vector<Result> done;
        std::set<std::string> busy;   // path + tag, queued or decoding
        bool stop = false;
        int efd = -1;
        ~Shared();
    };
    static void work(std::shared_ptr<Shared> s);
    static Result decode(const Job& j);
    std::shared_ptr<Shared> s_;
    int efd_ = -1;
};

} // namespace preview
