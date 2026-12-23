#!/usr/bin/env python3
"""data/appicons from the glass-desktop set (art/icons/glass-desktop/svg, art/icons/DESIGN.md).

For each icon of the table: <Name>.png and <Name>-dark.png (512 px), <Name>-small.png and
<Name>-small-dark.png (the set's -small.svg at 64 px), rendered with gdk-pixbuf (librsvg). With
--pngs DIR (the set's png/ folder, as it comes), the 512 px ones are copied from DIR/{light,dark}/512.

    tools/icons/appicons.py [--pngs DIR]               # every icon
    tools/icons/appicons.py [--pngs DIR] Calculator    # only these (installed names)
"""
import os
import shutil
import sys

import gi

gi.require_version("GdkPixbuf", "2.0")
from gi.repository import GdkPixbuf  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SET = os.path.join(ROOT, "art", "icons", "glass-desktop", "svg")
OUT = os.path.join(ROOT, "data", "appicons")

# set file -> installed as (the names the apps ask for: sphere/appindex.cpp, sphere/app.cpp, shell)
ICONS = {
    "settings-alt": "Settings",
    "files-alt": "Files",
    "terminal-alt": "Terminal",
    "app-drawer-alt": "Launchpad",
    "disk-utility": "Disk Utility",
    "system-monitor": "Activity Monitor",
    "camera": "Camera",
    "calculator": "Calculator",
    "notepad": "Notepad",
    "logs": "Logs",
    "media-devices": "Media Devices",
    "download": "Downloads",
    "trash-empty": "trashempty@2x",
    "trash-full": "trashfull@2x",
    "folder": "folder default",
    "file": "file",
    "executable": "executable",
    "archive": "archive",
    # Files: the special folders, This Computer, the Network and the kinds of drive
    "folder-home": "folder home",
    "folder-desktop": "folder desktop",
    "folder-documents": "folder docs",
    "folder-downloads": "folder downloads",
    "folder-music": "folder music",
    "folder-pictures": "folder pictures",
    "folder-videos": "folder videos",
    "folder-public": "folder public",
    "folder-locked": "folder locked",
    "computer": "computer",
    "network": "network",
    "drive-ssd": "drive ssd",
    "drive-hdd": "drive hdd",
    "drive-m2": "drive m2",
    "drive-network": "drive network",
    # Files: kinds of document (by MIME type: apps/files/common.cpp)
    "text-plain": "file text",
    "text-markdown": "file markdown",
    "text-html": "file html",
    "text-x-source": "file source",
    "text-x-script": "file script",
    "application-json": "file json",
    "application-pdf": "file pdf",
    "application-x-cd-image": "file disc image",
    "audio-x-generic": "file audio",
    "video-x-generic": "file video",
    "image-x-generic": "file image",
    "font-x-generic": "file font",
    "package-x-generic": "file package",
    "x-office-document": "file document",
    "x-office-spreadsheet": "file spreadsheet",
    "x-office-presentation": "file presentation",
    # aliases (symbolic links) and launchers
    "file-alias": "alias file",
    "folder-alias": "alias folder",
    "app-shortcut": "alias app",
    "emblem-shortcut": "emblem alias",
}


def render(svg, px, out):
    GdkPixbuf.Pixbuf.new_from_file_at_size(svg, px, px).savev(out, "png", [], [])


def main():
    args = sys.argv[1:]
    pngs = None
    if args[:1] == ["--pngs"]:
        pngs, args = args[1], args[2:]
    only = set(args)
    for src, name in ICONS.items():
        if only and name not in only:
            continue
        for mode, suffix in (("light", ""), ("dark", "-dark")):
            d = os.path.join(SET, mode)
            big = os.path.join(OUT, name + suffix + ".png")
            if pngs and os.path.exists(os.path.join(pngs, mode, "512", src + ".png")):
                shutil.copyfile(os.path.join(pngs, mode, "512", src + ".png"), big)
            else:
                render(os.path.join(d, src + ".svg"), 512, big)
            small = os.path.join(d, src + "-small.svg")
            render(small if os.path.exists(small) else os.path.join(d, src + ".svg"), 64,
                   os.path.join(OUT, name + "-small" + suffix + ".png"))
        print(name)


if __name__ == "__main__":
    main()
