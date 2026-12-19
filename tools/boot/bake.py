#!/usr/bin/env python3
# Velocity Boot's pictures and words (src/boot), drawn here ahead of time: an EFI program has no font engine
# and no image decoder. What it shows: the Startup Manager (the disks to start from, as a Mac shows them when
# Option is held), over the desktop picture, blurred.
#
#   tools/boot/bake.py     writes src/boot/art.h (where everything is, and the sizes) and src/boot/art.bin
#                          (the pixels, which src/boot/art.S puts into the program); commit both: the boot
#                          loader's build doesn't run this
#
# The words are Inter (data/fonts) as the desktop sets them: its ASCII characters, at the label's and the
# small text's sizes, for what is only known at start (the System's version); and "Recovery" in each
# language, as a whole (Thai is Google Sans; Chinese and Japanese Noto Sans CJK, which must be installed).
# Everything at 1x and 2x (screens from 1600 px high). Icons only at 2x: the boot loader halves them.
# Needs cairo, Pango and PyGObject with GdkPixbuf (and its SVG loader).
import os, struct, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT_H = os.path.join(ROOT, "src/boot/art.h")
OUT_BIN = os.path.join(ROOT, "src/boot/art.bin")
ICONS = os.path.join(ROOT, "data/appicons")
WALLPAPER = os.path.join(ROOT, "data/wallpapers/resonance-glass.jpg")
SYMBOL = os.path.join(ROOT, "os/plymouth/velocityos/watermark.png")

conf = tempfile.NamedTemporaryFile("w", suffix=".conf", delete=False)
conf.write(f'<?xml version="1.0"?><!DOCTYPE fontconfig SYSTEM "fonts.dtd"><fontconfig>'
           f'<dir>{os.path.join(ROOT, "data/fonts")}</dir><include ignore_missing="yes">/etc/fonts/fonts.conf</include>'
           f'</fontconfig>')
conf.close()
os.environ["FONTCONFIG_FILE"] = conf.name

import ctypes, gi
gi.require_version("GdkPixbuf", "2.0")
from gi.repository import GdkPixbuf

cairo = ctypes.CDLL("libcairo.so.2")
pango = ctypes.CDLL("libpango-1.0.so.0")
pangocairo = ctypes.CDLL("libpangocairo-1.0.so.0")
gobject = ctypes.CDLL("libgobject-2.0.so.0")
P, I, D = ctypes.c_void_p, ctypes.c_int, ctypes.c_double
for lib, name, res, args in [
    (cairo, "cairo_image_surface_create", P, [I, I, I]), (cairo, "cairo_create", P, [P]),
    (cairo, "cairo_move_to", None, [P, D, D]), (cairo, "cairo_destroy", None, [P]),
    (cairo, "cairo_surface_destroy", None, [P]), (cairo, "cairo_surface_flush", None, [P]),
    (cairo, "cairo_image_surface_get_data", P, [P]), (cairo, "cairo_image_surface_get_stride", I, [P]),
    (cairo, "cairo_font_options_create", P, []), (cairo, "cairo_font_options_set_antialias", None, [P, I]),
    (cairo, "cairo_font_options_set_hint_style", None, [P, I]),
    (cairo, "cairo_font_options_set_hint_metrics", None, [P, I]),
    (pangocairo, "pango_cairo_create_layout", P, [P]), (pangocairo, "pango_cairo_show_layout", None, [P, P]),
    (pangocairo, "pango_cairo_context_set_font_options", None, [P, P]),
    (pango, "pango_layout_get_context", P, [P]), (pango, "pango_layout_context_changed", None, [P]),
    (pango, "pango_font_description_new", P, []), (pango, "pango_font_description_free", None, [P]),
    (pango, "pango_font_description_set_family", None, [P, ctypes.c_char_p]),
    (pango, "pango_font_description_set_weight", None, [P, I]),
    (pango, "pango_font_description_set_absolute_size", None, [P, D]),
    (pango, "pango_font_description_set_variations", None, [P, ctypes.c_char_p]),
    (pango, "pango_layout_set_font_description", None, [P, P]),
    (pango, "pango_layout_set_text", None, [P, ctypes.c_char_p, I]),
    (pango, "pango_layout_get_extents", None, [P, P, P]),
    (pango, "pango_layout_get_pixel_extents", None, [P, P, P]), (pango, "pango_layout_get_baseline", I, [P]),
    (gobject, "g_object_unref", None, [P])]:
    f = getattr(lib, name)
    f.restype, f.argtypes = res, args
PANGO_SCALE = 1024
A8, ANTIALIAS_GRAY, HINT_STYLE_NONE, HINT_METRICS_OFF = 2, 2, 1, 1


class Rect(ctypes.Structure):
    _fields_ = [("x", I), ("y", I), ("width", I), ("height", I)]


FONTOPTS = cairo.cairo_font_options_create()
cairo.cairo_font_options_set_antialias(FONTOPTS, ANTIALIAS_GRAY)
cairo.cairo_font_options_set_hint_style(FONTOPTS, HINT_STYLE_NONE)
cairo.cairo_font_options_set_hint_metrics(FONTOPTS, HINT_METRICS_OFF)
SANS, THAI, SC, JP = "Inter", "Google Sans", "Noto Sans CJK SC", "Noto Sans CJK JP"


