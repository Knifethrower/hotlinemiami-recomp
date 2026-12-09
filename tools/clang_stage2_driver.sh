#!/bin/bash
# Stage 2 of the kit compiler: clang + lld 18.1.8 for aarch64 handhelds, cross-built in WSL:
# AArch64 target only, static LLVM/clang libraries + static libstdc++/libgcc (no libLLVM/libclang-cpp .so),
# PGO from stage 1's training (kitcc.profdata) + ThinLTO. glibc from the bullseye sysroot (as the old kit).
#   clang_stage2_driver.sh [nopgo|pgo] [cmakeonly] -> $KITCC/stage2-driver/bin/llvm (clang + lld in one multi-call binary)
set -e
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
S=$LLVM_SRC; B=$KITCC/stage2-driver${1:+-$1}; [ "$1" = pgo ] && B=$KITCC/stage2-driver; SR=$SYSROOT; T1=$KITCC/stage1/bin
PGO=(-DLLVM_PROFDATA_FILE=$KITCC/kitcc.profdata); [ "$1" = nopgo ] && PGO=()
[ "$1" = pgo ] && set -- "" "$2"
rm -rf "$B"; mkdir -p "$B" && cd "$B"
cmake "$S/llvm" -G Ninja -DCMAKE_MAKE_PROGRAM=/usr/bin/ninja -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
  -DCMAKE_AR=/usr/bin/llvm-ar -DCMAKE_RANLIB=/usr/bin/llvm-ranlib -DLLVM_NATIVE_TOOL_DIR=$T1 -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_PROJECTS="clang;lld" -DLLVM_TARGETS_TO_BUILD=AArch64 \
  -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_TERMINFO=OFF \
  -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_FFI=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_INCLUDE_TESTS=OFF \
  -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DCLANG_ENABLE_ARCMT=OFF \
  -DCLANG_ENABLE_STATIC_ANALYZER=OFF -DCLANG_PLUGIN_SUPPORT=OFF -DLLVM_ENABLE_PLUGINS=OFF \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 -DCMAKE_SYSROOT=$SR \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_C_COMPILER_TARGET=aarch64-linux-gnu -DCMAKE_CXX_COMPILER_TARGET=aarch64-linux-gnu \
  -DLLVM_HOST_TRIPLE=aarch64-linux-gnu -DLLVM_DEFAULT_TARGET_TRIPLE=aarch64-linux-gnu \
  -DLLVM_TABLEGEN=$T1/llvm-tblgen -DCLANG_TABLEGEN=$T1/clang-tblgen \
  -DLLVM_USE_LINKER=lld -DLLVM_ENABLE_LTO=Thin -DLLVM_PARALLEL_LINK_JOBS=2 \
  -DLLVM_TOOL_LLVM_DRIVER_BUILD=ON \
  -DLLVM_TOOL_SANCOV_BUILD=OFF -DLLVM_TOOL_LLVM_SYMBOLIZER_BUILD=OFF -DLLVM_TOOL_LLVM_SIZE_BUILD=OFF -DLLVM_TOOL_LLVM_READOBJ_BUILD=OFF -DLLVM_TOOL_LLVM_RC_BUILD=OFF -DLLVM_TOOL_LLVM_PROFDATA_BUILD=OFF -DLLVM_TOOL_LLVM_OBJDUMP_BUILD=OFF -DLLVM_TOOL_LLVM_NM_BUILD=OFF -DLLVM_TOOL_LLVM_MT_BUILD=OFF -DLLVM_TOOL_LLVM_ML_BUILD=OFF -DLLVM_TOOL_LLVM_LIPO_BUILD=OFF -DLLVM_TOOL_LLVM_LIBTOOL_DARWIN_BUILD=OFF -DLLVM_TOOL_LLVM_IFS_BUILD=OFF -DLLVM_TOOL_LLVM_GSYMUTIL_BUILD=OFF -DLLVM_TOOL_LLVM_DWP_BUILD=OFF -DLLVM_TOOL_LLVM_DEBUGINFOD_BUILD=OFF -DLLVM_TOOL_LLVM_CXXFILT_BUILD=OFF -DLLVM_TOOL_LLVM_AR_BUILD=OFF -DLLVM_TOOL_DSYMUTIL_BUILD=OFF -DCLANG_TOOL_CLANG_SCAN_DEPS_BUILD=OFF \
  -DLLVM_STATIC_LINK_CXX_STDLIB=ON -DCMAKE_EXE_LINKER_FLAGS="-static-libgcc" \
  "${PGO[@]}" > cmake.log 2>&1 || { tail -30 cmake.log; exit 1; }
echo "driver tools: $(grep -o 'LLVM_DRIVER_TOOL("[^"]*"' tools/llvm-driver/LLVMDriverTools.def | tr '\n' ' ')"
[ "$2" = cmakeonly ] && exit 0
/usr/bin/time -f "stage2 build %e s" ninja -j10 llvm-driver > ninja.log 2>&1 || { grep -m5 -B2 -A10 "error" ninja.log; exit 1; }
tail -1 ninja.log
ls -la bin/llvm
aarch64-linux-gnu-readelf -d bin/llvm | grep NEEDED
aarch64-linux-gnu-objdump -T bin/llvm | grep -oE "GLIBC_[0-9.]+" | sort -Vu | tail -1
