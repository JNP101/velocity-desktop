// velocity-mediadevices: the tabs' readers, by tab (audio.cpp, midi.cpp, video.cpp)
#include "devices.h"

#include "sphere/i18n.h"

#include <algorithm>

namespace mdev {

std::vector<Device> audioScan();
void audioDescribe(Device& d);
std::vector<Device> midiScan();
void midiDescribe(Device& d);
std::vector<Device> videoScan();
void videoDescribe(Device& d);
// each tab's controls and buttons: "" = not mine, "ok" = done, else what went wrong
std::string audioChange(const std::string& control, float level, const std::string& choice);
std::string videoChange(const std::string& control, float level, const std::string& choice);
std::string audioRun(const std::string& action, std::string* select);
std::string midiRun(const std::string& action, std::string* select);
std::string videoRun(const std::string& action, std::string* select);
std::vector<Act> midiMenu(const std::string& what);
std::vector<Act> audioAddMenu();
std::vector<Act> midiAddMenu();

std::string sectionName(int s) {
    switch (s) {
    case SServer: return tr("Sound Server");
    case SBuiltIn: return tr("Built-in");
    case SUsb: return "USB";
    case SPci: return tr("Expansion Cards");
    case SBluetooth: return "Bluetooth";
    case SCameras: return tr("Cameras");
    case SCapture: return tr("Capture Cards");
    case SHardware: return tr("Devices");
    case SVirtual: return tr("Virtual");
    case SApps: return tr("Applications");
    default: return tr("Other");
    }
}

std::vector<Device> scan(Tab t) {
    std::vector<Device> v = t == TAudio ? audioScan() : t == TMidi ? midiScan() : videoScan();
    std::stable_sort(v.begin(), v.end(), [](const Device& a, const Device& b) { return a.section < b.section; });
    return v;
}

void describe(Tab t, Device& d) {
    if (t == TAudio) audioDescribe(d);
    else if (t == TMidi) midiDescribe(d);
    else videoDescribe(d);
}

std::string change(const std::string& control, float level, const std::string& choice) {
    for (auto* f : {audioChange, videoChange}) {
        std::string r = f(control, level, choice);
        if (!r.empty()) return r == "ok" ? "" : r;
    }
    return "";
}

std::string run(const std::string& action, std::string* select) {
    for (auto* f : {audioRun, midiRun, videoRun}) {
        std::string r = f(action, select);
        if (!r.empty()) return r == "ok" ? "" : r;
    }
    return "";
}

std::vector<Act> menu(const std::string& what) { return midiMenu(what); }

std::vector<Act> addMenu(Tab t) {
    return t == TAudio ? audioAddMenu() : t == TMidi ? midiAddMenu() : std::vector<Act>{};
}

} // namespace mdev
