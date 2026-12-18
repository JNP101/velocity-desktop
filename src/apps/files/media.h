#pragma once
// Music and movies in Quick Look, played through FFmpeg: the ffprobe and ffmpeg programs (FFmpeg's own
// command-line tools, run as child processes; no FFmpeg libraries are linked). ffmpeg decodes the
// picture to raw RGBA frames and the sound to 48 kHz stereo PCM, each down a pipe; the sound goes to
// PulseAudio (PipeWire's pulse server). The two keep time with one clock: the wall clock while playing,
// started when the first sound (or, without sound, the first picture) is there.
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace finder::media {

struct Info {
    bool ok = false;           // ffprobe could read it
    double duration = 0;       // seconds (0: not known)
    bool video = false;        // a moving picture (not only an album's cover)
    bool audio = false;
    bool cover = false;        // a picture attached (an album's cover art)
    int w = 0, h = 0;          // the picture as shown (turned if the file says so)
    double fps = 0;
    std::string title, artist, album;
};
// Asks ffprobe (blocking: run it off the UI thread).
Info probe(const std::string& path);
// The attached picture (cover art) written to `png`; false if there is none.
bool coverArt(const std::string& path, const std::string& png);

// "1:05", "12:40", "1:02:03"
std::string clock(double seconds);

// what the sound server shows the sound as (its application and stream): Quick Look's by default
void setSoundName(const char* app, const char* stream);

class Player {
public:
    // maxW / maxH: the largest frame worth decoding (the window's size in pixels)
    Player(std::string path, const Info& info, int maxW, int maxH);
    ~Player();
    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;

    void play();               // at the end: from the start
    void pause();
    bool playing() const { return playing_; }
    void seek(double t);       // seconds
    double position() const;   // seconds
    double duration() const { return info_.duration; }
    const Info& info() const { return info_; }
    bool ended() const;
    bool silent() const { return noSound_; }   // no sound out (no PulseAudio server)
    // how loud, 0..1 (the samples scaled before they go out; the system's volume still applies on top)
    void setVolume(float v) { volume_ = v < 0 ? 0 : v > 1 ? 1 : v; }
    float volume() const { return volume_; }
    // The frame to show now; true when `px` (w x h RGBA, rows top first) was replaced by a newer one.
    bool frame(std::vector<unsigned char>& px, int& w, int& h);
    // something changed that the window should draw (a frame came, the clock started)
    bool waiting() const;      // started, but nothing decoded yet

private:
    struct Run;                // one ffmpeg pair, from one position (a seek starts another)
    void start(double t);
    void stopRun();
    void videoLoop(std::shared_ptr<Run> run);
    void audioLoop(std::shared_ptr<Run> run);
    double now() const;

    std::string path_;
    Info info_;
    int fw_ = 0, fh_ = 0;      // the frames' size
    double fps_ = 30;
    std::atomic<bool> playing_{false};
    std::atomic<bool> noSound_{false};
    std::atomic<float> volume_{1};
    std::shared_ptr<Run> run_;
    void* pulse_ = nullptr;    // pa_simple*, kept between runs (made on the sound thread)
    std::mutex pulseM_;
    // the clock: `base_` seconds at wall time `wall_` while running; it starts once something decoded
    mutable std::mutex clockM_;
    double base_ = 0, wall_ = 0;
    bool running_ = false;
    std::atomic<bool> ready_{false};
    void markReady();
};

} // namespace finder::media
