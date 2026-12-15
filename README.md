# simpsons-recomp

A native Android (ARM64) port of **The Simpsons Game** (PS3, 2007), built by statically recompiling **your own
copy** of the game. First target: the AYN Thor (Snapdragon 8 Gen 2, Adreno 740, 8 GB). A Windows build of the
same runtime is used for development and debugging.

> [!IMPORTANT]
> This repository **does not contain the game, keys, firmware or executables**, and it does not explain how to
> get them. You need your own legally owned copy, with its executable already decrypted and readable on disk.
> Nothing here decrypts or works around any protection. Everything the build creates (generated code, shaders,
> extracted assets, saves, the APK) comes from your game and stays with you. Never share those files.
>
> simpsons-recomp is an independent project and is not affiliated with, authorized or endorsed by Electronic
> Arts, 20th Television or Sony Interactive Entertainment. "The Simpsons" is a trademark of 20th Television.
> "PlayStation" and "PS3" are trademarks of Sony Interactive Entertainment Inc.

## Project status

Last updated December 2026, about 40 commits after the project started on 7 December 2026.

**On Windows the game is playable through its first level.** Measured on a PC with an RTX 4070:

| What | How it goes |
|---|---|
| Start-up | The logo movies (Fox, Gracie Films), the title screen and the menus play, with music and voices |
| Story mode | The first cinematic plays and the first level, "Land of Chocolate", is played |
| Graphics | The level is drawn as on the console: cel-shading outlines, shadows, effects, HUD. Speed is the game's own 30 frames per second |
| Fighting | Walking, punching and breaking things work; the screen no longer goes black on hits |
| Sound | Music, voices and effects through any Windows output (7.1 or stereo); about 1 block in 1900 is late |
| Controls | Any XInput controller, or the keyboard (arrows, Enter, Z/X/A/S) |
| Saves | Written to `data\dev_hdd0`, in the RPCS3 layout |
| Launcher | `SimpsonsLauncher.exe`: first-time setup, builds, settings, updates |

Not done yet, and what that means in the game:

- Only the first level has been checked; later levels may use RSX features that are still missing (vertex shader
  branches, instancing, cube and 3D textures).
- The first time an effect appears there is a short hitch while its shader compiles; it is kept on disk after
  that.
- SPU code that the game has not run before is interpreted, which is slower: play, then rebuild, and it is
  compiled in.
- **Android (the AYN Thor): the app runs.** On the Thor it plays the logo movies and the intro at 30 fps. Only
  the start has been tried so far. See "Building (Android)" below.

The changes, version by version, are in [CHANGELOG.md](CHANGELOG.md); the findings behind them are in
[docs/design.md](docs/design.md).

## How it works

This is **not an emulator**. The PS3 PPU code is translated ahead of time to C++, compiled for ARM64 with the
Android NDK and linked against a runtime that replaces the PS3 system software:

| Piece | What it does | Status |
|---|---|---|
| Inspector | Lists segments, imported libraries/functions and embedded SPU programs of the game's ELF | `tools/` (done) |
| PPU recompiler | Finds every function and translates PowerPC 64 + VMX into C++, one function per guest function | `recompiler/`: translates 100% of the game's instructions (integer, FPU, VMX, switch tables); the game runs from its output |
| SPU | Runs the game's SPU code: recompiled where it was recorded, interpreted elsewhere | `runtime/src/` (interpreter, MFC, LV2 SPU thread groups, dispatcher) and `recompiler/` (`spu-recomp`): playing records SPU code in `data/spu_cache/`, the next build compiles it in |
| HLE libraries | Native versions of the PS3 libraries the game imports (`cellGcmSys`, `cellAudio`, `cellFs`, `cellPad`, `sysPrxForUser`…) | `runtime/src/`: enough to play the first level |
| RSX → Vulkan | Turns the game's GCM command buffers and RSX shaders into Vulkan | `runtime/src/`: command processor, shader decompilers, Vulkan 1.1 renderer; the movies, the menus and the first level are drawn (shadows, cartoon outlines, effects) at the game's 30 frames per second |
| Android app | `NativeActivity` built with the NDK: Vulkan, AAudio, controller, files in the app's folder | runs the start of the game on the Thor |

