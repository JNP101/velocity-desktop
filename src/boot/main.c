// Velocity Boot: what starts (boot.h says what it is). The partitions are found by name on its own disk
// (velocity-layout): the System's kernel in KERN-A or KERN-B, its squashfs in ROOT-A or ROOT-B, Data in STATE,
// Recovery in KERN-C and ROOT-C. /velocity/grubenv, as velocity-system and velocityos-install keep it:
//   slot=a|b           the System that starts (velocity-system mark-good, once a start went well)
//   next_slot=a|b      the System to try once, at the next start (a new one, after velocity-system update):
//                      cleared before it starts, so a System that doesn't come up isn't started again
//   ver_a, ver_b       what each System is (none: that slot is empty)
//   sys_a, sys_b, data, recovery   the partitions' PARTUUIDs (a computer installed before the layout above:
//                      its kernels are files, /velocity/a, /velocity/b, /velocity/recovery)
//   velocity_debug=1   every start in debug mode (velocity-system debug on|off)
//   velocity_starting=a|b  the System a start began, until it got as far as its services (velocity-system
//                      mark-good clears it): still there at the next start, that one is in debug mode
//   velocity_failed=a|b    that System's start failed once already (and the next one is in debug mode): a
//                      third start after two that failed is Recovery's (velocity-system mark-good clears it)
//   lang               the installed language (Recovery's)
//   next_boot=recovery the next start is Recovery's, once (velocity-system recovery: Restart into Recovery)
//   cmdline            more for the kernel (by hand: velocity-bootenv FILE set cmdline=...)
//   velocity_keywait   how long to look for keys held as the computer starts, in ms (300)
//
// On the USB stick the installer starts from (os/debian/build.sh img: the same layout), the same file has
// live=1 and ver (the version on it) only: Velocity Boot starts the live system there (KERN-A, ROOT-A, its
// changes kept in STATE: velocity.live), with the same keys (Ctrl-R excepted), and changes nothing on it.
#include "boot.h"

static EFI_HANDLE self;
static EFI_LOADED_IMAGE *image;

// what the kernel and the services are told. Quiet: say nothing (errors too, unless critical), no cursor, and
// no text console on the screen at all (fbcon=map:9: the consoles belong to a 10th display, which no
// computer has). With no console to show it, a start that fails restarts rather than wait on a black screen:
// a kernel panic or the initramfs's (panic=10), systemd itself (crash_reboot), emergency mode
// (velocity-failed-start). Debug: everything, on the text console, no splash, and a failure stays on the
// screen (velocity.debug: for Velocity OS's own scripts)
#define SILENT "quiet splash loglevel=3 udev.log_level=3 systemd.show_status=false vt.global_cursor_default=0 fbcon=map:9"
static const char kSilent[] = SILENT " panic=10 systemd.crash_reboot=1";
static const char kSilentLive[] = SILENT;   // (the live system: no restarts, there's nothing to change)
static const char kDebug[] = "velocity.debug loglevel=7 systemd.show_status=true plymouth.enable=0";

static int layout;   // the partitions are velocity-layout's (KERN-A there)

static UINTN wide(const char *s, CHAR16 *w) {
    int i;
    for (i = 0; s[i]; i++) w[i] = (unsigned char)s[i];
    w[i] = 0;
    return (i + 1) * sizeof(CHAR16);
}

// Linux through its EFI stub: from the KERN partition named, or (installed before velocity-layout) from DIR on
// this partition (\velocity\a, ...), with the initramfs beside it
static EFI_STATUS start_linux(const char *kern, const char *dir, const char *args) {
    static char opts[2048];
    static CHAR16 path[64], wopts[2048];
    if (layout) {
        const VbPart *p = disk_part(kern);
        if (!p) return EFI_NOT_FOUND;
        UINTN n = wide(args, wopts);
        return kern_start(self, p, wopts, n);
    }
    char p[64];
    vb_strlcpy(p, dir, sizeof p);
    vb_strlcpy(opts, "initrd=", sizeof opts);
    vb_strlcat(opts, p, sizeof opts);
    vb_strlcat(opts, "\\initrd.img ", sizeof opts);
    vb_strlcat(opts, args, sizeof opts);
    vb_strlcat(p, "\\vmlinuz", sizeof p);
    wide(p, path);
    UINTN n = wide(opts, wopts);
    EFI_DEVICE_PATH *dp = FileDevicePath(image->DeviceHandle, path);
    if (!dp) return EFI_OUT_OF_RESOURCES;
    EFI_HANDLE k = NULL;
    EFI_STATUS st = BS->LoadImage(FALSE, self, dp, NULL, 0, &k);
    FreePool(dp);
    if (st != EFI_SUCCESS) return st;
    EFI_LOADED_IMAGE *kli;
    st = BS->HandleProtocol(k, &LoadedImageProtocol, (void **)&kli);
    if (st != EFI_SUCCESS) return st;
    kli->LoadOptions = wopts;
    kli->LoadOptionsSize = (UINT32)n;
    return BS->StartImage(k, NULL, NULL);
}

