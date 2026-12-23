#!/usr/bin/env python3
"""Velocity OS Symbols from system-mono v3 (art/symbols/system-mono-v3, the system UI's icon set).

The UI asks for symbols by dotted names (wifi.slash, folder.fill...). MAP says which icon
of the set each one is, and which of its two drawings: the outline, or the fill (names ending in .fill
and the status families, as the set's own rules have it: fill for emphasis and the menu bar's status).

Each one is written to data/symbols/<name>.svg cropped tight to what it draws, as the symbols there
always were (the callers size their boxes for that), in white (the renderer tints it). Families that
swap in place share one crop so nothing moves between states: Wi-Fi (centred on the full fan) and the
battery. Names not in MAP stay symbols.py's own drawings (it skips the ones in MAP).

    tools/symbols/mono.py              # writes data/symbols
    tools/symbols/mono.py --sheet out.png   # every mapped symbol, old beside new, for a look
"""
import os
import re
import sys

import gi

gi.require_version("GdkPixbuf", "2.0")
from gi.repository import GdkPixbuf  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SET = os.path.join(ROOT, "art", "symbols", "system-mono-v3")
OUT = os.path.join(ROOT, "data", "symbols")

O, F = "outline", "fill"
MAP = {
    # connectivity
    "wifi": ("wifi-3", F), "wifi.1": ("wifi-1", F), "wifi.2": ("wifi-2", F),
    "wifi.exclamationmark": ("wifi-exclamation", F), "wifi.slash": ("wifi-off", F),
    "bluetooth": ("bluetooth", O), "airplane": ("airplane", O), "globe": ("globe", O),
    "globe.asia.australia.fill": ("globe", F), "network": ("globe", O), "cable.connector": ("ethernet", O),
    "dot.radiowaves.left.and.right": ("broadcast", O), "audio.output": ("airplay", O),
    "rectangle.on.rectangle": ("screen-mirror", O),
    # battery & power
    "battery.0percent": ("battery-0", F), "battery.25percent": ("battery-25", F),
    "battery.50percent": ("battery-50", F), "battery.75percent": ("battery-75", F),
    "battery.100percent": ("battery-100", F), "battery.100percent.bolt": ("battery-charging", F),
    "bolt.fill": ("bolt", F), "power": ("power", O),
    # the firewall
    "shield.fill": ("shield", F), "checkmark.shield.fill": ("shield-check", F),
    "shield.slash.fill": ("shield-off", F), "exclamationmark.shield.fill": ("shield-exclamation", F),
    # sound
    "speaker.fill": ("volume-off", F), "speaker.slash.fill": ("volume-mute", F),
    "speaker.wave.1.fill": ("volume-1", F), "speaker.wave.2.fill": ("volume-2", F),
    "speaker.wave.3.fill": ("volume-3", F), "hifispeaker.fill": ("speaker", F),
    "headphones": ("headphones", O), "headset": ("headset", O), "earbuds": ("earbuds", O),
    "microphone.fill": ("microphone", F), "music.note": ("music-note", O),
    "waveform": ("waveform", O), "pianokeys": ("piano-keys", O), "slider.horizontal.3": ("sliders", O),
    # media
    "play.fill": ("play", F), "pause.fill": ("pause", F), "forward.fill": ("forward", F),
    "backward.fill": ("backward", F), "eject.fill": ("eject", F), "film": ("film", O),
    "video": ("video-camera", O), "tv": ("tv", O), "web.camera": ("webcam", O),
    "record.circle": ("record-circle", O), "cable.usb": ("usb", O),
    # devices
    "desktopcomputer": ("desktop", O), "display": ("monitor", O), "smartphone": ("phone", O),
    "keyboard": ("keyboard", O), "keyboard.fill": ("keyboard", F), "computermouse.fill": ("mouse", F),
    "gamecontroller.fill": ("gamepad", F), "printer.fill": ("printer", F), "camera.fill": ("camera", F),
    "cpu": ("cpu", O), "server.rack": ("server", O), "internaldrive": ("hard-drive", O),
    "internaldrive.fill": ("hard-drive", F), "externaldrive": ("usb-drive", O), "cylinder.split": ("database", O),
    # system
    "gearshape": ("gear", O), "gearshape.fill": ("gear", F), "switch.2": ("control-center", O),
    "accessibility": ("accessibility", O), "lock": ("lock", O), "lock.fill": ("lock", F),
    "lock.open": ("unlock", O), "lock.open.fill": ("unlock", F), "key": ("key", O),
    "shield.lefthalf.filled": ("shield", O), "bell.fill": ("bell", F), "bell.badge.fill": ("bell-badge", F),
    "moon.fill": ("moon", F), "sun.max.fill": ("brightness-high", F), "sun.min": ("brightness-low", O),
    "circle.lefthalf.filled": ("dark-mode", O), "clock.fill": ("clock", F), "calendar.badge.clock": ("calendar", O),
    "location.fill": ("location-arrow", F), "person.fill": ("user", F), "person.2.fill": ("users", F),
    "hand.raised.fill": ("hand-raised", F), "cursorarrow": ("cursor", O), "dock.rectangle": ("dock", O),
    "sidebar.left": ("sidebar-left", O), "window": ("window", O), "terminal": ("terminal", O),
    "terminal.fill": ("terminal", F), "square.grid.2x2": ("app-grid", O), "square.grid.3x3.fill": ("app-grid", F),
    "camera.viewfinder": ("screenshot", O), "target": ("target", O), "stethoscope": ("first-aid", O),
    # files
    "folder": ("folder", O), "folder.fill": ("folder", F), "folder.badge.plus": ("folder-add", O),
    "document": ("file", O), "text.document": ("file-text", O), "trash": ("trash", O), "trash.fill": ("trash", F),
    "list.clipboard": ("clipboard", O), "photo": ("image", O), "square.stack.3d.up": ("layers", O),
    "square.and.arrow.up.fill": ("share", F), "arrow.down.circle": ("arrow-circle-down", O),
    "arrow.down.circle.fill": ("arrow-circle-down", F), "chart.pie": ("chart-pie", O),
    # Files' context menu
    "doc.on.doc": ("copy", O), "scissors": ("scissors", O), "doc.on.clipboard": ("paste", O),
    "eye": ("eye", O), "eye.slash": ("eye-off", O), "pencil": ("pencil", O), "link": ("link", O),
    "arrow.up.forward.app": ("external-link", O), "plus.square.on.square": ("files", O),
    "trash.restore": ("trash-restore", O), "xmark.circle": ("x-circle", O), "arrow.move": ("arrows-move", O),
    "rectangle.grid.1x2": ("images", O), "folder.open": ("folder-open", O),
    # editing
    "eraser": ("eraser", O), "square.and.pencil": ("pen-line", O), "magnifyingglass": ("search", O),
    "plus.magnifyingglass": ("zoom-in", O), "minus.magnifyingglass": ("zoom-out", O),
    "rotate.left": ("rotate-left", O), "rotate.right": ("rotate-right", O), "textformat.size": ("text-size", O),
    "list.bullet": ("list-bullet", O), "rectangle.split.3x1": ("columns", O), "camera.macro": ("leaf", O),
    # interface
    "plus": ("plus", O), "minus": ("minus", O), "xmark": ("close", O), "checkmark": ("check", O),
    "plus.circle": ("plus-circle", O), "minus.circle": ("minus-circle", O), "xmark.circle.fill": ("x-circle", F),
    "info.circle": ("info", O), "exclamationmark.triangle.fill": ("warning", F), "ellipsis.circle": ("more-circle", O),
    "star.fill": ("star", F), "house": ("home", O), "house.fill": ("home", F), "percent": ("percent", O),
    "arrow.clockwise": ("refresh", O), "arrow.uturn.backward": ("arrow-uturn-left", O),
    "chevron.left": ("chevron-left", O), "chevron.right": ("chevron-right", O), "chevron.up": ("chevron-up", O),
    "chevron.down": ("chevron-down", O), "chevron.up.chevron.down": ("chevron-up-down", O),
}
# crops shared by a family: (members, the one it is centred on horizontally, or None: just the union)
FAMILIES = [
    (["wifi", "wifi.1", "wifi.2", "wifi.exclamationmark", "wifi.slash"], "wifi"),
    (["battery.0percent", "battery.25percent", "battery.50percent", "battery.75percent",
      "battery.100percent", "battery.100percent.bolt"], None),
]

