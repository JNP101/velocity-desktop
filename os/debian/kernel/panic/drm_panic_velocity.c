// SPDX-License-Identifier: GPL-2.0 or MIT
/*
 * Velocity OS's panic screen: drm.panic_screen=velocity (CONFIG_DRM_PANIC_SCREEN="velocity").
 *
 * The design (1920 x 1080, scaled to the screen): the Velocity OS lockup, "SYSTEM STOPPED", what happened
 * and what comes next in plain words, the same once more in the system's language (drm.panic_lang: en, th,
 * vi, zh or ja; /usr/lib/velocityos/velocity-panic-language sets it from the system's locale), then the
 * kernel's own words: why it stopped, its version, the task, how long it had been running.
 *
 * Everything but the kernel's words is drawn ahead of time (tools/panic/bake.py: Inter, Google Sans,
 * Noto Sans CJK, unhinted, Inter in the desktop's optical sizes), smoothed in 16 levels, at 2/3 and 1 times
 * the design: doubled or tripled here for bigger screens. The kernel's words are set from Inter's ASCII
 * characters, drawn ahead of time at four positions within a pixel, with Inter's kerning. Every
 * colour is blended with the background here, which is the one colour under everything. Nothing is
 * allocated, nothing waits: drawing is filling runs of pixels, which drm_panic_fill() does on any of the
 * buffers drm_panic can draw on. A screen too small for the design (under 800 x 600) gets the
 * "user" screen instead.
 *
 * Not built on its own: drm_panic.c includes it (os/debian/kernel/panic/drm_panic.patch), for its
 * drm_panic_fill() and the panic's description.
 */

#include <linux/moduleparam.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/smp.h>
#include <linux/string.h>

#include "drm_panic_velocity_art.h"

static char panic_lang[8] = "en";
module_param_string(panic_lang, panic_lang, sizeof(panic_lang), 0644);
MODULE_PARM_DESC(panic_lang, "the language of the velocity panic screen's second message: en, th, vi, zh or ja");

#define VP_BG		0x0e1015
#define VP_FG		0xeef1f6
#define VP_MUTED	0x8e97aa
#define VP_ACCENT	0xff7a59
#define VP_RULE		0x252935

enum { VP_INK_FG, VP_INK_MUTED, VP_INK_ACCENT, VP_NINKS };

/* the design, in its 1920 x 1080 pixels: where each thing goes (text: the left of its baseline) */
#define VP_W		1920
#define VP_H		1080
#define VP_LEFT		168	/* the left margin */
#define VP_VALUE_X	300	/* the kernel's words, right of their labels */
#define VP_RULE_Y	728
#define VP_RULE_W	1040
#define VP_RULE_H	2
#define VP_TOP		116	/* the content: from the logo's top... */
#define VP_BOTTOM	990	/* ...to under the last line */
#define VP_MARGIN	8	/* the least room around it, in the screen's pixels */

static const struct { u8 img, ink; u16 x, y; } vp_layout[] = {
	{ VP_LOGO, VP_INK_FG, VP_LEFT, VP_TOP },
	{ VP_EYEBROW, VP_INK_ACCENT, VP_LEFT, 338 },
	{ VP_TITLE1, VP_INK_FG, VP_LEFT, 420 },
	{ VP_TITLE2, VP_INK_FG, VP_LEFT, 502 },
	{ VP_BODY1, VP_INK_MUTED, VP_LEFT, 578 },
	{ VP_BODY2, VP_INK_MUTED, VP_LEFT, 622 },
	{ VP_REASON, VP_INK_MUTED, VP_LEFT, 786 },
	{ VP_KERNEL, VP_INK_MUTED, VP_LEFT, 830 },
	{ VP_TASK, VP_INK_MUTED, VP_LEFT, 874 },
	{ VP_UPTIME, VP_INK_MUTED, VP_LEFT, 918 },
	{ VP_FOOTER, VP_INK_MUTED, VP_LEFT, 977 },
};
#define VP_LANG_Y	676
#define VP_ROW_Y(i)	(786 + (i) * 44)

struct vp {
	struct drm_scanout_buffer *sb;
	unsigned int base;	/* vp_scales[base], drawn ahead of time... */
	int mul;		/* ...times mul */
	int x0, y0;		/* where the design's 0, 0 is on the screen */
	int clip;		/* the kernel's words stop here */
	u32 ink[VP_NINKS][16];	/* each ink's 16 levels over the background, in the buffer's format */
};

/* the design's pixels in the screen's */
static int vp_px(const struct vp *v, int d)
{
	int num = vp_scales[v->base].num * v->mul, den = vp_scales[v->base].den;

	return (d * num + den / 2) / den;
}

static void vp_fill(struct vp *v, int x, int y, int w, int h, u32 color)
{
	struct drm_rect r;

	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	w = min(w, (int)v->sb->width - x);
	h = min(h, (int)v->sb->height - y);
	if (w <= 0 || h <= 0)
		return;
	r = DRM_RECT_INIT(x, y, w, h);
	drm_panic_fill(v->sb, &r, color);
}

