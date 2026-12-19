#!/usr/bin/env bash
# Builds Velocity OS's Debian edition: a USB stick's image (.img: the live system, which installs Velocity OS,
# and Recovery) on Debian 13 (trixie) with the Velocity OS desktop, and the System image beside it (.system,
# with its .sha256): the live medium's squashfs, which an
# installed computer runs read-only from a slot of its own and takes as an update (velocity-system update;
# velocityos-install says how the disk is laid out). The Arch-based edition is os/build.sh; this one needs no root: mmdebstrap builds the Debian
# trees in a user namespace (--mode=unshare; as root it uses root mode) and everything Debian-specific
# (apt, dpkg-buildpackage, mksquashfs, mkfs.fat) runs inside a Debian build environment.
#
#   os/debian/build.sh            # all of it: bootstrap, package, kernel, rootfs (and boot), recovery, img
#   os/debian/build.sh bootstrap  # the Debian build environment (WORK/env)
#   os/debian/build.sh package    # the .debs (os/debian/pkg: wlroots0.19, velocity-shell-desktop) into WORK/data/repo
#   os/debian/build.sh kernel     # Linux from kernel.org (os/debian/kernel) as a .deb into WORK/data/repo
#   os/debian/build.sh boot       # Velocity Boot, the boot loader (src/boot), into WORK/data/boot (rootfs
#                                 # builds it too, and puts it in the System)
#   os/debian/build.sh rootfs     # the live system (os/debian/packages.list + os/debian/rootfs) into WORK/data/rootfs
#   os/debian/build.sh recovery   # Velocity OS Recovery (os/debian/recovery) into WORK/data/recovery: the USB
#                                 # stick's /recovery, which velocityos-install puts on a partition of its own
#   os/debian/build.sh img        # the USB stick's image and the .system update from the live system, into
#                                 # os/out/: velocityOS-Linux_DATE.rBUILD-amd64.img (BUILD: the commits so far)
#   os/debian/build.sh shell      # a shell in the build environment
#   os/debian/build.sh clean      # delete WORK (the downloads too)
#
# WORK: /var/tmp/velocityos-debian-<user> (root: /var/lib/velocityos-debian-build). It is outside your home
# because the namespace's root (one of your subordinate ids, /etc/subuid) can't go through a home that is
# closed to others. Needs: apt and dpkg (mmdebstrap and Debian's keyring are fetched into WORK if missing),
# a subuid / subgid range and newuidmap (uidmap), unshare (util-linux), git; about 15 GB free.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SUITE=trixie
MIRROR="${MIRROR:-http://deb.debian.org/debian}"
SECURITY="${SECURITY:-http://security.debian.org/debian-security}"
COMPONENTS="main contrib non-free non-free-firmware"
if [ "$(id -u)" = 0 ]; then WORK="${WORK:-/var/lib/velocityos-debian-build}"; MODE=root
else WORK="${WORK:-/var/tmp/velocityos-debian-$(id -un)}"; MODE=unshare; fi
ENV="$WORK/env"          # the Debian build environment
DATA="$WORK/data"        # what is built (owned by the namespace's root): repo, build, rootfs, out
SRC="$WORK/src"          # the checkout's files, as the builds see them (/src)
OUT="$ROOT/os/out"

say() { printf '\033[1m[velocityos-debian]\033[0m %s\n' "$*"; }
die() { printf '\033[1;31m[velocityos-debian]\033[0m %s\n' "$*" >&2; exit 1; }

# ------------------------------------------------------------------ tools
# mmdebstrap and Debian's archive keyring: the system's, else downloaded with apt (checked by apt) into WORK
MM="" KEYRING=""
tools() {
    mkdir -p "$WORK/tools"
    chmod 755 "$WORK" "$WORK/tools"
    command -v apt-get >/dev/null && command -v dpkg >/dev/null || die "needs apt and dpkg (a Debian or Ubuntu system)"
    if command -v mmdebstrap >/dev/null; then MM="$(command -v mmdebstrap)"
    else
        MM="$WORK/tools/root/usr/bin/mmdebstrap"
        if [ ! -x "$MM" ]; then
            say "fetching mmdebstrap"
            (cd "$WORK/tools" && apt-get download mmdebstrap >/dev/null && dpkg-deb -x mmdebstrap_*.deb root && rm -f mmdebstrap_*.deb)
        fi
    fi
    KEYRING=/usr/share/keyrings/debian-archive-keyring.gpg
    if [ ! -f "$KEYRING" ]; then
        KEYRING="$WORK/tools/root/usr/share/keyrings/debian-archive-keyring.gpg"
        if [ ! -f "$KEYRING" ]; then
            say "fetching Debian's archive keyring"
            (cd "$WORK/tools" && apt-get download debian-archive-keyring >/dev/null &&
             dpkg-deb -x debian-archive-keyring_*.deb root && rm -f debian-archive-keyring_*.deb)
        fi
        [ -f "$KEYRING" ] || die "no Debian archive keyring"
    fi
    if [ "$MODE" = unshare ]; then
        command -v newuidmap >/dev/null || die "needs newuidmap / newgidmap (the uidmap package)"
        grep -q "^$(id -un):" /etc/subuid || die "no subordinate user ids for $(id -un) in /etc/subuid"
    fi
}

