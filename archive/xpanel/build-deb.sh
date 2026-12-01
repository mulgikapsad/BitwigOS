#!/usr/bin/env bash
# Собирает xpanel_<версия>_<arch>.deb. Запускать из папки с исходниками:
#   bash build-deb.sh
# Нужны: build-essential libx11-dev (dpkg-deb входит в систему).
set -euo pipefail

# Версия растёт с каждой сборкой, иначе apt не заменит уже установленный пакет
VERSION="${VERSION:-3.$(date +%Y%m%d%H%M)}"
cd "$(dirname "$(readlink -f "$0")")"
ARCH="$(dpkg --print-architecture)"
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
chmod 755 "$STAGE"

cc -O2 -Wall -Wno-format-truncation -o xpanel xpanel.c -lX11 -lm
install -D -m 755 -s xpanel "$STAGE/usr/bin/xpanel"
install -D -m 644 README.md "$STAGE/usr/share/doc/xpanel/README.md"

mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<CONTROL
Package: xpanel
Version: $VERSION
Section: x11
Priority: optional
Architecture: $ARCH
Depends: libc6, libx11-6, wpasupplicant
Recommends: wireplumber, xfonts-base
Conflicts: miniqtpanel, minipanel
Replaces: miniqtpanel, minipanel
Maintainer: local <root@localhost>
Description: Minimal Xlib panel for Openbox (brightness, volume, Wi-Fi, battery)
 Plain Xlib, no Qt/GTK. Volume through wpctl/pactl, Wi-Fi through wpa_cli.
 Icons are drawn by the program; text uses the core X fonts (xfonts-base).
CONTROL

OUT="xpanel_${VERSION}_${ARCH}.deb"
dpkg-deb --root-owner-group --build "$STAGE" "$OUT"
echo "Готово: $(pwd)/$OUT"