class Surface:
    def __init__(self, w, h):
        self.w, self.h = max(1, w), max(1, h)
        self.s = cairo.cairo_image_surface_create(A8, self.w, self.h)
        self.cr = cairo.cairo_create(self.s)

    def alpha(self):
        cairo.cairo_surface_flush(self.s)
        stride = cairo.cairo_image_surface_get_stride(self.s)
        data = ctypes.string_at(cairo.cairo_image_surface_get_data(self.s), stride * self.h)
        return [list(data[y * stride:y * stride + self.w]) for y in range(self.h)]

    def free(self):
        cairo.cairo_destroy(self.cr)
        cairo.cairo_surface_destroy(self.s)


SCRATCH = Surface(1, 1)


class Layout:
    def __init__(self, text, family, weight, px, cr=None):
        self.l = pangocairo.pango_cairo_create_layout(cr or SCRATCH.cr)
        pangocairo.pango_cairo_context_set_font_options(pango.pango_layout_get_context(self.l), FONTOPTS)
        pango.pango_layout_context_changed(self.l)
        d = pango.pango_font_description_new()
        pango.pango_font_description_set_family(d, family.encode())
        pango.pango_font_description_set_weight(d, weight)
        pango.pango_font_description_set_absolute_size(d, px * PANGO_SCALE)
        if family == SANS:   # Inter's cuts as the desktop uses them (src/text/text.cpp)
            pango.pango_font_description_set_variations(d, b"opsz=32" if px >= 20 else b"opsz=14")
        pango.pango_layout_set_font_description(self.l, d)
        pango.pango_font_description_free(d)
        pango.pango_layout_set_text(self.l, text.encode(), -1)

    def extents(self, pixel=True):
        ink, logical = Rect(), Rect()
        f = pango.pango_layout_get_pixel_extents if pixel else pango.pango_layout_get_extents
        f(self.l, ctypes.byref(ink), ctypes.byref(logical))
        return ink, logical

    def baseline(self):
        return pango.pango_layout_get_baseline(self.l) / PANGO_SCALE

    def free(self):
        gobject.g_object_unref(self.l)


def text_image(text, family, weight, px):
    """the text's ink, cropped: (w, h, dx, dy, rows), dx/dy from the left of its baseline to the ink's corner,
    and its advance"""
    probe = Layout(text, family, weight, px)
    ink, logical = probe.extents()
    _, exact = probe.extents(pixel=False)
    base = probe.baseline()
    probe.free()
    pad = 2
    surf = Surface(ink.width + 2 * pad, ink.height + 2 * pad)
    lay = Layout(text, family, weight, px, surf.cr)
    cairo.cairo_move_to(surf.cr, pad - ink.x, pad - ink.y)
    pangocairo.pango_cairo_show_layout(surf.cr, lay.l)
    rows = surf.alpha()
    lay.free()
    surf.free()
    adv = round(exact.width / PANGO_SCALE)
    ys = [y for y in range(len(rows)) if any(rows[y])]
    if not ys:
        return 0, 0, 0, 0, [], adv
    xs = [x for x in range(len(rows[0])) if any(rows[y][x] for y in ys)]
    x0, x1, y0, y1 = xs[0], xs[-1] + 1, ys[0], ys[-1] + 1
    return (x1 - x0, y1 - y0, x0 + ink.x - pad, round(y0 + ink.y - pad - base),
            [r[x0:x1] for r in rows[y0:y1]], adv)


blob = bytearray()


def put(data):
    """into art.bin, 4-byte aligned: its offset"""
    while len(blob) % 4:
        blob.append(0)
    off = len(blob)
    blob.extend(data)
    return off


h = ["// Generated by tools/boot/bake.py: don't edit. The pixels are in art.bin (art.S).",
     "#pragma once", "", "#include \"art_types.h\"", ""]

# ---- fonts: ASCII 32..126, one alpha atlas each (a row of glyphs)
FONTS = [("label", 600, 15), ("small", 400, 12)]
for name, weight, px in FONTS:
    for scale in (1, 2):
        glyphs, atlas_rows, x = [], None, 0
        imgs = [text_image(chr(c), SANS, weight, px * scale) for c in range(32, 127)]
        hh = max(1, max(i[1] for i in imgs))
        atlas = [[] for _ in range(hh)]
        for (w, gh, dx, dy, rows, adv) in imgs:
            for y in range(hh):
                atlas[y].extend(rows[y] if y < gh else [0] * w)
            glyphs.append((x, w, gh, dx, dy, adv))
            x += w
        aw = x
        off = put(bytes(v for row in atlas for v in row))
        ascent = -min(g[4] for g in glyphs if g[2])
        h.append(f"static const VbGlyph vb_{name}{scale}_glyphs[95] = {{")
        h.append("    " + ", ".join(f"{{{g[0]}, {g[1]}, {g[2]}, {g[3]}, {g[4]}, {g[5]}}}" for g in glyphs))
        h.append("};")
        h.append(f"static const VbFont vb_{name}{scale} = {{vb_{name}{scale}_glyphs, {off}, {aw}, {hh}, {ascent}}};")
