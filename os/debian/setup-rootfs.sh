#!/bin/sh
# Runs inside the Debian edition's live system as os/debian/build.sh makes it (after the packages and
# os/debian/rootfs are in): languages, the boot splash, services, and what velocityos-install needs later.
set -eu
export DEBIAN_FRONTEND=noninteractive

# the user interface's languages: English, Thai, Vietnamese, Simplified Chinese, Japanese
for l in 'en_US.UTF-8 UTF-8' 'th_TH.UTF-8 UTF-8' 'vi_VN UTF-8' 'zh_CN.UTF-8 UTF-8' 'ja_JP.UTF-8 UTF-8'; do
    sed -i "s/^# *$l\$/$l/" /etc/locale.gen
    grep -q "^$l\$" /etc/locale.gen || echo "$l" >> /etc/locale.gen
done
locale-gen
update-locale LANG=en_US.UTF-8

# the system calls itself Velocity OS: our /etc/os-release in place of base-files' link (diverted, so
# an update of base-files leaves it alone)
if ! dpkg-divert --list /etc/os-release | grep -q velocityos; then
    cp /etc/os-release /tmp/os-release.velocityos
    rm -f /etc/os-release
    dpkg-divert --package velocityos --rename --divert /etc/os-release.debian --add /etc/os-release
    mv /tmp/os-release.velocityos /etc/os-release
fi

# keyboards: US and Thai (GNOME's input sources, which velocityos-session reads), the console US
cat > /etc/default/keyboard <<'KB'
XKBMODEL="pc105"
XKBLAYOUT="us,th"
XKBVARIANT=","
XKBOPTIONS=""
BACKSPACE="guess"
KB
install -d /etc/dconf/profile /etc/dconf/db/local.d
printf 'user-db:user\nsystem-db:local\n' > /etc/dconf/profile/user
printf "[org/gnome/desktop/input-sources]\nsources=[('xkb', 'us'), ('xkb', 'th')]\n" > /etc/dconf/db/local.d/00-velocityos-keyboard
dconf update

# the login screen, the network, Bluetooth, Energy Mode
systemctl enable greetd NetworkManager bluetooth power-profiles-daemon
systemctl set-default graphical.target
# (greetd's own VT: no login prompt there)
systemctl mask getty@tty1.service

# ---- Brave, the web browser, from Brave's own repository (its key, over HTTPS from Brave), and the
# default for web pages
BRAVE=https://brave-browser-apt-release.s3.brave.com
curl -fsSLo /usr/share/keyrings/brave-browser-archive-keyring.gpg "$BRAVE/brave-browser-archive-keyring.gpg"
cat > /etc/apt/sources.list.d/brave-browser-release.sources <<SRC
Types: deb
URIs: $BRAVE/
Suites: stable
Components: main
Architectures: amd64
Signed-By: /usr/share/keyrings/brave-browser-archive-keyring.gpg
SRC
# (Brave's list only: the build's own repository, copy://, can't be reached from in here; Debian's lists
# are there from the bootstrap)
apt-get update -q -o Dir::Etc::SourceParts=- \
    -o Dir::Etc::SourceList=/etc/apt/sources.list.d/brave-browser-release.sources -o APT::Get::List-Cleanup=0
apt-get install -y -q --no-install-recommends brave-browser
cat > /etc/xdg/mimeapps.list <<'MIME'
[Default Applications]
x-scheme-handler/http=brave-browser.desktop
x-scheme-handler/https=brave-browser.desktop
text/html=brave-browser.desktop
application/xhtml+xml=brave-browser.desktop
MIME

# ---- Flatpak: more apps, kept in /var (on Data), with Flathub
install -d /etc/flatpak/remotes.d
curl -fsSLo /etc/flatpak/remotes.d/flathub.flatpakrepo https://dl.flathub.org/repo/flathub.flatpakrepo

# ---- the System as installed (velocityos-install, velocity-system): read-only, /data mounted on it by the
# initramfs (scripts/velocity), the EFI system partition at /boot/efi when velocity-system needs it
install -d /data /boot/efi
# the boot loader the installed computer starts: GRUB for UEFI, standalone (its modules inside), which
# finds the menu beside itself on the EFI system partition (/velocity/grub.cfg)
cat > /tmp/early.cfg <<'GRUB'
# (the modules stay in the memdisk: $prefix is left there, the menu's folder is $velocity)
insmod part_gpt
insmod fat
insmod regexp
insmod search_fs_file
insmod test
insmod configfile
# (GRUB's test doesn't stop at the first answer of -o: an empty $dev is never looked into)
if [ -n "$cmdpath" ]; then
    regexp --set=1:dev '^\(([^)]+)\)' "$cmdpath"
fi
if [ -n "$dev" ]; then
    if [ ! -f "($dev)/velocity/grub.cfg" ]; then set dev=; fi
fi
if [ -z "$dev" ]; then
    search --no-floppy --set=dev --file /velocity/grub.cfg
fi
set root=$dev
set velocity=($dev)/velocity
export velocity
# (source, not configfile: the menu is the top one, which Esc doesn't leave for GRUB's command line; a key
# pressed more than once as the computer starts lands on the menu still)
source $velocity/grub.cfg
GRUB
grub-mkstandalone -O x86_64-efi -o /usr/lib/velocityos/boot/BOOTX64.EFI --locales= --themes= --fonts= \
    "boot/grub/grub.cfg=/tmp/early.cfg"
rm -f /tmp/early.cfg
systemctl enable velocity-boot-good.service
# the kernel's panic screen in the system's language too (os/debian/kernel/panic)
systemctl enable velocity-panic-language.service

# the boot splash in the initramfs
plymouth-set-default-theme velocityos
# our own kernel can land before initramfs-tools' hook does, so a missing initramfs is made, not updated
for k in /boot/vmlinuz-*; do
    v="${k#/boot/vmlinuz-}"
    if [ -e "/boot/initrd.img-$v" ]; then update-initramfs -u -k "$v"; else update-initramfs -c -k "$v"; fi
done

# a machine id of its own for every boot (and every installed system)
: > /etc/machine-id
rm -f /var/lib/dbus/machine-id
apt-get clean