# a command as the namespace's root, with the same ids mmdebstrap uses (outside: your subordinate ids)
asroot() { "$MM" --unshare-helper "$@"; }
# remove what the namespace's root owns (shifted by one, as mmdebstrap's manual says)
remove() {
    local d
    for d in "$@"; do
        [ -e "$d" ] || continue
        if [ "$MODE" = root ]; then rm -rf --one-file-system "$d"
        else unshare --map-root-user --map-auto rm -rf --one-file-system "$d"; fi
    done
}
# DATA belongs to the namespace's root, so the builds can write there
data_dir() {
    [ -d "$DATA" ] && return 0
    mkdir -p "$DATA"
    [ "$MODE" = root ] || unshare --map-root-user --map-auto chown 1:1 "$DATA"
}

# the checkout's files (what git tracks or would track, and data/fonts) at SRC: readable by the namespace
export_src() {
    say "copying the checkout's files"
    rm -rf "$SRC"
    mkdir -p "$SRC"
    git -C "$ROOT" ls-files -z --cached --others --exclude-standard |
        (cd "$ROOT" && tar --null --ignore-failed-read -T - -cf - 2>/dev/null) | tar -xf - -C "$SRC"
    [ -d "$ROOT/data/fonts" ] && cp -r "$ROOT/data/fonts" "$SRC/data/" || true
    chmod -R a+rX "$SRC"
}

# a command inside the build environment, as its root, with /src and /work
inenv() {
    asroot /bin/sh -c '
        set -e
        CH="$1" SRC="$2" DATA="$3"; shift 3
        mount --make-rprivate / 2>/dev/null || true
        mount -t proc proc "$CH/proc"
        mount --rbind /sys "$CH/sys"
        mount --rbind /dev "$CH/dev"
        mount -t tmpfs tmpfs "$CH/tmp"
        mount -t tmpfs tmpfs "$CH/run"
        mkdir -p "$CH/src" "$CH/work"
        mount --bind "$SRC" "$CH/src"
        mount --bind "$DATA" "$CH/work"
        cp -L /etc/resolv.conf "$CH/etc/resolv.conf"
        exec chroot "$CH" /usr/bin/env -i HOME=/root TERM="${TERM:-xterm}" LANG=C.UTF-8 \
            PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin "$@"
    ' sh "$ENV" "$SRC" "$DATA" "$@"
}

mirrors() {
    echo "deb $MIRROR $SUITE $COMPONENTS"
    echo "deb $MIRROR $SUITE-updates $COMPONENTS"
    echo "deb $SECURITY $SUITE-security $COMPONENTS"
}

# ------------------------------------------------------------------ bootstrap
bootstrap() {
    tools
    data_dir
    if [ ! -x "$ENV/usr/bin/apt-get" ]; then
        remove "$ENV"
        say "making the Debian $SUITE build environment"
        mapfile -t M < <(mirrors)
        "$MM" --mode="$MODE" --variant=apt --keyring="$KEYRING" --components="${COMPONENTS// /,}" \
            --include=build-essential,dpkg-dev,debhelper,fakeroot,git,curl,ca-certificates,gnupg,dirmngr,apt-utils,cmake,ninja-build,meson,pkgconf,squashfs-tools,mtools,dosfstools,gdisk \
            "$SUITE" "$ENV" "${M[@]}"
    fi
}

# ------------------------------------------------------------------ package
package() {
    bootstrap
    export_src
    inenv apt-get update -qq
    # (wlroots only once: REBUILD=1 builds it again)
    if [ -n "${REBUILD:-}" ] || ! ls "$DATA"/repo/wlroots0.19_*.deb >/dev/null 2>&1; then
        inenv /src/os/debian/inside.sh wlroots
    fi
    local n h
    n="$(git -C "$ROOT" rev-list --count HEAD)"; h="$(git -C "$ROOT" rev-parse --short HEAD)"
    inenv /src/os/debian/inside.sh desktop "0.1.0+r$n.g$h"
    say "packages: $(cd "$DATA/repo" && echo *.deb)"
}

# ------------------------------------------------------------------ boot
# Velocity Boot (src/boot): the installed computer's boot loader, an EFI program, into WORK/data/boot
boot() {
    bootstrap
    export_src
    inenv /src/os/debian/inside.sh boot
    say "boot loader: $DATA/boot/velocityboot.efi"
}

