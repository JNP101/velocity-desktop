#!/bin/sh
# os/debian/build.sh's steps that run inside the Debian build environment (as its root):
#   inside.sh wlroots          wlroots 0.19's .deb (release tarball, checked) into /work/repo
#   inside.sh desktop VERSION  velocity-shell-desktop's .deb from /src (the checkout's files) into /work/repo
#   inside.sh kernel           Linux from kernel.org (os/debian/kernel) as a .deb into /work/repo
#   inside.sh iso NAME         the live ISO from /work/rootfs into /work/out/NAME
set -eu
export DEBIAN_FRONTEND=noninteractive
J="$(nproc)"
say() { printf '\033[1m[velocityos-debian]\033[0m %s\n' "$*"; }
mkdir -p /work/dl /work/build /work/repo /work/out

index() { (cd /work/repo && apt-ftparchive packages . > Packages); }

case "$1" in
wlroots)
    V=0.19.3
    SHA=5d02693175e5afd9af5f10e3e4976d6e9249dc39a90eb17d23fa5f54b125ccc5
    KEY=34FF9526CFEF0E97A340E2E40FDE7BE0E88F5E48   # Simon Ser, wlroots' release key
    URL="https://gitlab.freedesktop.org/wlroots/wlroots/-/releases/$V/downloads/wlroots-$V.tar.gz"
    T=/work/dl/wlroots-$V.tar.gz
    if [ ! -f "$T" ]; then
        say "downloading wlroots $V"
        curl -fL --progress-bar -o "$T.part" "$URL"
        curl -fsSL -o "$T.sig" "$URL.sig"
        mv "$T.part" "$T"
    fi
    echo "$SHA  $T" | sha256sum -c --quiet
    G="$(mktemp -d)"
    GNUPGHOME="$G" gpg -q --keyserver hkps://keys.openpgp.org --recv-keys "$KEY"
    GNUPGHOME="$G" gpg -q --status-fd 1 --verify "$T.sig" "$T" | grep -q "VALIDSIG $KEY" || { echo "bad signature: $T" >&2; exit 1; }
    rm -rf "$G"
    D=/work/build/wlroots0.19-$V
    rm -rf "$D" /work/build/wlroots0.19_*
    cp "$T" "/work/build/wlroots0.19_$V.orig.tar.gz"
    tar -xf "$T" -C /work/build
    mv "/work/build/wlroots-$V" "$D"
    cp -r /src/os/debian/pkg/wlroots0.19/debian "$D/"
    cd "$D"
    apt-get build-dep -y ./
    say "building wlroots0.19"
    dpkg-buildpackage -b -us -uc -j"$J"
    rm -f /work/repo/wlroots0.19_*.deb
    mv /work/build/wlroots0.19_*.deb /work/repo/
    apt-get install -y --reinstall /work/repo/wlroots0.19_*.deb
    index
    ;;
desktop)
    VER="$2"
    D=/work/build/velocity-shell-desktop-$VER
    rm -rf /work/build/velocity-shell-desktop*
    cp -a /src "$D"
    cp -r /src/os/debian/pkg/velocity-shell-desktop/debian "$D/"
    cat > "$D/debian/changelog" <<CL
velocity-shell-desktop ($VER) trixie; urgency=medium

  * Built from the Velocity OS checkout.

 -- Velocity OS <velocityos@users.noreply.github.com>  $(date -R)
