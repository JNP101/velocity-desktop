// Who is using the microphone and the camera now, for the menu bar's indicators (an orange capsule with
// a microphone, a green one with a camera) and their menus, which name the apps.
//
// A thread of its own looks every second:
//   microphone  the sound server's recording streams (libpulse: PipeWire's or PulseAudio's), not paused
//               and not recording what plays (a monitor: screen recorders' desktop audio); and programs
//               recording from an ALSA device themselves (/proc/asound/.../status: RUNNING, owner_pid)
//   camera      the processes holding a /dev/video* open (/proc/<pid>/fd), seen twice in a row (a
//               program listing the cameras opens each for a moment); when that is PipeWire, the apps
//               whose video streams run (pw-dump): browsers and portals use the camera through it
// The UI thread turns each process into an app's name (its desktop entry, by its executable, the desktop
// file it was started from, its Flatpak id; else the name its stream gives; else the app it was started
// from, as a browser's helper process or a command in Terminal; else its command).
#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace shell {

class MediaWatch {
public:
    struct Use {
        std::string app;      // "Google Chrome", "Camera"
        std::string device;   // "Digital Microphone", "Integrated Camera" ("" if unknown)
        int pid = 0;
    };

    MediaWatch();
    ~MediaWatch();
    // (the UI thread) true when who uses them changed since the last call
    bool changed();
    const std::vector<Use>& mic() const { return mic_; }
    const std::vector<Use>& camera() const { return cam_; }

    // what the thread found, before naming
    struct Raw {
        int pid = 0;
        std::string given;    // the stream's application.name
        std::string device;
        std::vector<std::set<std::string>> chain;   // the names the process and its parents go by
    };

private:
    void loop();
    std::vector<Use> name(const std::vector<Raw>& raw);

    std::thread thread_;
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::atomic<bool> fresh_{false};
    std::vector<Raw> rawMic_, rawCam_;   // under m_
    std::vector<Use> mic_, cam_;
};

} // namespace shell
