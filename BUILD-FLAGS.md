# Optimisation flags (the rule since 2026-11-21)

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
extra code to the hot loops. Measured 2026-11-14 to 11-17: plain -O2 is
5-10 % behind the best build of each game core, which only matters where a
frame is close to 16.7 ms.

## Compiler

`armv6-alpine-linux-musleabihf-gcc` in the n72-alpine image is clang 22
(a wrapper). n72-ui, n72-gles, n72-browser, n72-string, the RetroArch
frontend and the n72-alpine tools are built with it, so their -O2 is
clang -O2. Real gcc (Alpine armhf gcc 15.2, under qemu in an armhf root)
builds the game cores (n72-retro/tools/variants-gcc.sh) and the aports.
gcc -O2 beat clang -O2 by 8-11 % on the cores. Moving a clang-built hot
program to gcc is an A/B like the others, not a default: its clang profile
(n72-ui, n72-gles) would have to be made again as a gcc one. touchHLE is
rustc (opt-level) plus clang for OpenAL Soft.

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
| touchHLE | Rust release (opt-level 3), OpenAL Soft follows it | **off the norm**, plain -O2 never measured; PGO/LTO builds were no faster (n72/pgo/README). Moves to -O2 after an on-device A/B with identical altest checksums. |
| bluez-alsa (aport) | Alpine's CFLAGS + -flto=auto | **off the norm**, inherited from Alpine's APKBUILD; under 1 % of CPU, so it stays until it is rebuilt for another reason |
| stock Alpine packages (GStreamer, GLib, alsa-lib, ...) | Alpine's own | outside the rule unless they rank hot; rebuilding them is an aport like the others |

## Order of the remaining work

1. touchHLE: -O2 build, A/B against the installed -O3 on Spore (main and
   mixer thread ms/frame, altest checksums).
2. RetroArch frontend: profile and A/B (PGO-PLAN.md, rank 2).
3. Re-rank with perf on a current kernel (the 11-14 ranking was on #39):
   needs a perf build of the n72 branch.
4. Then down the ranking: the GStreamer/GLib/GObject stack under video
   and AAC playback, touchHLE's host code.
