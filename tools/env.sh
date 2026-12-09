# Paths shared by the build scripts (sourced). Override any of them in the environment.
X="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"   # this repository
: "${SYSROOT:=$HOME/chroot-bullseye}"    # Debian bullseye arm64 root (README: Build)
: "${LLVM_SRC:=$HOME/src/llvm-18.1.8}"   # llvm-project 18.1.8 source
: "${KITCC:=$HOME/kitcc}"                # kit compiler builds (stage1, profiles, stage2-driver)
: "${WORK:=$HOME/hotline}"               # other build output (lifter target, kit, runtime objects)
export X SYSROOT LLVM_SRC KITCC WORK
