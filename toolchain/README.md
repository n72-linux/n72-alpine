# Building on the Mac

Everything that is compiled for the iPod touch 2G is compiled on the Mac,
with GCC where GCC can build it and with clang for the rest. No container
compiles anything any more.

    . n72-alpine/toolchain/env.sh        # PATH, CROSS, N72_SYSROOT, pkg-config

(Our build scripts source it themselves when the cross gcc is not on PATH.)

## Compilers

| for | compiler | where it comes from |
|---|---|---|
| userland (Alpine armhf: ARMv6KZ, VFPv2, hard float, musl) | `armv6-alpine-linux-musleabihf-gcc`, `-g++`: GCC 16.2.0, GNU binutils 2.47 | `build-toolchain.sh` builds them from the GNU tarballs into `"$PWD"/toolchain/gcc-16.2.0` |
| kernel, U-Boot | `arm-none-eabi-gcc` 16.2.0, binutils 2.47 | Homebrew (`arm-none-eabi-gcc`, `arm-none-eabi-binutils`) |
| programs that run on the Mac (kernel and U-Boot host tools, generators) | `gcc-16` 16.2.0 | Homebrew (`gcc`); the system `cc` when it is missing |
| what GCC cannot build, and the clang-profiled builds | `armv6-alpine-linux-musleabihf-clang`, `-clang++`: Homebrew clang (LLVM 23) + lld | `bin/` here, a wrapper around `/opt/homebrew/opt/llvm` |

The cross gcc is configured the way Alpine configures its own armhf gcc
(same `--with-arch/-tune/-fpu/-float`, PIE and stack protector by default,
libstdc++ without symbol versions), so it needs no `-mcpu` flags and its
objects link with Alpine's libraries. Two defaults differ from the clang
wrapper's and show in what it builds: `-fstack-protector-strong` (clang:
none; BUILD-FLAGS.md) and C23 (`-std=gnu23`; clang: gnu17). Its sysroot is
`build/alpine/sysroot-armhf` (through a link in the prefix).

`N72_CC=gcc|clang` chooses the compiler in n72-gles' Makefile, n72-ui's
`build.sh`, `n72-alpine/build.sh`, `n72-retro/build.sh`,
`n72-browser/build.sh` and touchHLE's `n72/env.sh`. The default is `gcc`
everywhere except `touchHLE/n72/env.sh`, which defaults to `N72_CC=clang`.

### The C++ and gcc runtime

The iPod has Alpine's `libstdc++.so.6` and `libgcc_s.so.1` from gcc 15.2,
and Alpine's libstdc++ has no symbol versions, so a program linked against
a newer shared libstdc++ would fail on a missing symbol at run time, not at
install time. So this gcc's own shared libstdc++, libgcc_s and libatomic
are kept out of the link path (`<prefix>/armv6-alpine-linux-musleabihf/lib/shared-16.2.0`):

- `-lstdc++` links gcc 16's `libstdc++.a` into the program or library (it
  is built PIC, so it goes into `.so` files too);
- `-lgcc_s` resolves to the sysroot's, the one on the device.

Nothing has to be installed on the iPod for a gcc 16 build to run.

## What is built how

| what | command | compiler |
|---|---|---|
| kernel | `sh n72-alpine/toolchain/kernel.sh` -> `build/linux/` | arm-none-eabi-gcc; host tools gcc-16 |
| kernel uapi headers | `sh n72-alpine/toolchain/kernel.sh headers` | |
| U-Boot | `sh n72-alpine/toolchain/uboot.sh` -> `build/u-boot/` | arm-none-eabi-gcc; host tools gcc-16 |
| FIT image | `bash n72-alpine/build.sh itb` (kernel of `build/linux`, the existing initramfs) | |
| n72-gles | `make -C n72-gles` | gcc |
| n72-ui | `sh n72-ui/build.sh` | gcc |
| device tools, n72-player, gst-amc, umtprd | `bash n72-alpine/build.sh programs` | gcc |
| RetroArch and the cores | `sh n72-retro/build.sh [STEP...]` | gcc |
| NetSurf + our front end | `sh n72-browser/build.sh` | gcc |
| touchHLE | `. touchHLE/n72/env.sh && cargo build ...` | rustc (LLVM) + clang 23 (`N72_CC=clang` default; `N72_CC=gcc` optional) |
| n72-string tests, small tools | `make` / `...-gcc` directly | gcc |

## What still is not GCC, or not on the Mac

- **Rust (touchHLE)**: rustc is LLVM; `touchHLE/n72/env.sh` defaults to
  `N72_CC=clang` (`-O2`, fat LTO, `cgu=1`), matching `n72/pgo/build.sh`
  (`N72_CC=gcc` selects the cross gcc for OpenAL Soft and linking).
- **iOS-side programs (`n72-uboot-loader`, `touchHLE/n72/mediatest`)**: Mach-O
  for armv6. GCC has no such target and macOS's own linker refuses armv6, so
  these stay clang + cctools ld64 + ldid in the `ios-armv6-tc` Docker image
  (`docker build -t ios-armv6-tc -f n72-alpine/docker/Dockerfile.ios-armv6 n72-alpine/docker`;
  beside `n72-alpine/docker/Dockerfile` and `Dockerfile.toolchain`).
