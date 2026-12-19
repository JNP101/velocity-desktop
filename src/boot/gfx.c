// Velocity Boot: drawing, into a buffer the screen's size (whole numbers only: no floating point in here),
// then onto the screen through the firmware's Graphics Output (Blt, whatever its pixels are).
#include "boot.h"
#include "art.h"

int gfx_open(Screen *sc) {
    SetMem(sc, sizeof *sc, 0);
    if (LibLocateProtocol(&GraphicsOutputProtocol, (void **)&sc->gop) != EFI_SUCCESS || !sc->gop) return -1;
    sc->w = sc->gop->Mode->Info->HorizontalResolution;
    sc->h = sc->gop->Mode->Info->VerticalResolution;
    if (sc->w <= 0 || sc->h <= 0) return -1;
    sc->s = sc->h >= 1600 ? 2 : 1;
    sc->px = AllocatePool((UINTN)sc->w * sc->h * 4);
    sc->bg = AllocatePool((UINTN)sc->w * sc->h * 4);
    return sc->px && sc->bg ? 0 : -1;
}

void gfx_show(Screen *sc) {
    sc->gop->Blt(sc->gop, (EFI_GRAPHICS_OUTPUT_BLT_PIXEL *)sc->px, EfiBltBufferToVideo, 0, 0, 0, 0, sc->w, sc->h, 0);
}

void gfx_black(Screen *sc) {
    SetMem(sc->px, (UINTN)sc->w * sc->h * 4, 0);
}

static inline UINT32 blend(UINT32 d, UINT32 rgb, int a) {   // a: 0..255
    UINT32 dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
    UINT32 r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
    dr = (r * a + dr * (255 - a) + 127) / 255;
    dg = (g * a + dg * (255 - a) + 127) / 255;
    db = (b * a + db * (255 - a) + 127) / 255;
    return (dr << 16) | (dg << 8) | db;
}
static inline void plot(Screen *sc, int x, int y, UINT32 rgb, int a) {
    if (x < 0 || y < 0 || x >= sc->w || y >= sc->h || a <= 0) return;
    UINT32 *p = &sc->px[(UINTN)y * sc->w + x];
    *p = a >= 255 ? rgb : blend(*p, rgb, a);
}

// the desktop picture (already blurred, small), stretched smoothly to cover the screen, then dimmed
void gfx_background(Screen *sc) {
    const VbImage *im = &vb_background;
    const unsigned char *src = vb_art + im->off;
    int sw = im->w, sh = im->h;
    // source pixels a screen pixel spans (16.16): the smaller ratio, so the picture covers the screen
    UINT64 kx = ((UINT64)sw << 16) / sc->w, ky = ((UINT64)sh << 16) / sc->h;
    UINT64 k = kx < ky ? kx : ky;
    INT64 ox = (((INT64)sw << 16) - (INT64)k * sc->w) / 2, oy = (((INT64)sh << 16) - (INT64)k * sc->h) / 2;
    for (int y = 0; y < sc->h; y++) {
        INT64 fy = oy + (INT64)k * y + (INT64)k / 2 - 32768;
        if (fy < 0) fy = 0;
        int y0 = (int)(fy >> 16), y1 = y0 + 1 < sh ? y0 + 1 : y0;
        UINT32 wy = (UINT32)(fy & 0xffff) >> 8;
        for (int x = 0; x < sc->w; x++) {
            INT64 fx = ox + (INT64)k * x + (INT64)k / 2 - 32768;
            if (fx < 0) fx = 0;
            int x0 = (int)(fx >> 16), x1 = x0 + 1 < sw ? x0 + 1 : x0;
            UINT32 wx = (UINT32)(fx & 0xffff) >> 8;
            UINT32 out = 0;
            for (int c = 0; c < 3; c++) {
                UINT32 a = src[(y0 * sw + x0) * 4 + c], b = src[(y0 * sw + x1) * 4 + c];
                UINT32 cc = src[(y1 * sw + x0) * 4 + c], d = src[(y1 * sw + x1) * 4 + c];
                UINT32 top = a * (256 - wx) + b * wx, bot = cc * (256 - wx) + d * wx;
                UINT32 v = (top * (256 - wy) + bot * wy) >> 16;
                v = v * 120 / 255;   // dimmed: the choices are the thing to see
                out |= v << (16 - 8 * c);
            }
            sc->bg[(UINTN)y * sc->w + x] = out;
        }
    }
    CopyMem(sc->px, sc->bg, (UINTN)sc->w * sc->h * 4);
}