Where it helps, pieces are adapted from RPCS3 (GPL-2.0), which already describes PPU/SPU semantics, the system
libraries and the RSX in detail. The plan is in [docs/design.md](docs/design.md).

## Layout

```
recompiler/        ppu-recomp (C++20) and its tests
runtime/include/   PPU state and guest memory helpers used by the generated code
runtime/src/       the runtime: memory, threads, LV2 system calls, system libraries (simpsons.exe)
scripts/           launcher.ps1 (build and run menu), build.ps1 (build), recompile.ps1 (run ppu-recomp),
                   update.ps1 (update to the latest release)
tools/             research tools (Python, no dependencies)
tests/             tests for the tools
docs/              design and notes on this game
game/              your copy of the game (ignored by git)
generated/         output of ppu-recomp (ignored by git)
data/              saves and other files the game writes (ignored by git)
```

The runtime and the Android app are added as they are started; `docs/design.md` describes where each one goes.

## Building (Windows)

Needs Visual Studio 2022 or later with the *C++ Clang tools for Windows* component, CMake 3.24+, Ninja and the
[Vulkan SDK](https://vulkan.lunarg.com/) (its installer sets `VULKAN_SDK`; the build uses its headers, loader and
shaderc).

The quickest way is the launcher, `SimpsonsLauncher.exe`: in a release it is ready in the main zip; in a git
clone, double-click `launcher.cmd` once and it builds it (a few seconds with the C# compiler that ships with
Windows, `launcher\build.cmd`) and opens it; every build of the tools rebuilds it. Its window does the first-time setup (tools,
recompiling your EBOOT.elf, building the game), rebuilds, and plays the game at the resolution you pick, in a
window or full screen (Alt+Enter switches in game), with the build and game logs in a panel. It shows the game's
own artwork, read from your copy (`PS3_GAME\PIC1.PNG`, `PIC0.PNG`, `ICON0.PNG`), and keeps its settings in
`data\launcher.json`. The window is a plain Windows program (C# and WPF on the .NET Framework that comes with
Windows); for builds and updates it runs `scripts\launcher.ps1` hidden. From a console, `launcher.cmd` takes the
same actions (`scripts\launcher.cmd` alone shows a text menu):

```
.\launcher.cmd                                   # the launcher window (builds SimpsonsLauncher.exe if needed)
.\launcher.cmd -Action Setup                     # first build: tools, recompile, game (several minutes)
.\launcher.cmd -Action BuildRun                  # rebuild what changed, then run
.\launcher.cmd -Action Run -Resolution 1920x1080 -Fullscreen
.\launcher.cmd -Action Run -Autopress 4 -Screenshots shots -ScreenshotEvery 300
.\launcher.cmd -Action Update                    # update to the latest release, then rebuild everything
```

