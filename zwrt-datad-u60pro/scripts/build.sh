#!/bin/bash
# Build u60-datad with the local Bootlin aarch64 musl toolchain.
# Usage: wsl -- bash -lc 'bash /mnt/d/.../u60-datad/scripts/build.sh'
set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TC="$HOME/aarch64--musl--stable-2025.08-1/bin"
if command -v aarch64-unknown-linux-musl-gcc >/dev/null 2>&1; then
    CC="${CC:-aarch64-unknown-linux-musl-gcc}"
    SIZE="${SIZE:-aarch64-unknown-linux-musl-size}"
    STRIP="${STRIP:-aarch64-unknown-linux-musl-strip}"
else
    CC="${CC:-$TC/aarch64-linux-gcc}"
    SIZE="${SIZE:-$TC/aarch64-linux-size}"
    STRIP="${STRIP:-$TC/aarch64-linux-strip}"
fi
cd "$ROOT"

command -v "$CC" >/dev/null 2>&1 || { echo "toolchain missing: $CC"; exit 1; }

CFLAGS="-std=c11 -Os -ffunction-sections -fdata-sections \
  -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE -Iinclude"

$CC $CFLAGS src/*.c -static -Wl,--gc-sections -o u60-datad
echo ">> link OK"
"$SIZE" u60-datad
"$STRIP" -o u60-datad.stripped u60-datad 2>/dev/null || true
ls -lh u60-datad u60-datad.stripped 2>/dev/null
echo "BUILD-OK"