# The battery's charge alone, for tinting it apart from the dim body (the menu bar draws the charge
# yellow in Low Power Mode, red when low, green when charging, over the plain battery.0percent):
# the level's solid parts without the 30 % body and the terminal, in the battery family's crop.
# The empty battery has no charge to show, so its level is the body's rounded left end.
LEVELS = {
    "battery.0percent.level": "battery.0percent", "battery.25percent.level": "battery.25percent",
    "battery.50percent.level": "battery.50percent", "battery.75percent.level": "battery.75percent",
    "battery.100percent.level": "battery.100percent", "battery.100percent.bolt.level": "battery.100percent.bolt",
}
EMPTY_LEVEL = '<path d="M5.5 7A3 3 0 0 0 2.5 10V14A3 3 0 0 0 5.5 17Z" fill="white" stroke="none"/>'

RES = 20          # px per unit when measuring
ALPHA_MIN = 10    # what counts as drawn (the set's dimmed parts are 30 %)


def source(name, variant):
    return os.path.join(SET, "svg", variant, name + ".svg")


def bounds(path):
    """What the icon draws, in its 24-unit grid: (x0, y0, x1, y1)."""
    pb = GdkPixbuf.Pixbuf.new_from_file_at_scale(path, 24 * RES, 24 * RES, False)
    w, h, rs, n = pb.get_width(), pb.get_height(), pb.get_rowstride(), pb.get_n_channels()
    px = pb.get_pixels()
    x0, y0, x1, y1 = w, h, -1, -1
    for y in range(h):
        a = px[y * rs + 3: y * rs + w * n: n]
        if max(a) < ALPHA_MIN:
            continue
        y0, y1 = min(y0, y), y
        first = next(i for i, v in enumerate(a) if v >= ALPHA_MIN)
        last = len(a) - 1 - next(i for i, v in enumerate(reversed(a)) if v >= ALPHA_MIN)
        x0, x1 = min(x0, first), max(x1, last + 1)
    if x1 < 0:
        raise SystemExit(f"{path}: draws nothing")
    return x0 / RES, y0 / RES, x1 / RES, (y1 + 1) / RES


