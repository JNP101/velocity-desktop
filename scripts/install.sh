#!/usr/bin/env bash
# Builds Velocity OS (Release) and installs it into /opt/velocityos, plus a
# "Velocity OS" entry for the login screen (/usr/share/wayland-sessions).
# Run it as yourself: it builds as you and asks sudo only for the copy.
#
#   scripts/install.sh                     # build + install to /opt/velocityos
#   scripts/install.sh --prefix /opt/foo   # elsewhere
#   scripts/install.sh --no-build          # install what build-release/ has
#   scripts/install.sh --no-assets         # without ./wallpapers
#   scripts/install.sh --dest /tmp/stage   # stage into a directory (no sudo; for packaging/tests)
#   scripts/install.sh --greeter           # also Velocity OS's login screen: greetd's config in /etc/greetd
#                                          # (the old one kept as config.toml.before-velocityos)
#   scripts/install.sh --keep-old          # leave an install from before the rename (SphereOS) alone
#
# Velocity OS was called SphereOS. An install of it (/opt/sphereos, its login-screen entry, portal,
# screen-sharing and login-items files, /etc/sphereos) is removed once the new one is in place, and a
# login screen (greetd) that ran its greeter is switched to Velocity OS's. Your settings move from
# ~/.config/sphereos to ~/.config/velocityos at the first login (the old folder stays).
#
# Builds velocity-compositor, the session's compositor: needs wlroots 0.19 (see the note below).
# Afterwards: log out, pick "Velocity OS" with the gear button on the login
# screen, log in. Remove with: sudo /opt/velocityos/bin/uninstall.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX=/opt/velocityos
DEST=""
BUILD=1
ASSETS=1
SESSION=1
GREETER=0
KEEP_OLD=0
OLD_PREFIX=/opt/sphereos   # SphereOS: the name before Velocity OS
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) PREFIX="$2"; shift ;;
    --dest) DEST="$(mkdir -p "$2" && cd "$2" && pwd)"; shift ;;
    --no-build) BUILD=0 ;;
    --no-assets) ASSETS=0 ;;
    --no-session) SESSION=0 ;;
    --greeter) GREETER=1 ;;
    --keep-old) KEEP_OLD=1 ;;
    -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done
say() { printf '\033[1m[velocityos]\033[0m %s\n' "$*"; }
BUILD_DIR="$ROOT/build-release"

