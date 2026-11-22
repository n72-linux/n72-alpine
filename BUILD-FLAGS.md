# Optimisation flags

**Norm: -O2.** Every program and library we build is built at -O2 with its
usual compiler, no LTO and no profile, unless it is on the exception list
below. This covers new code too.

**Exception: hot code gets -O3 + LTO + PGO, kept only where it wins.** A
program or library that ranks hot (a real share of CPU in a workload that
runs close to its frame or buffer budget, by perf: PGO-PLAN.md) gets a
training profile and A/B builds on the device:
-O2, -O2 + PGO, -O3 + PGO, and each with and without LTO, same profile,
same workload, output identical. -O3 + LTO + PGO is the build to beat. The
fastest build is kept, and the results go in that project's notes.

Why: on the ARM1176 (16 KiB instruction cache) -O3 and LTO make code
bigger and often slower; the profile is what lets -O3 pay, by keeping its
extra code to the hot loops. Measurements show plain -O2 is
5-10 % behind the best build of each game core, which only matters where a
frame is close to 16.7 ms.

## Compiler

Everything is compiled on the Mac (toolchain/README.md), with GCC wherever
GCC can build it:

- `armv6-alpine-linux-musleabihf-gcc` is now really gcc: GCC 16.2.0 with
  GNU binutils 2.47, built from source against the Alpine armhf sysroot.
  It is the default compiler of every build script (`N72_CC=gcc`).
- `armv6-alpine-linux-musleabihf-clang` is Homebrew clang (LLVM 23) + lld
  (`N72_CC=clang`): for what gcc cannot build (touchHLE's Rust is rustc)
  and for the builds whose profile is clang's.
- Kernel and U-Boot: Homebrew `arm-none-eabi-gcc` 16.2.0.

Before that, `...-gcc` in the n72-alpine image was a clang 22 wrapper
(n72-ui, n72-gles, n72-browser, n72-string, the RetroArch frontend and the
n72-alpine tools were clang -O2), and real gcc was Alpine armhf gcc 15.2
under qemu (the game cores, the aports). gcc -O2 beat clang -O2 by 8-11 %
on the cores.

**A profile belongs to its compiler.** The table below is what is installed
and measured, and the installed binaries are still the old compilers'
builds. A gcc 16 build of a profiled program has no profile yet: n72-ui
and libn72gles would need gcc profiles from the device (their build files
have the gcc path: `PGO_GEN=1`, then `pgo/gcc/*.gcda`), the cores new ones
in `n72-retro/pgo-gcc16` (gcc 16 rejects gcc 15.2's `.gcda`). Until then
gcc builds of those are -O2 without a profile, `N72_CC=clang` gives the
profiled clang builds, and which one goes on the device is an A/B like any
other. touchHLE is rustc (opt-level) plus the cross gcc for OpenAL Soft
(clang before; `N72_CC=clang` for its profiled variants).

**Stack protector.** The cross gcc has Alpine's defaults, among them
`-fstack-protector-strong`; Homebrew clang has not. So the gcc builds of
what clang built before now carry stack checks that the installed builds
do not: 522 guarded functions in n72-ui (46 before, all in musl's own
objects), 78 in libn72gles (0 before). The cores were already built that
way by Alpine's gcc. Whether `-fno-stack-protector` belongs in the hot
builds' flags is part of their A/B; nothing was changed for it.

## Where each build stands

| build | flags | status |
|---|---|---|
| n72-ui | -O2 + LTO + PGO (clang) | exception, measured: LTO text 11-19 % faster, PGO ~5 %; -O3 + PGO only canvas text faster, 45 KB bigger (pgo/README) |
| libn72gles | -O2 + PGO (clang) | exception, measured: -O3 + LTO + PGO 26.65 vs 26.3 ms a frame, -O3 alone slows uploads 70-80 % (pgo/README) |
| snes9x2002 | -O3 + LTO + PGO (gcc) | exception, measured fastest (n72-retro README) |
| fceumm, snes9x2005 | -O3 + PGO (gcc) | exception, measured: with LTO 12 % slower |
| gambatte, gpsp, picodrive, pcsx_rearmed, mame2003_plus | -O2 (gcc) | norm |
| QuickNES | -O2 (gcc) | norm (extra NES core, not hot yet) |
| RetroArch frontend | -O2 (clang) | norm; next on the PGO list (12.7 % of SNES play) |
| n72-browser, n72-string, n72-tools, n72-player | -O2 (clang) | norm |
| musl (aport) | -O2 | norm; memset/memcpy are assembly |
| touchHLE | -O2 (Rust opt-level 2 in n72/env.sh; OpenAL Soft follows it) | norm: -O3 measured no faster on Spore or altest, PGO/LTO builds neither (n72/pgo/README) |
| bluez-alsa (aport) | Alpine's CFLAGS + -flto=auto | **off the norm**, inherited from Alpine's APKBUILD; under 1 % of CPU, so it stays until it is rebuilt for another reason |
| stock Alpine packages (GStreamer, GLib, alsa-lib, ...) | Alpine's own | outside the rule unless they rank hot; rebuilding them is an aport like the others |

## Order of the remaining work

1. (done) touchHLE to -O2.
2. RetroArch frontend: profile and A/B (PGO-PLAN.md, rank 2).
3. Re-rank with perf on a current kernel (the 11-14 ranking was on #39):
   needs a perf build of the n72 branch.
4. Then down the ranking: the GStreamer/GLib/GObject stack under video
   and AAC playback, touchHLE's host code.
