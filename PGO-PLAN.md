# Profile-guided rebuilds of hot userspace

(The current flag policy, measured defaults, and status live in `BUILD-FLAGS.md`.)

Why: RetroArch's cores got 17% faster per frame with gcc -O3 + PGO (SNES
16.7 -> 13.9 ms, NES 18.1 -> 15.1) over clang -O2, while -O3 alone was
slower (ARM1176: 16 KB I-cache).

## 1. Rank first (one device slot, ~45 min)

Boot a perf-enabled `zImage` (`kexec` or FIT), then run a system-wide
`perf record -a -e cpu-clock` of each workload, panel on:

- n72-ui: list scroll (Files /usr/lib), Logs scroll, home paging, keyboard
- music: n72-player playing an AAC/MP3 file (decoder, dmix, GStreamer)
- YouTube: one video (curlhttpsrc, audio decode; H.264 is hardware)
- Spore under touchHLE (OpenAL Soft, dmix, touchHLE host code)
- RetroArch SNES with audio (frontend audio conversion and resampler)
- NetSurf: one heavy page load and a scroll (libcss, hubbub/libdom,
  duktape, libjpeg-turbo/libpng/zlib)

`perf report --sort dso,sym` per workload; rank DSOs by share of CPU
time. Return to the default kernel after.

## 2. Rebuild in rank order

For each library that holds a real share:

- Build natively on the Mac (`toolchain/README.md`) or via `aports/build-aport.sh`
  for Alpine packages.
- Training build `-fprofile-generate`, run the same workload on the
  device, collect .gcda (a long-running daemon needs an explicit
  __gcov_dump; n72-ui re-raises SIGTERM, so add a dump on exit there).
- Compare on the device, same workload, panel on:
  -O2 vs -O2+PGO vs -O3+PGO, each with and without LTO (same profile).
  n72-ui keeps LTO unless PGO changes that (LTO measured 11-19% faster
  text drawing).
- Keep the fastest; output must be unchanged (n72-ui --bench text
  checksums, audio bit-exact where the path allows). No quality settings
  change (resampler quality, decoder accuracy).

## 3. Ship

Rebuilt Alpine packages go into the `n72` apk repository (`packages/`).
Device test hygiene: avoid extracting large tarballs at `/` or `/root` and
restore panel state at the end of a run.

## Ranking (perf events, panel on)

System-wide cpu-clock, share of all samples during each workload (the
rest is idle and kernel). perf itself took up to ~30% during Spore.

| Workload | Busy | Top user-space DSOs |
|---|---|---|
| RetroArch SNES (gcc PGO core, n72out) | ~91% | snes9x2005 62.6, retroarch 12.7, musl 8.8 (memset 4.8, memcpy 3.3), libn72gles 6.1, libasound 1.0 |
| Spore (native runner) | ~36% + perf | JIT (game code) 11.9, libn72gles 11.7, touchHLE host (incl. OpenAL Soft mixer) 8.5, musl 3.3, libasound 0.5 |
| n72-ui list scroll (Files, /usr/lib) | ~19% | n72-ui 18.5 (LVGL), musl 0.2 |
| n72-ui Logs scroll | ~16% | n72-ui 16.1 |
| Video (H.264 in hardware) | ~20% | GStreamer core 5.3, musl 3.3, glib 2.4, gobject 2.3, gstaudio 2.1, gstbase 1.3, libasound 1.0 |
| AAC music (AMC decode) | ~8% | GStreamer 1.8, musl 1.2, glib 1.1, libasound 1.0, gobject 0.9, gstbase 0.7, gstaudio 0.6 |
| MP3 music (AMC decode) | <1% | (all under 0.2) |
| NetSurf page load (headless) | ~3% | libcrypto 1.2, musl 0.9, nsmonkey 0.4 (network bound: 12 s wall, 2.5 s CPU) |

See `BUILD-FLAGS.md` for current measured compiler flags and which non-PGO
defaults replaced the earlier gcc 15.2 / clang builds (remaining PGO candidates:
the RetroArch frontend, the GStreamer/GLib/GObject stack, and GCC 16 profiles
for `n72-ui` / `libn72gles` if needed). musl `memset`/`memcpy` are in assembly (`n72-string`).
