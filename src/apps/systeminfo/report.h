// velocity-systeminfo: what the computer is made of and what it runs, read from /sys, /proc, udev's
// database and libsphere's system backend. Nothing here needs administrator rights.
#pragma once
#include <string>
#include <vector>

namespace sysreport {

struct Row { std::string label, value; };
struct Group {
    std::string title, detail;   // title "" = the section's own rows, under no heading
    std::vector<Row> rows;
};
struct Section {
    std::vector<Group> groups;
    std::string note;            // shown when there are no groups (nothing of the kind), or under them
};

enum Category { Hardware, Network, Software };
struct Entry {
    const char* id;
    const char* title;           // English: show it with tr()
    const char* sym;             // Velocity OS Symbols
    Category category;
};
const std::vector<Entry>& entries();
const Entry* entry(const std::string& id);

// Reads one section now (some take a moment: PCI and USB names, fonts, applications)
Section read(const std::string& id);
// the section as plain text (Copy), and the whole report
std::string asText(const std::string& title, const Section& s);
std::string report();

// the GL renderer this process draws with (the window's, which only the app knows)
void setRenderer(const std::string& name);

// a processor's or a graphics card's name without trademark marks and the driver's details
std::string tidy(std::string s);

} // namespace sysreport
