#!/usr/bin/env bash
# One-click dependency check + build for the Sunniwell Z93C host GUI.
# Default is dynamic; pass --static for a fully static binary for cross-distro use.
# Compatible with Linux Mint 20/21/22, Deepin 20.x, Ubuntu/Debian, Fedora, Arch.
set -euo pipefail

cd "$(dirname "$0")"

CHECK_ONLY=0
STATIC_BUILD=0
for arg in "$@"; do
    case "$arg" in
        --check) CHECK_ONLY=1 ;;
        --static) STATIC_BUILD=1 ;;
        -h|--help)
            printf '用法: %s [--check] [--static]\n' "$0"
            exit 0
            ;;
        *) printf '错误: 未知参数 %s\n' "$arg" >&2; exit 2 ;;
    esac
done

say() { printf '%s\n' "$*"; }
die() { printf '错误: %s\n' "$*" >&2; exit 1; }

if [ -r /etc/os-release ]; then
    # shellcheck disable=SC1091
    . /etc/os-release
    say "系统: ${PRETTY_NAME:-unknown}"
fi

# Package name mapping per distro family.
FAMILY="unknown"
PKG_BUILD=""
PKG_PKGCONFIG=""
PKG_X11=""
PKG_XFT=""
PKG_FC=""
PKG_FC_TOOL=""
PKG_FONT=""
PKG_ZLIB=""
if command -v apt-get >/dev/null 2>&1; then
    FAMILY="apt"
    PKG_BUILD="build-essential"
    PKG_PKGCONFIG="pkg-config"
    PKG_X11="libx11-dev"
    PKG_XFT="libxft-dev"
    PKG_FC="libfontconfig1-dev"
    PKG_FC_TOOL="fontconfig"
    PKG_FONT="fonts-noto-cjk"
    PKG_ZLIB="zlib1g-dev"
elif command -v dnf >/dev/null 2>&1; then
    FAMILY="dnf"
    PKG_BUILD="gcc make"
    PKG_PKGCONFIG="pkgconf-pkg-config"
    PKG_X11="libX11-devel"
    PKG_XFT="libXft-devel"
    PKG_FC="fontconfig-devel"
    PKG_FC_TOOL="fontconfig"
    PKG_FONT="google-noto-sans-cjk-fonts"
    PKG_ZLIB="zlib-devel"
elif command -v yum >/dev/null 2>&1; then
    FAMILY="yum"
    PKG_BUILD="gcc make"
    PKG_PKGCONFIG="pkgconfig"
    PKG_X11="libX11-devel"
    PKG_XFT="libXft-devel"
    PKG_FC="fontconfig-devel"
    PKG_FC_TOOL="fontconfig"
    PKG_FONT="google-noto-sans-cjk-fonts"
    PKG_ZLIB="zlib-devel"
elif command -v pacman >/dev/null 2>&1; then
    FAMILY="pacman"
    PKG_BUILD="base-devel"
    PKG_PKGCONFIG="pkgconf"
    PKG_X11="libx11"
    PKG_XFT="libxft"
    PKG_FC="fontconfig"
    PKG_FC_TOOL="fontconfig"
    PKG_FONT="noto-fonts-cjk"
    PKG_ZLIB="zlib"
fi

SUDO=""
if [ "$(id -u)" -ne 0 ]; then
    if command -v sudo >/dev/null 2>&1; then
        SUDO="sudo"
    else
        SUDO=""
    fi
fi

install_pkgs() {
    [ "$#" -gt 0 ] || return 0
    say "需要安装依赖: $*"
    if [ "$CHECK_ONLY" -eq 1 ]; then
        return 1
    fi
    case "$FAMILY" in
        apt)
            [ -n "$SUDO" ] || [ "$(id -u)" -eq 0 ] || die "需要 root/sudo 安装依赖"
            $SUDO env DEBIAN_FRONTEND=noninteractive apt-get update
            $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "$@"
            ;;
        dnf)
            $SUDO dnf install -y "$@"
            ;;
        yum)
            $SUDO yum install -y "$@"
            ;;
        pacman)
            $SUDO pacman -S --needed --noconfirm "$@"
            ;;
        *)
            die "未识别的包管理器，请手工安装: $*"
            ;;
    esac
}

# ---- Step 1: core build tools ------------------------------------------------
need=()
if ! command -v gcc >/dev/null 2>&1 && ! command -v cc >/dev/null 2>&1; then
    read -r -a _tmp <<< "$PKG_BUILD"
    need+=("${_tmp[@]}")
fi
if ! command -v make >/dev/null 2>&1; then
    read -r -a _tmp <<< "$PKG_BUILD"
    need+=("${_tmp[@]}")
fi
if ! command -v pkg-config >/dev/null 2>&1; then
    read -r -a _tmp <<< "$PKG_PKGCONFIG"
    need+=("${_tmp[@]}")
fi
if [ "${#need[@]}" -gt 0 ]; then
    mapfile -t need < <(printf '%s\n' "${need[@]}" | awk 'NF' | sort -u)
    install_pkgs "${need[@]}" || die "缺少编译工具（gcc/make/pkg-config）；请安装后重试：${need[*]}"
