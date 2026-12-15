#!/usr/bin/env bash
# Nearby's phone protocol against an independent implementation of it (tools/headless/nearby-peer:
# rquickshare's library), in a headless Weston, on this machine:
#   1. the peer sends a photo and a note to Nearby's service; the question is answered yes; same bytes?
#   2. the same, answered no: nothing may arrive
#   3. the Nearby window finds the peer over mDNS (Avahi) and sends it a file and a folder; same bytes?
# Pictures of each step go to OUT. Needs cargo and protoc (protobuf-compiler, or PROTOC=path) to build the
# peer once (into build/nearby-peer), and avahi-daemon running for step 3.
#   tools/headless/nearby-phone-test.sh [OUT]
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$(mktemp -d -t velocity-nearby-phone.XXXXXX)}"
mkdir -p "$OUT"
export CARGO_TARGET_DIR="$ROOT/build/nearby-peer"
PEER="$CARGO_TARGET_DIR/debug/nearby-peer"
if [ ! -x "$PEER" ]; then
  command -v cargo >/dev/null || { echo "needs cargo (rustup.rs)"; exit 2; }
  [ -n "${PROTOC:-}" ] || command -v protoc >/dev/null || { echo "needs protoc: sudo apt install protobuf-compiler (or PROTOC=path)"; exit 2; }
  echo "building the peer (once)..."
  (cd "$ROOT/tools/headless/nearby-peer" && cargo build -q) || exit 2
fi
fail=0
W="$(mktemp -d -t velocity-nearby-phone-run.XXXXXX)"
SOCK="velocity-nearby-phone-$$"
weston --backend=headless --renderer=pixman --width=1400 --height=900 --shell=desktop --socket="$SOCK" \
       --idle-time=0 --debug --log="$W/weston.log" 2>/dev/null &
WPID=$!
cleanup() {
  for p in ${PIDS:-}; do kill "$p" 2>/dev/null; done
  for p in $(pgrep -f "$ROOT/build/velocity-nearby --incoming"); do kill "$p" 2>/dev/null; done
  kill "$WPID" 2>/dev/null; wait 2>/dev/null; rm -rf "$W"
}
trap cleanup EXIT
for _ in $(seq 100); do [ -S "$XDG_RUNTIME_DIR/$SOCK" ] && break; sleep 0.05; done
export WAYLAND_DISPLAY="$SOCK"
shot() { (cd "$W" && weston-screenshooter >/dev/null 2>&1 && mv wayland-screenshot*.png "$OUT/$1.png"); }

# ---- 1 and 2: the peer sends, Nearby's service takes it in
receive() {   # ANSWER (1 | decline), picture name
  local H="$W/recv-$2"
  mkdir -p "$H/home/Downloads" "$H/cfg" "$H/send"
  head -c 2500000 /dev/urandom > "$H/send/photo.jpg"; echo "hello" > "$H/send/note.txt"
  HOME="$H/home" XDG_CONFIG_HOME="$H/cfg" VELOCITY_NEARBY_ID="recv-$2" VELOCITY_NEARBY_NAME="Somchai Test" \
    VELOCITY_NEARBY_DEVICE="Velocity Laptop" VELOCITY_NEARBY_AUTOACCEPT="$1" "$ROOT/build/velocity-nearby" --serve 2>"$H/serve.log" &
  local SP=$!
  PIDS="$SP"
  sleep 1.5
  local port; port=$(grep -o "phones [0-9]*" "$H/serve.log" | awk '{print $2}')
  timeout 40 "$PEER" send "127.0.0.1:$port" "$H/send/photo.jpg" "$H/send/note.txt" >"$H/peer.log" 2>&1 &
  local PP=$!
  sleep 1.4; shot "$2-asked"
  wait $PP
  sleep 0.8; shot "$2-end"
  local code; code=$(grep -o 'pin=Some("[0-9]*")' "$H/peer.log" | head -1 | grep -o '[0-9]\{4\}')
  if [ "$1" = decline ]; then
    [ -z "$(ls -A "$H/home/Downloads")" ] && echo "declined: nothing arrived (code $code)" || { echo "FAIL: files arrived"; fail=1; }
  else
    cmp -s "$H/send/photo.jpg" "$H/home/Downloads/photo.jpg" && cmp -s "$H/send/note.txt" "$H/home/Downloads/note.txt" &&
      echo "received from the peer: the same bytes (code $code: compare with $OUT/$2-asked.png)" || { echo "FAIL: not received"; fail=1; }
  fi
  kill $SP 2>/dev/null; wait $SP 2>/dev/null
  for p in $(pgrep -f "$ROOT/build/velocity-nearby --incoming"); do kill "$p" 2>/dev/null; done
}
receive 1 1-receive
receive decline 2-decline

# ---- 3: the Nearby window sends to the peer (the one found sits at the top of the radar: 280, 191)
H="$W/send"
mkdir -p "$H/recv" "$H/cfg" "$H/send/album/sub"
head -c 1800000 /dev/urandom > "$H/send/video.mp4"; echo "one" > "$H/send/album/a.txt"
head -c 700000 /dev/urandom > "$H/send/album/sub/b.bin"
timeout 60 "$PEER" recv 47100 "$H/recv" >"$H/peer.log" 2>&1 &
PIDS="$!"
sleep 1
XDG_CONFIG_HOME="$H/cfg" VELOCITY_NEARBY_ID=send-1 VELOCITY_NEARBY_NAME="Ariz Test" VELOCITY_NEARBY_DEVICE="Velocity Desktop" \
  "$ROOT/build/velocity-nearby" "$H/send/video.mp4" "$H/send/album" --script "wait 150; click 280 191" 2>"$H/send.log" &
PIDS="$PIDS $!"
sleep 2.5; shot 3-found
sleep 6;   shot 3-sent
ok=1
for f in video.mp4 a.txt b.bin; do
  src=$(find "$H/send" -name "$f"); dst=$(find "$H/recv" -name "$f" | head -1)
  [ -n "$dst" ] && cmp -s "$src" "$dst" || ok=0
done
[ $ok = 1 ] && echo "sent to the peer: the same bytes" || { echo "FAIL: not sent (is avahi-daemon running?)"; fail=1; }
echo "pictures: $OUT"
exit $fail
