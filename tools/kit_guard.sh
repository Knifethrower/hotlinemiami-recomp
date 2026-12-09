#!/bin/bash
# kit_guard.sh KITDIR [GAMEDIR]: fail (exit 1) if anything generated from the game, or the game itself,
# is inside the kit. The kit build runs this as its last step (like Burnout 3's build_devkit.sh check).
# The kit may hold only our own code: lifter, runtime, toolchain, scripts. The lifted C, objects or
# binaries built from it, and the player's game files are made on the device and never ship.
set -u
K="${1:?usage: kit_guard.sh KITDIR [GAMEDIR]}"
GAME="${2:-}"
bad=0
report() { echo "kit_guard: $1" >&2; bad=1; }

[ -d "$K" ] || { echo "kit_guard: no kit at $K" >&2; exit 1; }

# 1. names of generated files / folders
while IFS= read -r f; do report "generated file by name: $f"; done < <(
  find "$K" \( -name "chunk_*.c" -o -name "chunk_*.ll" -o -name "chunk_*.ll.gz" -o -name "chunk_*.o" -o -name "cold_*.c" -o -name "cold_*.o" \
            -o -name "dispatch.c" -o -name "dispatch.o" -o -name "problems.txt" -o -name "unimpl.txt" \
            -o -path "*/gen/*" -o -path "*/gen-*/*" -o -path "*/obj/*" -o -path "*/obj-*/*" \) -print)

# 2. lifted C or LLVM IR by content (a lifted function definition), also inside gzip files
while IFS= read -r f; do report "lifted C/IR inside: $f"; done < <(
  grep -rlE --binary-files=without-match '^(u64 F_[0-9a-f]{8}\(|define i64 @F_[0-9a-f]{8}\()' "$K" 2>/dev/null)
while IFS= read -r f; do
  [ "$(head -c 2 "$f" | od -An -tx1 | tr -d ' ')" = 1f8b ] || continue
  if gzip -dc "$f" 2>/dev/null | grep -qE '^(u64 F_[0-9a-f]{8}\(|define i64 @F_[0-9a-f]{8}\()'; then report "lifted C/IR (gzip) inside: $f"; fi
done < <(find "$K" -type f)

# 3. compiled lifted code: objects, archives, binaries with F_<8 hex> symbols
while IFS= read -r f; do
  case "$(head -c 4 "$f" 2>/dev/null | od -An -tx1 | tr -d ' ')" in
    7f454c46|213c6172) ;;   # ELF or ar archive
    *) continue ;;
  esac
  if nm -A "$f" 2>/dev/null | grep -qE ' [TtWw] F_[0-9a-f]{8}$'; then report "compiled lifted code inside: $f"; fi
done < <(find "$K" -type f)

# 4. the player's game files (by content hash)
if [ -n "$GAME" ] && [ -d "$GAME" ]; then
  declare -A gh
  while read -r h p; do gh[$h]=$p; done < <(find "$GAME" -type f -size +0 -exec md5sum {} + 2>/dev/null)
  while read -r h p; do [ -n "${gh[$h]:-}" ] && report "game file ${gh[$h]##*/} inside: $p"; done \
    < <(find "$K" -type f -size +0 -exec md5sum {} + 2>/dev/null)
else
  echo "kit_guard: warning: no game folder given (GAMEDIR), game-file check skipped" >&2
fi

if [ "$bad" = 1 ]; then echo "kit_guard: FAILED - generated game code or game files found in the kit" >&2; exit 1; fi
echo "kit_guard: OK ($K)"
