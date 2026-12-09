#!/bin/bash
# Assemble the on-device build kit for Hotline Miami (WSL). No game code in it:
#   kit/bin/hmlift      the lifter + device build driver (aarch64)
#   kit/tc              own static clang + lld 18.1.8 (AArch64 only, PGO + ThinLTO; tools/clang_stage*.sh)
#   kit/sysroot         only the glibc/libgcc pieces a link needs
#   kit/lib/libhmrt.so  the runtime (our code + stb_vorbis), linked against the firmware's SDL2
# The player's binary becomes work/gen (LLVM IR, gzip) on the device; `hmlift build` compiles and links it there.
# The kit build fails if tools/kit_guard.sh finds generated game code or game files in the kit.
#
#   bash build_kit.sh        -> $WORK/kit + $WORK/hmkit.tar.xz   (GAMEDIR: game folder for kit_guard's file check)
set -e
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
RT="$X/runtime"; S=$SYSROOT
K=${KIT:-$WORK/kit}
KITXZ=${KITXZ:-$WORK/hmkit.tar.xz}
rm -rf "$K"; mkdir -p "$K"/{bin,tc/bin,sysroot,lib}

# --- lifter ------------------------------------------------------------------------------------
bash "$X/tools/build_lifter_a64.sh" > /dev/null || { echo "kit: lifter build failed" >&2; exit 1; }
cp "$WORK/target/aarch64-unknown-linux-gnu/release/hmlift" "$K/bin/"
aarch64-linux-gnu-strip "$K/bin/hmlift"

# --- toolchain: own clang + lld 18.1.8 (tools/clang_stage1.sh, clang_train.sh, clang_stage2.sh) ------------
# static (no libLLVM/libclang-cpp), AArch64 only, PGO-trained on lifted IR + ThinLTO. The device compiles only
# LLVM IR (no C, no headers), so no clang resource headers either.
# One multi-call binary (tools/clang_stage2_driver.sh): clang and lld share one copy of the LLVM libraries and
# are picked by the name they are called under.
KCC=$KITCC/stage2-driver/bin
cp $KCC/llvm "$K/tc/bin/"
aarch64-linux-gnu-strip "$K/tc/bin/llvm"
# clang and ld.lld are the multi-call binary under another argv[0]. Wrappers, not symlinks: the kit is unpacked onto
# the card, and exFAT/FAT cards cannot hold symlinks. clang finds ld.lld next to /proc/self/exe (tc/bin).
for t in clang ld.lld; do printf '#!/bin/bash
exec -a %s "${0%%/*}/llvm" "$@"
' $t > "$K/tc/bin/$t"; chmod 755 "$K/tc/bin/$t"; done

# --- sysroot: link pieces only ----------------------------------------------------------------------
L=usr/lib/aarch64-linux-gnu; G=usr/lib/gcc/aarch64-linux-gnu/10
mkdir -p "$K/sysroot/$L" "$K/sysroot/$G" "$K/sysroot/lib/aarch64-linux-gnu"
for f in crt1.o crti.o crtn.o Scrt1.o libc.so libc_nonshared.a libm.so libpthread.so libpthread_nonshared.a libdl.so libmvec.so; do
    [ -e $S/$L/$f ] && cp -P $S/$L/$f "$K/sysroot/$L/" || true
done
for f in libm.so.6 libpthread.so.0 libdl.so.2 libc.so.6 ld-linux-aarch64.so.1 libgcc_s.so.1; do
    cp -L $S/lib/aarch64-linux-gnu/$f "$K/sysroot/lib/aarch64-linux-gnu/"
done
for f in libdl.so libmvec.so; do
    [ -L "$K/sysroot/$L/$f" ] && { t=$(basename "$(readlink $S/$L/$f)"); rm "$K/sysroot/$L/$f"; ln -s ../../../lib/aarch64-linux-gnu/$t "$K/sysroot/$L/$f"; }
done
ln -s aarch64-linux-gnu/ld-linux-aarch64.so.1 "$K/sysroot/lib/ld-linux-aarch64.so.1"
cp $S/$G/{crtbegin.o,crtend.o,crtbeginS.o,crtendS.o,libgcc.a,libgcc_eh.a} "$K/sysroot/$G/"
# clang's driver links -lgcc_s: the dev symlink, pointing inside the kit sysroot
ln -s ../../../../../lib/aarch64-linux-gnu/libgcc_s.so.1 "$K/sysroot/$G/libgcc_s.so"

# --- header + runtime library ----------------------------------------------------------------------------
B="$WORK/rtobj-kit"; rm -rf "$B"; mkdir -p "$B"
CC="$X/tools/clang-a64"
CFLAGS=(-O2 -g -fPIC -fno-strict-aliasing -fwrapv -Wall -Wno-unused-function "-I$RT" "-I$S/usr/include/SDL2" -D_REENTRANT)
{
  echo '#include "rt.h"'
  while read -r n; do
    echo "__attribute__((weak)) HM_FN(I_$n) { (void)esp; (void)eax; (void)ecx; (void)edx; hm_die(\"import not implemented: $n\"); }"
  done < "$RT/imports.list"
} > "$B/stubs.c"
python3 -I "$X/tools/gl_gen.py" "$RT/gl.spec" "$RT/gl_gen.c" > /dev/null
for f in "$RT"/*.c "$B/stubs.c"; do
  "$CC" "${CFLAGS[@]}" -w -c "$f" -o "$B/$(basename "$f" .c).o" || { echo "kit: compile failed: $f" >&2; exit 1; }
done
"$CC" -shared -fuse-ld=lld -Wl,-soname,libhmrt.so -o "$K/lib/libhmrt.so" "$B"/*.o \
  -L"$S/usr/lib/aarch64-linux-gnu" -lSDL2 -lm -lpthread -ldl
aarch64-linux-gnu-strip --strip-debug "$K/lib/libhmrt.so"

# --- licenses -------------------------------------------------------------------------------------------
cp "$LLVM_SRC/llvm/LICENSE.TXT" "$K/LICENSE.llvm"
sed -n '/^This software is available under 2 licenses/,$p' "$RT/third_party/stb_vorbis.c" > "$K/LICENSE.stb_vorbis"

# --- guard, then pack ---------------------------------------------------------------------------------------
bash "$X/tools/kit_guard.sh" "$K" "${GAMEDIR:-}"
# tar.xz, unpacked on the device by PortMaster's own 7zzs (no mount: dArkOS 4.4 kernels have no xz squashfs, and a
# mount needs root). No symlinks either (exFAT/FAT cards): the sysroot's .so links become copies of their targets.
find "$K" -type l | while read -r l; do t=$(readlink -f "$l"); rm "$l"; cp "$t" "$l"; done
[ -z "$(find "$K" -type l)" ] || { echo "kit: symlinks left" >&2; exit 1; }
rm -f "$KITXZ"
tar -cf - -C "$K" --owner=0 --group=0 --sort=name . | xz -9e -T3 > "$KITXZ"
du -sh "$K" "$KITXZ"
echo "glibc needed by hmlift: $(aarch64-linux-gnu-objdump -T "$K/bin/hmlift" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)," \
     "libhmrt: $(aarch64-linux-gnu-objdump -T "$K/lib/libhmrt.so" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)"
