# Changelog

Releases contain the tools and the source, never the game or anything derived from it: you recompile your own
copy (see the README). The release workflow (`.github/workflows/release.yml`) copies the section of the version
it publishes into the release notes.

## [0.1] - 2026-12-07

First release. On Windows, the recompiled game boots, plays its logo movies, goes through its menus and into story
mode (the first cinematic). No sound yet, and the frame rate is held back by the SPU interpreter.

- `ppu-recomp`: translates every PPU instruction of the game's EBOOT (integer, FPU and VMX) to C++, including
  switch tables.
- Runtime: guest memory, PPU threads, LV2 system calls, the system libraries the game uses (file system, save
  data in RPCS3's layout, sync primitives, pad, sysutil, audio timing), SPU thread groups on an SPU interpreter.
- RSX: command processor, Vulkan renderer with vertex and fragment program decompilers, PNG screenshots.
- Controller: XInput or keyboard, connected the way the hardware reports it.
- Launcher (`launcher.cmd`): a window to set up, build and play, with resolution and full screen; a console
  version for scripts.
- Diagnostics: `--dump-after`, `--peek`, `--watch-write`, `--rsx-survey`, `--profile`.
