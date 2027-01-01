#!/bin/bash
# Build an installable .deb for Sunniwell Z93C Flasher on the current host.
# Default: dynamically linked binary (matches the build host's glibc/X11).
# STATIC=1: fully static X11/Xft/fontconfig/zlib binary for cross-distro use.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
VERSION="${VERSION:-1.0.1}"
STATIC="${STATIC:-0}"
ARCH="${ARCH:-$(dpkg --print-architecture)}"
OUTDIR="${OUTDIR:-$HERE/dist}"

cd "$HERE"

if ! command -v dpkg-deb >/dev/null 2>&1; then
    echo "错误: 缺少 dpkg-deb（请安装 dpkg-dev 或 dpkg）" >&2
    exit 1
fi
if [ ! -x ./build.sh ]; then
    echo "错误: 缺少 ./build.sh" >&2
    exit 1
fi

# Check dependencies, then compile on this host (static when STATIC=1).
if [ "$STATIC" = "1" ]; then
    ./build.sh --static
else
    ./build.sh
fi

for f in packaging/sunniwell-z93c-flasher-launch \
         packaging/sunniwell-z93c-flasher.desktop \
         packaging/sunniwell-z93c-flasher.svg \
         packaging/postinst; do
    [ -f "$f" ] || { echo "错误: 缺少 $f" >&2; exit 1; }
done

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT

install -d -m755 "$STAGE/DEBIAN"
install -d -m755 "$STAGE/usr/lib/sunniwell-z93c-flasher"
install -d -m755 "$STAGE/usr/bin"
install -d -m755 "$STAGE/usr/share/applications"
install -d -m755 "$STAGE/usr/share/icons/hicolor/scalable/apps"

install -m755 sunniwell-z93c-flasher "$STAGE/usr/lib/sunniwell-z93c-flasher/sunniwell-z93c-flasher"
install -m755 packaging/sunniwell-z93c-flasher-launch "$STAGE/usr/bin/sunniwell-z93c-flasher"
install -m644 packaging/sunniwell-z93c-flasher.desktop "$STAGE/usr/share/applications/sunniwell-z93c-flasher.desktop"
install -m644 packaging/sunniwell-z93c-flasher.svg "$STAGE/usr/share/icons/hicolor/scalable/apps/sunniwell-z93c-flasher.svg"
install -m755 packaging/postinst "$STAGE/DEBIAN/postinst"

SIZE_KB=$(du -sk "$STAGE/usr" | awk '{print $1}')
if [ "$STATIC" = "1" ]; then
    DEPENDS="pkexec | policykit-1"
    BUILD_NOTE="statically linked binary (no libX11/libXft/fontconfig/zlib runtime dependencies)"
else
    DEPENDS="libx11-6, libxft2, libfontconfig1, zlib1g, pkexec | policykit-1"
    BUILD_NOTE="dynamically linked binary (build on the target distribution)"
fi
cat > "$STAGE/DEBIAN/control" <<EOF
Package: sunniwell-z93c-flasher
Version: $VERSION
Section: utils
Priority: optional
Architecture: $ARCH
Maintainer: syb999 <syb999@users.noreply.github.com>
Depends: $DEPENDS
Recommends: fonts-noto-cjk | fonts-wqy-zenhei | fonts-wqy-microhei
Installed-Size: $SIZE_KB
Description: Sunniwell Z93C Armbian firmware flasher GUI
 Pure C/Xlib GUI tool to write an Armbian image to a USB/TF card,
 TTL-boot the card on the Sunniwell Z93C RK3568B2 AIO, and safely
 install the system to eMMC (boot p7 + userdata p17, auto-merge p7+p8)
 with preflight checks. Supports 1280x720 custom boot logo (RSCE), keeps p15 untouched, and never touches
 U-Boot/trust/security/misc/vbmeta/super.
 .
 The launcher uses pkexec (polkit) when started from the desktop icon and
 creates a desktop shortcut for existing users during installation.
 .
 Build: $BUILD_NOTE.
EOF

( cd "$STAGE" && find usr -type f -exec md5sum {} + > DEBIAN/md5sums )

mkdir -p "$OUTDIR"
DEB="$OUTDIR/sunniwell-z93c-flasher_${VERSION}_${ARCH}.deb"
dpkg-deb --root-owner-group -Zxz --build "$STAGE" "$DEB" >/dev/null
echo "已生成: $DEB"
sha256sum "$DEB"
