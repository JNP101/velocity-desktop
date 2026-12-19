// Velocity Boot: the keys held as the computer starts. A held key repeats, so it is read again and again; a
// modifier (Option, Shift, Ctrl) held alone doesn't, and isn't a keystroke at all: that is in the key state
// the firmware gives with each read. With partial keystrokes turned on (EFI_KEY_STATE_EXPOSED) it reports a
// modifier going down by itself too, and EDK2's console (most PCs' firmware, and OVMF) gives the state even
// when there is no keystroke to read. Firmware that does neither still has Esc (the Startup Manager), and
// Ctrl-R / Ctrl-V, whose R and V repeat with the modifier's state on them.
#include "boot.h"

#define MOD_SHIFT (EFI_LEFT_SHIFT_PRESSED | EFI_RIGHT_SHIFT_PRESSED)
#define MOD_CTRL (EFI_LEFT_CONTROL_PRESSED | EFI_RIGHT_CONTROL_PRESSED)
#define MOD_ALT (EFI_LEFT_ALT_PRESSED | EFI_RIGHT_ALT_PRESSED)
#define MOD_LOGO (EFI_LEFT_LOGO_PRESSED | EFI_RIGHT_LOGO_PRESSED)

static EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *in;

EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *keys_input(void) {
    static int looked;
    if (!looked) {
        looked = 1;
        if (BS->HandleProtocol(ST->ConsoleInHandle, &SimpleTextInputExProtocol, (void **)&in) != EFI_SUCCESS) in = NULL;
        if (in) {
            EFI_KEY_TOGGLE_STATE t = EFI_TOGGLE_STATE_VALID | EFI_KEY_STATE_EXPOSED;
            in->SetState(in, &t);   // (not all firmware can: then it says so, and nothing changes)
        }
    }
    return in;
}

void keys_scan(VbKeys *k, int wait_ms) {
    SetMem(k, sizeof *k, 0);
    keys_input();
    int limit = wait_ms, held = 0;
    for (int t = 0; t <= limit; t += 10) {
        for (;;) {
            EFI_KEY_DATA kd;
            SetMem(&kd, sizeof kd, 0);
            EFI_STATUS st = in ? in->ReadKeyStrokeEx(in, &kd) : ST->ConIn->ReadKeyStroke(ST->ConIn, &kd.Key);
            UINT32 sh = (kd.KeyState.KeyShiftState & EFI_SHIFT_STATE_VALID) ? kd.KeyState.KeyShiftState : 0;
            if (sh & MOD_ALT) k->startup = 1;
            if (sh & MOD_SHIFT) k->safe = 1;
            if (sh & (MOD_CTRL | MOD_LOGO)) held = 1;
            if (st != EFI_SUCCESS) break;
            CHAR16 c = kd.Key.UnicodeChar;
            int cmd = (sh & (MOD_CTRL | MOD_LOGO)) != 0;
            if (kd.Key.ScanCode == SCAN_ESC) k->startup = 1;
            if (((c == 'r' || c == 'R') && cmd) || c == 0x12) k->recovery = 1;   // (0x12: Ctrl-R, as a console gives it)
            if (((c == 'v' || c == 'V') && cmd) || c == 0x16) k->verbose = 1;
        }
        if (k->recovery || (k->startup && !held)) break;
        // Ctrl or Super is down: its letter's repeat may be on the way (a held key repeats after half a second)
        if (held && limit < 1200) limit = 1200;
        BS->Stall(10000);
    }
    if (k->recovery) k->startup = k->safe = 0;   // (Recovery starts as it does)
    // what is left to read was for this, not for the Startup Manager
    if (in) in->Reset(in, FALSE);
    else ST->ConIn->Reset(ST->ConIn, FALSE);
}
