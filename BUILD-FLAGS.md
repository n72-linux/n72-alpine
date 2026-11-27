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
  It is the default compiler of every C/C++ build script (`N72_CC=gcc`).
- `armv6-alpine-linux-musleabihf-clang` is Homebrew clang (LLVM 23) + lld
  (`N72_CC=clang`): the default in `touchHLE/n72/env.sh` (`rustc` + `clang 23`
  with `-flto`), and optional for the builds whose profile is clang's.
- Kernel and U-Boot: Homebrew `arm-none-eabi-gcc` 16.2.0.

Before that, `...-gcc` in the n72-alpine image was a clang 22 wrapper
(n72-ui, n72-gles, n72-browser, n72-string, the RetroArch frontend and the
n72-alpine tools were clang -O2), and real gcc was Alpine armhf gcc 15.2
under qemu (the game cores, the aports). gcc -O2 beat clang -O2 by 8-11 %
on the cores.

**A profile belongs to its compiler.** The table below records the measured
defaults currently built by each script: `n72-ui` builds with GCC 16
`-O3 -flto=auto -fno-stack-protector`, `libn72gles` builds with GCC 16
`-O2 -fno-stack-protector`, `n72-retro` defaults to GCC 16 `-O3 + LTO` for
`snes9x2002`, `quicknes`, and `gpsp` (`-O3` for `gambatte`, `-Os + LTO` for
RetroArch), and `touchHLE` builds with `rustc 1.99` + `clang 23` (`-O2` with
fat LTO and `-flto`). Generating GCC 16 profiles later would use
`PGO_GEN=1` (`pgo/gcc/*.gcda` for `n72-ui` / `libn72gles`, `pgo-gcc16/` for
cores; gcc 16 rejects gcc 15.2's `.gcda`); `N72_CC=clang` selects the
existing clang-profiled builds where present.

**Stack protector.** The cross gcc has Alpine's defaults, among them
`-fstack-protector-strong`; Homebrew clang has not. Keeping SSP on the
compute-heavy cores (`gpsp`, `snes9x2002`) measured equal or faster than
`-fno-stack-protector`, while disabling it on leaf-heavy `libn72gles`
(-17.0% sprites) and `n72-ui` (-7.4% row text) recovered significant frame time.

## Where each build stands

| build | flags | status |
|---|---|---|
| n72-ui | -O3 + LTO + `-fno-stack-protector` (gcc 16) | exception, measured (non-PGO): -11.4% row text, -7.3% canvas text vs -O2 + LTO |
| libn72gles | -O2 + `-fno-stack-protector` (gcc 16) | exception, measured (non-PGO): -17.0% short sprites, -14.6% fixed sprites vs -O2; -O3/LTO thrash 16 KiB I-cache |
| gpsp | -O3 + LTO (gcc 16) | exception, measured (non-PGO): -15.1% frame CPU (`7.73 -> 6.56 ms`) |
| snes9x2002 | -O3 + LTO (gcc 16) | exception, measured (non-PGO, SNES default): -4.0% frame CPU (`7.56 -> 7.25 ms`); snes9x2005 dropped from defaults |
| quicknes | -O3 + LTO (gcc 16) | exception, measured (non-PGO, NES default): -1.1% frame CPU, -15% size; fceumm dropped from defaults |
| gambatte | -O3 (gcc 16) | exception, measured (non-PGO): -1.7% frame CPU (`3.90 -> 3.84 ms`); LTO slower |
| pcsx_rearmed | -O2 explicit `CFLAGS_OPT=-O2` (gcc 16) | norm: ari64 dynarec dominates; `CFLAGS_OPT=-O2` prevents upstream `-Ofast` override |
| picodrive, mame2003_plus | -O2 (gcc 16) | norm |
| RetroArch frontend | -Os + LTO (gcc 16) | exception, measured (non-PGO): ties `gl1` speed (`~60.3 fps`), -9.0% `.text` (`-976 KiB`) |
| n72-browser, n72-string, n72-tools, n72-player, umtprd | -O2 (gcc) | norm |
| musl (aport) | -O2 | norm; memset/memcpy are assembly |
| touchHLE | -O2 + `lto="fat"`, `cgu=1` (rustc 1.99 + clang 23) | exception, measured: -36.2% binary size (`8.56 -> 5.45 MB`), ~10% GoF main-thread CPU; OpenAL Soft follows `-flto` |
| linux | -Os + SSP (`CONFIG_CC_OPTIMIZE_FOR_SIZE=y`) | norm: keeps +2.0 MiB RAM (`MemTotal 115.7 vs 113.6 MB`); -O2 speeds kernel IPC 25-36% but <1.5% userspace impact |
| bluez-alsa (aport) | Alpine's CFLAGS + -flto=auto | **off the norm**, inherited from Alpine's APKBUILD; under 1 % of CPU, so it stays until it is rebuilt for another reason |
| stock Alpine packages (GStreamer, GLib, alsa-lib, ...) | Alpine's own | outside the rule unless they rank hot; rebuilding them is an aport like the others |

## Order of the remaining work

1. (done) touchHLE to -O2.
2. RetroArch frontend: profile and A/B (PGO-PLAN.md, rank 2).
3. Re-rank with perf on a current kernel (the 11-14 ranking was on #39):
   needs a perf build of the n72 branch.
4. Then down the ranking: the GStreamer/GLib/GObject stack under video
   and AAC playback, touchHLE's host code.
