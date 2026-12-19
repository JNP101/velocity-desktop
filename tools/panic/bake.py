#!/usr/bin/env python3
# Velocity OS's kernel panic screen (drm.panic_screen=velocity, os/debian/kernel/panic): its logo and words,
# drawn here ahead of time, because a kernel that has panicked has no font engine. In the system's fonts
# (Inter; Google Sans for Thai; Noto Sans CJK for Chinese and Japanese), smoothed (16 levels, which the
# kernel blends with the background itself), at 2/3 and 1 times the 1920 x 1080 design (the kernel doubles
# or triples them on bigger screens). The kernel's own words (why it stopped, its version, the task) are set
# at panic time from Inter's ASCII characters, drawn here too.
#
#   tools/panic/bake.py        writes os/debian/kernel/panic/drm_panic_velocity_art.h (commit it: the
#                              kernel build doesn't run this)
#
# Needs cairo, Pango, PyGObject with GdkPixbuf (and its SVG loader), and Noto Sans CJK (fonts-noto-cjk);
# Inter and Google Sans come from data/fonts.
import os, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT = os.path.join(ROOT, "os/debian/kernel/panic/drm_panic_velocity_art.h")
LOGO = os.path.join(ROOT, "art/brand/velocity-os/svg/velocity-lockup-horizontal-white.svg")

# the system's fonts, the repository's first (data/fonts: Inter, Google Sans), whatever is installed
conf = tempfile.NamedTemporaryFile("w", suffix=".conf", delete=False)
conf.write(f'<?xml version="1.0"?><!DOCTYPE fontconfig SYSTEM "fonts.dtd"><fontconfig>'
           f'<dir>{os.path.join(ROOT, "data/fonts")}</dir><include ignore_missing="yes">/etc/fonts/fonts.conf</include>'
           f'</fontconfig>')
conf.close()
os.environ["FONTCONFIG_FILE"] = conf.name

import ctypes, gi
gi.require_version("GdkPixbuf", "2.0")
from gi.repository import GdkPixbuf

# cairo and Pango straight from their libraries (PyGObject's cairo bridge isn't always installed)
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
    (pango, "pango_attr_list_new", P, []), (pango, "pango_attr_list_insert", None, [P, P]),
    (pango, "pango_attr_list_unref", None, [P]),
    (pango, "pango_attr_letter_spacing_new", P, [I]), (pango, "pango_layout_set_attributes", None, [P, P]),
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