- **Profile-guided builds, until the profiles are made again.** A profile
  belongs to the compiler that wrote it. `n72-ui` and `libn72gles` have clang
  profiles (`pgo/*.profdata`, used when `N72_CC=clang`); by default `n72-ui`
  builds with GCC 16 `-O3 -flto=auto -fno-stack-protector`, `libn72gles` builds
  with `-O2 -fno-stack-protector`, and in `n72-retro` `snes9x2002`/`quicknes`/
  `gpsp` default to `-O3 + LTO` (`gambatte` `-O3`, others `-O2`). Training a
  GCC 16 profile (`pgo/gcc/*.gcda` or `n72-retro/pgo-gcc16/`) needs the device,
  or qemu-arm on Linux for cores.
- **Packing: apk packages, the root image, the initramfs** (`build.sh
  packages root image initramfs`) and **aports** (`aports/build-aport.sh`:
  abuild in an armhf root under qemu, Alpine's own gcc 15.2 for musl,
  bluez-alsa, the GStreamer plugins, n72-yt, sdl2). These need Linux with
  apk-tools, root ownership, device nodes and armhf package scripts; they
  are packing and Alpine's packaging tool, not something a compiler on the
  Mac replaces. `docker/Dockerfile` is the compiler-less image for them.
- **Tests under qemu-arm** (`n72-string make check`, the browser's
  `qemu-*.sh`, `pgotrain.sh` under qemu): Linux user-mode emulation, which
  macOS does not have.

## Files here

- `build-toolchain.sh`  binutils + gcc for armv6-alpine-linux-musleabihf (about 5 GB while building; `toolchain/build` can be deleted afterwards)
- `env.sh`              the environment
- `kernel.sh`, `uboot.sh`  kernel and U-Boot with arm-none-eabi-gcc
- `sysroot-add.py`      Alpine armhf packages into the sysroot from `build/alpine/apk-cache`, without apk (`--fetch`: from the mirror)
- `roottar.py`          a root-owned tar.gz of payload directories only, for kits made on the Mac
- `bin/`                the clang wrapper, `nproc`
- `cross-bin/uname`     uname as the iPod answers it, for cross builds whose build systems ask uname (RetroArch, the cores)

## The sysroot is shared and bigger than the container's was

`build/alpine/sysroot-armhf` now also holds the GStreamer `-dev` packages
and what they depend on (`sysroot-add.py`; the container unpacked those
into a `/sysroot` that was thrown away after each run). A build system that
looks for optional libraries finds more than it used to, and would link
them: RetroArch found liblzma (xdelta), libnsfb found wayland-client. Both
are switched off explicitly in their build scripts now. After adding
packages to the sysroot, or porting another autodetecting build, compare
the result's `readelf -d ... | grep NEEDED` with what the device has.

## Notes

- GNU make is `gmake` (Homebrew); macOS's `make` is 3.81. GNU sed is `gsed`.
- Kits for the iPod (`n72-retro/build.sh kit`, `n72-retro/build.sh kit-gpl`,
  and the browser's phase 0 kit)
  are packed on the Mac by `roottar.py`: every entry 0:0, only the payload
  directory, no macOS metadata, `./` and `root` refused (macOS's own `tar`
  is never used because it could alter `/root` ownership; kits are still
  unpacked with `-C /root`).

## Output layout (`build/`)

Every repo writes out-of-tree under `$W/build/`:

| output | built by |
|---|---|
| `build/linux/`, `build/u-boot/` | `toolchain/kernel.sh`, `toolchain/uboot.sh` |
| `build/alpine/` (`tools/`, `gst-amc/`, `gles-stage/`, `repo/`, `*.itb`, `*.strm.gz`, `*.cpio.gz`) | `n72-alpine/build.sh` |
| `build/n72-ui/` (or `build/n72-ui-clang/`, `build/n72-ui-debug/`) | `n72-ui/build.sh` |
| `n72-gles/build/`, `bin/` (`build-clang/`, `bin-clang/` for clang) | `make -C n72-gles` |
| `build/n72-retro/out/`, `out-gpl/`, `n72-retro-kit*.tar.gz` | `sh n72-retro/build.sh` |
| `build/n72-browser/out/`, `debug/` | `sh n72-browser/build.sh` |
| `touchHLE/target/armv6-n72-musleabihf/` (`touchHLE/n72/env.sh`) | `cargo build` |

- `N72_CC=clang` builds go to their own directories (`build/n72-ui-clang/`,
  `n72-gles/build-clang/`).
- The kernel build prints `find: -printf: unknown primary` once (macOS
  find, in `usr/gen_initramfs.sh` for the empty built-in initramfs); the
  image is not affected (`brew install findutils` silences it: kernel.sh
  uses GNU find when it is there).
- Do not edit a build script while it runs: sh reads it as it goes.
