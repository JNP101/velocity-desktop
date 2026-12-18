#pragma once
// Text in any font file, for Fonts' previews. The text system (src/text) draws with the few fonts the
// desktop uses; a preview has to draw with the very face it shows, so this shapes a line with HarfBuzz
// and rasterises it with FreeType into a picture of its own (premultiplied RGBA, rows bottom first, as the
// renderer's textures are). Colour glyphs (emoji) keep their colours, bitmap-only fonts are scaled.
#include "gfx/types.h"

#include <string>
#include <vector>

namespace fontsapp {

struct Raster {
    int w = 0, h = 0;                    // physical px
    std::vector<unsigned char> rgba;     // w * h * 4, bottom row first, premultiplied
    float baseline = 0;                  // from the top, physical px
    bool missing = false;                // some characters aren't in the font (drawn as its .notdef)
    bool ok = false;                     // the face could be opened
};
// one line of `text` in face `index` of `file` (fontconfig's index: named instances in the high bits), `px`
// pixels to the em, in `ink`; cut at maxW px
Raster renderLine(const std::string& file, int index, float px, const std::string& text, Color ink, int maxW);

// true if the face has every character of `text` (spaces aside)
bool covers(const std::string& file, int index, const std::string& text);
// up to n characters the face has, from the first it maps (symbol fonts), with spaces between
std::string someCharacters(const std::string& file, int index, int n);

// what the face says about itself (its name table), for Fonts' info
struct About {
    std::string family, style, fullName, postscript, version, designer, maker, copyright, license, format;
    long glyphs = 0;
    bool color = false, variable = false;
    std::vector<std::string> axes;       // a variable font's axes: "Weight 100–900"
};
About describe(const std::string& file, int index);

// the faces in a font file (a collection has several): family and style, and their count; empty if it
// isn't a font FreeType can read
struct FileFace { std::string family, style; int index = 0; };
std::vector<FileFace> facesIn(const std::string& file);

// forgets the open faces of a file (it was removed or replaced)
void forget(const std::string& file);

} // namespace fontsapp
