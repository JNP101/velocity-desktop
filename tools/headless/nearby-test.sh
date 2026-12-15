#!/usr/bin/env bash
# Nearby between two "computers" on this machine, in a headless Weston: a receiving service (its own
# home, Downloads and settings) and a Nearby window that sends it a file and a folder. Pictures of the
# window, the question and the end go to OUT; the files that arrived are compared with the ones sent.
#   tools/headless/nearby-test.sh [OUT]
#   ANSWER=decline tools/headless/nearby-test.sh      (the receiver says no: nothing may arrive)
# The loopback only (VELOCITY_NEARBY_LOOPBACK): the firewall doesn't come into it.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$(mktemp -d -t velocity-nearby.XXXXXX)}"
W="$(mktemp -d -t velocity-nearby-run.XXXXXX)"
mkdir -p "$OUT" "$W/home/Downloads" "$W/cfg-a" "$W/cfg-b" "$W/send/folder/sub"
cp "$ROOT/README.md" "$W/send/notes.md"
echo hello > "$W/send/folder/a.txt"
head -c 3000000 /dev/urandom > "$W/send/folder/sub/big.bin"
SOCK="velocity-nearby-$$"
weston --backend=headless --renderer=pixman --width=1400 --height=900 --shell=desktop --socket="$SOCK" \
       --idle-time=0 --debug --log="$W/weston.log" 2>/dev/null &
WPID=$!
cleanup() { kill "${SPID:-}" "${DPID:-}" 2>/dev/null; pkill -f "$ROOT/build/velocity-nearby --incoming" 2>/dev/null; kill "$WPID" 2>/dev/null; wait 2>/dev/null; rm -rf "$W"; }
trap cleanup EXIT
for _ in $(seq 100); do [ -S "$XDG_RUNTIME_DIR/$SOCK" ] && break; sleep 0.05; done
export WAYLAND_DISPLAY="$SOCK" VELOCITY_NEARBY_LOOPBACK=1
HOME="$W/home" XDG_CONFIG_HOME="$W/cfg-b" VELOCITY_NEARBY_ID=test-b VELOCITY_NEARBY_NAME="Somchai Test" \
  VELOCITY_NEARBY_DEVICE="Test Laptop" VELOCITY_NEARBY_AUTOACCEPT="${ANSWER:-1}" "$ROOT/build/velocity-nearby" --serve 2>"$W/serve.log" &
DPID=$!
sleep 1
# the one computer found sits at the top of the radar (window 560 x 580): its circle is at (280, 191)
XDG_CONFIG_HOME="$W/cfg-a" VELOCITY_NEARBY_ID=test-a VELOCITY_NEARBY_NAME="Ariz Test" \
  "$ROOT/build/velocity-nearby" "$W/send/notes.md" "$W/send/folder" --script "wait 90; click 280 191" 2>"$W/send.log" &
SPID=$!
shot() { (cd "$W" && weston-screenshooter >/dev/null 2>&1 && mv wayland-screenshot*.png "$OUT/$1.png"); }
sleep 2.5; shot 1-found
sleep 1.2; shot 2-asked
sleep 3;   shot 3-done
# (a busy machine may take longer: up to 20 s more for the files, or for an answer of no)
same() { cmp -s "$W/send/notes.md" "$W/home/Downloads/notes.md" && cmp -s "$W/send/folder/sub/big.bin" "$W/home/Downloads/folder/sub/big.bin" &&
         cmp -s "$W/send/folder/a.txt" "$W/home/Downloads/folder/a.txt"; }
asked=0
for _ in $(seq 40); do
  if [ "${ANSWER:-1}" = decline ]; then   # the question came and went
    if pgrep -f "$ROOT/build/velocity-nearby --incoming" >/dev/null; then asked=1; elif [ $asked = 1 ]; then break; fi
  else same && break; fi
  sleep 0.5
done
ok=0
if [ "${ANSWER:-1}" = decline ]; then
  [ -z "$(ls -A "$W/home/Downloads")" ] && echo "declined: nothing arrived" || { echo "FAIL: files arrived"; ok=1; }
else
  same && echo "received: the same bytes" || { echo "FAIL: not received"; ok=1; }
fi
echo "pictures: $OUT"
exit $ok
