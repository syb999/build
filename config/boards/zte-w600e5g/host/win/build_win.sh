#!/usr/bin/env bash
# Cross-compile the static Windows (x64) port of the ZTE W600E5G flasher.
set -euo pipefail
cd "$(dirname "$0")"

TC=${LLVM_MINGW:-/home/oem/opt/llvm-mingw/llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64}
CC="$TC/bin/x86_64-w64-mingw32-gcc"
AR="$TC/bin/x86_64-w64-mingw32-ar"
WINDRES="$TC/bin/x86_64-w64-mingw32-windres"
for t in "$CC" "$AR" "$WINDRES"; do
    [ -x "$t" ] || { echo "missing $t (set LLVM_MINGW)"; exit 1; }
done

python3 gen_embed.py

rm -rf build_obj && mkdir -p build_obj
CFLAGS="-O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -D_WIN32_WINNT=0x0601 -DUNICODE -D_UNICODE -I. -Izlib"
# zlib (static, small; only the files we need)
for f in adler32 compress crc32 deflate gzclose gzlib gzread gzwrite infback inffast inflate inftrees trees uncompr zutil; do
    "$CC" $CFLAGS -c "zlib/$f.c" -o "build_obj/z_$f.o"
done
"$CC" $CFLAGS -c fat.c -o build_obj/fat.o
"$CC" $CFLAGS -c initrd_patch.c -o build_obj/initrd_patch.o
"$CC" $CFLAGS -c win_app.c -o build_obj/win_app.o
"$WINDRES" win_app.rc -O coff -o build_obj/win_app.res

"$CC" -static -mwindows -municode -o zte-w600e5g-flasher-win.exe \
    build_obj/win_app.o build_obj/fat.o build_obj/initrd_patch.o \
    build_obj/z_*.o build_obj/win_app.res \
    -lcomctl32 -lcomdlg32 -lsetupapi -ladvapi32 -lshell32 -lgdi32 -luser32

echo "built: $(pwd)/zte-w600e5g-flasher-win.exe"
file zte-w600e5g-flasher-win.exe
objdump -p zte-w600e5g-flasher-win.exe | grep "DLL Name" || true
