#!/usr/bin/env bash
# Собирает xfiles_<версия>_<arch>.deb. Запускать из папки с исходниками:
#   bash build-deb.sh
# Нужны: build-essential libx11-dev
set -euo pipefail

VERSION="${VERSION:-1.$(date +%Y%m%d%H%M)}"
cd "$(dirname "$(readlink -f "$0")")"
ARCH="$(dpkg --print-architecture)"
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
chmod 755 "$STAGE"

cc -O2 -Wall -Wno-format-truncation -o xfiles xfiles.c -lX11 -lm
install -D -m 755 -s xfiles "$STAGE/usr/bin/xfiles"
install -D -m 644 README.md "$STAGE/usr/share/doc/xfiles/README.md"

mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<CONTROL
Package: xfiles
Version: $VERSION
Section: x11
Priority: optional
Architecture: $ARCH
Depends: libc6, libx11-6, coreutils, findutils
Recommends: xfonts-base, xdg-utils, sudo
Maintainer: local <root@localhost>
Description: Minimal Xlib file manager
 Plain Xlib, no toolkit. Copy/move/delete run through cp, mv and rm.
 Icons are drawn by the program; text uses the core X fonts (xfonts-base).
CONTROL

OUT="xfiles_${VERSION}_${ARCH}.deb"
dpkg-deb --root-owner-group --build "$STAGE" "$OUT"
echo "Готово: $(pwd)/$OUT"