# ---- build (never as root: the tree stays yours)
if [ "$BUILD" = 1 ]; then
  if [ "$(id -u)" = 0 ]; then
    echo "Run this as your normal user (it calls sudo itself for the copy)." >&2
    exit 1
  fi
  missing=()
  for p in wayland-client wayland-egl wayland-cursor wayland-protocols egl glesv2 xkbcommon freetype2 harfbuzz \
           fontconfig gdk-pixbuf-2.0 libpng gio-2.0 gio-unix-2.0 libpulse libpulse-simple alsa libdrm libcrypto; do
    pkg-config --exists "$p" || missing+=("$p")
  done
  for t in cmake pkg-config wayland-scanner; do command -v "$t" >/dev/null || missing+=("$t"); done
  if [ ${#missing[@]} -gt 0 ]; then
    echo "Missing build dependencies: ${missing[*]}" >&2
    echo "On Ubuntu/Debian: sudo apt install build-essential cmake ninja-build pkg-config wayland-protocols \\" >&2
    echo "  libwayland-dev libegl-dev libgles-dev libxkbcommon-dev libfreetype-dev libharfbuzz-dev \\" >&2
    echo "  libfontconfig-dev libgdk-pixbuf-2.0-dev libpng-dev libglib2.0-dev libpulse-dev libasound2-dev \\" >&2
    echo "  libdrm-dev libssl-dev" >&2
    exit 1
  fi
  # velocity-compositor: the session runs on nothing else
  comp_missing=()
  for p in wlroots-0.19 wayland-server libinput xcb pangocairo cairo pixman-1; do
    pkg-config --exists "$p" || comp_missing+=("$p")
  done
  if [ ${#comp_missing[@]} -gt 0 ] && [ "$SESSION" = 1 ]; then
    echo "velocity-compositor, the session's compositor, can't be built (missing: ${comp_missing[*]})." >&2
    echo "  sudo apt install libwlroots-0.19-dev libinput-dev libxcb1-dev libpango1.0-dev libcairo2-dev libpixman-1-dev" >&2
    echo "  (--no-session installs the apps alone, for another desktop)" >&2
    exit 1
  fi
  gen=(); command -v ninja >/dev/null && gen=(-G Ninja)
  extra=()
  # reuse the Yoga checkout of the dev build instead of fetching it again
  [ -d "$ROOT/build/_deps/yoga-src" ] && extra+=("-DFETCHCONTENT_SOURCE_DIR_YOGA=$ROOT/build/_deps/yoga-src")
  if [ ! -f "$BUILD_DIR/CMakeCache.txt" ]; then
    say "configuring ($BUILD_DIR)"
    cmake -S "$ROOT" -B "$BUILD_DIR" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" "${extra[@]}"
  else
    cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_INSTALL_PREFIX="$PREFIX" >/dev/null
  fi
  say "building"
  cmake --build "$BUILD_DIR" --parallel
fi
[ -x "$BUILD_DIR/velocity-shell" ] || { echo "no build in $BUILD_DIR (drop --no-build)" >&2; exit 1; }

# ---- privileges for the copy
SUDO=()
target="${DEST:-/}"
if [ "$(id -u)" != 0 ] && { [ -z "$DEST" ] || [ ! -w "$DEST" ]; }; then
  SUDO=(sudo)
  say "installing into $target${PREFIX#/} needs root; sudo will ask for your password"
fi
run() { "${SUDO[@]}" "$@"; }

if [ "$SESSION" = 1 ] && [ ! -x "$BUILD_DIR/velocity-compositor" ]; then
  echo "velocity-compositor wasn't built: the Velocity OS session can't run without it" >&2
  exit 1
fi
# an older install's velocity-compositor must not stay behind when this build has none
if [ ! -x "$BUILD_DIR/velocity-compositor" ] && [ -e "$DEST$PREFIX/bin/velocity-compositor" ]; then
  say "removing the old velocity-compositor (this build has none)"
fi

# a previous install's binaries go away first (assets are replaced below)
if [ -d "$DEST$PREFIX/bin" ]; then run rm -f "$DEST$PREFIX"/bin/velocity-*; fi

say "installing to $DEST$PREFIX"
run env DESTDIR="$DEST" cmake --install "$BUILD_DIR" --prefix "$PREFIX" >/dev/null
# only our files: drop anything a bundled dependency (Yoga) installs
run rm -rf "$DEST$PREFIX/include" "$DEST$PREFIX/lib" "$DEST$PREFIX/share/cmake"

# Velocity OS fonts (Inter, Google Sans; OFL): scripts/get-fonts.sh puts them in data/fonts
if [ -d "$ROOT/data/fonts" ] && ls "$ROOT"/data/fonts/*.ttf >/dev/null 2>&1; then
  say "copying fonts (Inter, Google Sans)"
  run rm -rf "$DEST$PREFIX/share/velocityos/fonts"
  run mkdir -p "$DEST$PREFIX/share/velocityos"
  run cp -r "$ROOT/data/fonts" "$DEST$PREFIX/share/velocityos/fonts"
else
  say "note: no data/fonts (run scripts/get-fonts.sh for Inter and Google Sans; until then the system's fonts are used)"
fi

if [ "$ASSETS" = 1 ]; then
  # wallpapers/ is your own local, personal-use copy (git-ignored, never distributed)
  for d in wallpapers; do
    if [ -d "$ROOT/$d" ]; then
      say "copying $d/ (personal use)"
      run rm -rf "$DEST$PREFIX/$d"
      run cp -r "$ROOT/$d" "$DEST$PREFIX/$d"
    fi
  done
fi

if [ "$SESSION" = 1 ]; then
  sessions="$DEST/usr/share/wayland-sessions"
  say "login screen entry: $sessions/velocityos.desktop"
  run mkdir -p "$sessions"
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/velocityos.desktop" | run tee "$sessions/velocityos.desktop" >/dev/null
  run chmod 644 "$sessions/velocityos.desktop"
  # Open / Save dialogs as Files panels: xdg-desktop-portal only reads backends from /usr/share
  portals="$DEST/usr/share/xdg-desktop-portal/portals"
  services="$DEST/usr/share/dbus-1/services"
  say "portal (file chooser, permission dialogs): $portals/velocity.portal"
  run mkdir -p "$portals" "$services"
  run install -m 644 "$ROOT/session/velocity.portal" "$portals/velocity.portal"
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/org.freedesktop.impl.portal.desktop.velocity.service" |
    run tee "$services/org.freedesktop.impl.portal.desktop.velocity.service" >/dev/null
  run chmod 644 "$services/org.freedesktop.impl.portal.desktop.velocity.service"
  # screen sharing: xdg-desktop-portal-wlr asks in the shell's "Choose what to share" sheet. It reads
  # its config only from /etc/xdg (or ~/.config), in a file named after the desktop
  xdpw="$DEST/etc/xdg/xdg-desktop-portal-wlr"
  say "screen sharing chooser: $xdpw/VelocityOS"
  run mkdir -p "$xdpw"
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/xdg-desktop-portal-wlr.conf" | run tee "$xdpw/VelocityOS" >/dev/null
  run chmod 644 "$xdpw/VelocityOS"
  # login items: systemd 262 refuses manual starts of xdg-desktop-autostart.target,
  # which the session starts itself once the display environment is ready
  autostart="$DEST/usr/lib/systemd/user/xdg-desktop-autostart.target.d"
  say "login items: $autostart/50-velocityos.conf"
  run mkdir -p "$autostart"
  run install -m 644 "$ROOT/session/xdg-desktop-autostart.target.d/50-velocityos.conf" \
    "$autostart/50-velocityos.conf"
  # the firewall: pkexec runs libexec/velocityos/velocity-firewall{,-status}; polkit reads actions only
  # from /usr/share/polkit-1/actions (reading the rules needs no password, changing them an administrator)
  actions="$DEST/usr/share/polkit-1/actions"
  say "firewall (ufw): $actions/org.velocityos.firewall.policy"
  run mkdir -p "$actions"
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/polkit/org.velocityos.firewall.policy" |
    run tee "$actions/org.velocityos.firewall.policy" >/dev/null
  run chmod 644 "$actions/org.velocityos.firewall.policy"
  # Boot Manager: pkexec runs libexec/velocityos/velocity-boot{,-status} (the menu read without a password,
  # GRUB and the kernel's modules changed by an administrator)
  say "boot manager: $actions/org.velocityos.boot.policy"
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/polkit/org.velocityos.boot.policy" |
    run tee "$actions/org.velocityos.boot.policy" >/dev/null
  run chmod 644 "$actions/org.velocityos.boot.policy"
  # Memory Compression: pkexec runs libexec/velocityos/velocity-zram (an administrator)
  say "memory compression: $actions/org.velocityos.zram.policy"
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/polkit/org.velocityos.zram.policy" |
    run tee "$actions/org.velocityos.zram.policy" >/dev/null
  run chmod 644 "$actions/org.velocityos.zram.policy"
  # Hosts: pkexec runs libexec/velocityos/velocity-hosts-save (an administrator)
  say "hosts: $actions/org.velocityos.hosts.policy"
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/polkit/org.velocityos.hosts.policy" |
    run tee "$actions/org.velocityos.hosts.policy" >/dev/null
  run chmod 644 "$actions/org.velocityos.hosts.policy"
  # the lock screen (velocity-greeter --lock) checks passwords through PAM, as logging in does
  say "lock screen: $DEST/etc/pam.d/velocity-lock"
  run install -Dm644 "$ROOT/session/pam/velocity-lock" "$DEST/etc/pam.d/velocity-lock"
  # the colour emoji font (SphereColorEmoji, in <prefix>/share/fonts/velocityos): fontconfig finds it and
  # ranks it ahead of the other emoji fonts for every app through a rule in /etc/fonts/conf.d
  fcconf="$DEST/etc/fonts/conf.d"
  say "emoji font: $fcconf/71-velocityos-emoji.conf"
  run mkdir -p "$fcconf"
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/fontconfig/71-velocityos-emoji.conf" |
    run tee "$fcconf/71-velocityos-emoji.conf" >/dev/null
  run chmod 644 "$fcconf/71-velocityos-emoji.conf"
  if [ -z "$DEST" ] && command -v fc-cache >/dev/null; then run fc-cache -f "$PREFIX/share/fonts/velocityos" >/dev/null 2>&1 || true; fi
  command -v ufw >/dev/null || say "note: the firewall needs ufw (sudo apt install ufw)"
  # Media Device Manager (sample rate, buffer size) and the menu bar's camera light read PipeWire's tools
  command -v pw-dump >/dev/null && command -v pw-metadata >/dev/null ||
    say "note: Media Device Manager and the camera indicator need PipeWire's tools (sudo apt install pipewire-bin)"
  if [ ! -x /usr/libexec/xdg-desktop-portal-wlr ] && [ ! -x /usr/lib/xdg-desktop-portal-wlr ]; then
    say "note: screen sharing needs xdg-desktop-portal-wlr (sudo apt install xdg-desktop-portal-wlr)"
  fi
fi
# a login screen that runs SphereOS's greeter would be left without one once it is removed: switch it
if [ "$KEEP_OLD" = 0 ] && grep -qs 'sphereos-greeter' "$DEST/etc/greetd/config.toml"; then
  say "the login screen ran SphereOS's greeter: switching it to Velocity OS's"
  GREETER=1
fi
if [ "$GREETER" = 1 ]; then
  # the login screen: greetd runs velocityos-greeter (velocity-compositor --greeter + velocity-greeter)
  greetd="$DEST/etc/greetd"
  say "login screen: $greetd/config.toml (greetd)"
  run mkdir -p "$greetd" "$DEST/etc/velocityos"
  if [ -f "$greetd/config.toml.before-sphereos" ] && [ ! -f "$greetd/config.toml.before-velocityos" ]; then
    run mv "$greetd/config.toml.before-sphereos" "$greetd/config.toml.before-velocityos"
  fi
  if [ -f "$greetd/config.toml" ] && ! grep -q 'velocityos-greeter\|sphereos-greeter' "$greetd/config.toml"; then
    run cp -f "$greetd/config.toml" "$greetd/config.toml.before-velocityos"
  fi
  sed "s|@PREFIX@|$PREFIX|g" "$ROOT/session/greetd/config.toml" | run tee "$greetd/config.toml" >/dev/null
  run chmod 644 "$greetd/config.toml"
  # the old login screen's settings (its language) carry over
  if [ ! -f "$DEST/etc/velocityos/greeter.conf" ] && [ -f "$DEST/etc/sphereos/greeter.conf" ]; then
    run install -m 644 "$DEST/etc/sphereos/greeter.conf" "$DEST/etc/velocityos/greeter.conf"
  fi
  if [ ! -f "$DEST/etc/velocityos/greeter.conf" ]; then
    run install -m 644 "$ROOT/session/greetd/greeter.conf" "$DEST/etc/velocityos/greeter.conf"
  fi
  command -v greetd >/dev/null || [ -n "$DEST" ] || say "note: greetd isn't installed (sudo apt install greetd / pacman -S greetd)"
  [ -n "$DEST" ] || say "to use it: sudo systemctl disable gdm sddm lightdm 2>/dev/null; sudo systemctl enable greetd"
fi
# readable and runnable by every user of the machine
run chmod -R a+rX "$DEST$PREFIX"
# the apps' entries: which one opens which file type (Notepad, Fonts, Media Player...)
if [ -d "$DEST$PREFIX/share/applications" ] && command -v update-desktop-database >/dev/null; then
  run update-desktop-database -q "$DEST$PREFIX/share/applications" || true
fi
apps=$(ls "$DEST$PREFIX/share/applications"/org.velocityos.*.desktop 2>/dev/null | wc -l)
say "apps: $apps entries in $PREFIX/share/applications (Launchpad lists every one not marked NoDisplay)"
run sh -c "printf '%s\n' '$PREFIX' > '$DEST$PREFIX/.installed-prefix'"

# ---- SphereOS, the install from before the rename: gone now that Velocity OS is in place
remove_old() {
  local old="$DEST$OLD_PREFIX" f
  [ "$OLD_PREFIX" != "$PREFIX" ] || return 0
  if [ -d "$old" ] && { [ -f "$old/.installed-prefix" ] || [ -x "$old/bin/sphere-shell" ]; }; then
    say "removing SphereOS (the old name) from $old"
    # its files outside the prefix, each only if it is the old install's
    f="$DEST/usr/share/wayland-sessions/sphereos.desktop"
    grep -qs "$OLD_PREFIX/bin/sphereos-session" "$f" && run rm -f "$f"
    f="$DEST/usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.sphere.service"
    if grep -qs "$OLD_PREFIX/bin/sphere-files" "$f"; then
      run rm -f "$f" "$DEST/usr/share/xdg-desktop-portal/portals/sphere.portal"
    fi
    f="$DEST/etc/xdg/xdg-desktop-portal-wlr/SphereOS"
    grep -qs "$OLD_PREFIX/bin/sphere-shell" "$f" && run rm -f "$f"
    run rm -f "$DEST/usr/lib/systemd/user/xdg-desktop-autostart.target.d/50-sphereos.conf"
    run rm -rf "$old"
    OLD_REMOVED=1
  fi
  # the old login screen's settings, once nothing uses them
  if [ -d "$DEST/etc/sphereos" ] && ! grep -qs 'sphereos-greeter' "$DEST/etc/greetd/config.toml"; then
    run rm -rf "$DEST/etc/sphereos"
  fi
  return 0
}
OLD_REMOVED=0
[ "$KEEP_OLD" = 1 ] || remove_old

say "done."
if [ -z "$DEST" ]; then
  cat <<MSG

  Log out, click the gear icon on the login screen, choose "Velocity OS", log in.
  Already in a Velocity OS session: log out and in again, so the shell and compositor are the new ones
  (until then Launchpad, the menu bar and the window titlebars are the old build's).
  Session log:   ~/.local/state/velocityos/session.log   (compositor: \$XDG_RUNTIME_DIR/velocityos/weston.log)
  Uninstall:     sudo $PREFIX/bin/uninstall.sh
MSG
  if [ "$OLD_REMOVED" = 1 ]; then
    cat <<MSG
  SphereOS is removed. If you are in a SphereOS session now, log out soon: its programs are gone
  from $OLD_PREFIX. Your settings come over from ~/.config/sphereos at your next login.
MSG
  fi
fi
