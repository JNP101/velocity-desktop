// Velocity Boot: the boot loader of a computer Velocity OS is installed on (the Debian edition), an EFI
// program on the EFI system partition (\EFI\velocityos\velocityboot.efi, and \EFI\BOOT\BOOTX64.EFI); and
// of the USB stick the installer starts from (\EFI\BOOT\BOOTX64.EFI: os/debian/build.sh img, main.c).
//
// It starts Velocity OS as a Mac starts macOS: nothing on the screen (the computer's logo stays up until the
// boot splash), no menu and no wait, unless keys held as the computer starts ask for something else:
//   Option (Alt) or Esc   the Startup Manager: the Systems and Recovery, to pick from (startup.c)
//   Ctrl-R or Super-R     Recovery (Command-R on a Mac)
//   Ctrl-V or Super-V     this start in debug mode: the kernel's and the services' messages, no splash
//                         (verbose mode, Command-V on a Mac)
//   Shift                 this start with safe graphics (nomodeset; Safe Mode on a Mac)
//
// What it starts, and how, is in /velocity/grubenv on the same partition, as GRUB kept it before (the same
// format: velocity-system, velocityos-install and Recovery read and change it with velocity-bootenv): see
// main.c.
// The kernels are in partitions of their own on the same disk (velocity-layout): KERN-A and KERN-B (one for
// each System), KERN-C (Recovery's), read raw and started through their EFI stub (disk.c). A computer
// installed before that layout has them on the EFI system partition, /velocity/a, /velocity/b and
// /velocity/recovery, which still start.
#pragma once

#include <efi.h>
#include <efilib.h>

#include "art_types.h"

// ---- small string helpers (ASCII)
int vb_strlen(const char *s);
int vb_streq(const char *a, const char *b);
int vb_startswith(const char *s, const char *prefix);
void vb_strlcpy(char *dst, const char *src, int size);
void vb_strlcat(char *dst, const char *src, int size);

// ---- /velocity/grubenv (env.c)
int env_load(EFI_FILE_HANDLE root);       // 0: read
const char *env_get(const char *key);     // "" when not there
void env_set(const char *key, const char *value);   // "" takes it out
int env_save(void);                       // 0: written (only when something changed)

// ---- the disk it started from (disk.c): its GPT's partitions by name, and Linux from a KERN partition
typedef struct {
    char name[36];
    UINT8 guid[16];          // the partition's own GUID (Linux's PARTUUID)
    UINT64 first, last;      // blocks
} VbPart;
int disk_open(EFI_HANDLE esp);            // 0: its GPT was read
const VbPart *disk_part(const char *name);   // NULL when there's none of that name
void disk_partuuid(const VbPart *p, char out[37]);
int kern_valid(const VbPart *p);          // something to start in it (velocity-kernimg)
EFI_STATUS kern_start(EFI_HANDLE self, const VbPart *p, CHAR16 *opts, UINTN opts_size);   // only returns on failure

// ---- the screen (gfx.c): drawn into a buffer of the screen's size, then put on it whole
typedef struct {
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
    UINT32 *px;      // 0x00RRGGBB, w * h
    UINT32 *bg;      // the background, kept
    int w, h;
    int s;           // 1, or 2 on screens from 1600 px high
} Screen;
int gfx_open(Screen *sc);                 // 0: there is a graphics screen
void gfx_background(Screen *sc);          // the desktop picture, blurred and dimmed, into px (bg kept)
void gfx_show(Screen *sc);
void gfx_black(Screen *sc);
void gfx_fill_round(Screen *sc, int x, int y, int w, int h, int r, UINT32 rgb, int alpha);
void gfx_circle(Screen *sc, int cx, int cy, int r, UINT32 rgb, int alpha);
int gfx_text_width(Screen *sc, int small, const char *s);
void gfx_text(Screen *sc, int small, int x, int baseline, const char *s, UINT32 rgb, int alpha);
void gfx_words(Screen *sc, const VbText *t, int x, int baseline, UINT32 rgb, int alpha);
void gfx_image(Screen *sc, const VbImage *im, int x, int y, int half);
void gfx_handoff(Screen *sc);             // black, the boot splash's symbol where Plymouth puts it

// ---- the Startup Manager (startup.c)
enum { VB_SYSTEM, VB_RECOVERY };
typedef struct {
    int kind;
    char slot;              // VB_SYSTEM: 'a' or 'b'
    const char *version;    // VB_SYSTEM: ver_a / ver_b
} VbChoice;
// the choices, the one selected first; returns the one picked (with *make_default: Ctrl-Return, start from it
// from now on), or -1 when there's no screen to show them on
int startup_manager(Screen *sc, const VbChoice *c, int n, int selected, const char *lang, int *make_default);

// ---- the keyboard (keys.c)
typedef struct {
    int startup, recovery, verbose, safe;
} VbKeys;
void keys_scan(VbKeys *k, int wait_ms);   // what is held as the computer starts
EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *keys_input(void);
