#!/bin/bash
# clang_train.sh [GEN]: run the instrumented stage-1 clang over a training set taken from a lifted tree (the exact
# kit workload: IR chunks at -O2, cold C parts at -O1, dispatch.c), then merge to $KITCC/kitcc.profdata.
# GEN: a lifted tree from `hmlift gen <Hotline> GEN`.
set -e
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
G="${1:?usage: clang_train.sh GEN}"; C=$KITCC/stage1/bin/clang
P=$KITCC/profiles; T=$KITCC/train-obj
rm -rf "$P" "$T"; mkdir -p "$P" "$T"
export C T X P
one() {
  f="$1"; b=$(basename "$f")
  case "$f" in
    *.ll.gz) o=-O2; case "$b" in cold_*) o=-O1;; esac
       gzip -dc "$f" | LLVM_PROFILE_FILE="$P/%m-%p.profraw" "$C" --target=aarch64-linux-gnu -march=armv8-a $o -c -w -x ir - -o "$T/$b.o";;
    *) o=-O2; case "$b" in cold_*) o=-O1;; esac
       LLVM_PROFILE_FILE="$P/%m-%p.profraw" "$C" --target=aarch64-linux-gnu -march=armv8-a $o -c -w \
         -ffreestanding -fno-strict-aliasing -fwrapv -fno-inline-functions -I"$X/runtime" "$f" -o "$T/$b.o";;
  esac
}
export -f one
# every 4th IR chunk and cold part by size, dispatch
{ ls -S "$G"/chunk_*.ll.gz | awk 'NR % 4 == 1'; ls -S "$G"/cold_*.ll.gz | awk 'NR % 4 == 1'; ls "$G"/dispatch.*; } > "$T/list"
echo "training on $(wc -l < "$T/list") files"
/usr/bin/time -f "train %e s" xargs -a "$T/list" -P 8 -I{} bash -c 'one {}'
llvm-profdata merge -o $KITCC/kitcc.profdata "$P"/*.profraw
ls -la $KITCC/kitcc.profdata; du -sh "$P"
