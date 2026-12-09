#!/bin/bash
# Stage 1 of the kit compiler: instrumented (IR PGO) native clang 18.1.8, AArch64 target only.
# Profiles land in $KITCC/profiles when it compiles the training corpus (clang_train.sh).
set -e
. "$(dirname "${BASH_SOURCE[0]}")/env.sh"
S=$LLVM_SRC; B=$KITCC/stage1
COMMON=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_PROJECTS=clang -DLLVM_TARGETS_TO_BUILD=AArch64
  -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_TERMINFO=OFF
  -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_FFI=OFF -DLLVM_ENABLE_LIBPFM=OFF -DLLVM_INCLUDE_TESTS=OFF
  -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DCLANG_ENABLE_ARCMT=OFF
  -DCLANG_ENABLE_STATIC_ANALYZER=OFF -DCLANG_PLUGIN_SUPPORT=OFF -DLLVM_ENABLE_PLUGINS=OFF)
mkdir -p "$B" && cd "$B"
cmake "$S/llvm" "${COMMON[@]}" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DLLVM_USE_LINKER=lld \
  -DLLVM_BUILD_INSTRUMENTED=IR -DLLVM_BUILD_RUNTIME=OFF -DLLVM_PROFILE_DATA_DIR=$KITCC/profiles > cmake.log 2>&1
/usr/bin/time -f "stage1 build %e s" ninja -j10 clang > ninja.log 2>&1
tail -2 ninja.log; ls -la bin/clang-18
