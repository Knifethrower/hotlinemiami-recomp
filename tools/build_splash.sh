#!/bin/bash
# build_splash.sh: hmsplash for aarch64 handhelds (WSL), linked against the firmware's SDL2 like libhmrt.
# Output: release/hotlinemiami/tools/hmsplash (shipped in the port folder; it runs before the kit is mounted).
# It reads the logo, font and music from the player's own game files at run time; no game data in the binary.
set -e
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
S=$SYSROOT; OUT=${1:-$X/release/hotlinemiami/tools/hmsplash}
"$X/tools/clang-a64" -O2 -w -fuse-ld=lld -D_REENTRANT -I"$S/usr/include/SDL2" -I"$S/usr/include" \
  -o "$OUT" "$X/splash/hmsplash.c" -L"$S/usr/lib/aarch64-linux-gnu" -lSDL2 -lm
aarch64-linux-gnu-strip "$OUT"
ls -la "$OUT"; md5sum "$OUT" | cut -c1-8
aarch64-linux-gnu-readelf -d "$OUT" | grep NEEDED
echo "glibc: $(aarch64-linux-gnu-objdump -T "$OUT" | grep -oE 'GLIBC_[0-9.]+' | sort -Vu | tail -1)"
