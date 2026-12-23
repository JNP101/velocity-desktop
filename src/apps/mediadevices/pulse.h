// velocity-mediadevices: the sound server (PipeWire through its PulseAudio side, or PulseAudio), asked and
// told synchronously: its devices with their volumes, ports and profiles, and the modules that make the
// virtual devices. The connection is made on first use and kept.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mdev::pa {

struct Port {
    std::string name, desc;
    bool available = true;   // something is plugged in (or it can't tell)
};
struct Node {                // a sink (output) or a source (input)
    uint32_t index = 0;
    std::string name, desc, driver;
    bool source = false, mute = false;
    std::vector<std::string> channelNames;   // "front-left"
    std::vector<float> volumes;              // 1 = 100 %
    std::string format;                      // "s32le"
    unsigned rate = 0, channels = 0;
    uint32_t card = UINT32_MAX, module = UINT32_MAX;
    std::string monitorOf;                   // a sink's monitor source: the sink
    std::vector<Port> ports;
    std::string activePort;
    std::map<std::string, std::string> props;
    int alsaCard() const;                    // -1 if it isn't an ALSA PCM
    float volume() const;                    // the loudest channel
};
struct Profile {
    std::string name, desc;
    bool available = true;
    uint32_t priority = 0;
};
struct Card {
    uint32_t index = 0;
    std::string name, driver;
    std::vector<Profile> profiles;
    std::string active;
    std::map<std::string, std::string> props;
    int alsaCard() const;
};
struct Module {
    uint32_t index = 0;
    std::string name, arg;
};
struct Snapshot {
    bool ok = false;
    std::string server, version, defaultSink, defaultSource;
    std::vector<Node> sinks, sources;
    std::vector<Card> cards;
    std::vector<Module> modules;
};

// asks the server now (refresh) or gives what it said last time
const Snapshot& snapshot(bool refresh = true);
bool setVolume(bool source, const std::string& name, int channel, float v);   // channel -1: all, keeping the balance
bool setMute(bool source, const std::string& name, bool mute);
bool setDefault(bool source, const std::string& name);
bool setProfile(const std::string& card, const std::string& profile);
bool setPort(bool source, const std::string& name, const std::string& port);
int loadModule(const std::string& name, const std::string& args, std::string* error = nullptr);   // index, -1
bool unloadModule(uint32_t index);

// A short chime on the output: left, then right (on a thread of its own: returns at once)
void testSound(const std::string& sink);

// "front-left" -> "Front Left" (translated)
std::string channelName(const std::string& pa);

} // namespace mdev::pa
