#!/bin/bash
# Build hmlift for x86_64 (PC) and aarch64 (kit). Fails if either build fails (a stale binary must never reach
# the kit).
set -e
. "$HOME/.cargo/env"
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
export CARGO_TARGET_DIR="$WORK/target"
cd "$X/lifter"
for t in "" "--target aarch64-unknown-linux-gnu"; do
  if ! out=$(cargo build --release -q $t 2>&1); then
    echo "$out" | grep -E "^error" -A8 | head -40 >&2
    echo "build_lifter_a64: cargo build $t FAILED" >&2
    exit 1
  fi
done
ls -la "$CARGO_TARGET_DIR/aarch64-unknown-linux-gnu/release/hmlift"
aarch64-linux-gnu-objdump -T "$CARGO_TARGET_DIR/aarch64-unknown-linux-gnu/release/hmlift" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1
