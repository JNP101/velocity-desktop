#pragma once
// The installed fonts, as fontconfig knows them (what every app on the desktop can use), by family; and
// installing and removing the person's own (~/.local/share/fonts: no administrator needed).
#include <string>
#include <vector>

namespace fontsapp {

struct Face {
    std::string file, style;
    int index = 0;                 // fontconfig's: face in the file, named instance in the high bits
    int weight = 80, slant = 0, width = 100;
};
struct Family {
    std::string name;
    std::vector<Face> faces;       // lightest to boldest, upright before italic
    bool mine = false;             // every file is the person's own (it can be removed)
    bool mono = false;             // monospaced
    bool thai = false, cjk = false, emoji = false;
    // the face shown first: the regular one if there is one
    const Face& regular() const;
};

// every family (sorted by name, each once); reads fontconfig's caches (fast once fc-cache ran)
std::vector<Family> scan();
// fontconfig again from the disk (after fc-cache: fonts installed or removed)
void reload();

// where the person's fonts go: $XDG_DATA_HOME/fonts
std::string userDir();
bool isMine(const std::string& file);   // in userDir() or ~/.fonts

// Copies a font file into userDir(); "" or why not (not a font, couldn't copy). `already`: a file of that
// name with the same bytes was there (nothing to do).
std::string install(const std::string& file, std::string* installedAs, bool* already);
// Moves the family's files to the Trash; "" or why not
std::string remove(const Family& f);
// fontconfig's cache for userDir() made again (fc-cache): blocking, run it off the UI thread
void refreshCache();

} // namespace fontsapp
