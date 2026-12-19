#!/bin/sh
# The kernel panic screen (os/debian/kernel/panic), drawn by its own code into pictures, at each size given:
#
#   tools/panic/preview.sh OUTDIR [WIDTHxHEIGHT ...]     (default: 1280x800 1920x1080 2560x1440 3840x2160)
#
# LANG_=th|vi|zh|ja|en (the second message), REASON=..., UPTIME=seconds. Writes OUTDIR/WxH.ppm.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$1"; shift
[ $# -gt 0 ] || set -- 1280x800 1920x1080 2560x1440 3840x2160
B="$(mktemp -d)"
trap 'rm -rf "$B"' EXIT
# the kernel headers drm_panic_velocity.c includes: preview.c defines what it uses
mkdir -p "$B/linux/sched"
for h in moduleparam sched smp string sched/clock; do : > "$B/linux/$h.h"; done
cc -O2 -std=gnu11 -Wall -Wno-unused-function -I"$B" -I"$HERE/../../os/debian/kernel/panic" \
    -o "$B/preview" "$HERE/preview.c"
mkdir -p "$OUT"
for s in "$@"; do
    if "$B/preview" "$OUT/$s.ppm" "${s%x*}" "${s#*x}" "${LANG_:-en}" \
        "${REASON:-VFS: Unable to mount root fs on unknown-block(0,0)}" "${UPTIME:-2.39342}"; then
        echo "$OUT/$s.ppm"
    fi
done
