# Building on the Mac

Since 2026-11-22 everything that is compiled for the iPod touch 2G is
compiled on the Mac, with GCC where GCC can build it and with clang for the
rest. No container compiles anything any more.

    . n72-alpine/toolchain/env.sh        # PATH, CROSS, N72_SYSROOT, pkg-config

(Our build scripts source it themselves when the cross gcc is not on PATH.)

## Compilers

| for | compiler | where it comes from |
|---|---|---|
| userland (Alpine armhf: ARMv6KZ, VFPv2, hard float, musl) | `armv6-alpine-linux-musleabihf-gcc`, `-g++`: GCC 16.2.0, GNU binutils 2.47 | `build-toolchain.sh` builds them from the GNU tarballs into `~/n72-linux/toolchain/gcc-16.2.0` |
| kernel, U-Boot | `arm-none-eabi-gcc` 16.2.0, binutils 2.47 | Homebrew (`arm-none-eabi-gcc`, `arm-none-eabi-binutils`) |
| programs that run on the Mac (kernel and U-Boot host tools, generators) | `gcc-16` 16.2.0 | Homebrew (`gcc`); the system `cc` when it is missing |
| what GCC cannot build, and the clang-profiled builds | `armv6-alpine-linux-musleabihf-clang`, `-clang++`: Homebrew clang (LLVM 23) + lld | `bin/` here, a wrapper around `/opt/homebrew/opt/llvm` |

The cross gcc is configured the way Alpine configures its own armhf gcc
(same `--with-arch/-tune/-fpu/-float`, PIE and stack protector by default,
libstdc++ without symbol versions), so it needs no `-mcpu` flags and its
objects link with Alpine's libraries. Two defaults differ from the clang
wrapper's and show in what it builds: `-fstack-protector-strong` (clang:
none; BUILD-FLAGS.md) and C23 (`-std=gnu23`; clang: gnu17). Its sysroot is
`alpine-work/sysroot-armhf` (through a link in the prefix).

`N72_CC=gcc|clang` chooses the compiler in n72-gles' Makefile, n72-ui's
`build.sh`, `n72-alpine/build.sh`, `n72-retro/build.sh`,
`n72-browser/build.sh`, `n72-ramboot/tools/vgp/build.sh` and touchHLE's
`n72/env.sh`. The default is gcc.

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
| kernel | `sh n72-alpine/toolchain/kernel.sh` -> `linux-build-mac/` | arm-none-eabi-gcc; host tools gcc-16 |
| kernel uapi headers | `sh n72-alpine/toolchain/kernel.sh headers` | |
| U-Boot | `sh n72-alpine/toolchain/uboot.sh O=build-n72 ...` | arm-none-eabi-gcc; host tools gcc-16 |
| FIT image | `bash n72-alpine/build.sh itb` (kernel of `linux-build-mac`, the existing initramfs) | |
| n72-gles | `make -C n72-gles` | gcc |
| n72-ui | `sh n72-ui/build.sh` | gcc |
| device tools, n72-player, gst-amc | `bash n72-alpine/build.sh programs` | gcc |
| RetroArch and the cores | `sh n72-retro/build.sh [STEP...]` | gcc |
| NetSurf + our front end | `sh n72-browser/build.sh` | gcc |
| touchHLE | `. touchHLE/n72/env.sh && cargo build ...` | rustc (LLVM) for the Rust code: **no GCC front end can build it**; gcc for OpenAL Soft and the link |
| n72-string tests, small tools | `make` / `...-gcc` directly | gcc |

## What still is not GCC, or not on the Mac

- **Rust (touchHLE)**: rustc is LLVM. Its C and C++ parts and the link use
  the cross gcc; `N72_CC=clang` gives the old all-LLVM build, which
  `n72/pgo/build.sh`'s profiled and LTO variants need.
- **iOS-side programs (kloader, ios-tc/physread)**: Mach-O for armv6. GCC
  has no such target and macOS's own linker refuses armv6, so these stay
  clang + cctools ld64 + ldid in the `ios-armv6-tc` Docker image (the one
  image left; `ios-tc/ios-armv6-tc.image.tar.gz` is a saved copy of it,
  `docker load` restores it without a rebuild).
- **Profile-guided builds, until the profiles are made again.** A profile
  belongs to the compiler that wrote it. n72-ui and libn72gles have clang
  profiles (`pgo/*.profdata`): their gcc builds are -O2 (+ LTO for n72-ui)
  without a profile, and `N72_CC=clang` gives the profiled clang builds
  (the kind that is on the device). The cores' profiles in `n72-retro/pgo` are gcc
  15.2's; gcc 16 cannot read them, so fceumm, snes9x2005 and snes9x2002
  build at plain -O2 until `n72-retro/pgo-gcc16/` exists. Training needs the
  device, or qemu-arm on Linux for the cores. Whether a gcc build replaces a
  clang one on the device is the usual A/B (BUILD-FLAGS.md).
