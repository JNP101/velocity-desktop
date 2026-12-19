// Velocity Boot: the Startup Manager, as a Mac shows it with Option held. Over the desktop picture (blurred,
// dimmed), the choices in a row in the middle: the System that starts, the other one (the version before an
// update), Recovery. Each is an icon with its name under it, and the System's version; the selected one has
// a light rounded square behind it and the start button (an arrow in a circle) under it.
//   Left / Right, Tab    select           Return, Space    start it
//   Ctrl-Return          start it, and from now on (a System: what velocity-system switch does)
//   Ctrl-R               Recovery
#include "boot.h"
#include "art.h"

#define CELL 200    // a choice's width, at 1x
#define GAP 40
#define ICON 128

static void draw(Screen *sc, const VbChoice *c, int n, int sel, int lang) {
    int s = sc->s;
    CopyMem(sc->px, sc->bg, (UINTN)sc->w * sc->h * 4);
    int total = n * CELL * s + (n - 1) * GAP * s;
    int x0 = (sc->w - total) / 2;
    int iconTop = sc->h * 42 / 100 - ICON * s / 2;
    int label = iconTop + ICON * s + 26 * s;     // baselines
    int sub = label + 19 * s;
    for (int i = 0; i < n; i++) {
        int x = x0 + i * (CELL + GAP) * s, cx = x + CELL * s / 2;
        if (i == sel)
            gfx_fill_round(sc, x, iconTop - 16 * s, CELL * s, sub - iconTop + 30 * s, 18 * s, 0xffffff, 34);
        gfx_image(sc, c[i].kind == VB_RECOVERY ? &vb_recovery : &vb_drive, cx - ICON * s / 2, iconTop, s == 1);
        if (c[i].kind == VB_RECOVERY) {
            const VbText *t = &(s == 2 ? vb_recovery2 : vb_recovery1)[lang];
            gfx_words(sc, t, cx - t->adv / 2, label, 0xffffff, 245);
        } else {
            const char *name = "Velocity OS";
            gfx_text(sc, 0, cx - gfx_text_width(sc, 0, name) / 2, label, name, 0xffffff, 245);
            const char *v = c[i].version;
            gfx_text(sc, 1, cx - gfx_text_width(sc, 1, v) / 2, sub, v, 0xffffff, 150);
        }
        if (i == sel) {
            // the start button: an arrow in a light circle
            int by = sub + 46 * s, r = 15 * s;
            gfx_circle(sc, cx, by, r, 0xffffff, 230);
            const VbText *a = s == 2 ? &vb_arrow2 : &vb_arrow1;
            // (the arrow's ink centred on the circle's centre)
            gfx_words(sc, a, cx - a->w / 2 - a->dx, by - a->h / 2 - a->dy, 0x1c1c1e, 255);
        }
    }
    gfx_show(sc);
}

int startup_manager(Screen *sc, const VbChoice *c, int n, int sel, const char *lang, int *make_default) {
    *make_default = 0;
    if (!sc->gop || n <= 0) return -1;
    int li = 0;
    for (int i = 0; i < (int)(sizeof vb_langs / sizeof vb_langs[0]); i++)
        if (vb_startswith(lang, vb_langs[i])) li = i;
    gfx_background(sc);
    EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *in = keys_input();
    for (;;) {
        draw(sc, c, n, sel, li);
        EFI_KEY_DATA kd;
        SetMem(&kd, sizeof kd, 0);
        UINTN idx;
        if (in) {
            BS->WaitForEvent(1, &in->WaitForKeyEx, &idx);
            if (in->ReadKeyStrokeEx(in, &kd) != EFI_SUCCESS) continue;
        } else {
            BS->WaitForEvent(1, &ST->ConIn->WaitForKey, &idx);
            if (ST->ConIn->ReadKeyStroke(ST->ConIn, &kd.Key) != EFI_SUCCESS) continue;
        }
        UINT32 sh = (kd.KeyState.KeyShiftState & EFI_SHIFT_STATE_VALID) ? kd.KeyState.KeyShiftState : 0;
        int ctrl = (sh & (EFI_LEFT_CONTROL_PRESSED | EFI_RIGHT_CONTROL_PRESSED | EFI_LEFT_LOGO_PRESSED |
                          EFI_RIGHT_LOGO_PRESSED)) != 0;
        CHAR16 ch = kd.Key.UnicodeChar;
        UINT16 sc_ = kd.Key.ScanCode;
        if (sc_ == SCAN_LEFT || sc_ == SCAN_UP) sel = (sel + n - 1) % n;
        else if (sc_ == SCAN_RIGHT || sc_ == SCAN_DOWN || ch == CHAR_TAB) sel = (sel + 1) % n;
        else if (ch == CHAR_CARRIAGE_RETURN || ch == CHAR_LINEFEED || ch == ' ') {
            *make_default = ctrl && c[sel].kind == VB_SYSTEM;
            return sel;
        } else if (((ch == 'r' || ch == 'R') && ctrl) || ch == 0x12) {
            for (int i = 0; i < n; i++)
                if (c[i].kind == VB_RECOVERY) return i;
        }
    }
}
