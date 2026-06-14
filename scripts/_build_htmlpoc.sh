#!/bin/bash
# Build u60pro-devui: drm_disp + html_view(litehtml) + FreeType.
set -e
TC="$HOME/aarch64--musl--stable-2025.08-1/bin"
if command -v aarch64-unknown-linux-musl-gcc >/dev/null 2>&1; then
    CC="${CC:-aarch64-unknown-linux-musl-gcc}"
    CXX="${CXX:-aarch64-unknown-linux-musl-g++}"
    STRIP="${STRIP:-aarch64-unknown-linux-musl-strip}"
else
    CC="${CC:-$TC/aarch64-linux-gcc}"
    CXX="${CXX:-$TC/aarch64-linux-g++}"
    STRIP="${STRIP:-$TC/aarch64-linux-strip}"
fi
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FT="$HOME/freetype-musl"
LH="$HOME/litehtml-musl"
UI_DIR="${UI_DIR:-/data/ui}"
cd "$ROOT"

[ -f "$LH/lib/liblitehtml.a" ] || { echo "build liblitehtml first (_build_litehtml.sh)"; exit 1; }
[ -f "$FT/include/ft2build.h" ] || { echo "build freetype first (_build_freetype.sh)"; exit 1; }
[ -f "$FT/lib/libfreetype.a" ] || { echo "build freetype first (_build_freetype.sh)"; exit 1; }

for f in drm_disp json data touch_input key_input backlight htmlmain; do
    "$CC" -O2 -D_GNU_SOURCE -DUI_DIR="\"$UI_DIR\"" -Iinclude -c "src/$f.c" -o "/tmp/$f.o"
done
"$CXX" -O2 -std=c++17 -w -Iinclude -I"$FT/include" \
       -I"$LH/include" -I"$LH/include/litehtml" -c src/html_view.cpp -o /tmp/html_view.o

"$CXX" -static /tmp/drm_disp.o /tmp/json.o /tmp/data.o /tmp/touch_input.o \
       /tmp/key_input.o /tmp/backlight.o /tmp/htmlmain.o /tmp/html_view.o \
       "$LH/lib/liblitehtml.a" "$FT/lib/libfreetype.a" -lm -o u60pro-devui

"$STRIP" -o u60pro-devui.stripped u60pro-devui
ls -lh u60pro-devui.stripped
echo "UI_DIR=$UI_DIR"
echo "BUILD-OK"
