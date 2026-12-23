// velocity-mediadevices: what Media Device Manager shows, read from the kernel (ALSA, the sequencer,
// V4L2), sysfs, udev's database and the PCI / USB ID lists. Nothing here needs administrator rights.
//
// Each tab is a list of physical devices (scan): a sound card, a MIDI interface, a camera or a capture
// card, with its maker and model. describe() reads the rest for the one shown (it opens the ALSA PCMs and
// the mixer, and asks every V4L2 node for its formats): call it for the selected device only.
#pragma once
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace mdev {

enum Tab { TAudio, TMidi, TVideo, TabCount };

// A button at the end of a line, or an item of a menu. With askTitle the app first asks for a name
// (askInitial filled in) and runs action + the name. "menu:<what>" opens menu(what) instead.
struct Act {
    std::string label, action;
    std::string askTitle, askInitial;
    bool destructive = false;
    bool checked = false;         // a menu item that is the current choice
};

struct Row {
    std::string label, value;     // value: "\n" starts a new line
    std::vector<Act> acts;        // buttons at the end of the line
    std::string badge;            // a word there instead ("Default")
    bool mono = false;            // the value in the monospaced font (MIDI activity)
    // a control instead of the value: change(control, ...) when it is moved
    enum Kind { Text, Slider, Toggle, Choice } kind = Text;
    float level = 0;              // Slider: 0..1 (value: the text beside it)
    bool on = false;              // Toggle
    std::vector<std::string> options, values;   // Choice: shown, and what change() gets
    int chosen = -1;
    std::string control;
    bool enabled = true;
};
struct Group {
    std::string title, detail;
    std::vector<Row> rows;
};

struct Device {
    std::string key;              // stays the same across scans: "card:<ALSA id>", "seq:<client name>", "video:<sysfs>"
    std::string name, vendor;     // the model and its brand ("Scarlett 2i2 USB", "Focusrite")
    std::string line;             // the sidebar's second line ("USB · hw:2")
    std::string sym;              // Velocity OS Symbols
    int section = 0;              // sidebar heading (sectionName)
    std::vector<Group> groups;    // describe()
    std::string note;             // under the groups
    bool described = false;

    int card = -1;                                // the ALSA card (audio, MIDI)
    std::vector<std::pair<int, int>> sources;     // MIDI: the ports it plays into the computer from
    std::string capturePath, captureName, captureBus;   // video: the node a preview opens ("" = none)
};

// sidebar headings: Built-in, USB, Other, Virtual, Applications, Cameras, Capture Cards...
enum Section { SServer, SBuiltIn, SUsb, SPci, SBluetooth, SCameras, SCapture, SHardware, SVirtual, SApps, SOther };
std::string sectionName(int s);   // translated

std::vector<Device> scan(Tab t);
void describe(Tab t, Device& d);

// A control moved: a slider to `level` (0..1), a switch to on (level 1) or off, a choice to `choice`
// (one of the row's values). "" when done, else what went wrong.
std::string change(const std::string& control, float level, const std::string& choice);
// A button's action ("" when done, else what went wrong); `select` may name the device to show next
// (a virtual device just made)
std::string run(const std::string& action, std::string* select);
// the items of a "menu:<what>" button, and the tab's + menu (new virtual devices)
std::vector<Act> menu(const std::string& what);
std::vector<Act> addMenu(Tab t);
// the sound server as it is now, in two strings to compare with the last ones: what devices there are
// (a change: scan again), and their volumes, ports, defaults (a change: describe the shown one again)
void audioPoll(std::string& devices, std::string& state);
// --virtual-midi: the virtual MIDI ports' process (a user service, made when the first port is)
int virtualMidiDaemon();

// ------------------------------------------------------------------------------------- MIDI monitor
// Our own sequencer client that listens to the selected device's ports and to the system's
// announcements (clients and ports coming and going).
struct MidiEvent {
    double t = 0;                 // seconds since the monitor opened
    std::string port, text;
};
class MidiMonitor {
public:
    ~MidiMonitor();
    bool open();                  // false: no sequencer (snd-seq not loaded, or no access)
    int fd() const { return fd_; }
    void listen(const std::vector<std::pair<int, int>>& sources);   // instead of the ones before
    // reads what came; true if a client or port came or went (the MIDI list wants a new scan)
    bool drain();
    const std::deque<MidiEvent>& events() const { return events_; }
    void clear() { events_.clear(); }
    uint64_t count() const { return count_; }   // events seen since open (the view's "something new")

private:
    void* seq_ = nullptr;
    int port_ = -1, fd_ = -1, me_ = -1;
    double t0_ = 0;
    uint64_t count_ = 0;
    std::vector<std::pair<int, int>> listening_;
    std::deque<MidiEvent> events_;
};

} // namespace mdev