/*
 * An image drawn ahead of time (see tools/panic/bake.py's rle()), w x h at its own scale, its top left at
 * x, y on the screen, mul times bigger; nothing right of clip.
 */
static void vp_draw(struct vp *v, const u8 *rle, int w, int h, int x, int y, const u32 *ink, int clip)
{
	int px = 0, py = 0;

	while (py < h) {
		u8 b = *rle++;
		int level, n;

		if (b < 0x40) {
			level = 0;
			n = b + 1;
		} else if (b < 0x80) {
			level = 15;
			n = b - 0x40 + 1;
		} else {
			level = (b - 0x80) / 8 + 1;
			n = (b - 0x80) % 8 + 1;
		}
		while (n > 0 && py < h) {
			int k = min(n, w - px);

			if (level) {
				int x1 = x + px * v->mul;
				int len = min(k * v->mul, clip - x1);

				vp_fill(v, x1, y + py * v->mul, len, v->mul, ink[level]);
			}
			px += k;
			n -= k;
			if (px == w) {
				px = 0;
				py++;
			}
		}
	}
}

static void vp_draw_img(struct vp *v, unsigned int i, int x, int y, unsigned int ink)
{
	const struct vp_img *im = &vp_img[v->base][i];

	vp_draw(v, vp_art + im->off, im->w, im->h, x + im->dx * v->mul, y + im->dy * v->mul,
		v->ink[ink], v->sb->width);
}

/* a character of the kernel's words: ' ' to '~', anything else a '?' */
static char vp_char(char c)
{
	return c < ' ' || c > '~' ? '?' : c;
}

/* Inter's kerning for a pair, in 1/16 of a pixel at the scale drawn ahead of time */
static int vp_kerning(const struct vp *v, char a, char b)
{
	int lo = vp_kern_start[v->base], hi = vp_kern_start[v->base + 1] - 1;

	a = vp_char(a);
	b = vp_char(b);
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		const struct vp_kern *k = &vp_kern[mid];
		int d = k->a != (u8)a ? k->a - (u8)a : k->b - (u8)b;

		if (!d)
			return k->k;
		if (d < 0)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return 0;
}

/* how far the pen goes after the i-th of len characters: its advance and the kerning with the next */
static int vp_step(const struct vp *v, const char *s, size_t i, size_t len)
{
	return vp_adv[v->base][vp_char(s[i]) - ' '] + (i + 1 < len ? vp_kerning(v, s[i], s[i + 1]) : 0);
}

/* the width of len characters of the kernel's words, in 1/16 of a pixel at the scale drawn ahead of time */
static int vp_measure(const struct vp *v, const char *s, size_t len)
{
	int w = 0;
	size_t i;

	for (i = 0; i < len; i++)
		w += vp_step(v, s, i, len);
	return w;
}

/*
 * The kernel's words, from x on the baseline y, ending in "..." when they don't fit before v->clip: set as
 * the desktop sets text, each character a quarter of a pixel from where its advances and kerning put it
 */
static void vp_draw_value(struct vp *v, const char *s, int x, int y)
{
	static char line[200];
	size_t len = min_t(size_t, strlen(s), sizeof(line) - 4), i;
	int room = (v->clip - x) * 16 / v->mul;
	int dots = vp_measure(v, "...", 3);
	int pen = 0;

	memcpy(line, s, len);
	line[len] = 0;
	if (vp_measure(v, line, len) > room) {
		while (len && vp_measure(v, line, len) + dots > room)
			len--;
		memcpy(line + len, "...", 4);
		len += 3;
	}
	for (i = 0; i < len; i++) {
		int q = (pen * VP_PHASES + 8) >> 4;	/* in 1/VP_PHASES px */
		const struct vp_glyph *g = &vp_glyph[v->base][vp_char(line[i]) - ' '][q % VP_PHASES];
		int gx = x + q / VP_PHASES * v->mul;

		if (g->w)
			vp_draw(v, vp_art + g->off, g->w, g->h, gx + g->dx * v->mul, y + g->dy * v->mul,
				v->ink[VP_INK_FG], v->clip);
		pen += vp_step(v, line, i, len);
	}
}

static u32 vp_mix(u32 bg, u32 fg, unsigned int level)
{
	u32 out = 0;
	int shift;

	for (shift = 0; shift <= 16; shift += 8) {
		int b = (bg >> shift) & 0xff, f = (fg >> shift) & 0xff;

		out |= (u32)((b * (15 - level) + f * level + 7) / 15) << shift;
	}
	return out;
}

/*
 * The biggest scale whose 1920 x 1080 fits the screen; else (an unusual shape: 4:3, 5:4...) the biggest
 * whose content fits. false if none.
 */
static bool vp_choose(struct vp *v)
{
	/* (base, mul), smallest first: 2/3, 1, 4/3, 2, 3 */
	static const u8 cand[][2] = { { 0, 1 }, { 1, 1 }, { 0, 2 }, { 1, 2 }, { 1, 3 } };
	int W = v->sb->width, H = v->sb->height;
	int pass, i;

	for (pass = 0; pass < 2; pass++) {
		for (i = ARRAY_SIZE(cand) - 1; i >= 0; i--) {
			v->base = cand[i][0];
			v->mul = cand[i][1];
			if (pass == 0 && vp_px(v, VP_W) <= W && vp_px(v, VP_H) <= H)
				return true;
			if (pass == 1 && vp_px(v, VP_RULE_W) + 2 * VP_MARGIN <= W &&
			    vp_px(v, VP_BOTTOM - VP_TOP) + 2 * VP_MARGIN <= H)
				return true;
		}
	}
	return false;
}

