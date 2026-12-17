# Hotline Miami for PortMaster: on-device static recompilation

Hotline Miami's Linux version (GOG or Steam) is a 32-bit x86 program. This project turns the player's own copy into a
native aarch64 program on the handheld itself: the first launch of the PortMaster port lifts the game binary to LLVM
IR and compiles and links it there with a kit carried by the port. No game code, lifted or compiled, is in this
repository or in the port; everything game-specific is made on the device from the player's files.

| Folder | What |
|--|--|
| `lifter/` | `hmlift` (Rust): x86 decoder and lifter to LLVM IR, plus `hmlift build`, the on-device build driver (memory-aware parallel compile, resumable, then link) |
| `runtime/` | `libhmrt.so` (C): what the game imports. libc/libstdc++/pthread thunks, an SDL2 window, OpenGL 1.x and the game's Cg shaders on GLES 2, OpenAL on SDL audio with stb_vorbis, the joystick and rumble devices the game opens, and offline Steam API stubs for the Steam build |
| `splash/` | `hmsplash`: the progress screen shown during the first-launch build (logo, font and music read from the player's game files) |
| `port/` | the PortMaster launcher and the first-launch `setup` script |
| `tools/` | build scripts for the kit compiler, the kit and the splash |

The kit (`hmkit.tar.xz`, about 21 MB; setup unpacks it with PortMaster's own 7zzs, so no mount or root is needed, then deletes it) holds `hmlift`, `libhmrt.so`, one multi-call clang + lld 18.1.8 binary
(AArch64 only, static, PGO + ThinLTO) and the few Debian bullseye glibc/libgcc files a link needs. `tools/kit_guard.sh`
fails the kit build if lifted code, objects built from it or game files are inside.

## Build

Everything is built on an x86-64 Linux host (Ubuntu 24.04; WSL works) and runs on aarch64 handhelds with glibc 2.30 or
newer. The scripts keep their output under `~/hotline` and `~/kitcc`; `tools/env.sh` lists the paths and the
variables that override them (`SYSROOT`, `LLVM_SRC`, `KITCC`, `WORK`).

### 1. Host packages and Rust

```bash
sudo apt-get install clang lld llvm ninja-build cmake python3 curl patch xz-utils \
     binutils-aarch64-linux-gnu debootstrap qemu-user-static
curl --proto '=https' -sSf https://sh.rustup.rs | sh -s -- -y
. ~/.cargo/env && rustup target add aarch64-unknown-linux-gnu
```

### 2. Debian bullseye arm64 sysroot (glibc 2.31, SDL2 headers)

```bash
sudo debootstrap --arch=arm64 bullseye ~/chroot-bullseye http://deb.debian.org/debian
sudo chroot ~/chroot-bullseye apt-get install -y libsdl2-dev libgcc-10-dev
```

### 3. stb_vorbis

```bash
bash tools/fetch_third_party.sh
```

### 4. Lifter

```bash
bash tools/build_lifter_a64.sh    # ~/hotline/target/{release,aarch64-unknown-linux-gnu/release}/hmlift
```

### 5. Kit compiler (clang + lld 18.1.8)

The compiler is trained on the work it does on the device: compiling the lifted game. Training needs the game's Linux
binary (`Hotline` from the GOG or Steam version); the profile holds only clang's own counters.

```bash
mkdir -p ~/src && curl -fsSL https://github.com/llvm/llvm-project/releases/download/llvmorg-18.1.8/llvm-project-18.1.8.src.tar.xz | tar -xJ -C ~/src
mv ~/src/llvm-project-18.1.8.src ~/src/llvm-18.1.8
bash tools/clang_stage1.sh                                     # instrumented host clang
~/hotline/target/release/hmlift gen /path/to/Hotline ~/hotline/train-gen
bash tools/clang_train.sh ~/hotline/train-gen                  # -> ~/kitcc/kitcc.profdata
bash tools/clang_stage2_driver.sh pgo                          # -> ~/kitcc/stage2-driver/bin/llvm (about 80 min on 10 cores)
```

### 6. Kit and splash

```bash
GAMEDIR=/path/to/game/folder bash tools/build_kit.sh   # -> ~/hotline/hmkit.tar.xz (GAMEDIR: checks no game file got in)
bash tools/build_splash.sh ~/hotline/hmsplash
```

The port folder is then `hotlinemiami/` with `hmkit.tar.xz`, `tools/setup` and `tools/hmsplash`, next to
`Hotline Miami.sh`.

## License

The lifter, runtime, splash and scripts: MIT (`LICENSE`). Third-party parts used by the build: LLVM (Apache 2.0 with
LLVM exception), stb_vorbis (public domain or MIT, fetched by `tools/fetch_third_party.sh` with a one-line patch),
glibc and libgcc from Debian (LGPL 2.1 and GPL 3 with the GCC Runtime Library Exception). Hotline Miami is by
Dennaton Games and Devolver Digital; this project contains none of it.