static void add(char *buf, const char *s) {
    if (!*s) return;
    if (*buf) vb_strlcat(buf, " ", 2048);
    vb_strlcat(buf, s, 2048);
}

// "PARTUUID=" and the partition's: from the GPT (velocity-layout), else what grubenv says
static void add_part(char *args, const char *arg, const char *name, const char *key) {
    add(args, arg);
    vb_strlcat(args, "PARTUUID=", 2048);
    const VbPart *p = layout ? disk_part(name) : NULL;
    if (p) {
        char u[37];
        disk_partuuid(p, u);
        vb_strlcat(args, u, 2048);
    } else {
        vb_strlcat(args, env_get(key), 2048);
    }
}

// a System to start in that slot: its version in grubenv, and its kernel there
static int have_system(char slot) {
    char v[8] = "ver_x", k[8] = "KERN-X";
    v[4] = slot;
    k[5] = slot == 'b' ? 'B' : 'A';
    return *env_get(v) && (!layout || kern_valid(disk_part(k)));
}

static EFI_STATUS start_system(char slot, const char *mode, int safe) {
    static char args[2048];
    char key[8] = "sys_x", sl[2] = {slot, 0}, root[8] = "ROOT-X", kern[8] = "KERN-X";
    key[4] = slot;
    root[5] = kern[5] = slot == 'b' ? 'B' : 'A';
    // (this start, until velocity-system mark-good says it went well)
    env_set("velocity_starting", sl);
    env_save();
    args[0] = 0;
    add(args, "boot=velocity velocity.slot=");
    vb_strlcat(args, sl, sizeof args);
    add_part(args, "velocity.system=", root, key);
    add_part(args, "velocity.data=", "STATE", "data");
    add(args, "ro");
    if (safe) add(args, "nomodeset");
    add(args, mode);
    add(args, env_get("cmdline"));
    return start_linux(kern, slot == 'b' ? "\\velocity\\b" : "\\velocity\\a", args);
}

static EFI_STATUS start_recovery(const char *why, const char *mode) {
    static char args[2048];
    env_save();
    args[0] = 0;
    add(args, "boot=velocity");
    add_part(args, "velocity.recovery=", "ROOT-C", "recovery");
    add(args, "velocity.why=");
    vb_strlcat(args, why, sizeof args);
    add(args, "velocity.lang=");
    vb_strlcat(args, *env_get("lang") ? env_get("lang") : "en", sizeof args);
    add(args, "ro");
    add(args, mode);
    add(args, env_get("cmdline"));
    return start_linux("KERN-C", "\\velocity\\recovery", args);
}

// the USB stick's live system (the installer): the System in ROOT-A, what it changes kept in STATE
static EFI_STATUS start_live(const char *mode, int safe) {
    static char args[2048];
    if (!layout) return EFI_NOT_FOUND;
    args[0] = 0;
    add(args, "boot=velocity velocity.live");
    add_part(args, "velocity.system=", "ROOT-A", "");
    add_part(args, "velocity.data=", "STATE", "");
    add(args, "ro");
    if (safe) add(args, "nomodeset");
    add(args, mode);
    add(args, env_get("cmdline"));
    return start_linux("KERN-A", "", args);
}

static void fail(Screen *sc, int screen, EFI_STATUS st) {
    if (screen) gfx_black(sc), gfx_show(sc);
    ST->ConOut->ClearScreen(ST->ConOut);
    Print(L"Velocity OS can't start: %r.\nThe computer restarts in 30 seconds.\n", st);
    BS->Stall(30 * 1000 * 1000);
    RT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
}

static int number(const char *s, int dflt) {
    if (!*s) return dflt;
    int n = 0;
    for (; *s >= '0' && *s <= '9'; s++) n = n * 10 + (*s - '0');
    return n;
}