def crops():
    box = {ours: bounds(source(*MAP[ours])) for ours in MAP}
    for members, centre in FAMILIES:
        bs = [box[m] for m in members]
        x0, y0 = min(b[0] for b in bs), min(b[1] for b in bs)
        x1, y1 = max(b[2] for b in bs), max(b[3] for b in bs)
        if centre:   # as wide on both sides of the base glyph's centre: it doesn't drift left or right
            c = (box[centre][0] + box[centre][2]) / 2
            half = max(c - x0, x1 - c)
            x0, x1 = c - half, c + half
        for m in members:
            box[m] = (x0, y0, x1, y1)
    return box


def convert(ours, b):
    name, variant = MAP[ours]
    s = open(source(name, variant), encoding="utf-8").read()
    pad = 0.15
    x, y, w, h = b[0] - pad, b[1] - pad, b[2] - b[0] + 2 * pad, b[3] - b[1] + 2 * pad
    head = re.match(r"<svg\b[^>]*>", s).group(0)
    new = re.sub(r'(?<![\w-])width="[^"]*"', f'width="{w:.2f}"', head)
    new = re.sub(r'(?<![\w-])height="[^"]*"', f'height="{h:.2f}"', new)
    new = re.sub(r'\bviewBox="[^"]*"', f'viewBox="{x:.2f} {y:.2f} {w:.2f} {h:.2f}"', new)
    note = (f"\n  <!-- Velocity OS Symbols: {ours}, system-mono v3's {name} ({variant}); "
            "art/symbols/system-mono-v3, tools/symbols/mono.py -->\n  ")
    body = s[len(head):].replace("currentColor", "white")
    return new.replace("currentColor", "white") + note + body


def level(ours, b):
    """LEVELS[ours]'s symbol with only its charge (see LEVELS)."""
    base = LEVELS[ours]
    s = convert(base, b).replace(f"Symbols: {base},", f"Symbols: {ours}, the charge of")
    s = re.sub(r'<rect [^>]*opacity="\.3"[^>]*/>', "", s)        # the dim body and terminal
    s = re.sub(r'<rect x="20\.6"[^>]*/>', "", s)                  # a full battery's terminal
    if "<path" not in s and 'width="17"' not in s:
        s = s.replace("</g>", EMPTY_LEVEL + "</g>")
    return s


def sheet(out):
    """Old (data/symbols as committed) beside new, 48 px each, in MAP's order."""
    import subprocess
    import tempfile
    S, P, cols = 48, 12, 10
    names = list(MAP)
    rows = (len(names) + cols - 1) // cols
    W, H = cols * (2 * S + 3 * P), rows * (S + 2 * P)
    bg = GdkPixbuf.Pixbuf.new(GdkPixbuf.Colorspace.RGB, True, 8, W, H)
    bg.fill(0xFFFFFFFF)
    tmp = tempfile.mkdtemp()
    for i, ours in enumerate(names):
        cx, cy = (i % cols) * (2 * S + 3 * P) + P, (i // cols) * (S + 2 * P) + P
        old = subprocess.run(["git", "-C", ROOT, "show", f"HEAD:data/symbols/{ours}.svg"], capture_output=True)
        files = []
        if old.returncode == 0:
            p = os.path.join(tmp, ours + ".old.svg")
            open(p, "wb").write(old.stdout.replace(b'"white"', b'"black"'))
            files.append((0, p))
        p = os.path.join(tmp, ours + ".new.svg")
        open(p, "w").write(open(os.path.join(OUT, ours + ".svg")).read().replace('"white"', '"black"'))
        files.append((1, p))
        for j, f in files:
            pb = GdkPixbuf.Pixbuf.new_from_file_at_scale(f, S, S, True)
            x = cx + j * (S + P) + (S - pb.get_width()) // 2
            y = cy + (S - pb.get_height()) // 2
            pb.composite(bg, x, y, pb.get_width(), pb.get_height(), x, y, 1, 1, GdkPixbuf.InterpType.HYPER, 255)
    bg.savev(out, "png", [], [])


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--sheet":
        return sheet(sys.argv[2])
    box = crops()
    for ours in MAP:
        with open(os.path.join(OUT, ours + ".svg"), "w", encoding="utf-8") as f:
            f.write(convert(ours, box[ours]))
    for ours, base in LEVELS.items():
        with open(os.path.join(OUT, ours + ".svg"), "w", encoding="utf-8") as f:
            f.write(level(ours, box[base]))
    print(f"{len(MAP)} symbols from system-mono v3 and {len(LEVELS)} battery levels in {OUT}")


if __name__ == "__main__":
    main()