h.append("")

# ---- words in each language, whole (label font): VbText {offset, w, h, dx, dy, advance}
LANGS = [("en", "Recovery", SANS), ("th", "การกู้คืน", THAI), ("vi", "Khôi phục", SANS), ("zh", "恢复", SC),
         ("ja", "復旧", JP)]
for scale in (1, 2):
    entries = []
    for code, word, fam in LANGS:
        w, th, dx, dy, rows, adv = text_image(word, fam, 600, 15 * scale)
        off = put(bytes(v for row in rows for v in row))
        entries.append(f"{{{off}, {w}, {th}, {dx}, {dy}, {adv}}}")
    h.append(f"static const VbText vb_recovery{scale}[{len(LANGS)}] = {{{', '.join(entries)}}};")
h.append("static const char *const vb_langs[] = {" + ", ".join(f'"{c}"' for c, _, _ in LANGS) + "};")
# the boot button's arrow (Inter's)
for scale in (1, 2):
    w, th, dx, dy, rows, adv = text_image("↑", SANS, 700, 15 * scale)
    off = put(bytes(v for row in rows for v in row))
    h.append(f"static const VbText vb_arrow{scale} = {{{off}, {w}, {th}, {dx}, {dy}, {adv}}};")
h.append("")


# ---- pictures, straight RGBA
def rgba(pb):
    if not pb.get_has_alpha():
        pb = pb.add_alpha(False, 0, 0, 0)
    w, ph, stride = pb.get_width(), pb.get_height(), pb.get_rowstride()
    px = pb.get_pixels()
    return w, ph, b"".join(px[y * stride:y * stride + w * 4] for y in range(ph))


def picture(name, pb):
    w, ph, data = rgba(pb)
    off = put(data)
    h.append(f"static const VbImage vb_{name} = {{{off}, {w}, {ph}}};")


picture("drive", GdkPixbuf.Pixbuf.new_from_file_at_size(os.path.join(ICONS, "drive ssd-dark.png"), 256, 256))
picture("recovery", GdkPixbuf.Pixbuf.new_from_file_at_size(os.path.join(ICONS, "Installer-dark.png"), 256, 256))
# the boot splash's own symbol (os/plymouth/velocityos/watermark.png), put where Plymouth puts it as the chosen
# system starts, so the splash comes up over the same picture
picture("symbol", GdkPixbuf.Pixbuf.new_from_file(SYMBOL))
# the desktop picture, blurred: much smaller first (averaged: the blur), then back up to 240 x 135 (bilinear, then
# box blurs, so no steps show), which the boot loader stretches to the screen
def blurred(path, sw, sh, w, h, passes=3, radius=4):
    small = GdkPixbuf.Pixbuf.new_from_file(path).scale_simple(sw, sh, GdkPixbuf.InterpType.HYPER)
    _, _, src = rgba(small)
    px = [[0.0] * 3 for _ in range(w * h)]
    for y in range(h):
        fy = min(max((y + 0.5) * sh / h - 0.5, 0), sh - 1)
        y0 = int(fy); y1 = min(y0 + 1, sh - 1); wy = fy - y0
        for x in range(w):
            fx = min(max((x + 0.5) * sw / w - 0.5, 0), sw - 1)
            x0 = int(fx); x1 = min(x0 + 1, sw - 1); wx = fx - x0
            for c in range(3):
                a, b = src[(y0 * sw + x0) * 4 + c], src[(y0 * sw + x1) * 4 + c]
                d, e = src[(y1 * sw + x0) * 4 + c], src[(y1 * sw + x1) * 4 + c]
                px[y * w + x][c] = (a * (1 - wx) + b * wx) * (1 - wy) + (d * (1 - wx) + e * wx) * wy
    for _ in range(passes):
        for horizontal in (True, False):
            out = [[0.0] * 3 for _ in range(w * h)]
            for y in range(h):
                for x in range(w):
                    acc, n = [0.0, 0.0, 0.0], 0
                    for k in range(-radius, radius + 1):
                        xx, yy = (min(max(x + k, 0), w - 1), y) if horizontal else (x, min(max(y + k, 0), h - 1))
                        q = px[yy * w + xx]
                        acc[0] += q[0]; acc[1] += q[1]; acc[2] += q[2]; n += 1
                    out[y * w + x] = [v / n for v in acc]
            px = out
    return w, h, bytes(v for p in px for v in (round(p[0]), round(p[1]), round(p[2]), 255))


bw, bh, bdata = blurred(WALLPAPER, 40, 22, 240, 135)
h.append(f"static const VbImage vb_background = {{{put(bdata)}, {bw}, {bh}}};")

h.append("")
h.append(f"#define VB_ART_SIZE {len(blob)}")
open(OUT_H, "w").write("\n".join(h) + "\n")
open(OUT_BIN, "wb").write(bytes(blob))
print(f"{OUT_H}, {OUT_BIN}: {len(blob)} bytes")
