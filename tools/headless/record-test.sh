#!/usr/bin/env bash
# Headless test of screen recordings and of screenshots over Mission Control (velocity-compositor,
# record.cpp / screenshot.cpp). Nothing appears on your screen; needs ffprobe (ffmpeg).
#   dbus-run-session -- tools/headless/record-test.sh
# 1. Super-Shift-3 while Mission Control is open: a picture is saved.
# 2. "record screen" for 3 s, then "record stop": an MP4 of about 3 s, H.264, the screen's size.
# 3. "record area" of a portion, stopped with Ctrl-Super-Esc: an MP4 of the portion's size.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
T=$(mktemp -d)
SIZE=1280x720
fail=0
ok() { echo "ok:   $*"; }
bad() { echo "FAIL: $*"; fail=1; }
mkdir -p "$T/shots" "$T/videos" "$T/config"
export XDG_CONFIG_HOME="$T/config" XDG_STATE_HOME="$T/state"
export VELOCITY_SCREENSHOT_DIR="$T/shots" VELOCITY_RECORDING_DIR="$T/videos"
cat > "$T/keys" <<KEYS
W-Tab mission-control
W-S-3 screenshot screen
W-S-5 screenshot
C-W-Escape record stop
KEYS
WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_HEADLESS_OUTPUTS=1 VELOCITY_SCALE=1 VELOCITY_HEADLESS_SIZE=$SIZE \
  "$ROOT/build/velocity-compositor" --keys "$T/keys" -s "echo \"\$WAYLAND_DISPLAY \$DISPLAY\" > $T/env" > "$T/comp.log" 2>&1 &
CP=$!
for _ in $(seq 1 50); do [ -s "$T/env" ] && break; sleep 0.1; done
read -r WD XD < "$T/env"
export WAYLAND_DISPLAY="$WD" DISPLAY="$XD"
CTL="$XDG_RUNTIME_DIR/velocity-compositor-$WD.ctl"
ctl() { printf '%s\n' "$1" > "$CTL"; }
VIN="$ROOT/build/velocity-vinput $SIZE"
# something that moves: the shell (its clock, the Dock) and a terminal
VELOCITY_TEST=1 "$ROOT/build/velocity-shell" > "$T/shell.log" 2>&1 &
sleep 2
"$ROOT/build/velocity-terminal" > /dev/null 2>&1 &
sleep 2

# 1. a screenshot over Mission Control
ctl mission-control
sleep 1
$VIN key super+shift+3
sleep 2
n=$(find "$T/shots" -name '*.png' | wc -l)
[ "$n" -ge 1 ] && ok "Super-Shift-3 over Mission Control saved a picture" || bad "no picture over Mission Control"
ctl mission-control
sleep 1

# 2. the whole screen, 3 s
ctl "record screen"
$VIN move 200 200 wait 500 move 900 500 wait 500 move 400 300
sleep 2.2
ctl "record stop"
for _ in $(seq 1 50); do ls "$T/videos/"*.mp4 >/dev/null 2>&1 && break; sleep 0.2; done
f=$(ls "$T/videos/"*.mp4 2>/dev/null | head -1)
if [ -n "$f" ]; then
  info=$(ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,width,height,nb_frames:format=duration -of csv=p=0 "$f" | tr '\n' ' ')
  echo "      $info"
  case "$info" in
    h264,1280,720,*) ok "screen recording: H.264 1280x720" ;;
    *) bad "screen recording: $info" ;;
  esac
  dur=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$f")
  awk -v d="$dur" 'BEGIN { exit !(d > 2.4 && d < 4.0) }' && ok "about 3 s long ($dur s)" || bad "length $dur s"
  ffmpeg -v error -i "$f" -f null - 2>"$T/decode.log" && [ ! -s "$T/decode.log" ] && ok "decodes without errors" || bad "decode errors: $(head -3 "$T/decode.log")"
  ffmpeg -v error -ss 1.5 -i "$f" -frames:v 1 "$T/frame.png" 2>/dev/null && [ -n "${KEEP:-}" ] && cp "$T/frame.png" "$KEEP-screen.png"
  [ -n "${KEEP:-}" ] && cp "$f" "$KEEP-screen.mp4"
  rm -f "$f"
else
  bad "no screen recording"
fi

# 3. a portion, stopped with Ctrl-Super-Esc
ctl "record area 101 81 501 301"
sleep 2
$VIN key ctrl+super+Escape
for _ in $(seq 1 50); do ls "$T/videos/"*.mp4 >/dev/null 2>&1 && break; sleep 0.2; done
f=$(ls "$T/videos/"*.mp4 2>/dev/null | head -1)
if [ -n "$f" ]; then
  info=$(ffprobe -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0 "$f")
  [ "$info" = "500,300" ] && ok "portion recording 500x300 (made even)" || bad "portion recording: $info"
  [ -n "${KEEP:-}" ] && cp "$f" "$KEEP-area.mp4"
else
  bad "no portion recording (Ctrl-Super-Esc)"
fi
grep -E "recording|screenshot" "$T/comp.log" | sed 's/^/      /'
kill $CP 2>/dev/null; wait $CP 2>/dev/null
pkill -P $$ 2>/dev/null
rm -rf "$T"
exit $fail
