#!/usr/bin/env bash
# Собирает xpanel_<версия>_<arch>.deb. Запускать из папки с исходниками:
#   bash build-deb.sh
# Нужны: build-essential libx11-dev (dpkg-deb входит в Debian; на RPM-хостах
# пакет собирается напрямую через ar + tar + xz).
set -euo pipefail

VERSION="${VERSION:-3.$(date +%Y%m%d%H%M)}"
cd "$(dirname "$(readlink -f "$0")")"

if command -v dpkg >/dev/null 2>&1; then
    ARCH="$(dpkg --print-architecture)"
else
    case "$(uname -m)" in
        x86_64|amd64)         ARCH=amd64 ;;
        aarch64|arm64)        ARCH=arm64 ;;
        armv7*|armv6*|armhf)  ARCH=armhf ;;
        i386|i486|i586|i686)  ARCH=i386 ;;
        riscv64)              ARCH=riscv64 ;;
        ppc64le)              ARCH=ppc64el ;;
        s390x)                ARCH=s390x ;;
        *)                    ARCH="$(uname -m)" ;;
    esac
fi

STAGE="$(mktemp -d)"
BUILD_TMP="$(mktemp -d)"
trap 'rm -rf "$STAGE" "$BUILD_TMP"' EXIT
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
OUT_ABS="$(pwd)/$OUT"
if command -v dpkg-deb >/dev/null 2>&1; then
    dpkg-deb --root-owner-group --build "$STAGE" "$OUT_ABS"
else
    printf '2.0\n' > "$BUILD_TMP/debian-binary"
    mkdir "$BUILD_TMP/ctrl"
    cp "$STAGE/DEBIAN/control" "$BUILD_TMP/ctrl/control"
    tar --format=gnu --owner=0 --group=0 --numeric-owner \
        -C "$BUILD_TMP/ctrl" -cJf "$BUILD_TMP/control.tar.xz" ./control
    tar --format=gnu --owner=0 --group=0 --numeric-owner \
        --exclude='./DEBIAN' --exclude='DEBIAN' \
        -C "$STAGE" -cJf "$BUILD_TMP/data.tar.xz" .
    rm -f "$OUT_ABS"
    ( cd "$BUILD_TMP" && ar rcD "$OUT_ABS" debian-binary control.tar.xz data.tar.xz )
fi
echo "Готово: $OUT_ABS"