Updates: the launcher shows the version of your copy next to the title (in a git clone, with the commits past
the release: `v0.3 +2 (git)`). When it opens it asks GitHub for the latest release (untick "Check for updates
when the launcher opens" to stop that), and the "Check for updates" button asks again whenever you click it.
If there is a newer release, the button becomes "Update to vX.Y": it updates this copy, rebuilds the tools
and the game, and opens the launcher again. A git clone is fast-forwarded to the release tag (refused if you have
local changes to tracked files or commits of your own); a copy unpacked from a source zip gets the new source zip,
checked against the release's `SHA256SUMS.txt`. Your game files, saves and settings (`game\`, `data\`) and the
build folders are never touched. `scripts\update.cmd -Check` only says whether there is an update.

The same steps by hand:

```
.\scripts\build.cmd -Tests                  # ppu-recomp, recompiler and runtime tests (build\Release)
.\scripts\recompile.cmd                     # game\...\USRDIR\EBOOT.elf -> generated\ and generated\report.txt
.\scripts\build.cmd -Generated -Jobs 8      # also compile the generated code and the runtime (simpsons.exe)
```

Running it:

```
build\Release\simpsons.exe "game\Simpsons Game, The" [--resolution 1920x1080] [--fullscreen] [--volume 0-100] [--no-audio]
```

The log goes to the console. `--dump-after 30` prints where every thread (PPU and SPU) is after 30 seconds,
`--dump-every 5` repeats that every 5 seconds, and `--autopress 4`
presses START and cross in turns (`--autopress-stop 135` stops after 135 seconds, which leaves the game in the
first level). Input: an XInput controller, or the keyboard (arrows, Enter = START, Z = cross,
X = circle, A = square, S = triangle). The window shows what the game draws, rendered with Vulkan, and the sound plays
on the default Windows output device (7.1, or mixed down to stereo). `--headless` (which is silent) runs without the window and `--screenshots <folder>` saves a PNG of every 60th flip;
`--rsx-survey`, `--peek`, `--watch-write`, `--profile <seconds>` (where each thread spends its time) and `--audio-dump <file.wav>` are diagnostics (see [docs/design.md](docs/design.md)). The game
plays its logo movies, its menus, the first cinematic and the first level ("Land of Chocolate") at 30 frames per
second on a PC with an RTX 4070. Compiled shaders are kept in `data\shader_cache`, so an effect only hitches
the first time it appears. Saves go to `data\dev_hdd0\home\00000001\savedata`, in the same layout as RPCS3, so save folders can be
copied between the two.

The `.cmd` launchers run the `.ps1` scripts with `-ExecutionPolicy Bypass` for that run only, so they work even
when PowerShell scripts are disabled on the system. The system policy is not changed.

`report.txt` lists the functions found, how many instructions are translated and, by kind, what is not
translated yet. The generated code is about 210 MB of C++ and compiles in about a minute on 16 threads.

## Building (Android)

Build the Windows game first (`scripts\build.cmd -Generated`). Then, with the Android SDK (NDK, build-tools and
platform 36) in `%USERPROFILE%\Android\sdk` and a JDK 17 in `%USERPROFILE%\Android\jdk17`:

```
scripts\android.cmd                     # build\android\simpsons-recomp.apk (the first build also builds shaderc, ~10 min)
scripts\android.cmd -Action Install     # install it on the device over USB (USB debugging on)
scripts\android.cmd -Action PushGame    # copy game\<folder>\PS3_GAME to the device
scripts\android.cmd -Action Log         # fetch the game's log.txt from the device
```

The game goes in `Android/data/space.joustech.simpsonsrecomp/files/game` on the device. The APK holds the
recompiled game, like `simpsons.exe`: keep it for your own device and never share it.

## Releases

Each `vX.Y` tag is built and tested on a Windows runner and published on Forgejo and on the GitHub mirror
(`.github/workflows/release.yml`; notes from [CHANGELOG.md](CHANGELOG.md)). A release has
`simpsons-recomp-vX.Y-windows-x64.zip` (the source with `SimpsonsLauncher.exe` built: unpack it and open the
launcher), the tools (`ppu-recomp`, `spu-recomp`, `rsx_shader_tool`) and the bare source. It never has the game:
`simpsons.exe` contains the recompiled game code, so you build it from your own copy with the launcher ->
First-time setup.

## Getting the source

```
git clone https://git.joustech.space/Jous/simpsons-recomp
```

## Tools

```
python tools/ps3_elf_inspect.py <dump>/EBOOT.ELF                 # segments, imports, SPU programs
python tools/ps3_elf_inspect.py <dump>/EBOOT.ELF --json
python tools/ps3_elf_inspect.py <dump>/EBOOT.ELF --symbols --names names.txt
python tools/ps3_elf_inspect.py --nid cellGcmInitBody             # NID of a name
python -m unittest discover tests
```

`--names` takes a text file with one function name per line; the tool hashes each name and uses it to name the
NIDs it finds. The tool refuses a file that is still a signed `SELF` container.

## License

GPL-2.0-only, so code can be shared with RPCS3 (see [LICENSE](LICENSE)).
