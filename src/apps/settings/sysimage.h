// System Settings ▸ General ▸ Software Update on Velocity OS's read-only System (os/debian: velocity-system):
// the System running, the other slot, Data, and a new System from a .system file into the other slot.
// VELOCITY_FAKE_SYSTEM=1: a pretend computer with slots (headless tests): nothing is run.
#pragma once

#include <functional>
#include <string>

namespace sysimage {

// a System in slots (/run/velocity/slot, which the initramfs's scripts/velocity writes)
bool present();

struct Status {
    bool read = false;
    std::string slot;      // "a" / "b": the one running
    std::string running;   // its version ("0.1.0 (2026.12.14.r20)")
    std::string other;     // the other slot's ("" = empty)
    std::string next;      // the slot that starts once at the next start ("" = none)
    long long dataSize = 0, dataFree = 0;
    bool encrypted = false;
    bool recovery = false;  // this computer has Velocity OS Recovery (its partition: velocityos-install)
    // writing a new System (update) / choosing the other one (switch)
    bool busy = false;
    int progress = -1;     // 0..100, -1 = not known
    std::string stage;     // what velocity-system is doing (English: tr it)
    std::string error;     // why it failed ("" = it didn't)
    bool done = false;     // an update is in: restart to start it
    std::string op;        // what is (or was last) running: "update", "switch", "recovery"
};

const Status& status();
void refresh();
void update(const std::string& file);   // pkexec velocity-system update FILE
void switchOther();                     // pkexec velocity-system switch
// pkexec velocity-system recovery (the next start is Recovery's, once), then `then` (the restart)
void restartIntoRecovery(std::function<void()> then);
bool poll();                            // true: something changed (call it often while busy)

} // namespace sysimage