CL
    cd "$D"
    apt-get install -y /work/repo/wlroots0.19_*.deb
    apt-get build-dep -y ./
    say "building velocity-shell-desktop $VER"
    dpkg-buildpackage -b -us -uc -j"$J"
    rm -f /work/repo/velocity-shell-desktop_*.deb
    mv /work/build/velocity-shell-desktop_*.deb /work/repo/
    rm -f /work/build/velocity-shell-desktop-dbgsym_* /work/build/*.buildinfo /work/build/*.changes
    index
    ;;
kernel)
    # Linux as kernel.org releases it, set up as Debian's own kernel is (its config, for the same hardware) with
    # Velocity OS's changes on top (os/debian/kernel/velocity.config). Version and checksum: os/debian/kernel/release
    . /src/os/debian/kernel/release
    MAJOR="${V%%.*}"
    URL="https://cdn.kernel.org/pub/linux/kernel/v$MAJOR.x"
    T=/work/dl/linux-$V.tar.xz
    apt-get install -y -q --no-install-recommends bc bison flex libssl-dev libelf-dev libdw-dev dwarves cpio kmod \
        rsync python3 xz-utils zstd patch >/dev/null
    if [ ! -f "$T" ]; then
        say "downloading Linux $V"
        curl -fL --progress-bar -o "$T.part" "$URL/linux-$V.tar.xz"
        mv "$T.part" "$T"
    fi
    echo "$SHA  $T" | sha256sum -c --quiet
    # (kernel.org signs the tar itself: checked against the stable maintainers' keys, from kernel.org's WKD)
    curl -fsSL -o "$T.sign" "$URL/linux-$V.tar.sign"
    G="$(mktemp -d)"
    GNUPGHOME="$G" gpg -q --auto-key-locate clear,wkd --locate-keys gregkh@kernel.org sashal@kernel.org >/dev/null 2>&1 || true
    xz -dc "$T" | GNUPGHOME="$G" gpg -q --status-fd 1 --verify "$T.sign" - 2>/dev/null |
        grep -Eq "VALIDSIG ($KEYS)" || { echo "bad signature: $T" >&2; exit 1; }
    rm -rf "$G"
    D=/work/build/linux-$V
    rm -rf "$D" /work/build/linux-image-* /work/build/linux-headers-* /work/build/linux-libc-dev_* /work/build/linux-upstream*
    tar -xf "$T" -C /work/build
    cd "$D"
    # Velocity OS's panic screen (drm.panic_screen=velocity): its code and pictures beside drm_panic.c, which
    # learns its name (os/debian/kernel/panic; the pictures: tools/panic/bake.py)
    cp /src/os/debian/kernel/panic/drm_panic_velocity.c /src/os/debian/kernel/panic/drm_panic_velocity_art.h \
        drivers/gpu/drm/
    patch -p1 --forward --quiet < /src/os/debian/kernel/panic/drm_panic.patch
    # Debian's config for this suite (from its kernel package), then ours over it; what is new since takes its default
    rm -rf /work/build/debian-kernel && mkdir /work/build/debian-kernel
    DEB="$(apt-cache depends linux-image-amd64 | sed -n 's/^ *Depends: \(linux-image-[0-9].*\)$/\1/p' | head -1)"
    (cd /work/build/debian-kernel && apt-get download -q "$DEB" >/dev/null && dpkg-deb -x ./*.deb root)
    cp /work/build/debian-kernel/root/boot/config-* .config
    scripts/kconfig/merge_config.sh -m .config /src/os/debian/kernel/velocity.config >/dev/null
    make olddefconfig >/dev/null
    for o in FRAMEBUFFER_CONSOLE_DEFERRED_TAKEOVER DEBUG_INFO_NONE HYPERV DRM_PANIC; do
        grep -q "^CONFIG_$o=y" .config || { echo "kernel config: CONFIG_$o didn't stay on" >&2; exit 1; }
    done
    say "building Linux $V ($(nproc) jobs)"
    make -j"$J" bindeb-pkg KDEB_PKGVERSION="$V-1velocity" KDEB_SOURCENAME=linux-velocity >/work/build/linux.log 2>&1 ||
        { tail -40 /work/build/linux.log >&2; exit 1; }
    rm -f /work/repo/linux-image-*.deb
    mv /work/build/linux-image-[0-9]*_"$V-1velocity"_amd64.deb /work/repo/
    rm -rf "$D" /work/build/debian-kernel /work/build/linux-headers-* /work/build/linux-libc-dev_* /work/build/linux-image-*-dbg_*
    index
    ;;
iso)
    NAME="$2"
    R=/work/rootfs
    T=/work/iso-tree
    rm -rf "$T"
    mkdir -p "$T/live" "$T/boot/grub"
    K="$(ls "$R"/boot/vmlinuz-* | sort -V | tail -1)"
    KV="${K##*/vmlinuz-}"
    install -m 644 "$K" "$T/live/vmlinuz"
    install -m 644 "$R/boot/initrd.img-$KV" "$T/live/initrd.img"
    say "squashing the live system"
    mksquashfs "$R" "$T/live/filesystem.squashfs" -noappend -comp zstd -Xcompression-level 15 -b 1M \
        -wildcards -e 'proc/*' 'sys/*' 'dev/*' 'run/*' 'tmp/*'
    du -sx --block-size=1 "$R" | cut -f1 > "$T/live/filesystem.size"
    # Velocity OS Recovery (build.sh recovery): its kernel, initramfs and system, which velocityos-install puts
    # on the installed computer (its EFI system partition and its own partition)
    RC=/work/recovery
    mkdir -p "$T/recovery"
    K="$(ls "$RC"/boot/vmlinuz-* | sort -V | tail -1)"
    KV="${K##*/vmlinuz-}"
    install -m 644 "$K" "$T/recovery/vmlinuz"
    install -m 644 "$RC/boot/initrd.img-$KV" "$T/recovery/initrd.img"
    say "squashing Velocity OS Recovery"
    mksquashfs "$RC" "$T/recovery/recovery.squashfs" -noappend -comp zstd -Xcompression-level 15 -b 1M \
        -wildcards -e 'proc/*' 'sys/*' 'dev/*' 'run/*' 'tmp/*' 'boot/*'
    install -m 644 /src/os/debian/grub.cfg "$T/boot/grub/grub.cfg"
    say "making the ISO (UEFI only)"
    # grub-mkrescue makes a medium for every GRUB platform installed: without grub-pc-bin, UEFI alone
    # (an environment bootstrapped before the edition went UEFI-only still has it)
    if dpkg -s grub-pc-bin >/dev/null 2>&1; then apt-get purge -y -q grub-pc-bin >/dev/null; fi
    rm -f "/work/out/$NAME"
    grub-mkrescue -o "/work/out/$NAME" "$T" -- -volid VELOCITYOS_DEB
    chmod 644 "/work/out/$NAME"
    ;;
*) echo "inside.sh: unknown step $1" >&2; exit 2 ;;
esac