class Surface:
    def __init__(self, w, h):
        self.w, self.h = max(1, w), max(1, h)
        self.s = cairo.cairo_image_surface_create(A8, self.w, self.h)
        self.cr = cairo.cairo_create(self.s)

    def levels(self):
        """rows of 0..15 levels"""
        cairo.cairo_surface_flush(self.s)
        stride = cairo.cairo_image_surface_get_stride(self.s)
        data = ctypes.string_at(cairo.cairo_image_surface_get_data(self.s), stride * self.h)
        return [[(data[y * stride + x] * 15 + 127) // 255 for x in range(self.w)] for y in range(self.h)]

    def free(self):
        cairo.cairo_destroy(self.cr)
        cairo.cairo_surface_destroy(self.s)

# (numerator, denominator) of the 1920 x 1080 design; the kernel doubles or triples them for bigger screens
SCALES = [(2, 3), (1, 1)]

# what is drawn, in the order of drm_panic_velocity.c's VP_* (text: family, weight, size in px at 1x,
# letter spacing in px at 1x)
SANS, THAI, SC, JP = "Inter", "Google Sans", "Noto Sans CJK SC", "Noto Sans CJK JP"
ITEMS = [
    ("LOGO", None),
    ("EYEBROW", ("SYSTEM STOPPED", SANS, 600, 20, 3)),
    ("TITLE1", ("Velocity OS ran into a problem", SANS, 500, 66, 0)),
    ("TITLE2", ("and had to stop.", SANS, 500, 66, 0)),
    ("BODY1", ("Unsaved work may be lost. The computer will", SANS, 400, 30, 0)),
    ("BODY2", ("restart on its own in a moment.", SANS, 400, 30, 0)),
    ("REASON", ("Reason", SANS, 500, 22, 0)),
    ("KERNEL", ("Kernel", SANS, 500, 22, 0)),
    ("TASK", ("Task", SANS, 500, 22, 0)),
    ("UPTIME", ("Uptime", SANS, 500, 22, 0)),
    ("FOOTER", ("If it doesn't restart, hold the power button for 5 seconds.", SANS, 400, 22, 0)),
    # the same in the system's language, under the English (drm.panic_lang)
    ("LANG_TH", ("ระบบเกิดปัญหาและต้องหยุดทำงาน เครื่องจะเริ่มต้นใหม่เองในไม่ช้า", THAI, 400, 26, 0)),
    ("LANG_VI", ("Hệ thống gặp sự cố và phải dừng lại. Máy tính sẽ tự khởi động lại trong giây lát.",
                 SANS, 400, 26, 0)),
    ("LANG_ZH", ("系统遇到问题，必须停止运行。电脑将很快自动重新启动。", SC, 400, 26, 0)),
    ("LANG_JA", ("問題が発生したため、システムを停止しました。まもなく自動的に再起動します。", JP, 400, 26, 0)),
]
LOGO_H = 48               # the lockup's height at 1x
VALUE = (SANS, 400, 24)   # the kernel's words (ASCII, set at panic time)
PHASES = 4                # ...each character drawn at 0, 1/4, 1/2 and 3/4 of a pixel (as the desktop places text)


def opsz(family, px):
    """Inter as the desktop sets it (src/text/text.cpp): its text cut (opsz 14), its display cut (32) from 20 px"""
    return (b"opsz=32" if px >= 20 else b"opsz=14") if family == SANS else None


FONTOPTS = cairo.cairo_font_options_create()
cairo.cairo_font_options_set_antialias(FONTOPTS, ANTIALIAS_GRAY)
cairo.cairo_font_options_set_hint_style(FONTOPTS, HINT_STYLE_NONE)
cairo.cairo_font_options_set_hint_metrics(FONTOPTS, HINT_METRICS_OFF)
SCRATCH = Surface(1, 1)


class Layout:
    def __init__(self, text, family, weight, px, spacing, cr=None):
        self.l = pangocairo.pango_cairo_create_layout(cr or SCRATCH.cr)
        pangocairo.pango_cairo_context_set_font_options(pango.pango_layout_get_context(self.l), FONTOPTS)
        pango.pango_layout_context_changed(self.l)
        d = pango.pango_font_description_new()
        pango.pango_font_description_set_family(d, family.encode())
        pango.pango_font_description_set_weight(d, weight)
        pango.pango_font_description_set_absolute_size(d, px * PANGO_SCALE)
        if opsz(family, px):
            pango.pango_font_description_set_variations(d, opsz(family, px))
        pango.pango_layout_set_font_description(self.l, d)
        pango.pango_font_description_free(d)
        attrs = pango.pango_attr_list_new()
        if spacing:
            pango.pango_attr_list_insert(attrs, pango.pango_attr_letter_spacing_new(int(spacing * PANGO_SCALE)))
        pango.pango_layout_set_attributes(self.l, attrs)
        pango.pango_attr_list_unref(attrs)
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


def crop(rows):
    """rows of levels -> cropped to the ink: (w, h, x, y, levels)"""
    ys = [y for y in range(len(rows)) if any(rows[y])]
    if not ys:
        return 0, 0, 0, 0, []
    xs = [x for x in range(len(rows[0])) if any(rows[y][x] for y in ys)]
    x0, x1, y0, y1 = xs[0], xs[-1] + 1, ys[0], ys[-1] + 1
    return x1 - x0, y1 - y0, x0, y0, [r[x0:x1] for r in rows[y0:y1]]


def text_image(text, family, weight, px, spacing, phase=0.0):
    """the text, its origin at the left of its baseline (phase: that much of a pixel right of it):
    (w, h, dx, dy, levels)"""
    probe = Layout(text, family, weight, px, spacing)
    ink, _ = probe.extents()
    base = probe.baseline()
    probe.free()
    pad = 2
    surf = Surface(ink.width + 2 * pad + 1, ink.height + 2 * pad)
    lay = Layout(text, family, weight, px, spacing, surf.cr)
    cairo.cairo_move_to(surf.cr, pad - ink.x + phase, pad - ink.y)
    pangocairo.pango_cairo_show_layout(surf.cr, lay.l)
    rows = surf.levels()
    lay.free()
    surf.free()
    w, h, x, y, lv = crop(rows)
    return w, h, x + ink.x - pad, round(y + ink.y - pad - base), lv


def width(text, family, weight, px):
    """its advance, in px"""
    lay = Layout(text, family, weight, px, 0)
    _, logical = lay.extents(pixel=False)
    lay.free()
    return logical.width / PANGO_SCALE


def logo_image(height):
    """the lockup (white: its alpha is all), its origin at its top left"""
    pb = GdkPixbuf.Pixbuf.new_from_file_at_scale(LOGO, -1, height, True)
    assert pb.get_has_alpha() and pb.get_n_channels() == 4
    w, h, stride, px = pb.get_width(), pb.get_height(), pb.get_rowstride(), pb.get_pixels()
    rows = [[(px[y * stride + x * 4 + 3] * 15 + 127) // 255 for x in range(w)] for y in range(h)]
    return crop(rows)


def rle(levels):
    """row after row, a byte a run: 0x00-0x3f 1 to 64 pixels of nothing, 0x40-0x7f 1 to 64 of ink,
    0x80 + (level - 1) * 8 + (length - 1) 1 to 8 of level 1 to 14 (out of 15)"""
    out, flat = bytearray(), [v for row in levels for v in row]
    i = 0
    while i < len(flat):
        v, n = flat[i], 1
        most = 64 if v in (0, 15) else 8
        while i + n < len(flat) and flat[i + n] == v and n < most:
            n += 1
        out.append((n - 1) if v == 0 else 0x40 + (n - 1) if v == 15 else 0x80 + (v - 1) * 8 + (n - 1))
        i += n
    return out


def main():
    blob = bytearray()
    images, glyphs, advances, kerns, kstart = [], [], [], [], []
    for num, den in SCALES:
        row = []
        for name, t in ITEMS:
            if t is None:
                w, h, dx, dy, lv = logo_image(round(LOGO_H * num / den))
            else:
                text, fam, wt, px, sp = t
                w, h, dx, dy, lv = text_image(text, fam, wt, px * num / den, sp * num / den)
            assert w < 65536 and h < 65536 and -32768 <= dx < 32768 and -32768 <= dy < 32768, name
            row.append((w, h, dx, dy, len(blob)))
            blob += rle(lv)
        images.append(row)
        fam, wt, px = VALUE
        size = px * num / den
        grow, arow = [], []
        for c in range(32, 127):
            adv = width(chr(c), fam, wt, size)
            assert adv < 65536, chr(c)
            arow.append(round(adv * 16))                        # 1/16 px
            for ph in range(PHASES):
                if c == 32:
                    grow.append((0, 0, 0, 0, 0))
                    continue
                w, h, dx, dy, lv = text_image(chr(c), fam, wt, size, 0, ph / PHASES)
                assert w < 256 and h < 256 and -128 <= dx < 128 and -128 <= dy < 128, chr(c)
                grow.append((w, h, dx, dy, len(blob)))
                blob += rle(lv)
        glyphs.append(grow)
        advances.append(arow)
        # Inter's kerning: what a pair is set closer (or wider) than its two characters alone
        k0 = len(kerns)
        for a in range(33, 127):
            for b in range(33, 127):
                k = round((width(chr(a) + chr(b), fam, wt, size) - width(chr(a), fam, wt, size)
                           - width(chr(b), fam, wt, size)) * 16)
                if k:
                    assert -128 <= k < 128
                    kerns.append((a, b, k))
        kstart.append(k0)
    kstart.append(len(kerns))

    o = ["/* SPDX-License-Identifier: GPL-2.0 or MIT */",
         "/* Generated by tools/panic/bake.py: don't edit. Velocity OS's panic screen, drawn ahead of time:",
         " * see drm_panic_velocity.c. Inter, Google Sans: SIL Open Font License 1.1; Noto Sans CJK: the same. */",
         "", "#define VP_NSCALES %d" % len(SCALES),
         "static const struct { u8 num, den; } vp_scales[VP_NSCALES] = {",
         "\t" + ", ".join("{ %d, %d }" % s for s in SCALES), "};", "",
         "enum {"]
    o += ["\tVP_%s," % name for name, _ in ITEMS]
    o += ["\tVP_NIMG", "};", "",
          "struct vp_img { u16 w, h; s16 dx, dy; u32 off; };",
          "static const struct vp_img vp_img[VP_NSCALES][VP_NIMG] = {"]
    for row in images:
        o.append("\t{")
        for (w, h, dx, dy, off), (name, _) in zip(row, ITEMS):
            o.append("\t\t[VP_%s] = { %d, %d, %d, %d, %d }," % (name, w, h, dx, dy, off))
        o.append("\t},")
    o += ["};", "",
          "/* the kernel's words: Inter's ASCII (' ' to '~'), each at VP_PHASES positions within a pixel */",
          "#define VP_PHASES %d" % PHASES,
          "struct vp_glyph { u8 w, h; s8 dx, dy; u32 off; };",
          "static const struct vp_glyph vp_glyph[VP_NSCALES][95][VP_PHASES] = {"]
    for grow in glyphs:
        o.append("\t{")
        for i in range(0, len(grow), PHASES):
            o.append("\t\t{ " + " ".join("{ %d, %d, %d, %d, %d }," % g for g in grow[i:i + PHASES]) + " },")
        o.append("\t},")
    o += ["};", "", "/* their advances, in 1/16 px */",
          "static const u16 vp_adv[VP_NSCALES][95] = {"]
    for arow in advances:
        o.append("\t{")
        for i in range(0, 95, 16):
            o.append("\t\t" + " ".join("%d," % a for a in arow[i:i + 16]))
        o.append("\t},")
    o += ["};", "",
          "/* kerning: pairs (in order) set closer or wider, in 1/16 px; a scale's from vp_kern_start[scale] */",
          "struct vp_kern { u8 a, b; s8 k; };",
          "static const u16 vp_kern_start[VP_NSCALES + 1] = { %s };" % ", ".join(map(str, kstart)),
          "static const struct vp_kern vp_kern[%d] = {" % len(kerns)]
    for i in range(0, len(kerns), 8):
        o.append("\t" + " ".join("{ %d, %d, %d }," % k for k in kerns[i:i + 8]))
    o += ["};", "", "static const u8 vp_art[%d] = {" % len(blob)]
    for i in range(0, len(blob), 16):
        o.append("\t" + " ".join("0x%02x," % b for b in blob[i:i + 16]))
    o += ["};", ""]
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w") as f:
        f.write("\n".join(o))
    print(f"{os.path.relpath(OUT, ROOT)}: {len(blob)} bytes of images", file=sys.stderr)
    os.unlink(conf.name)


main()
