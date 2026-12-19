// The kernel panic screen (os/debian/kernel/panic/drm_panic_velocity.c), drawn here as the kernel would
// draw it, into a picture: no kernel to build, no panic to cause. tools/panic/preview.sh builds and runs it.
//
//   preview OUT.ppm WIDTH HEIGHT [LANG [REASON [UPTIME_SECONDS]]]
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint32_t u32;
typedef unsigned long long u64;

// what drm_panic.c and the kernel give it
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min_t(t, a, b) min((t)(a), (t)(b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define module_param_string(name, var, size, perm)
#define MODULE_PARM_DESC(name, desc)
#define NSEC_PER_SEC 1000000000ULL
#define NSEC_PER_MSEC 1000000ULL
#define do_div(n, base) ({ u32 r_ = (u32)((n) % (base)); (n) /= (base); r_; })

struct drm_rect { int x1, y1, x2, y2; };
#define DRM_RECT_INIT(x, y, w, h) ((struct drm_rect){ .x1 = (x), .y1 = (y), .x2 = (x) + (w), .y2 = (y) + (h) })
struct drm_format_info { u32 format; };
struct drm_scanout_buffer { const struct drm_format_info *format; unsigned int width, height; };
struct drm_panic_line { u32 len; const char *txt; };

static u8* fb;
static unsigned int fbw, fbh;
static bool tooSmall;

static void drm_panic_fill(struct drm_scanout_buffer* sb, struct drm_rect* r, u32 color) {
    (void)sb;
    if (r->x1 < 0 || r->y1 < 0 || r->x2 > (int)fbw || r->y2 > (int)fbh || r->x1 >= r->x2 || r->y1 >= r->y2) {
        fprintf(stderr, "preview: a fill off the screen: %d,%d %d,%d\n", r->x1, r->y1, r->x2, r->y2);
        exit(1);
    }
    for (int y = r->y1; y < r->y2; y++)
        for (int x = r->x1; x < r->x2; x++) {
            u8* p = fb + ((size_t)y * fbw + x) * 3;
            p[0] = color >> 16; p[1] = color >> 8; p[2] = color;
        }
}
static u32 drm_draw_color_from_xrgb8888(u32 color, u32 format) { (void)format; return color; }
static void draw_panic_screen_user(struct drm_scanout_buffer* sb) { (void)sb; tooSmall = true; }
static struct drm_panic_line panic_msg[] = {{0, NULL}, {0, NULL}};
static const size_t panic_msg_lines = ARRAY_SIZE(panic_msg);

struct new_utsname { char release[65], machine[65]; };
static struct new_utsname uts = {"7.3.9-velocity", "x86_64"};
#define init_utsname() (&uts)
struct task_struct { char comm[16]; int pid; };
static struct task_struct curTask = {"swapper/0", 1};
#define current (&curTask)
#define task_pid_nr(t) ((t)->pid)
#define raw_smp_processor_id() 3
static u64 clockNs = 2393420000ULL;
static u64 local_clock(void) { return clockNs; }

#include "drm_panic_velocity.c"

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: preview OUT.ppm WIDTH HEIGHT [LANG [REASON [UPTIME_SECONDS]]]\n");
        return 2;
    }
    fbw = atoi(argv[2]);
    fbh = atoi(argv[3]);
    if (argc > 4) snprintf(panic_lang, sizeof panic_lang, "%s", argv[4]);
    const char* reason = argc > 5 ? argv[5] : "VFS: Unable to mount root fs on unknown-block(0,0)";
    panic_msg[1].txt = reason;
    panic_msg[1].len = strlen(reason);
    if (argc > 6) clockNs = (u64)(atof(argv[6]) * 1e9);
    fb = calloc((size_t)fbw * fbh, 3);
    struct drm_format_info fmt = {0};
    struct drm_scanout_buffer sb = {&fmt, fbw, fbh};
    draw_panic_screen_velocity(&sb);
    if (tooSmall) {
        fprintf(stderr, "preview: %ux%u is too small: the kernel draws its \"user\" screen\n", fbw, fbh);
        return 3;
    }
    FILE* f = fopen(argv[1], "wb");
    if (!f) { perror(argv[1]); return 1; }
    fprintf(f, "P6\n%u %u\n255\n", fbw, fbh);
    fwrite(fb, 3, (size_t)fbw * fbh, f);
    fclose(f);
    return 0;
}
