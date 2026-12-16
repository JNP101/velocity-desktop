#!/usr/bin/env bash
# Removes an installed Velocity OS (installed by scripts/install.sh) and its
# login-screen entry. Your settings in ~/.config/velocityos stay.
#   sudo /opt/velocityos/bin/uninstall.sh
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
PREFIX="$(dirname "$HERE")"
if [ ! -f "$PREFIX/.installed-prefix" ] || [ ! -x "$PREFIX/bin/velocity-shell" ]; then
  echo "$PREFIX doesn't look like a Velocity OS install; nothing removed." >&2
  exit 1
fi
if [ "$(id -u)" != 0 ] && [ ! -w "$(dirname "$PREFIX")" ]; then
  exec sudo "$0" "$@"
fi
entry=/usr/share/wayland-sessions/velocityos.desktop
if [ -f "$entry" ] && grep -q "^Exec=$PREFIX/bin/velocityos-session" "$entry"; then rm -f "$entry"; fi
service=/usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.velocity.service
if [ -f "$service" ] && grep -q "^Exec=$PREFIX/bin/velocity-files" "$service"; then
  rm -f "$service" /usr/share/xdg-desktop-portal/portals/velocity.portal
fi
xdpw=/etc/xdg/xdg-desktop-portal-wlr/VelocityOS
if [ -f "$xdpw" ] && grep -q "^chooser_cmd=$PREFIX/bin/velocity-shell" "$xdpw"; then rm -f "$xdpw"; fi
autostart=/usr/lib/systemd/user/xdg-desktop-autostart.target.d/50-velocityos.conf
if [ -f "$autostart" ]; then
  rm -f "$autostart"
  rmdir --ignore-fail-on-non-empty "$(dirname "$autostart")" 2>/dev/null || true
fi
policy=/usr/share/polkit-1/actions/org.velocityos.firewall.policy
if [ -f "$policy" ] && grep -q "$PREFIX/libexec/velocityos/velocity-firewall" "$policy"; then rm -f "$policy"; fi
for name in boot zram hosts; do
  policy=/usr/share/polkit-1/actions/org.velocityos.$name.policy
  if [ -f "$policy" ] && grep -q "$PREFIX/libexec/velocityos/velocity-$name" "$policy"; then rm -f "$policy"; fi
done
rm -rf "$PREFIX"
echo "[velocityos] removed $PREFIX"