// (called by gnu-efi's crt0, once it has relocated the program: as a C function, not with the firmware's
// calling convention)
EFI_STATUS efi_main(EFI_HANDLE handle, EFI_SYSTEM_TABLE *systab) {
    InitializeLib(handle, systab);
    self = handle;
    BS->SetWatchdogTimer(0, 0, 0, NULL);
    if (BS->HandleProtocol(self, &LoadedImageProtocol, (void **)&image) != EFI_SUCCESS) return EFI_LOAD_ERROR;
    EFI_FILE_HANDLE root = LibOpenRoot(image->DeviceHandle);
    if (!root || env_load(root) != 0) {
        Print(L"Velocity OS can't start: \\velocity\\grubenv isn't there or can't be read.\n");
        BS->Stall(10 * 1000 * 1000);
        return EFI_NOT_FOUND;
    }

    layout = disk_open(image->DeviceHandle) == 0 && disk_part("KERN-A") != NULL;

    int wait = number(env_get("velocity_keywait"), 300);
    if (wait > 5000) wait = 5000;
    VbKeys keys;
    keys_scan(&keys, wait);
    Screen sc;
    int screen = 0;

    if (vb_streq(env_get("live"), "1")) {
        const char *mode = vb_streq(env_get("velocity_debug"), "1") || keys.verbose ? kDebug : kSilentLive;
        if (keys.startup && gfx_open(&sc) == 0) {
            screen = 1;
            VbChoice c = {VB_SYSTEM, 'a', env_get("ver")};
            int make_default;
            startup_manager(&sc, &c, 1, 0, env_get("lang"), &make_default);
            gfx_handoff(&sc);
        }
        EFI_STATUS st = start_live(mode, keys.safe);
        fail(&sc, screen, st);
        return st;
    }

    char slot = vb_streq(env_get("slot"), "b") ? 'b' : 'a';
    int have_recovery = layout ? kern_valid(disk_part("KERN-C")) : *env_get("recovery") != 0;
    const char *why = "";
    if (have_recovery) {
        if (vb_streq(env_get("next_boot"), "recovery")) {
            why = "asked";
            env_set("next_boot", "");
        } else if (keys.recovery) {
            why = "key";
        }
    }
    // a new System, once (after an update): the one before starts again if this one doesn't come up
    const char *next = env_get("next_slot");
    if (vb_streq(next, "a") || vb_streq(next, "b")) slot = next[0];
    env_set("next_slot", "");
    char other = slot == 'a' ? 'b' : 'a';
    char sl[2] = {slot, 0};

    // a start of this System that didn't get as far as its services (velocity_starting still there) is
    // followed by one in debug mode, so what went wrong is on the screen; and debug again until a start goes
    // well. Two in a row that failed (the second in debug mode): Recovery, which says so; the start after it
    // tries this System again (unless Recovery chose another)
    int failed_before = vb_streq(env_get("velocity_starting"), sl);
    if (failed_before) {
        if (vb_streq(env_get("velocity_failed"), sl) && have_recovery && !*why) {
            why = "boot-failed";
            env_set("velocity_starting", "");
            env_set("velocity_failed", "");
            failed_before = 0;
        } else if (!vb_streq(env_get("velocity_failed"), sl)) {
            env_set("velocity_failed", sl);
        }
    }
    int debug = vb_streq(env_get("velocity_debug"), "1");
    const char *mode = debug || failed_before || keys.verbose ? kDebug : kSilent;
    const char *rmode = debug || keys.verbose ? kDebug : kSilent;

    if (keys.startup && gfx_open(&sc) == 0) {
        screen = 1;
        static char vbuf[2][80];
        VbChoice c[3];
        int n = 0, sel = 0;
        char order[2] = {slot, other};
        for (int i = 0; i < 2; i++) {
            char vk[8] = "ver_x";
            vk[4] = order[i];
            if (i == 1 && !have_system(order[i])) continue;   // (no other System)
            vb_strlcpy(vbuf[i], *env_get(vk) ? env_get(vk) : "", sizeof vbuf[i]);
            c[n].kind = VB_SYSTEM;
            c[n].slot = order[i];
            c[n].version = vbuf[i];
            n++;
        }
        if (have_recovery) {
            if (*why) sel = n;
            c[n].kind = VB_RECOVERY;
            c[n].slot = 0;
            c[n].version = "";
            n++;
        }
        int make_default = 0;
        int picked = startup_manager(&sc, c, n, sel, env_get("lang"), &make_default);
        if (picked >= 0) {
            if (c[picked].kind == VB_RECOVERY) {
                if (!*why) why = "menu";
            } else {
                why = "";
                slot = c[picked].slot;
                if (make_default) {
                    char d[2] = {slot, 0};
                    env_set("slot", d);
                }
                if (slot != sl[0]) mode = debug || keys.verbose ? kDebug : kSilent;   // (the other one: fresh)
            }
        }
        gfx_handoff(&sc);
    }

    // (each returns only when what it starts isn't there, or can't be started)
    EFI_STATUS st;
    if (*why) st = start_recovery(why, rmode);
    st = start_system(slot, mode, keys.safe);
    // the System's kernel isn't there: the other one's, then Recovery
    char o = slot == 'a' ? 'b' : 'a';
    if (have_system(o)) st = start_system(o, mode, keys.safe);
    if (have_recovery) st = start_recovery("boot-failed", rmode);
    fail(&sc, screen, st);
    return st;
}