static const char *vp_description(void)
{
	static char desc[160];
	const struct drm_panic_line *line = &panic_msg[panic_msg_lines - 1];
	size_t len = min_t(size_t, line->len, sizeof(desc) - 1);

	if (!line->txt || !len)
		return "Unknown";
	memcpy(desc, line->txt, len);
	desc[len] = 0;
	return desc;
}

static void vp_uptime(char *buf, size_t size)
{
	u64 ns = local_clock();
	u32 ms = do_div(ns, NSEC_PER_SEC) / NSEC_PER_MSEC;
	u64 s = ns;

	if (s < 60)
		snprintf(buf, size, "%llu.%03u s", s, ms);
	else if (s < 3600)
		snprintf(buf, size, "%llu min %llu s", s / 60, s % 60);
	else if (s < 86400)
		snprintf(buf, size, "%llu h %llu min", s / 3600, s / 60 % 60);
	else
		snprintf(buf, size, "%llu d %llu h", s / 86400, s / 3600 % 24);
}

static void draw_panic_screen_velocity(struct drm_scanout_buffer *sb)
{
	static const u32 inks[VP_NINKS] = { VP_FG, VP_MUTED, VP_ACCENT };
	struct vp v = { .sb = sb };
	char kernel[136], task[64], uptime[32];
	unsigned int i, l, lang = VP_NIMG;
	int left;

	if (!vp_choose(&v)) {
		draw_panic_screen_user(sb);
		return;
	}
	for (i = 0; i < VP_NINKS; i++)
		for (l = 0; l < 16; l++)
			v.ink[i][l] = drm_draw_color_from_xrgb8888(vp_mix(VP_BG, inks[i], l), sb->format->format);

	/* the design in the middle of the screen; on a screen it doesn't fit, its content */
	v.x0 = ((int)sb->width - vp_px(&v, VP_W)) / 2;
	v.y0 = ((int)sb->height - vp_px(&v, VP_H)) / 2;
	v.x0 = max(v.x0, VP_MARGIN - vp_px(&v, VP_LEFT));
	v.y0 = max(v.y0, VP_MARGIN - vp_px(&v, VP_TOP));
	v.y0 = min(v.y0, (int)sb->height - VP_MARGIN - vp_px(&v, VP_BOTTOM));
	v.clip = (int)sb->width - (v.x0 + vp_px(&v, VP_LEFT));	/* as far from the right as from the left */

	vp_fill(&v, 0, 0, sb->width, sb->height, drm_draw_color_from_xrgb8888(VP_BG, sb->format->format));

	for (i = 0; i < ARRAY_SIZE(vp_layout); i++)
		vp_draw_img(&v, vp_layout[i].img, v.x0 + vp_px(&v, vp_layout[i].x), v.y0 + vp_px(&v, vp_layout[i].y),
			    vp_layout[i].ink);

	if (!strncmp(panic_lang, "th", 2))
		lang = VP_LANG_TH;
	else if (!strncmp(panic_lang, "vi", 2))
		lang = VP_LANG_VI;
	else if (!strncmp(panic_lang, "zh", 2))
		lang = VP_LANG_ZH;
	else if (!strncmp(panic_lang, "ja", 2))
		lang = VP_LANG_JA;
	if (lang != VP_NIMG)
		vp_draw_img(&v, lang, v.x0 + vp_px(&v, VP_LEFT), v.y0 + vp_px(&v, VP_LANG_Y), VP_INK_MUTED);

	left = v.x0 + vp_px(&v, VP_LEFT);
	vp_fill(&v, left, v.y0 + vp_px(&v, VP_RULE_Y), vp_px(&v, VP_RULE_W), max(1, vp_px(&v, VP_RULE_H)),
		drm_draw_color_from_xrgb8888(VP_RULE, sb->format->format));

	snprintf(kernel, sizeof(kernel), "%s (%s)", init_utsname()->release, init_utsname()->machine);
	snprintf(task, sizeof(task), "%s, PID %d, CPU %d", current->comm, task_pid_nr(current),
		 raw_smp_processor_id());
	vp_uptime(uptime, sizeof(uptime));
	left = v.x0 + vp_px(&v, VP_VALUE_X);
	vp_draw_value(&v, vp_description(), left, v.y0 + vp_px(&v, VP_ROW_Y(0)));
	vp_draw_value(&v, kernel, left, v.y0 + vp_px(&v, VP_ROW_Y(1)));
	vp_draw_value(&v, task, left, v.y0 + vp_px(&v, VP_ROW_Y(2)));
	vp_draw_value(&v, uptime, left, v.y0 + vp_px(&v, VP_ROW_Y(3)));
}
