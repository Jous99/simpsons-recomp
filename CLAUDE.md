# CLAUDE.md

Static recompilation of The Simpsons Game (PS3, BLES00142) into a native Windows program; Android ARM64 (AYN Thor,
Snapdragon 8 Gen 2) is the end target. Not an emulator: `ppu-recomp` turns the game's PPU code into C++ ahead of
time, and the runtime implements the PS3 system (LV2, HLE libraries, SPU, RSX on Vulkan, audio). The design, the
findings and why things are the way they are live in `docs/design.md`: read the section you touch.

## Hard rules

- **Nothing from the game is ever committed or released.** `game/`, `generated/`, `build/`, `data/` (saves,
  `data/spu_cache/records.bin`) are gitignored and stay that way. `simpsons.exe` contains the recompiled game code:
  never in a release. The release workflow refuses packages holding such files; don't weaken that check.
- No keys, nothing decrypts: users bring their own decrypted `EBOOT.elf`.
- Commit and push to `main` (Forgejo `origin`, mirrored to GitHub) as each working step lands. Stage only your
  own files: other sessions may be working in this folder.
- Don't change the PowerShell execution policy. Run scripts through their `.cmd` wrappers (`scripts\*.cmd`), which
  use `-ExecutionPolicy Bypass` for that run only.

## Layout

| Path | What |
|---|---|
| `recompiler/src/` | `ppu-recomp` (ELF -> C++, `translate.cpp`), `spu-recomp` (recorded SPU code -> C++) |
| `runtime/src/` | The runtime: `main.cpp`, `lv2*.cpp`, `hle_*.cpp`, `spu_*` (interpreter, analysis, recompiled path), `rsx*.cpp`, `vk_renderer.cpp`, `window.cpp`, `hle_cell_audio.cpp` (WASAPI) |
| `runtime/tests/`, `recompiler/tests/` | C++ tests (`runtime_tests`, `recomp_tests`), run by ctest |
| `tools/` | Python tools (standard library only), `tools/rsx/rsx_shader_tool.cpp` |
| `tests/` | Python unittest on synthetic files |
| `launcher/` | `SimpsonsLauncher.exe`: C# 5 + WPF, built by `launcher\build.cmd` with the .NET Framework `csc.exe` that ships with Windows |
| `scripts/` | `build.ps1`, `recompile.ps1`, `launcher.ps1` (console launcher, and what the exe runs for builds), `update.ps1`, `android.ps1` (APK) |
| `android/` | `AndroidManifest.xml`; the entry point is `runtime/src/android_main.cpp`. Platform code is `#ifdef _WIN32` in the same files (design.md section 10) |
| `.github/workflows/release.yml` | Release on a `vX.Y[.Z]` tag (runs on GitHub through the push mirror) |

## Build and test

Needs Visual Studio with *C++ Clang tools for Windows*, CMake, Ninja and the Vulkan SDK (`VULKAN_SDK`).

```
scripts\build.cmd -Tests                                   # tools + launcher + C++ tests (no game needed)
python -m unittest discover tests                          # Python tests
scripts\build.cmd -Generated -Target simpsons -Jobs 8      # the game (needs generated\ from recompile)
launcher.cmd -Action Setup                                 # first time: tools, ppu-recomp on the EBOOT, game
launcher\build.cmd                                         # only the launcher exe
```

Before a release, check that a clean copy builds the way the workflow does: `git archive HEAD` into a scratch
folder, then `scripts\build.cmd -Tests` there.

## Running and checking

```
build\Release\simpsons.exe "game\Simpsons Game, The" [--resolution WxH] [--fullscreen] [--volume 0-100] [--no-audio]
```

- `--headless --autopress 4` runs without a window and presses START/cross: reaches the menus in about 95 s.
- `--audio-dump <file.wav>` records the mix; check sound by analysing the WAV (RMS, sample correlation, empty
  256-sample blocks) rather than by ear. The log line `audio: filled in N of M blocks` counts blocks the SPU
  mixer was late for: a good SPU speed metric.
- Diagnostics: `--dump-after`, `--dump-every`, `--peek`, `--watch-write`, `--rsx-survey`, `--profile <s>`,
  `--screenshots <dir>`. `SIMPSONS_RSX_TRACE=<flip>` logs every clear, draw and copy of one frame. To see a
  level: `--autopress 4 --autopress-stop 135` stays in the first level from about flip 4500; add
  `SIMPSONS_AUTOPLAY=1` to walk and punch, and `SIMPSONS_RSX_TRACE_EVERY=<n>` with `--screenshot-every <n>` to
  trace the frames saved. Audio: check a windowed run too: `--headless` opens no audio device. `SIMPSONS_SPU_INTERPRETER=1`, `SIMPSONS_SPU_RECORD=0`, `SIMPSONS_VK_VALIDATION=1`.
- SPU recompiler: the game records the SPU code it runs to `data/spu_cache/records.bin`; the next build runs
  `spu-recomp` on it and compiles it in. Play, then rebuild.
- Launcher: `SIMPSONS_LAUNCHER_SNAPSHOT=<png>` saves the window and exits. Drive its buttons with Windows UI
  Automation (AutomationId = the XAML `x:Name`) instead of screen control.

## Things that bit before

- Wrong HLE error codes hang the game (e.g. `cellSyncMutexTryLock` must return `CELL_SYNC_ERROR_BUSY`). RPCS3's
  behaviour is the reference for PS3 semantics.
- SPU floats have no infinities, NaNs or denormals (exponent 255 is a finite range, overflow saturates,
  `frest(0)` times 0 is 0). The interpreter and the recompiled code must keep this, or the music turns into a
  constant full-scale tone. `test_float_range` in `runtime/tests/spu_tests.cpp` covers it.
- `Sleep(1)` is 1–2 ms; use `rt::sleep_us` (high-resolution timer) for anything paced.
- Files mix CRLF and LF; `.ps1`/`.cmd` are CRLF (`.gitattributes`). Scripted edits must keep each file's line
  endings. Python heredocs that write C++ turn `\n` into real newlines: use raw strings or the editor.
- The launcher's C# must stay C# 5 (no `$""`, `?.`, `nameof`, expression-bodied members): that is what the
  in-box compiler accepts.
- `7z l a.zip b.zip` lists only `a.zip`, and 7-Zip on Windows prints paths with backslashes.

## Writing

- Docs, comments, commit messages and the CHANGELOG in English; plain, factual, with the numbers measured.
- Every user-visible change gets a line under `## [Unreleased]` in `CHANGELOG.md`; the release workflow copies the
  version's section into the release notes. To release: turn `[Unreleased]` into `[X.Y.Z] - date`, commit,
  `git tag -a vX.Y.Z`, push the tag.
- Findings that explain the design go into `docs/design.md`.
- License GPL-2.0-only; keep the legal disclaimer in the README.
