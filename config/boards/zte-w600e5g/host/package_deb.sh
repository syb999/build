#!/bin/bash
# Build an installable .deb for ZTE W600E5G Flasher on the current host.
# Default: dynamically linked binary (matches the build host's glibc/X11).
# STATIC=1: fully static X11/Xft/fontconfig/zlib binary for cross-distro use.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
VERSION="${VERSION:-1.0.6}"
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

for f in packaging/zte-w600e5g-flasher-launch \
         packaging/zte-w600e5g-flasher.desktop \
         packaging/zte-w600e5g-flasher.svg \
         packaging/postinst; do
    [ -f "$f" ] || { echo "错误: 缺少 $f" >&2; exit 1; }
done

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT

install -d -m755 "$STAGE/DEBIAN"
install -d -m755 "$STAGE/usr/lib/zte-w600e5g-flasher"
install -d -m755 "$STAGE/usr/bin"
install -d -m755 "$STAGE/usr/share/applications"
install -d -m755 "$STAGE/usr/share/icons/hicolor/scalable/apps"

install -m755 zte-w600e5g-flasher "$STAGE/usr/lib/zte-w600e5g-flasher/zte-w600e5g-flasher"
install -m755 packaging/zte-w600e5g-flasher-launch "$STAGE/usr/bin/zte-w600e5g-flasher"
install -m644 packaging/zte-w600e5g-flasher.desktop "$STAGE/usr/share/applications/zte-w600e5g-flasher.desktop"
install -m644 packaging/zte-w600e5g-flasher.svg "$STAGE/usr/share/icons/hicolor/scalable/apps/zte-w600e5g-flasher.svg"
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
Package: zte-w600e5g-flasher
Version: $VERSION
Section: utils
Priority: optional
Architecture: $ARCH
Maintainer: syb999 <syb999@users.noreply.github.com>
Depends: $DEPENDS
Recommends: fonts-noto-cjk | fonts-wqy-zenhei | fonts-wqy-microhei
Installed-Size: $SIZE_KB
Description: ZTE W600E5G Armbian firmware flasher GUI
 Pure C/Xlib GUI tool to write an Armbian image to a USB/TF card,
 TTL-boot the card on the ZTE W600E5G RK3568 laptop, and safely
 install the system to eMMC (boot_a + userdata) with preflight checks.
 .
 The launcher uses pkexec (polkit) when started from the desktop icon and
 creates a desktop shortcut for existing users during installation.
 .
 Build: $BUILD_NOTE.
EOF

( cd "$STAGE" && find usr -type f -exec md5sum {} + > DEBIAN/md5sums )

mkdir -p "$OUTDIR"
DEB="$OUTDIR/zte-w600e5g-flasher_${VERSION}_${ARCH}.deb"
dpkg-deb --root-owner-group -Zxz --build "$STAGE" "$DEB" >/dev/null
echo "已生成: $DEB"
sha256sum "$DEB"
