// Velocity Boot: what tools/boot/bake.py drew (art.h says where it is in art.bin, which art.S puts into the
// program as vb_art). Offsets are bytes into vb_art.
#pragma once

// a character of a font, in its atlas (a row of glyphs, one byte of coverage a pixel): x, its ink's size, the
// ink's corner from the pen (on the baseline), the advance
typedef struct {
    unsigned short x;
    unsigned char w, h;
    signed char dx, dy;
    unsigned char adv;
} VbGlyph;

typedef struct {
    const VbGlyph *glyphs;   // ' ' to '~'
    unsigned off;            // the atlas
    unsigned short aw;       // its width
    unsigned char h;         // its height
    unsigned char ascent;    // above the baseline
} VbFont;

// words drawn whole (coverage): the ink's size and corner from the pen, and the advance
typedef struct {
    unsigned off;
    unsigned short w, h;
    short dx, dy, adv;
} VbText;

// a picture: straight (not premultiplied) RGBA
typedef struct {
    unsigned off;
    unsigned short w, h;
} VbImage;

extern const unsigned char vb_art[];
