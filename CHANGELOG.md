# Changelog

Releases contain the tools and the source, never the game or anything derived from it: you recompile your own
copy (see the README). The release workflow (`.github/workflows/release.yml`) copies the section of the version
it publishes into the release notes.

## [Unreleased]

- Vertex programs that index their constants out of range read zeros. NVIDIA happened to return zeros there; the
  Thor's Adreno returned garbage, about 1500 NaN vertex positions a minute in fights.
- Primitives whose vertex data holds NaN are dropped before drawing. The game marks dead particles that way and
  counts on the GPU to drop them; NVIDIA does, but the AYN Thor's Adreno drew them as the striped blocks seen
  in fights. `SIMPSONS_VK_DEBUG=nanmark` counts the NaN vertex positions that still reach the GPU.
- A clear followed by a copy into the same image gets a barrier (the synchronisation validation layer found the
  race). A recreated render target also drops its old sampling views: the Thor's driver reuses image handles,
  so they read freed memory.
- Vertex shaders declare gl_Position invariant, so passes that redraw the same geometry with an EQUAL or LEQUAL
  depth test match exactly. On the AYN Thor they did not: striped z-fighting on breakable objects.
- Draws reuse their vertex and index lists instead of allocating them each time: the rsx thread in a fight went
  from 83% to 36% of a core on the PC.
- Render passes order themselves after earlier passes and before later reads (subpass dependencies). On the AYN
  Thor, whose GPU draws the screen in tiles, fights split the picture into three vertical bands of stale pixels
  and z-fighting stripes.
- Point draws (debris, sparks and dust when something breaks) now get their size from `SET_POINT_SIZE` or the
  vertex program, and point sprites get their texture coordinates. Without a size the AYN Thor drew them huge:
  stripes and black blocks over half the screen. Found with the Vulkan validation layer on the device.
- Android: sound plays. The system mixer disabled the stream because it started less than full; it is now filled
  with silence before it starts, and holds 80 ms (the Thor mixes 20 ms at a time): 0 underruns.
- Android: `files/options.txt` can set environment variables (`NAME=value`).
- `--language <en|es|fr|it|...>` sets the system language the game reads: `es` gives the Spanish voices, text and
  movies of the PAL disc. On Android it goes in `files/options.txt`.
- Android: the runtime builds for arm64 with the NDK as a `NativeActivity` app (Vulkan on the activity's window,
  AAudio, controller events), packaged by `scripts\android.cmd` without Gradle, with the launcher's donut as its icon. On the AYN Thor it plays the
  logo movies and the intro at 30 fps. `-Action PushGame` copies the game with `tar`, since `adb push` cannot make
  folders inside the app's folder.

## [0.4] - 2026-12-15

- SPU: byte shuffles (`shufb`, quadword rotates and shifts) use SSE4.1/NEON vector instructions, and float
  add/multiply/multiply-add check four lanes at once (the SPU float rules are unchanged; tests compare them
  with the per-lane definitions). The video decoder needs a third of the CPU it did (10.3 s to 3.0 s for the
  first movie), kernel 0 about half. The SPU code is built for x86-64-v2 (any x86-64 CPU since about 2009).
- Graphics: the world no longer goes black for a few seconds when Homer hits or breaks something (a clear of the
  alpha channel alone cleared the colour too).
- Sound: with the game window open, about half of the game's sound blocks were skipped (crackles); now 1-2 in
  1876. The blocks are taken at a steady pace instead of in bursts.
- Compiled shaders are kept in `data\shader_cache`: an effect hitches only the first time it appears.
- Diagnostics: `SIMPSONS_RSX_TRACE_EVERY=<n>` traces the frames `--screenshot-every <n>` saves;
  `SIMPSONS_AUTOPLAY=1` walks and punches after `--autopress-stop`, to test fights unattended.
- Graphics: the levels are drawn. The first level was black but for the HUD; it now shows with its shadows and
  cartoon outlines at 30 frames per second. The renderer does depth textures (shadow maps, and the depth buffer
  read as colour by the post-processing), several colour targets at once (MRT), polygon offset, NV3089 copies
  (on the GPU) and NV308A writes, and the depth clear value starts at the far plane as on the hardware.
- Diagnostics: `SIMPSONS_RSX_TRACE=<flip>` logs every clear, draw and copy of one frame; `--autopress-stop
  <seconds>` stops `--autopress` after that long, so an unattended run can stay in a level.
- Launcher: when the game has recorded SPU code the last build did not compile, the game line says so
  ("Build compiles it in"), also right after the game closes.

## [0.3.1] - 2026-12-08

- Launcher: the update button is always there. "Check for updates" asks GitHub now and says what it found;
  when there is a newer release it becomes "Update to vX.Y". A badge next to the title shows the version of
  this copy (in a git clone, also the commits past the release).

## [0.3] - 2026-12-08

Faster SPU, and the launcher is a Windows program that updates itself.

- SPU recompiler: the game records the SPU code it runs in `data/spu_cache/records.bin`, and the next build
  turns it into C++ (`spu-recomp`) and compiles it in. Compiled code runs about 3.5 times as fast as the
  interpreter, and the sound mixer is almost never late any more (blocks filled in per 10 s: from 110–560 to
  1–2 most of the time). Play once, rebuild, and the SPU code you played through is compiled; the rest stays
  on the interpreter. `SIMPSONS_SPU_INTERPRETER=1` runs the interpreter only, `SIMPSONS_SPU_RECORD=0` records
  nothing.
- Launcher: `SimpsonsLauncher.exe`, a Windows program (C#/WPF on the .NET Framework that ships with Windows),
  replaces the PowerShell window; same look and features, with a doughnut icon. Releases add
  `simpsons-recomp-vX.Y-windows-x64.zip` with it ready to open; in a git clone `launcher.cmd` builds it once,
  and every build of the tools rebuilds it (it replaces itself even while open).
- Release workflow: the check that no package holds game-derived files now looks inside every package (it only
  listed the first one) and understands the backslashes 7-Zip prints on Windows (it would have missed a
  `generated\` or `game\` folder).

## [0.2.1] - 2026-12-07

Less crackling sound, and the launcher can update itself.

- Release workflow: run by hand, it accepts a tag without the v (`0.2.1`) and says so clearly when the tag
  does not exist.
- Sound: fewer crackles. When the game's SPU mixer is late it skips a 5 ms block (up to 25 a second in the
  menus); such a block is now filled in from its neighbours instead of played as silence.
- Launcher: checks GitHub for a newer release when it opens and offers "Update to vX.Y", which updates the
  source (git fast-forward, or the release's source zip checked against `SHA256SUMS.txt`) and rebuilds the game;
  `launcher.cmd -Action Update` from a console. Game files, saves and settings are kept.

## [0.2] - 2026-12-07

The game has sound, and holds its 30 frames per second on the PC.

- Sound: the game's audio plays through WASAPI on the default output device (7.1 or stereo). New options
  `--volume 0-100`, `--no-audio` and `--audio-dump <file.wav>`; the launcher has a volume slider (0 = mute).
- SPU interpreter: single-precision add, subtract, multiply and multiply-add follow the SPU's rules (no
  infinities or NaNs: results saturate). The menu music came out as a constant full-scale tone without it.
- Frame rate: the game now holds its 30 frames per second on the PC (it wandered between 21 and 30). Its frame
  limiter sleeps 0.5 ms at a time, and those sleeps lasted 1–2 ms; `sys_timer_usleep`, flip pacing and the
  audio clock now use a high-resolution timer.
- SPU interpreter: threaded dispatch (computed gotos), about 7 % faster.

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
