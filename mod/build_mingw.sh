#!/usr/bin/env bash
# Build t6mod (xinput1_3.dll, 32-bit Windows) with llvm-mingw or MinGW-w64 (i686 target).
# usage: bash mod/build_mingw.sh
#   CXX=/path/to/i686-w64-mingw32-clang++   compiler (default: the one on PATH)
#   VERSION=0.1.0                           version string baked into the DLL
#   MOD_DIR=/path/to/game                   also copy the DLL and t6mod.ini there (optional)
# The generated headers (src/*_gen.h) are checked in; this build does not need anything from the game.
set -e
cd "$(dirname "$0")"
CXX=${CXX:-i686-w64-mingw32-clang++}
VERSION=${VERSION:-0.1.0}
mkdir -p out
"$CXX" -O2 -std=c++17 -Wall -shared -static -static-libgcc -fno-exceptions -DT6MOD_VERSION="\"$VERSION\"" \
    -o out/xinput1_3.dll src/main.cpp src/util.cpp src/patch.cpp src/runtime.cpp src/reloc.cpp src/pads.cpp \
    src/lc.cpp src/lcn.cpp src/scripts.cpp src/shot.cpp src/compose.cpp src/xinput1_3_mingw.def \
    -Wl,--enable-stdcall-fixup -lkernel32 -luser32 -lgdi32 -lgdiplus
cp t6mod.ini out/
echo "built out/xinput1_3.dll ($VERSION)"
if [ -n "$MOD_DIR" ]; then
    if cp out/xinput1_3.dll "$MOD_DIR/xinput1_3.dll" 2>/dev/null; then echo "copied to $MOD_DIR"
    else echo "NOT copied: $MOD_DIR/xinput1_3.dll is in use (game running?)"; fi
fi
