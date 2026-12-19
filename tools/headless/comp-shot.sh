#!/usr/bin/env bash
# Headless test of velocity-compositor: the compositor + velocity-shell + an app, then a screenshot.
# Nothing appears on your screen. Run inside a private session bus:
#   dbus-run-session -- tools/headless/comp-shot.sh OUT.png "app command" [seconds]
# Env: SHOT_DATA_DIRS (in place of /usr/local/share:/usr/share), NOSHELL=1, COMP_ARGS="-v", SHELL_ENV="VAR=x ...", SHELL_ARGS="--blur 1.5", SHELL_SCRIPT="...", KEEPLOG=file, SIZE=1440x900, SCALE=1, OUTPUTS=2,
#      REAL_CONFIG=1 (your own settings, not a copy: what the test changes stays changed),
#      ACTIONS="cmd; cmd" (run before the shot; e.g. $VIN move 300 200 click: velocity-vinput for the screen)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$1"; APP="$2"; WAIT="${3:-6}"
T=$(mktemp -d)
mkdir -p "$T/share/themes" "$T/dconf/db.d"
ln -s "$ROOT/themes/VelocityOS" "$T/share/themes/VelocityOS"
printf "[org/gnome/desktop/wm/preferences]\nbutton-layout='close,minimize,maximize:'\n" > "$T/dconf/db.d/00"
dconf compile "$T/dconf/db" "$T/dconf/db.d" && printf "user-db:user\nfile-db:%s\n" "$T/dconf/db" > "$T/dconf/profile"
export XDG_DATA_DIRS="$T/share:${SHOT_DATA_DIRS:-/usr/local/share:/usr/share}"
export GTK_THEME=VelocityOS:dark DCONF_PROFILE="$T/dconf/profile"
# A copy of your settings (Velocity's, GSettings', GTK's, fonts'): the test looks like your desktop, and
# what it changes (a Dock dragged bigger, an accent clicked) stays in the copy. REAL_CONFIG=1: your own.
if [ -z "${REAL_CONFIG:-}" ]; then
  SRC="${XDG_CONFIG_HOME:-$HOME/.config}"
  mkdir -p "$T/config"
  for d in velocityos dconf gtk-3.0 gtk-4.0 fontconfig; do
    [ -e "$SRC/$d" ] && cp -r "$SRC/$d" "$T/config/" 2>/dev/null
  done
  export XDG_CONFIG_HOME="$T/config"
fi
# apps' state (Files' window sizes and folders...) in the temp folder: a test never changes yours
export XDG_STATE_HOME="${SHOT_STATE_HOME:-$T/state}"
mkdir -p "$XDG_STATE_HOME"
dbus-update-activation-environment GTK_THEME DCONF_PROFILE XDG_DATA_DIRS XDG_STATE_HOME ${XDG_CONFIG_HOME:+XDG_CONFIG_HOME} 2>/dev/null
cat > "$T/keys" <<KEYS
W-t exec echo W-t >> $T/keys.log
Super_L release exec echo Super_L >> $T/keys.log
W-S-3 exec echo W-S-3 >> $T/keys.log
A-Tab switcher
A-S-Tab switcher-back
W-Tab mission-control
W-p screen-mode
C-W-l lineup
C-W-t tiling
W-S-f tile-float
W-Return tile-main
W-Left snap-left
W-Right snap-right
W-Up maximize
W-S-4 screenshot area
W-S-5 screenshot
KEYS
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_HEADLESS_OUTPUTS="${OUTPUTS:-1}" VELOCITY_SCALE="${SCALE:-1}" VELOCITY_HEADLESS_SIZE="${SIZE:-}" \
  "$ROOT/build/velocity-compositor" ${COMP_ARGS:-} --keys "$T/keys" -s "echo \"\$WAYLAND_DISPLAY \$DISPLAY\" > $T/env" > "$T/comp.log" 2>&1 &
CP=$!
for i in $(seq 1 50); do [ -s "$T/env" ] && break; sleep 0.1; done
read -r WD XD < "$T/env"
export WAYLAND_DISPLAY="$WD" DISPLAY="$XD"
dbus-update-activation-environment WAYLAND_DISPLAY DISPLAY 2>/dev/null
if [ -z "${NOSHELL:-}" ]; then
  # shellcheck disable=SC2086
  if [ -n "${SHELL_SCRIPT:-}" ]; then
    env VELOCITY_TEST=1 ${SHELL_ENV:-} VELOCITY_NOTIFY_SERVER=1 "$ROOT/build/velocity-shell" ${SHELL_ARGS:-} --script "$SHELL_SCRIPT" > "$T/shell.log" 2>&1 &
  else
    env VELOCITY_TEST=1 ${SHELL_ENV:-} "$ROOT/build/velocity-shell" ${SHELL_ARGS:-} > "$T/shell.log" 2>&1 &
  fi
  sleep 1.5
fi
bash -c "$APP" > "$T/app.log" 2>&1 &
sleep "$WAIT"
export ROOT
export VIN="$ROOT/build/velocity-vinput ${SIZE:-1280x720}"
[ -n "${ACTIONS:-}" ] && bash -c "$ACTIONS"
"$ROOT/build/velocity-screenshot" "$OUT"
if [ -n "${KEEPLOG:-}" ]; then
  cp "$T/comp.log" "$KEEPLOG.comp" 2>/dev/null
  cp "$T/shell.log" "$KEEPLOG" 2>/dev/null
  cp "$T/app.log" "$KEEPLOG.app" 2>/dev/null
  cp "$T/keys.log" "$KEEPLOG.keys" 2>/dev/null
fi
kill $CP 2>/dev/null; wait $CP 2>/dev/null
pkill -P $$ 2>/dev/null
rm -rf "$T"