fi
command -v gcc >/dev/null 2>&1 || command -v cc >/dev/null 2>&1 || die "找不到 C 编译器 gcc/cc"
command -v make >/dev/null 2>&1 || die "找不到 make"
command -v pkg-config >/dev/null 2>&1 || die "找不到 pkg-config"

# ---- Step 2: X11/Xft/fontconfig development packages -------------------------
need=()
if ! pkg-config --exists x11 2>/dev/null; then
    read -r -a _tmp <<< "$PKG_X11"
    need+=("${_tmp[@]}")
fi
if ! pkg-config --exists xft 2>/dev/null; then
    read -r -a _tmp <<< "$PKG_XFT"
    need+=("${_tmp[@]}")
fi
if ! pkg-config --exists fontconfig 2>/dev/null; then
    read -r -a _tmp <<< "$PKG_FC"
    need+=("${_tmp[@]}")
fi
if ! pkg-config --exists zlib 2>/dev/null && [ ! -f /usr/include/zlib.h ]; then
    read -r -a _tmp <<< "$PKG_ZLIB"
    need+=("${_tmp[@]}")
fi
if [ "${#need[@]}" -gt 0 ]; then
    mapfile -t need < <(printf '%s\n' "${need[@]}" | awk 'NF' | sort -u)
    install_pkgs "${need[@]}" || die "缺少开发包：${need[*]}"
fi
pkg-config --exists x11 || die "pkg-config 找不到 x11（libx11-dev）"
pkg-config --exists xft || die "pkg-config 找不到 xft（libxft-dev）"
pkg-config --exists fontconfig || die "pkg-config 找不到 fontconfig（libfontconfig1-dev）"
pkg-config --exists zlib 2>/dev/null || [ -f /usr/include/zlib.h ] || die "找不到 zlib 头文件（zlib1g-dev / zlib-devel）"
say "依赖检查通过: X11=$(pkg-config --modversion x11), Xft=$(pkg-config --modversion xft), fontconfig=$(pkg-config --modversion fontconfig)"

# ---- Step 3: optional Chinese font check ------------------------------------
font_has_zh() {
    command -v fc-list >/dev/null 2>&1 || return 1
    local n
    n=$(fc-list :lang=zh 2>/dev/null | grep -c . || true)
    [ "${n:-0}" -gt 0 ]
}
font_ok=0
if command -v fc-list >/dev/null 2>&1; then
    if font_has_zh; then
        font_ok=1
    fi
else
    if [ "$CHECK_ONLY" -eq 0 ] && [ -n "$PKG_FC_TOOL" ]; then
        read -r -a _tmp <<< "$PKG_FC_TOOL"
        install_pkgs "${_tmp[@]}" || true
    fi
    if font_has_zh; then
        font_ok=1
    fi
fi
if [ "$font_ok" -eq 0 ] && [ "$CHECK_ONLY" -eq 0 ] && [ -n "$PKG_FONT" ]; then
    read -r -a _tmp <<< "$PKG_FONT"
    say "未检测到中文字体，尝试安装 ${PKG_FONT}（不影响编译，只影响界面中文显示）"
    if ! install_pkgs "${_tmp[@]}" >/dev/null 2>&1; then
        if [ "$FAMILY" = "apt" ]; then
            install_pkgs fonts-wqy-microhei >/dev/null 2>&1 || true
        fi
    fi
fi
if font_has_zh; then
    say "中文字体检查通过"
else
    say "提示: 未检测到中文字体，界面中文可能显示为方块；建议安装 fonts-noto-cjk 或 fonts-wqy-microhei"
fi

if [ "$CHECK_ONLY" -eq 1 ]; then
    say "依赖检查完成（--check 模式不编译）"
    exit 0
fi

# ---- Step 4: build ----------------------------------------------------------
if [ "$STATIC_BUILD" -eq 1 ]; then
    say "开始静态编译（-static，含 X11/Xft/fontconfig/zlib）..."
    make clean
    make STATIC=1
    [ -x ./sunniwell-z93c-flasher ] || die "静态编译失败，未生成 sunniwell-z93c-flasher"
    if readelf -l ./sunniwell-z93c-flasher 2>/dev/null | grep -q 'INTERP'; then
        die "静态编译结果仍有 ELF 解释器（动态可执行文件），请检查 -static 以及 *.a 静态库是否齐全"
    fi
    say "静态编译成功: $(pwd)/sunniwell-z93c-flasher (不依赖目标系统 glibc/X11/Xft/zlib 动态库)"
    say "运行方式: sudo $(pwd)/sunniwell-z93c-flasher"
else
    say "开始动态编译（不静态链接）..."
    make clean
    make
    [ -x ./sunniwell-z93c-flasher ] || die "编译失败，未生成 sunniwell-z93c-flasher"
    if ! readelf -l ./sunniwell-z93c-flasher 2>/dev/null | grep -q 'INTERP'; then
        die "检测到静态可执行文件，但当前为动态编译模式（需要静态包请加 --static）"
    fi
    say "编译成功: $(pwd)/sunniwell-z93c-flasher"
    say "运行方式: sudo $(pwd)/sunniwell-z93c-flasher"
    say "注意: 动态版本在目标系统上编译即可兼容该系统（Mint 20/21/22、Deepin 20.x 等）；跨发行版分发请用 ./build.sh --static"
fi