# ------------------------------------------------------------------ kernel
# (once for each release in os/debian/kernel/release: REBUILD=1 builds it again)
kernel_deb() {
    local v; v="$(sed -n 's/^V=//p' "$ROOT/os/debian/kernel/release")"
    ls "$DATA"/repo/linux-image-"$v"-velocity_*.deb 2>/dev/null | head -1
}
kernel() {
    bootstrap
    if [ -z "${REBUILD:-}" ] && [ -n "$(kernel_deb)" ]; then say "kernel: $(basename "$(kernel_deb)")"; return; fi
    export_src
    inenv apt-get update -qq
    inenv /src/os/debian/inside.sh kernel
    say "kernel: $(basename "$(kernel_deb)")"
}

# ------------------------------------------------------------------ rootfs
rootfs() {
    bootstrap
    ls "$DATA"/repo/velocity-shell-desktop_*.deb >/dev/null 2>&1 || package
    [ -n "$(kernel_deb)" ] || kernel
    boot   # (Velocity Boot as the checkout has it now: a few seconds)
    export_src   # (the overlay and the setup script as they are now)
    local pkgs kpkg
    # (linux-image-velocity in the list: the kernel step's package, by its name)
    kpkg="$(basename "$(kernel_deb)")"; kpkg="${kpkg%%_*}"
    pkgs="$(sed 's/#.*//' "$ROOT/os/debian/packages.list" | sed "s/^linux-image-velocity\$/$kpkg/" | xargs | tr ' ' ',')"
    # what this System is (velocity-system and the boot menu show it): the release and the build
    local ver
    ver="$(sed -n 's/^VERSION_ID=//p' "$ROOT/os/debian/rootfs/etc/os-release") ($(date +%Y.%m.%d).r$(git -C "$ROOT" rev-list --count HEAD))"
    remove "$DATA/rootfs"
    asroot mkdir "$DATA/rootfs"   # (DATA is the namespace root's: mmdebstrap can't make it from outside)
    say "making the live system"
    # (the files from the checkout come in as their owner, uid 1000: they are made root's and not writable by
    # others, else the first account - uid 1000 too - would own /, /etc, /usr and what is in them)
    mapfile -t M < <(mirrors)
    "$MM" --mode="$MODE" --variant=important --keyring="$KEYRING" --components="${COMPONENTS// /,}" \
        --aptopt='APT::Install-Recommends "false"' \
        --include="$pkgs" \
        --customize-hook="sync-in $SRC/os/debian/rootfs /" \
        --customize-hook='mkdir -p "$1/etc/velocityos" "$1/usr/lib/velocityos/boot"' \
        --customize-hook="cp $DATA/boot/velocityboot.efi \"\$1/usr/lib/velocityos/boot/\"" \
        --customize-hook="echo '$ver' > \"\$1/usr/lib/velocityos/version\"" \
        --customize-hook="copy-in $SRC/session/greetd/greeter.conf /etc/velocityos" \
        --customize-hook="copy-in $SRC/os/debian/setup-rootfs.sh /tmp" \
        --customize-hook='chroot "$1" sh -c "find / -xdev \( -uid 1000 -o -gid 1000 \) ! -type l -exec chmod go-w {} + ; find / -xdev \( -uid 1000 -o -gid 1000 \) -exec chown -h root:root {} +"' \
        --customize-hook='chroot "$1" /bin/sh /tmp/setup-rootfs.sh' \
        --customize-hook='rm -f "$1/tmp/setup-rootfs.sh" "$1/etc/apt/sources.list"' \
        "$SUITE" "$DATA/rootfs" "${M[@]}" "deb [trusted=yes] copy://$DATA/repo ./"
}