- **Packing: apk packages, the root image, the initramfs** (`build.sh
  packages root image initramfs`) and **aports** (`aports/build-aport.sh`:
  abuild in an armhf root under qemu, Alpine's own gcc 15.2 for musl,
  bluez-alsa, the GStreamer plugins, n72-yt). These need Linux with
  apk-tools, root ownership, device nodes and armhf package scripts; they
  are packing and Alpine's packaging tool, not something a compiler on the
  Mac replaces. `docker/Dockerfile` is the (now compiler-less) image for
  them; it has not been rebuilt since the old one was deleted.
- **Tests under qemu-arm** (`n72-string make check`, the browser's
  `qemu-*.sh`, `pgotrain.sh` under qemu): Linux user-mode emulation, which
  macOS does not have.

## Files here

- `build-toolchain.sh`  binutils + gcc for armv6-alpine-linux-musleabihf (about 5 GB while building; `toolchain/build` can be deleted afterwards)
- `env.sh`              the environment
- `kernel.sh`, `uboot.sh`  kernel and U-Boot with arm-none-eabi-gcc
- `sysroot-add.py`      Alpine armhf packages into the sysroot from `alpine-work/apk-cache`, without apk (`--fetch`: from the mirror)
- `roottar.py`          a root-owned tar.gz of payload directories only, for kits made on the Mac
- `bin/`                the clang wrapper, `nproc`
- `cross-bin/uname`     uname as the iPod answers it, for cross builds whose build systems ask uname (RetroArch, the cores)

## The sysroot is shared and bigger than the container's was

`alpine-work/sysroot-armhf` now also holds the GStreamer `-dev` packages
and what they depend on (`sysroot-add.py`; the container unpacked those
into a `/sysroot` that was thrown away after each run). A build system that
looks for optional libraries finds more than it used to, and would link
them: RetroArch found liblzma (xdelta), libnsfb found wayland-client. Both
are switched off explicitly in their build scripts now. After adding
packages to the sysroot, or porting another autodetecting build, compare
the result's `readelf -d ... | grep NEEDED` with what the device has.

## Notes

- GNU make is `gmake` (Homebrew); macOS's `make` is 3.81. GNU sed is `gsed`.
- Kits for the iPod (`n72-retro/build.sh kit`) are packed on the Mac by
  `roottar.py`: every entry 0:0, only the payload directory, `./` and
  `root` refused. That keeps what the "container-made kits only" rule was
  for, but the user has not confirmed Mac-made kits yet: the kit is written
  as `n72-retro-kit.mac.tar.gz`, beside the last container-made
  `n72-retro-kit.tar.gz`, and should be listed (`tar tvzf`) before it is
  unpacked on the device.

## What the output directories hold since 2026-11-22

The usual output paths now hold **gcc 16.2 builds that have never run on
the iPod**. The builds that were there (what the device has, or close to
it) were kept beside them:

| output (gcc 16.2, untested) | the earlier build |
|---|---|
| `n72-ui-build/` | `n72-ui-build.clang23/` (Mac clang 23, installed 53ce387) |
| `n72-gles/build/`, `bin/` | `n72-gles/build.clang23/` |
| `n72-retro-build/out/`, `debug/` | `out.container-2026-11/`, `debug.container-2026-11/`; kit `n72-retro-kit.tar.gz` |
| `n72-browser-build/out/`, `debug/` | `out.container-2026-11/`, `debug.container-2026-11/` |
| `alpine-work/tools/`, `gst-amc/`, `gles-stage/` | not kept: the last packages in `alpine-work/repo/armhf` (n72-tools, n72-gles) have them |
| `touchHLE/target/n72-gcc/` | `touchHLE/target/arm-unknown-linux-musleabihf/` is untouched (clang, c1c8834) |
| `linux-build-mac/` (#72, same source as #70) | `linux-build-alpine/` (#70, the default kernel); `alpine-work/n72-alpine.itb` is untouched, the Mac-built test image is `toolchain/n72-mac-test.itb` |

`N72_CC=clang` builds go to their own directories (`n72-ui-build-clang/`,
`n72-gles/build-clang/`). Checked against the installed n72-ui: 311 of its
313 objects come out byte for byte the same; the two that differ (main.o,
mbx_gpu.o) include sources that changed after that build.
- The kernel build prints `find: -printf: unknown primary` once (macOS
  find, in `usr/gen_initramfs.sh` for the empty built-in initramfs); the
  image is not affected (`brew install findutils` silences it: kernel.sh
  uses GNU find when it is there).
- Do not edit a build script while it runs: sh reads it as it goes.
- Nothing built here has been run: macOS has no qemu-arm, and the first
  gcc 16 binaries still have to be tried on the iPod.
