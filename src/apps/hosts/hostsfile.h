// Hosts: /etc/hosts as lines. An entry is an address and its host names (and a comment after them); one
// commented out with "#" is an entry that is off. Every other line (comments, blank lines) is kept as it
// was, and so is an entry nobody changed: saving rewrites only what was edited.
// VELOCITY_FAKE_HOSTS=DIR: DIR/etc/hosts instead, saved without pkexec (headless tests).
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace hostsfile {

struct Line {
    std::string raw;             // as read ("" for a new one)
    bool entry = false;          // an address and host names
    bool on = true;              // not commented out
    std::string addr, names, comment;   // names: separated by single spaces
    bool changed = false;        // written again from the fields when saved
};

struct File {
    std::vector<Line> lines;
    std::string sha;             // sha256 of the file as read ("none": there was none)
    bool readable = true;
};

std::string path();
bool fake();
File read();
File parse(const std::string& text);
std::string text(const File& f);
std::string sha256(const std::string& data);

// checks: "" when it will do, else what is wrong (English, tr it)
std::string checkAddress(const std::string& a);
std::string checkNames(const std::string& names);   // one or more, separated by spaces
bool validName(const std::string& n);
// the system's own entries (localhost, the IPv6 ones, this computer's name): shown, not changed here
bool isSystem(const Line& l);
// names typed in any way: single spaces, no commas
std::string tidyNames(const std::string& s);

// saving: velocity-hosts-save under pkexec, the file on its standard input; done(ok, error)
void save(const File& f, std::function<void(bool, const std::string&)> done);

} // namespace hostsfile
