#!/bin/sh
# Runs inside Velocity OS Recovery's system as os/debian/build.sh recovery makes it (after its packages,
# os/debian/recovery/rootfs and the initramfs's files from os/debian/rootfs are in): languages, the
# session (as root, no login), the boot splash and the initramfs.
set -eu
export DEBIAN_FRONTEND=noninteractive

# the user interface's languages, as Velocity OS's
for l in 'en_US.UTF-8 UTF-8' 'th_TH.UTF-8 UTF-8' 'vi_VN UTF-8' 'zh_CN.UTF-8 UTF-8' 'ja_JP.UTF-8 UTF-8'; do
    sed -i "s/^# *$l\$/$l/" /etc/locale.gen
    grep -q "^$l\$" /etc/locale.gen || echo "$l" >> /etc/locale.gen
done
locale-gen
update-locale LANG=en_US.UTF-8

# Velocity OS's name (our os-release, as the System's)
if ! dpkg-divert --list /etc/os-release | grep -q velocityos; then
    cp /etc/os-release /tmp/os-release.velocityos
    rm -f /etc/os-release
    dpkg-divert --package velocityos --rename --divert /etc/os-release.debian --add /etc/os-release
    mv /tmp/os-release.velocityos /etc/os-release
fi
echo velocity-recovery > /etc/hostname
printf '127.0.0.1\tlocalhost\n127.0.1.1\tvelocity-recovery\n' > /etc/hosts

# greetd starts Recovery's session as root, no login (os/debian/recovery/rootfs/etc/greetd/config.toml)
systemctl enable greetd
systemctl set-default graphical.target
systemctl mask getty@tty1.service
# nothing Recovery doesn't need at start (udisks2 starts when Disk Utility asks for it)
systemctl mask apt-daily.timer apt-daily-upgrade.timer e2scrub_reap.service 2>/dev/null || true

# the boot splash in the initramfs, and the initramfs (scripts/velocity: velocity.recovery=)
plymouth-set-default-theme velocityos
for k in /boot/vmlinuz-*; do
    v="${k#/boot/vmlinuz-}"
    if [ -e "/boot/initrd.img-$v" ]; then update-initramfs -u -k "$v"; else update-initramfs -c -k "$v"; fi
done

: > /etc/machine-id
rm -f /var/lib/dbus/machine-id
apt-get clean
rm -rf /var/lib/apt/lists/* /usr/share/doc/* /usr/share/man/* /usr/share/info/*