# ------------------------------------------------------------------ recovery
# Velocity OS Recovery: Debian too, with the same kernel and desktop package, and only what Recovery needs
# (os/debian/recovery/packages.list); the System's initramfs scripts (velocity.recovery=), boot splash,
# quiet start and velocity-system come from os/debian/rootfs
RECOVERY_SHARED="etc/initramfs-tools etc/os-release etc/plymouth/plymouthd.conf usr/sbin/velocity-system
usr/lib/velocityos/velocity-bootenv usr/lib/velocityos/velocity-kernimg usr/lib/velocityos/velocity-failed-start usr/lib/systemd/system/emergency.service.d
usr/lib/systemd/system/getty@.service.d usr/lib/systemd/system/rescue.service.d"
recovery() {
    bootstrap
    ls "$DATA"/repo/velocity-shell-desktop_*.deb >/dev/null 2>&1 || package
    [ -n "$(kernel_deb)" ] || kernel
    export_src
    local pkgs kpkg ver f hooks=()
    kpkg="$(basename "$(kernel_deb)")"; kpkg="${kpkg%%_*}"
    pkgs="$(sed 's/#.*//' "$ROOT/os/debian/recovery/packages.list" | sed "s/^linux-image-velocity\$/$kpkg/" | xargs | tr ' ' ',')"
    ver="$(sed -n 's/^VERSION_ID=//p' "$ROOT/os/debian/rootfs/etc/os-release") ($(date +%Y.%m.%d).r$(git -C "$ROOT" rev-list --count HEAD))"
    for f in $RECOVERY_SHARED; do
        hooks+=(--customize-hook="mkdir -p \"\$1/$(dirname "$f")\"")
        if [ -d "$SRC/os/debian/rootfs/$f" ]; then hooks+=(--customize-hook="mkdir -p \"\$1/$f\"" --customize-hook="sync-in $SRC/os/debian/rootfs/$f /$f")
        else hooks+=(--customize-hook="copy-in $SRC/os/debian/rootfs/$f /$(dirname "$f")"); fi
    done
    remove "$DATA/recovery"
    asroot mkdir "$DATA/recovery"
    say "making Velocity OS Recovery"
    mapfile -t M < <(mirrors)
    "$MM" --mode="$MODE" --variant=important --keyring="$KEYRING" --components="${COMPONENTS// /,}" \
        --aptopt='APT::Install-Recommends "false"' \
        --include="$pkgs" \
        "${hooks[@]}" \
        --customize-hook="sync-in $SRC/os/debian/recovery/rootfs /" \
        --customize-hook='mkdir -p "$1/usr/lib/velocityos"' \
        --customize-hook="echo '$ver' > \"\$1/usr/lib/velocityos/version\"" \
        --customize-hook="copy-in $SRC/os/debian/recovery/setup-recovery.sh /tmp" \
        --customize-hook='chroot "$1" sh -c "find / -xdev \( -uid 1000 -o -gid 1000 \) ! -type l -exec chmod go-w {} + ; find / -xdev \( -uid 1000 -o -gid 1000 \) -exec chown -h root:root {} +"' \
        --customize-hook='chroot "$1" /bin/sh /tmp/setup-recovery.sh' \
        --customize-hook='rm -f "$1/tmp/setup-recovery.sh" "$1/etc/apt/sources.list"' \
        "$SUITE" "$DATA/recovery" "${M[@]}" "deb [trusted=yes] copy://$DATA/repo ./"
}

# ------------------------------------------------------------------ img
# The USB stick's image: write it to a USB stick whole (dd, balenaEtcher, Rufus in DD mode, GNOME Disks'
# Restore Disk Image) and start the computer from it: Velocity Boot starts the live system, which installs
# Velocity OS (UEFI only). Its partitions are an installed computer's (velocity-layout): the live system in
# KERN-A and ROOT-A, Recovery in KERN-C and ROOT-C, what the live system changes in STATE
img() {
    bootstrap
    [ -x "$DATA/rootfs/usr/bin/apt-get" ] || rootfs
    [ -x "$DATA/recovery/usr/bin/apt-get" ] || recovery
    boot   # (as the checkout has it now: a few seconds)
    local stamp ver name
    stamp="$(date +%Y.%m.%d).r$(git -C "$ROOT" rev-list --count HEAD)"
    ver="$(sed -n 's/^VERSION_ID=//p' "$ROOT/os/debian/rootfs/etc/os-release") ($stamp)"
    name="velocityOS-Linux_$stamp-amd64.img"
    inenv /src/os/debian/inside.sh img "$name" "$ver"
    mkdir -p "$OUT"
    cp --sparse=always "$DATA/out/$name" "$OUT/$name"
    asroot rm -f "$DATA/out/$name"
    # the System by itself: what velocity-system update writes into an installed computer's other slot
    local sys="${name%.img}.system"
    cp "$DATA/img/root-a.squashfs" "$OUT/$sys"
    (cd "$OUT" && sha256sum "$sys" > "$sys.sha256")
    say "done: $OUT/$name and $OUT/$sys"
}

case "${1:-all}" in
bootstrap) bootstrap ;;
package) package ;;
kernel) kernel ;;
boot) boot ;;
rootfs) rootfs ;;
img) img ;;
recovery) recovery ;;
all) package; kernel; rootfs; recovery; img ;;
shell) bootstrap; inenv /bin/bash -l ;;
clean) tools; remove "$ENV" "$DATA"; rm -rf "$SRC" "$WORK/tools"; say "cleaned $WORK" ;;
*) die "unknown step: $1 (bootstrap, package, kernel, boot, rootfs, recovery, img, all, shell, clean)" ;;
esac
