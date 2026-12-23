// velocity-mediadevices: virtual sound devices, made by the sound server's modules:
//   Multi-Output Device   plays on several outputs at once (module-combine-sink)
//   Virtual Cable         an output whose sound comes back as a microphone (module-null-sink and a
//                         module-remap-source of its monitor): one app's sound into another app
//   Loopback              an input heard on an output (module-loopback): a capture card's sound
// What there is lives in ~/.config/velocityos/virtual-audio; each is loaded now and written to
// ~/.config/pipewire/pipewire-pulse.conf.d/90-velocity-virtual.conf, so the sound server makes it
// again each time it starts. Every module carries velocity.virtual=<id> to be found again.
//
// The sound server's clock (PipeWire's settings metadata: the sample rate and the buffer size for
// everything) the same way: now through pw-metadata, and ~/.config/pipewire/pipewire.conf.d/
// 90-velocity-clock.conf for the next start.
#pragma once
#include <map>
#include <string>
#include <vector>

namespace mdev::va {

struct Virtual {
    int id = 0;
    std::string type;                   // "multi", "cable", "loop"
    std::string name;
    std::vector<std::string> members;   // multi: the outputs (sink names)
    std::string from, to;               // loop: source and sink
    int latency = 50;                   // loop: ms
    bool on = true;                     // loop: playing (a new one starts off: a microphone on the speakers howls)
};

std::vector<Virtual> load();
const Virtual* find(const std::vector<Virtual>& all, int id);
std::string sinkName(int id);           // "velocity_v3" (multi, cable)
std::string sourceName(int id);         // "velocity_v3_in" (cable)
bool owns(const std::string& moduleArg, int id);
bool running(int id);                   // the sound server has its modules (asks it)

// makes (or remakes, after an edit) it now and for every start; "" or what went wrong
std::string apply(Virtual v);
std::string remove(int id);
int nextId();
// the ones in the list that the sound server doesn't have (it was restarted without the file, say)
void ensureLoaded();

// clock: PipeWire's settings ("clock.rate", "clock.force-rate", "clock.quantum", ...); empty if none
std::map<std::string, std::string> clockSettings();
// rate 0 / quantum 0: automatic. allowedAll: follow each stream's rate (44.1 to 192 kHz)
std::string setClock(unsigned rate, unsigned quantum, bool followStreams);

std::string clean(std::string name);   // a name as it can go into module arguments

} // namespace mdev::va
