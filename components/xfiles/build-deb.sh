#!/usr/bin/env bash
# Собирает xfiles_<версия>_<arch>.deb. Запускать из папки с исходниками:
#   bash build-deb.sh
# Бинарник и .deb кладутся в OUTDIR (по умолчанию — родительская папка, BitwigOS-oc).
# Нужны: build-essential libx11-dev
# Если dpkg/dpkg-deb отсутствуют, пакет собирается напрямую через ar + tar + xz.
set -euo pipefail

VERSION="${VERSION:-1.$(date +%Y%m%d%H%M)}"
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

OUTDIR="${OUTDIR:-$(pwd)}"
BIN="$OUTDIR/xfiles"
OUT="xfiles_${VERSION}_${ARCH}.deb"
OUT_ABS="$OUTDIR/$OUT"

cc -O2 -Wall -Wno-format-truncation -o "$BIN" xfiles.c -lX11 -lm
install -D -m 755 -s "$BIN" "$STAGE/usr/bin/xfiles"
install -D -m 644 README.md "$STAGE/usr/share/doc/xfiles/README.md"

mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<CONTROL
Package: xfiles
Version: $VERSION
Section: x11
Priority: optional
Architecture: $ARCH
Depends: libc6, libx11-6, coreutils, findutils, 7zip | p7zip-full, zip
Recommends: xfonts-base, xdg-utils, sudo, xterm
Maintainer: local <root@localhost>
Description: Minimal Xlib file manager
 Plain Xlib, no toolkit. Copy/move/delete run through cp, mv and rm.
 Icons are drawn by the program; text uses the core X fonts (xfonts-base).
CONTROL

if command -v dpkg-deb >/dev/null 2>&1; then
    dpkg-deb --root-owner-group --build "$STAGE" "$OUT_ABS"
else
    # A .deb is just an ar archive with three members. This fallback keeps
    # the build working on systems without dpkg-deb (e.g. RPM-based hosts).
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
