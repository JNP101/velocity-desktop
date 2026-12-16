#!/usr/bin/env bash
# The README's screenshots (screenshots/*.webp): the desktop only (shell and apps), on a headless
# velocity-compositor, so nothing appears on your screen. A scratch home and config: the default
# wallpaper (data/wallpapers/resonance-glass.jpg, the project's own), generic folders, fake disks.
# The Velocity OS installer and Setup Assistant (os/) are not in them.
#   tools/headless/readme-shots.sh [out-dir] [name...]     (default: screenshots/, every picture)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$(cd "${1:-$ROOT/screenshots}" && pwd)"; shift || true
ONLY=" ${*:-} "
B="$ROOT/build"
W=$(mktemp -d)
mkdir -p "$W/home" "$W/config/velocityos" "$W/cache"
for d in Desktop Documents Downloads Music Pictures Public Templates Videos Projects; do mkdir -p "$W/home/$d"; done
printf 'Velocity Shell Desktop\n' > "$W/home/Documents/Notes.txt"
cp "$ROOT/art/brand/velocity-os/png/app-tile/black/velocity-app-tile-512.png" "$W/home/Pictures/Velocity.png"
cp "$ROOT/data/wallpapers/resonance-glass.jpg" "$W/home/Pictures/Resonance Glass.jpg"
# nothing of this computer's: a neutral account and prompt, Velocity OS's logo, and only the project's own
# apps (the data folders hold no other .desktop files; VELOCITY_XDG_STRICT leaves out flatpak and snap)
printf '%s\n' "PS1='\[\e[1;34m\]\w\[\e[0m\] \$ '" 'cd ~; ls' > "$W/home/.bashrc"
printf '. ~/.bashrc\n' > "$W/home/.bash_profile"   # Terminal starts a login shell
mkdir -p "$W/share" "$W/data"
for d in /usr/share/*; do [ "${d##*/}" = applications ] || ln -s "$d" "$W/share/${d##*/}"; done
export HOME="$W/home" USER=velocity LOGNAME=velocity XDG_CONFIG_HOME="$W/config" XDG_CACHE_HOME="$W/cache"
export XDG_DATA_HOME="$W/data" SHOT_DATA_DIRS="$W/share" VELOCITY_XDG_STRICT=1 GSETTINGS_BACKEND=memory
export SIZE=1440x900 VELOCITY_DISTRO=velocityos VELOCITY_FAKE_DISKS=1 VELOCITY_FAKE_DRIVES=1 VELOCITY_NO_DISKS=1
# made-up accounts, so the account's full name (AccountsService) never shows in a picture
export VELOCITY_FAKE_USERS=1 VELOCITY_FAKE_NAME=Velocity
# made-up VPN connections, so this computer's own never show in Control Center
export VELOCITY_FAKE_VPN=1
unset VELOCITY_GRAPHICS WLR_RENDERER VELOCITY_LANG VELOCITY_APPEARANCE
# English, with English dates and numbers, whatever this machine speaks
unset LANGUAGE $(env | sed -n 's/^\(LC_[A-Z_]*\)=.*/\1/p')
export LANG=en_US.UTF-8
export VELOCITY_APPEARANCE=light   # (the dark pictures say so; else Auto would follow the hour)
SEND="$B/velocity-shell --send"
# PNG to WebP (ffmpeg's libwebp)
webp() { ffmpeg -loglevel error -y -i "$1" -c:v libwebp -quality 92 -compression_level 6 "$2"; }

# shot NAME "apps" "actions" [env...]: apps start in the scratch home; actions run before the picture.
# Taken as PNG in the scratch folder, kept as WebP (quality 92: text stays crisp, a tenth of the size)
shot() {
  local name="$1" apps="$2" actions="$3"; shift 3
  case "$ONLY" in "  ") ;; *" $name "*) ;; *) return ;; esac
  env "$@" ACTIONS="$actions" dbus-run-session -- "$ROOT/tools/headless/comp-shot.sh" "$W/$name.png" \
    "cd $HOME; $apps" 4 >/dev/null 2>&1
  webp "$W/$name.png" "$OUT/$name.webp" && echo "screenshot: $OUT/$name.webp"
}
# Files up and left, Terminal down and right: Files first (so Terminal opens on top), then Super+drag
TWO="$B/velocity-files & sleep 2.5; $B/velocity-terminal & sleep 1; wait"
ARRANGE='$VIN hold super move 720 360 down wait 80 move 800 420 wait 50 move 1035 588 wait 50 up release super; sleep 0.3; $VIN hold super move 700 300 down wait 80 move 640 260 wait 50 move 550 247 wait 50 up release super; sleep 0.3; $VIN move 1200 720 click; sleep 0.4'

shot desktop         "$TWO" "$ARRANGE"
shot desktop-dark    "$TWO" "$ARRANGE" VELOCITY_APPEARANCE=dark
shot menu            "$TWO" "$ARRANGE; \$VIN move 500 480 click; sleep 0.5; \$VIN move ${VIEW_X:-194} 12 click; sleep 0.6"
shot control-center  "$TWO" "$ARRANGE; \$VIN move ${CC_X:-1313} 12 click; sleep 0.8"
shot notifications   "$TWO" "$ARRANGE; \$VIN move ${CLOCK_X:-1380} 12 click; sleep 0.8"
shot launchpad       "sleep 1" "$SEND launchpad; sleep 1.2"
shot spotlight       "$TWO" "$ARRANGE; $SEND spotlight; sleep 0.6; \$VIN key t key e key r key m; sleep 0.8"
shot mission-control "$TWO" "$ARRANGE; $SEND mission-control; sleep 1.2"
shot settings        "$B/velocity-settings dock & sleep 2; wait" "sleep 0.5"
shot thai            "$B/velocity-settings accessibility & sleep 2; wait" "sleep 0.5" VELOCITY_LANG=th
# Preview, then Calculator over it, dragged to the right
shot apps            "$B/velocity-preview '$HOME/Pictures/Resonance Glass.jpg' & sleep 2.5; $B/velocity-calculator & sleep 1.5; wait" \
                     '$VIN hold super move 720 450 down wait 80 move 900 470 wait 50 move 1180 500 wait 50 up release super; sleep 0.5'
echo "72 discharging 250" > "$W/battery"
shot battery         "$B/velocity-settings battery & sleep 2.5; wait" '$VIN move 840 470; sleep 0.4' VELOCITY_FAKE_BATTERY="$W/battery"
shot diskutil        "$B/velocity-diskutil & sleep 2; wait" "sleep 0.5"
# the firewall, faked: Settings' Firewall pane, and the shell asking about an app that started listening
mkdir -p "$W/fw"
printf 'installed yes\nenabled yes\nincoming deny\nrule allow 22/tcp\tSSH\nrule allow 8080/tcp\tvelocity: Python\nrule deny 3306/tcp\t\nrule allow from 192.168.1.0/24 to any port 445 proto tcp\tFile Sharing\n' > "$W/fw/firewall"
printf '22 tcp 0.0.0.0 -1 - -\n8080 tcp 0.0.0.0 4242 python3 /usr/bin/python3\n5173 tcp 0.0.0.0 4343 node /usr/bin/node\n' > "$W/fw/listeners"
shot firewall        "$B/velocity-settings firewall & sleep 2.5; wait" "sleep 9.5" VELOCITY_FAKE_FIREWALL="$W/fw"
rm -rf "$W"