// how much of pixel (i, j) (0..16: 4 x 4 samples) is inside the circle of radius r around the point (cx, cy)
// (a pixel's corner)
static int coverage(int i, int j, int cx, int cy, int r) {
    int n = 0;
    for (int v = 0; v < 4; v++)
        for (int u = 0; u < 4; u++) {
            int dx = i * 8 + u * 2 + 1 - cx * 8, dy = j * 8 + v * 2 + 1 - cy * 8;   // (in 1/8 px)
            if (dx * dx + dy * dy <= 64 * r * r) n++;
        }
    return n;
}

void gfx_fill_round(Screen *sc, int x, int y, int w, int h, int r, UINT32 rgb, int alpha) {
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int a = alpha;
            int cx = -1, cy = -1;
            if (i < r) cx = r;
            else if (i >= w - r) cx = w - r;
            if (j < r) cy = r;
            else if (j >= h - r) cy = h - r;
            if (cx >= 0 && cy >= 0) a = alpha * coverage(i, j, cx, cy, r) / 16;
            plot(sc, x + i, y + j, rgb, a);
        }
}

void gfx_circle(Screen *sc, int cx, int cy, int r, UINT32 rgb, int alpha) {
    for (int j = -r - 1; j <= r; j++)
        for (int i = -r - 1; i <= r; i++) {
            int c = coverage(i, j, 0, 0, r);
            if (c) plot(sc, cx + i, cy + j, rgb, alpha * c / 16);
        }
}

static const VbFont *font(Screen *sc, int small) {
    if (small) return sc->s == 2 ? &vb_small2 : &vb_small1;
    return sc->s == 2 ? &vb_label2 : &vb_label1;
}

int gfx_text_width(Screen *sc, int small, const char *s) {
    const VbFont *f = font(sc, small);
    int w = 0;
    for (; *s; s++)
        if (*s >= 32 && *s <= 126) w += f->glyphs[*s - 32].adv;
    return w;
}

static void coverage_map(Screen *sc, const unsigned char *a, int stride, int w, int h, int x, int y, UINT32 rgb,
                         int alpha) {
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int c = a[j * stride + i];
            if (c) plot(sc, x + i, y + j, rgb, alpha * c / 255);
        }
}

void gfx_text(Screen *sc, int small, int x, int baseline, const char *s, UINT32 rgb, int alpha) {
    const VbFont *f = font(sc, small);
    for (; *s; s++) {
        if (*s < 32 || *s > 126) continue;
        const VbGlyph *g = &f->glyphs[*s - 32];
        coverage_map(sc, vb_art + f->off + g->x, f->aw, g->w, g->h, x + g->dx, baseline + g->dy, rgb, alpha);
        x += g->adv;
    }
}

void gfx_words(Screen *sc, const VbText *t, int x, int baseline, UINT32 rgb, int alpha) {
    coverage_map(sc, vb_art + t->off, t->w, t->w, t->h, x + t->dx, baseline + t->dy, rgb, alpha);
}

// a straight-alpha RGBA picture at (x, y): whole, or halved (2 x 2 pixels averaged, by their alpha)
void gfx_image(Screen *sc, const VbImage *im, int x, int y, int half) {
    const unsigned char *p = vb_art + im->off;
    int f = half ? 2 : 1, w = im->w / f, h = im->h / f;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            UINT32 r = 0, g = 0, b = 0, a = 0;
            for (int v = 0; v < f; v++)
                for (int u = 0; u < f; u++) {
                    const unsigned char *q = p + (((j * f + v) * im->w) + i * f + u) * 4;
                    r += q[0] * q[3], g += q[1] * q[3], b += q[2] * q[3], a += q[3];
                }
            if (!a) continue;
            UINT32 rgb = ((r / a) << 16) | ((g / a) << 8) | (b / a);
            plot(sc, x + i, y + j, rgb, a / (f * f));
        }
}

// the boot splash's first picture (os/plymouth/velocityos: the watermark, at WatermarkHorizontalAlignment .5,
// WatermarkVerticalAlignment .42), so it comes up over the same one; doubled on very big screens, as
// Plymouth's scale 2 does
void gfx_handoff(Screen *sc) {
    gfx_black(sc);
    const VbImage *im = &vb_symbol;
    int f = sc->h >= 2000 ? 2 : 1, w = im->w * f, h = im->h * f;
    int x0 = (sc->w - w) / 2, y0 = (sc->h - h) * 42 / 100;
    const unsigned char *p = vb_art + im->off;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            const unsigned char *q = p + ((j / f) * im->w + i / f) * 4;
            plot(sc, x0 + i, y0 + j, ((UINT32)q[0] << 16) | ((UINT32)q[1] << 8) | q[2], q[3]);
        }
    gfx_show(sc);
}
