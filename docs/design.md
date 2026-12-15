# Design

## 0. The game

The Simpsons Game, PS3 version (EA Redwood Shores, 2007). Record the title ID, version and the SHA-256 of the
decrypted executable here once known: generated code, function lists and patches are tied to one exact build.

| Field | Value |
|---|---|
| Title ID | BLES00142 (Europe, disc) |
| Version (`PARAM.SFO` `APP_VER` / `VERSION`) | 01.00 / 01.00 |
| Minimum system version (`PS3_SYSTEM_VER`) | 01.93 |
| Executables | `USRDIR/EBOOT.BIN` only, no game `.sprx` modules |
| `EBOOT.BIN` (signed SELF) SHA-256 | `73019ff7264b1b0fbcaeac3572994e66e4a1163bd6ceeee333cd9af6d495c5a6` |
| `EBOOT.ELF` (decrypted) SHA-256 | `092a8dbf6530e897ab0395ed45b3941e0723b8d50d361b0e958a5a6991d90fbc` |
| SDK version (`PT_PROC_PARAM`) | `0x190002` (1.90) |
| Primary thread | priority 1001, stack 128 KB, malloc page size 1 MB |
| Code (`.text`) | `0x10240`–`0xA73EA8`, 10.4 MB (about 2.7 million instructions) |
| Function descriptors (`.opd`) | 39,258 at `0xAA8F60` |
| TLS | 8 bytes initialised, 0x1B4 bytes in total |
| Imported libraries / functions | 15 / 180 (no `.sprx` modules of the game's own, no variables) |
| Embedded SPU programs | 3 (6.2 KB, 108 KB, 7.8 KB) |

### Inventory (milestone 1)

Run on the decrypted `EBOOT.ELF` with `tools/ps3_elf_inspect.py`.

Segments: code `0x00010000` (r-x, 10.5 MB), data `0x00AA0000` (rw-, 447 KB), read-only data `0x10000000`
(714 KB, holds the SPU programs), data and BSS `0x100B0000` (1.6 MB in the file, 3.2 MB in memory). The guest
image needs well under 32 MB of the 256 MB main memory.

| Library | Functions | Notes |
|---|---:|---|
| `sceNp` | 33 | PSN sign-in, trophies did not exist yet: stub as "offline" |
| `sys_net` | 25 | online play: stub as "no network" |
| `cellGcmSys` | 20 | RSX setup and command buffers: core of the graphics work |
| `cellSysutil` | 17 | system callbacks, save data, dialogs, video/audio settings |
| `sysPrxForUser` | 14 | threads, mutexes, lightweight mutexes, heap, TLS, `sys_process_exit` |
| `sys_fs` | 14 | files: map `/dev_bdvd/PS3_GAME` to the user's dump on the device |
| `cellAudio` | 9 | output ports (up to 8 channels): WASAPI on Windows (section 9), AAudio on Android |
| `cellMic` | 9 | voice chat: stub as "no microphone" |
| `cellAdec` | 8 | audio decoder (probably ATRAC3+ or MP3 for `audiostreams/`) |
| `cellCelpEnc` | 8 | voice chat codec: stub |
| `cellNetCtl` | 8 | network state: stub as "disconnected" |
| `sys_io` | 6 | controller (`cellPad`) |
| `cellSync` | 4 | atomics shared with the SPUs |
| `cellRtc` | 3 | clock |
| `cellSysmodule` | 2 | load/unload system modules: always succeed |

What this means for the plan:

- **Small HLE surface.** 180 functions in total, and about 83 of them (`sceNp`, `sys_net`, `cellMic`,
  `cellCelpEnc`, `cellNetCtl`) are online or voice chat features that can be stubbed. About 100 functions need
  real implementations.
- **No SPURS.** The game does not import `cellSpurs`, so it starts its SPU programs directly through LV2 system
  calls (`sys_spu_thread_group_*`, `sys_spu_image_*`, `sys_raw_spu_*`). With only 3 SPU programs, an SPU
  interpreter is a realistic first step, and recompiling the three programs by hand later is a bounded job.
- **The PPU code is the big part.** 10.4 MB of code and about 39,000 functions. The recompiler has to be
  automatic and correct by construction; any per-function manual work does not scale here.
- **Section names are missing.** A decrypted SELF keeps the section headers but not their name table, so the
  tools identify sections by address and content (`.opd` is the section that holds `e_entry`).

Target device: AYN Thor, Snapdragon 8 Gen 2 (1× Cortex-X3, 4× A715/A710, 3× A510), Adreno 740 (Vulkan 1.3,
Turnip or Qualcomm driver), 8 GB RAM, Android.

## 1. Approach

Static recompilation, as done by XenonRecomp (Xbox 360) and N64Recomp: the guest machine code is translated
once, on the developer's PC, into C++ that is compiled for the host. The result is a normal Android app; there
is no JIT and no interpreter for PPU code at run time.

```
EBOOT.ELF ──► ppu-recomp ──► generated/*.cpp ──┐
                                               ├──► NDK (clang, arm64-v8a) ──► libsimpsons.so ──► APK
              runtime (C++) ───────────────────┘
```

### Why the PS3 is harder than the 360

- **SPU.** Six SPUs run small programs out of 256 KB local stores and move data with DMA. EA's engine uses them
  for animation, skinning, culling and audio. They are found and counted with `ps3_elf_inspect.py`; the
  runtime starts with an SPU interpreter running on its own host threads and recompiles the hot programs once
  correct.
- **RSX.** The game writes GCM command buffers directly; there is no D3D-like API to hook. The runtime must
  parse the RSX command stream (as RPCS3 does) and translate RSX vertex/fragment programs to SPIR-V.
- **Address space.** Guest pointers are 32-bit. The runtime reserves a 4 GB host region and maps guest memory
  at fixed offsets inside it (main memory at `0x00010000`, stack/RSX local memory at their usual guest
  addresses), so a guest pointer becomes `base + addr`.
- **Byte order.** The PS3 is big-endian, ARM64 here is little-endian: every guest memory access swaps bytes.
  Registers stay native.

## 2. Components and where they live

| Directory | Contents |
|---|---|
| `tools/` | Python research tools: `ps3_elf_inspect.py` (done), later a function-boundary analyser |
| `recompiler/` | `ppu-recomp`: ELF loader, function discovery (`.opd`, call targets, jump tables), PPC64 + VMX → C++ emitter. Host tool, built for Windows |
| `runtime/core/` | Guest memory, PPU context (`r0–r31`, `f0–f31`, `v0–v31`, CR, LR, CTR, XER, FPSCR, VSCR), threads, syscalls (`sys_*` LV2) |
| `runtime/src/spu_*`, `lv2_spu.cpp` | SPU interpreter, channels, MFC DMA (done), then SPU recompiler |
| `runtime/hle/` | One file per imported library, functions registered by NID |
| `runtime/rsx/` | GCM command parser, RSX state, shader translation, Vulkan backend |
| `android/` | `AndroidManifest.xml` of a `NativeActivity` with no Java code; `scripts/android.ps1` builds and packages it (section 10) |
| `generated/` | Output of `ppu-recomp`. Derived from the game: ignored by git, never committed |

Code adapted from RPCS3 keeps its license headers and a note of the RPCS3 commit it came from.

## 3. Milestones

1. **Inventory.** Run `ps3_elf_inspect.py` on the decrypted executable and its `.sprx` modules. Record the
   imported libraries and function count, the SPU programs and the SDK version in section 0. This sizes the
   HLE and SPU work.
2. **Recompiler, first pass.** Function discovery and the integer/branch/load-store subset. Every unknown
   instruction becomes a call to a trap that logs its address, so the output always compiles. *Done, see
   section 5.*
3. **Boot on Windows.** Runtime with memory, PPU threads, LV2 syscalls and stubs for every imported function.
   Goal: reach `main` and log the first calls into the system libraries. *Done, and past it: the game runs its
   front end loop at 60 frames per second without graphics (section 6).*
4. **VMX and FPU** coverage, checked against an interpreter on the same inputs. *Translation done (100% of the
   game's instructions, section 5); the check against an interpreter or real hardware is still to do.*
5. **SPU interpreter** and the `sysSpu`/`cellSpurs` paths the game uses. *Interpreter, MFC and the LV2 SPU
   thread group calls done (section 6); the intro movie decodes on the SPUs.*
6. **RSX.** Command parser and Vulkan backend on Windows until the first frame. *Done: command processor,
   program decompilers and a Vulkan 1.1 renderer; the logo movies and the front end menu are drawn (section 7).*
7. **Android.** Same runtime built with the NDK; first frame on the Thor. *The runtime builds for arm64 and is
   packaged as an APK (section 10); on the Thor it plays the logo movies and the intro at 30 fps.*
8. **Performance**: SPU recompilation, shader cache, frame pacing. *Frame pacing done and the profiler in place
   (section 8); SPU recompilation is next.*

Write progress in `docs/` (what runs, where it stops, what was fixed), so every step can be reproduced.

## 4. Executable format notes

These notes back `tools/ps3_elf_inspect.py`.

- The PPU executable is ELF64, big-endian, `e_machine` 21 (`EM_PPC64`). `e_entry` points to a **function
  descriptor** (`.opd` entry: 32-bit code address, 32-bit TOC), not to code.
- `PT_PROC_PARAM` (`0x60000001`) holds `sys_process_param`: magic `0x13BCC5F6`, SDK version, primary thread
  priority and stack size, malloc page size.
- `PT_PROC_PRX` (`0x60000002`) holds `sys_process_prx_info`: magic `0x1B434CEC`, then the start/end addresses
  of the export table (`libent`) and the import table (`libstub`).
- Each import entry (`0x2C` bytes) holds the library name, the function NID table, the function stub address
  table and the variable NID table. Each export entry (`0x1C` bytes) holds the name and one table of NIDs
  (functions, then variables) followed by addresses.
- A **NID** is the first 4 bytes of `SHA-1(name + suffix)`, read little-endian, with the 16-byte suffix
  `67 59 65 99 04 25 04 90 56 64 27 49 94 89 74 1A`. `sys_process_exit` → `0xE6F2C1E7`.
- Embedded SPU programs are ELF32, big-endian, `e_machine` 23 (`EM_SPU`), stored inside the PPU file's data.
- A file starting with `SCE\0` is still a signed `SELF` container; the tools need the decrypted ELF.

## 5. Recompiler (milestones 2 and 4)

`ppu-recomp <EBOOT.elf> <dir>` writes `functions.h`, `ppu_NNN.cpp` (2000 functions per file),
`function_table.cpp` and `report.txt`. Every guest function becomes `void sub_XXXXXXXX(ppu::Context&)`; the
helpers it calls are in `runtime/include/ppu/` (`context.h` integer, memory and CR; `fpu.h`; `vmx.h`).

**Function discovery.** Starts come from the `.opd` descriptors, the targets of `bl` and the import
trampolines. A function runs until the next start or the end of its code section. Falling off the end calls
the next function (that is what the guest does).

**Control flow.**

| Guest | C++ |
|---|---|
| `b`/`bc` inside the function | `goto loc_X` |
| `b` to another function | tail call: `sub_X(ctx); return;` |
| `bl` | `ctx.lr = next; sub_X(ctx);` (the host stack holds the return) |
| `bl next` (reads its own address) | `ctx.lr = next;` |
| `blr` | `return;` |
| `bctrl`, `blrl` | `ppu::call_indirect(ctx, target)` through the function table |
| `bctr` followed by a switch table | `switch (ctr) { case ...: goto loc_X; }` |
| other `bctr` | `ppu::call_indirect(ctx, ctr); return;` |
| import trampoline | `ppu::hle_call(ctx, NID)` |

**Switch tables.** The compiler places them right after the `bctr`: one signed offset per case, relative to the
start of the table (cases placed before the table have negative offsets). Entries are read while they point
inside the function on a 4-byte boundary; the table is accepted if no target falls inside the table itself.
Its words are then data, not instructions. All 570 `bctr` of the game are switch tables.

**Integer semantics** follow 64-bit mode on the Cell PPU: effective addresses are truncated to 32 bits, 32-bit
rotates see the low word duplicated in both halves, `divw`/`divwu` by zero give 0, and `lwarx`/`stwcx.` are a
compare-and-swap against the value read. The overflow-recording forms (`addo` etc.) are not translated; the
game does not use them.

**FPU.** Registers are host doubles. Single precision instructions compute in double and round the result to
float. The multiply-add family is fused (`std::fma`), as on the PPU. `fcmpu`/`fcmpo` set LT/GT/EQ/UN.
`fctiw[z]`/`fctid[z]` saturate and give `0x80000000…` for NaN. Known simplifications: the FPSCR is only
stored (no exception or FPRF bits are updated, so record forms copy whatever it holds into CR1), the rounding
mode is assumed to be round-to-nearest, and `fres`/`frsqrte` return exact results instead of the hardware's
estimates.

**VMX.** A `V128` keeps its bytes in guest (big-endian) order, so `lvx`/`stvx` are 16-byte copies and the
permutes (`vperm`, `vsldoi`, splats, merges, `lvsl`/`lvsr`) use the guest's byte indices unchanged; arithmetic
byte-swaps each element. Float operations flush denormal inputs and results to zero (the Cell's default
non-Java mode). `vmaddfp`/`vnmsubfp` are fused. Saturating conversions and adds set VSCR[SAT]; compare record
forms set CR6. The Cell-specific `lvlx`/`lvrx`/`stvlx`/`stvrx` load or store the left or right part of an
unaligned quadword. `vrefp`/`vrsqrtefp` are exact, like the FPU estimates.

These choices are covered by `recompiler/tests/tests.cpp`. They have not yet been compared with a real PS3 or
with RPCS3's interpreter on the same inputs; that comparison is the remaining part of milestone 4.

### Results on BLES00142

| | Milestone 2 | Milestone 4 |
|---|---|---|
| Functions | 41,249 (39,257 from `.opd`, 1,992 from calls); 180 import trampolines | same |
| Instructions | 2,716,348 | 2,714,251 (the rest are switch table words) |
| Translated | 96.54% | **100%** |
| Switch tables | 508 | 570 (9,380 table words) |
| Other indirect jumps | 62 | 0 |
| Unresolved branches | 0 | 0 |
| Generated C++ | about 210 MB; compiles in about 1 minute | 213 MB; compiles with no errors or warnings in 77 s (16 threads, -O3) |

Recompiling takes about 5 seconds. The 62 indirect jumps left after milestone 2 were switch tables with
negative offsets, now recognised.

## 6. Runtime (milestone 3)

`runtime/src/` builds, with the generated code, into `simpsons.exe <game folder>`. One host process, one host
thread per PPU thread and per SPU thread.

| File | What it does |
|---|---|
| `memory.cpp` | 4 GB reservation for the guest address space, committed by region: executable, user memory (`0x30000000`), RSX local memory (`0xC0000000`), stacks (`0xD0000000`), runtime data visible to the guest (`0x40000000`) |
| `loader.cpp` | Loads `PT_LOAD` segments, reads `PT_TLS` and `PT_PROC_PARAM` (stack size, malloc page size, SDK version) |
| `thread.cpp` | PPU threads, TLS, the main thread's start-up registers (RPCS3's convention), calls into guest code, fault reports, thread dump |
| `lv2.cpp` | System calls: processes, threads, mutexes, condition variables, semaphores, event flags, event queues and ports, time, memory, TTY. Unknown calls are logged once and return `CELL_OK` |
| `hle.cpp` | Dispatch by NID. `tools/nid_names.txt` names every NID (`tools/gen_nid_table.py` writes `nid_table.inc`); an unimplemented function is logged once and returns `CELL_OK` |
| `hle_sys_prx_for_user.cpp` | Lightweight mutexes, TLS, threads, process exit |
| `hle_cell_fs.cpp` | Files: `/dev_bdvd` and `/app_home` map to the game folder, `/dev_hdd0` to `data/` |
| `hle_cell_gcm.cpp` | RSX set-up: local memory, I/O mapping, command buffer, control register, labels, display buffers. Flips and waits for flips are written into the command buffer, as libgcm does |
| `rsx.cpp` | The RSX command processor (section 7) |
| `window.cpp` | The window (GDI for now), and PNG screenshots of flips |
| `hle_cell_audio.cpp` | Audio ports consumed at 48 kHz in 256-sample blocks, with notification events, played through WASAPI (section 9) |
| `hle_cell_pad.cpp` | One DualShock 3 from XInput or the keyboard |
| `hle_cell_game.cpp` | Game data check (calls the game's callback) |
| `hle_cell_save_data.cpp` | Save games: list, fixed and auto save/load with the game's list, fixed, stat and file callbacks. Saves go to `data/dev_hdd0/home/00000001/savedata/<folder>/`, written to a working folder and then swapped in. No dialogs yet: the focused save (or the new one the game offers) is chosen and confirmations are answered yes; the delete dialog is cancelled |
| `psf.cpp` | PARAM.SFO files in the PS3 format. Values read from a file are written back byte for byte, so RPCS3 saves can be copied in and out; checked on 15 RPCS3 saves (`runtime_tests <files>`) |
| `hle_misc.cpp` | Video mode (720p), system settings, clock, `cellSync` mutex, "offline" answers for the network and NP |
| `lv2_spu.cpp` | SPU thread groups: create, initialize threads from an image, start, join, terminate; event ports (`connect_event`, `bind_queue`), signals, mailboxes, local store access; `sys_spu_image_import` builds the segment list from the SPU ELF in memory |
| `spu_interpreter.cpp` | The SPU instruction set, decoded by the top 11 bits like RPCS3. Registers are kept byte-reversed (RPCS3's layout), the local store big-endian. Single precision follows the host with denormals flushed; reciprocal estimates use the SPU's tables |
| `spu_thread.cpp` | Channels (events, signals, mailboxes, decrementer, tag status), the MFC and the LV2 stop codes. DMA (single and list, with stall-and-notify) happens when the command is written. `getllar`/`putllc` compare the 128-byte line and write it 8 bytes at a time with compare-and-swap, so they work against the PPU's `lwarx`/`stwcx.`. Mailbox writes that encode system calls (send event, event flag bit) go to the kernel objects in `lv2.cpp` |

Host functions that the guest calls through a function descriptor (callbacks the system gives the game) get
code addresses from `0x1000` up; `ppu::call_indirect` sends those to the host.

### Diagnostics

- A fault prints the guest registers and the host call stack. The generated code is compiled with line tables,
  so each frame names the guest instruction (`sub_006322B0+0x696 (guest 0x0063241c)`).
- `--dump-after <seconds>` prints every thread's call stack and how many times each system call and library
  function has been called; `--dump-every <seconds>` repeats it. SPU threads show their program counter, the
  channel they wait on, how many instructions they ran and their lock-line atomics. Useful to find what a stalled
  game waits for.
- The flip log reports flips per second, and the RSX's clears, draws and copies so far; the thread dump adds how
  often each RSX method was written and its last value.
- `--headless` runs without a window; `--screenshots <folder>` writes a PNG of every 60th flip
  (`--screenshot-every <n>` to change it). With Vulkan the screenshot is read back from the GPU.
- `--rsx-survey <folder>` logs every new kind of draw (primitive, programs, attribute and texture formats, blend
  and depth) and saves each vertex and fragment program there; `rsx_shader_tool` decompiles and compiles those
  files offline. `SIMPSONS_VK_VALIDATION=1` turns on the Vulkan validation layer and logs what it reports;
  `SIMPSONS_VK_NO_BC=1` decodes DXT textures on the CPU as on GPUs without BC formats; `--no-vulkan` goes back
  to the CPU path.
- `--autopress <seconds>` presses START and cross in turns, for runs without anyone at the controls.
- `--peek "[*]address[+offset][:length]"` prints guest memory in every thread dump (`*` reads the address as a
  pointer first); give it several times for several areas.
- `--watch-write <address>` puts a hardware write breakpoint (debug register 0) on 4 bytes of guest memory in
  every PPU thread and prints the host call stack, with guest functions, of each write (the first 400).
- `--profile <seconds>` samples every host thread about once a millisecond and prints, every `<seconds>`, each
  thread's CPU use and the functions it was found in (guest functions with their hottest guest instruction),
  plus the program counter of SPU threads. Section 8 shows what it found.

### Where it stands on BLES00142

The game reaches `main`, sets up the RSX, audio, pad and its 30-odd threads, reads its Lua scripts and the front
end's strings and music stream, and runs its front end loop at 60 flips per second. Found and fixed on the way:

- The import stub saves the caller's TOC at 40(r1) and the caller reloads r2 from there: `hle_call` does the
  same, or r2 comes back as 0.
- The game manages its own command buffer ring and installs its own callback; it waits on the control
  register's `ref` value, so the RSX side has to carry out `SET_REFERENCE` and semaphores, not only move `get`.
- The game data check must call the game's callback; without it the game never leaves the start-up screen.
- With save data in place the game looks at its four save slots (`BLES00142-SIMPSONS_SLOT1` to `4`), finds them
  empty and goes on to the intro movie (`movies/en/ealogo.vp6`).

Then it starts its SPU programs (milestone 5): three thread groups, `VfxCullSPUThreadGroup` (1 thread, program
at `0xb59d80`) and `SPU_KERNEL_THREADS` (3 threads, then a fourth group of 1, program at `0xb76780`). The SPU
kernel is EA's own job system: the threads poll a job line with `getllar` or wait on signal notification 2,
which the PPU writes with `sys_spu_thread_write_snr`. The video decoder hands VP6 frames to the fourth thread:
`ealogo.vp6` (137 frames at 1280x720) takes about 3 billion SPU instructions, after which `VideoDecodeThread`
ends normally. The interpreter runs about 150 million SPU instructions per second per thread.

After the first movie the game stayed in the movie player (section 7 shows how that was seen). The audio thread
`RWAC Dac` mixes on the SPU kernel: each audio block it queues a job (descriptor at `0x103b4800`, job manager
at `0x32983a00`) and before the next one spins until the job's state byte (`+0x4E`, bits 4–6) says done. The
job never finished because the kernel's own lock, a `cellSyncMutex` at `manager + 1484` taken by the PPU with
`cellSyncMutexTryLock`/`Unlock` and by the SPUs with `getllar`/`putllc`, lost a ticket: our TryLock returned
`CELL_EBUSY` when the mutex was taken, the game only recognises `CELL_SYNC_ERROR_BUSY` (`0x8041010A`), took
anything else for success and unlocked a mutex an SPU held. "Now serving" then passed the next SPU's ticket and
that SPU waited for good. With the right code the game plays `ealogo.vp6`, `foxlogo.vp6` and `gracielogo.vp6`,
starts the menu music and draws its front end menu (about 250 draws per frame) at 30 flips per second.

Writing an actual save has not been exercised yet; it needs the game to reach gameplay.

## 7. RSX (milestone 6)

`rsx.cpp` runs on its own host thread like the RSX front end: it reads the command buffer from `get` to `put`,
follows jumps, calls and returns, and writes every method into a register file (`regs[method / 4]`). The methods
that do something act when written:

| Methods | What happens |
|---|---|
| `NV406E` reference, semaphore acquire/release; `NV4097` back-end and texture semaphores | Control register `ref` and labels, as before |
| `CLEAR_SURFACE` | Clears color targets A–D and depth/stencil in guest memory, within the surface clip and the scissor, honouring the channel mask (linear surfaces only) |
| `NV0039` buffer notify | Line copy between local and main memory (format 1:1) |
| `GCM_FLIP_COMMAND` (`0xFEAC`) | Paced to 60 Hz; shows the display buffer, clears label 1 and sets the flip status to done |
| `SET_BEGIN_END`, `DRAW_ARRAYS`, `DRAW_INDEX_ARRAY` | A draw, carried out by the Vulkan renderer |
| `TRANSFORM_PROGRAM`, `TRANSFORM_CONSTANT` (with their load slots) | Fill the 512-instruction program memory and the 468 constants |

`cellGcmSetFlip` writes the flip command into the game's command buffer, as libgcm does (and bumps `put` for the
default buffer only), so the flip happens in order with the frame's commands. `cellGcmSetWaitFlip` writes a
semaphore acquire on label 1. The default buffer's callback hands what was written to the RSX and wraps to the
start once the RSX has caught up.

Without Vulkan (`--no-vulkan`, or no GPU) clears happen in guest memory and the window shows the display buffer
with GDI.

### What the front end draws

With the window in place, 40 seconds of the front end (about 1000 flips at 29 flips per second) show:

- One 1280x720 A8R8G8B8 color surface with Z24S8 depth, rendered straight into the display buffers (color
  target A at the back buffer's offset), so no copy to the display buffer is needed.
- Four clears and two draws per frame. Each draw is `DRAW_ARRAYS` of 4 vertices (a full-screen quad) with a
  vertex program loaded through the transform program registers and a fragment program in local memory.
- Three textures: a 1280x720 8-bit one and two 640x360 8-bit ones — the Y, U and V planes of a video frame,
  converted to RGB by the fragment program. The Y plane holds black: the movie player keeps showing the last
  frame of `ealogo.vp6`, which fades to black: the game was stuck in the movie player, waiting for its audio
  (section 6). It now goes on to the other two logo movies and the menu, which draws about 250 times a frame.
- No semaphore acquire times out.

### The draw path

**Programs** (`rsx_shaders.cpp`). Vertex and fragment programs are decompiled to GLSL 4.50 the way RPCS3's
decompilers do it (their sources document the microcode): one statement per instruction, with swizzles, masks,
negate/abs, condition codes and conditional writes, saturation and the fragment precision clamps, scale
modifiers, `IFE`/`LOOP`/`REP`/`BRK`/`RET`, and the texture, pack and unpack instructions. The vertex program's
position goes through the viewport scale and offset registers to window coordinates and then to Vulkan clip
space for the surface. The constants embedded in a fragment program become a uniform array that the renderer
refills from guest memory at every draw, because games patch them in place; the program hash leaves them out.
shaderc compiles the GLSL to SPIR-V at first use. Not done: vertex program branches and subroutines, the
fp16/fp32 aliasing of fragment registers (h registers are kept apart), texture coordinate control.

**Renderer** (`vk_renderer.cpp`, Vulkan 1.1 and only the swapchain extension, so it can run on the Adreno 740):

- Render targets live on the GPU, one image per surface address; a flip blits the image at the display buffer's
  address into the window (keeping 16:9) or reads it back for a screenshot. Clears are `vkCmdClearAttachments`.
- Vertex attributes (all seven RSX types, big-endian) are converted to float4 per vertex, and every primitive
  type (quads, strips, fans, loops, with primitive restart) to an index list. A `DRAW_ARRAYS` or
  `DRAW_INDEX_ARRAY` range holds at most 256 items, so contiguous ranges continue one primitive: the front end's
  text is triangle lists split every 256 vertices, which came out garbled when each range was taken on its own.
- Textures: B8, A8R8G8B8, D8R8G8B8, the 16-bit packed formats, DXT1/3/5 (BC formats, or decoded on the CPU when
  the GPU has none, as on most Android drivers), X16, Y16_X16 and the float formats; swizzled ones are
  deswizzled; the remap register becomes the view's component mapping. They are cached by address and format
  and re-uploaded when a hash of their bytes, checked once per frame, changes. A texture at a render target's
  address samples that image.
- Pipelines are cached by programs, vertex layout, topology and blend, depth, stencil, cull and colour-mask state.

What the front end uses, from `--rsx-survey`: two vertex programs and three fragment programs; array draws of
quads, triangle strips and triangle lists; attributes of float2/float3 positions, UB colours and float2
coordinates; DXT3 and DXT5 textures (up to 2048x1024), 8-bit linear video planes and a 16x16 A8R8G8B8 one;
blending and depth tests. The logo movies, the title screen and the "press START" screen render correctly
(screenshots checked at several points). Not done yet: cube/3D textures, inline vertex arrays, instancing.

### What a level draws

The first level ("Land of Chocolate") came out black but for the HUD. `SIMPSONS_RSX_TRACE=<flip>` logs every
clear, draw and copy of the frame after that flip (targets, textures, depth state); with `--autopress-stop
<seconds>` the run stops pressing buttons and stays in the level. One frame:

1. Two shadow maps: depth-only passes into 1024x1024 and 2048x2048 Z24S8 buffers, with polygon offset
   (scale 0.001, bias 30000 or 9000).
2. A depth pass of the scene (colour mask 0), then the scene again with colour targets A and B (`0x13`, MRT) and
   depth test LEQUAL. Its fragment programs sample the shadow maps as `DEPTH24_D8` textures with a compare
   function (`TEXTURE_ADDRESS` bits 28-30): `sampler2DShadow`, the reference is the coordinate's z.
3. NV3089 copies A and B into two textures (two strips each, 1024 and 256 pixels wide).
4. Post-processing: two blur passes and a full-screen pass that reads the copies and the scene's depth buffer
   as A8R8G8B8 (the 24 depth bits as bytes, RPCS3's `convert_z24x8_to_rgba8`) and draws the outlines.
5. HUD and text.

Each of these needed something new: depth textures, MRT, NV3089 copies on the GPU (a copy whose source is a render
target makes its destination one), polygon offset, and NV308A, through which the game writes the constants of
its fragment programs into local memory (millions of words in the first minutes). The black screen itself was
the depth clear value: the game never sets `NV4097_SET_ZSTENCIL_CLEAR_VALUE` and relies on its power-on value,
0xFFFFFF00 (the far plane, as in RPCS3). The runtime started it at 0, so every draw failed LEQUAL.

When Homer hits or breaks something, the world went black for a few seconds and only the HUD stayed. In those
frames the game clears colour target A with mask `0x80`, alpha alone, after the scene is drawn.
`vkCmdClearAttachments` has no channel mask, so the RGB went black as well. A clear of some channels only is now
a full-screen triangle drawn with that colour write mask. Found with `SIMPSONS_AUTOPLAY=1` (after
`--autopress-stop`, walk in turns and punch twice a second), screenshots every 15 flips and
`SIMPSONS_RSX_TRACE_EVERY=15`, which traces the frames those screenshots show: of six HUD-only black frames, all
had the alpha clear and no normal frame did. With the fix, three five-minute runs had none. The remaining black
frames are the game's own fades, after "HA HA! You are lame." when Homer falls.

Shaders are compiled with shaderc when first seen; the shaders of a new effect took 16-60 ms, a hitch (690 ms
when the level loads). The SPIR-V is kept in `data/shader_cache`, named by a hash of the GLSL, so a later run
loads it instead. Pipelines are not kept: the NVIDIA driver keeps its own cache, and they took 1-22 ms.

The controller: right after `cellPadInit` the game reads `cellPadGetInfo` and records the ports already connected
without raising its connect event; its player manager, created later, only learns of a pad from that event. On
the hardware (and in RPCS3) the pad is noticed asynchronously after `cellPadInit`, so that first query sees no
pad. `hle_cell_pad.cpp` does the same (the first `cellPadGetInfo` after `cellPadInit` reports nothing, the next
one reports the pad with `ASSIGN_CHANGES`); reporting it at once left player 1 without a controller ("please
reconnect your controller"). With `--autopress 4` the game now goes through the menus into story mode and plays
the first cinematic (`loc_igc01.vp6`, "Land of Chocolate").

## 8. Performance

The game caps itself at 30 frames per second. Its frame limiter (`sub_003F75E4`) reads the time base and,
until the frame time is up, calls `sys_timer_usleep` with 0.5 ms (about 1000 calls a second). The runtime used
to turn that into `Sleep(1)`, which lasts 1 to 2 ms even with `timeBeginPeriod(1)`: the limiter overshot,
the flip missed its 60 Hz slot, and the rate wandered between 21 and 30 flips per second from run to run. A
high-resolution waitable timer (`rt::sleep_us`, also used for flip pacing and the audio clock) holds it at 29.9
through the menus, the first cinematic and the start of story mode (three runs of 70 s, one of 330 s).

Where the CPU goes, from `--profile` (menus and the first cinematic):

- The PPU threads use little: `main` 3–10 % of a core, `rsx` 3–10 %, the rest less.
- The SPUs are the expensive part. `SPU_KERNEL_0` runs a full core and `SPU_KERNEL_3` (the video decoder's
  group) 50–98 %; `SPU_KERNEL_1` and `_2` stay idle. That is the game's choice, not a missed wake-up: its job
  dispatcher (`sub_009AC76C`, called from `RWAC Dac` and others) wakes one idle kernel per job from a bit mask
  with `sys_spu_thread_write_snr`, and kernel 0 is free often enough to take nearly all of them (about 160 a
  second). Kernel 0's work is real computation (lock-line atomics are about 2000 a second); its single hottest
  loop, at LS `0x13f0`, is a 1 KB local-store copy.
- The interpreter runs about 165 million SPU instructions a second per thread. Dispatch uses computed gotos
  (each handler inlined at its own label, with its own jump to the next one), about 7 % faster than a call
  through the decode table.

### SPU recompiler

The kernel and its job modules are loaded into local store by DMA at run time, so SPU code is identified by
its contents, not by a file. The pieces:

- **Recording** (`runtime/src/spu_recompiled.cpp`, `spu_analysis.cpp`). Whenever the interpreter is about to
  run code at an address with no compiled code for it, the runtime finds the *region* there (everything
  reachable by falling through, direct branches and returns from calls; call targets and indirect branches
  end it) and appends it to `data/spu_cache/records.bin`: entry, FNV-1a hash of every (address, word) pair,
  and the words. Each (entry, hash) is written once. `SIMPSONS_SPU_RECORD=0` turns recording off.
- **spu-recomp** (`recompiler/src/spu_recomp.cpp`) reads the records. A region whose instructions all appear,
  identical, in a larger region becomes another entry of that region's *unit*; each unit becomes one C++
  function that calls the interpreter's handlers (`spu_ops.h`, shared, so the float semantics are the same)
  with the instruction word as a constant, and turns direct branches inside the unit into `goto`s. A
  `switch` on `t.pc` enters it and takes indirect branches that land inside it. The build runs it on every
  change of the records and compiles the output (`build/<config>/spu_units/`, game-derived, never
  committed) into the game.
- **Dispatcher** (`spu::run`). Per thread and per address it caches what to run: a unit, or the interpreter
  (which then stops at the first taken branch so the dispatcher can look again). A unit is used only after
  its words were compared with the local store. The 128-byte granules a cached answer relies on are marked;
  a store, DMA get or lock-line load into a marked granule makes compiled code return and the dispatcher
  forget every answer that depended on it. Writes from other threads (the PPU, LV2) make it forget
  everything. `SIMPSONS_SPU_INTERPRETER=1` runs the plain interpreter, for comparisons.

The units compile in about a minute (16 files). From one 130 s run (menus, the first cinematic, the start of
story mode): 2896 regions, 438 units, 97,500 instructions. On the next run, with the same input:

| | interpreter | compiled |
|---|---|---|
| `SPU_KERNEL_0`, instructions in 130 s | 6.4 billion | 22.8 billion |
| sound blocks filled in per 10 s (of ~1875) | 110–560 | 1–157, mostly 1–2 |
| video decoder threads (`SPU_KERNEL_3`) | 3,046,740,849 instructions | the same count |

Then the handlers themselves. `shufb` (185 of the 3800 instructions of the video decoder's hottest unit) and
the quadword byte rotates and shifts became single `pshufb` / `tbl` byte shuffles (SSE4.1 on x86-64, NEON on
ARM64, a per-byte loop elsewhere). Float add, multiply and multiply-add compute four lanes and check, without
branches, that every operand and result is an ordinary SPU float, falling back to the per-lane rules
otherwise. Multiply-add is done in double precision (exact product, two roundings) because `std::fma` is a
library call on baseline x86-64. Quadword loads and stores swap two 64-bit halves instead of 16 bytes. The
CPU time of the first video decoder thread (3,046,740,849 instructions every run) is the benchmark, printed
when the thread ends:

| | CPU time | `SPU_KERNEL_0`, share of a core |
|---|---|---|
| compiled units (fe594c2) | 10.3 s | 55–65 % |
| + float lanes, 64-bit swaps | 8.8 s | 48–56 % |
| + vector byte shuffles | 3.0 s | 30–35 % |

The identical instruction count of the deterministic video decoder threads is the check that compiled and
interpreted code do the same thing. Code the records do not cover (a level not played yet) runs on the
interpreter and is recorded; the next build compiles it. `sleep_us` still needs a POSIX version
(`clock_nanosleep`) for Android.

## 9. Sound

The game opens one `cellAudio` port: 8 channels, 8 blocks of 256 samples, big-endian floats in the 7.1 order
(front left, front right, centre, LFE, back left, back right, side left, side right). It never calls
`cellAdec`: its audio thread (`RWAC Dac`, EA's RenderWare audio core) decodes and mixes on the SPU kernel as
jobs, and the music streams (`menu_mus.mus`, `loc_mus.mus`) are read by a PPU thread.

`hle_cell_audio.cpp` plays the ports through WASAPI in shared mode, 48 kHz float, 7.1 when the device takes it
(Windows mixes it down for stereo devices; the runtime does its own downmix if only stereo opens). The device's
audio thread consumes one block every 5.3 ms on a timer (mixing every running port at its level, clearing the
block and notifying the port's event queues, as the system does) and queues it in the device, aiming at half the
device's buffer (20 ms); it runs 1 % fast or slow when the queue drifts from that, since the two clocks differ.
At first the device's events paced the blocks: two or three at once every 10 ms. The game's mixer takes its write
position from the read index, and with the index jumping it skipped about 875 blocks in 1877 (47 %) with a window
open; headless runs, timer-paced, skipped 1-12, which is how it showed. Timer-paced with the device, it is 1-2 in
1876, with no blocks dropped or underruns. Without a device, or when it goes away, the same timer runs on and the
device is opened again every two seconds. `--volume` scales only what goes to the device; `--no-audio` (and `--headless`) keep the timer.
`--audio-dump <file.wav>` writes the mix as 16-bit stereo, to check sound without listening.

The first output was the menu music as a constant +1.0, the game's own clamp of its mixer output. The SPU's
single precision has no infinities or NaNs: exponent 255 is an extended range of finite values, results beyond
it saturate, and `frest` of zero gives the largest value, which times zero is zero. On the host, the same steps
give NaN, which stayed in the mixer's filter state. `spu_interpreter.cpp` now does `fa`, `fs`, `fm`, `fma`, `fms`
and `fnms` the SPU's way (in double precision when an operand or the host result has exponent 255; the usual
case keeps the host path), and the music plays.

The music then crackled. The game mixes each block a few positions ahead of the read index, taking the position
from the read index when its SPU job runs; when the job is late (the interpreted SPU is roughly 15 times slower
than the real one, and kernel 0 is busy), the next job lands one position further and the block in between is
never written. Waiting for it does not help: it never comes. In the menus 5-15 % of the blocks were such single
5 ms holes. A skipped block (empty, between two with sound) is now filled with the previous block played
backwards, cross-faded into the next one played backwards, so both ends join without a jump; the log counts
them every 10 seconds. The jumps at block edges are now about as large as those inside the music (99th
percentile 852 against 620, from 3453). Most of these skips came from the bursty consumption above, not from the
SPU.

## 10. Android

The same runtime is built with the NDK (r30, Clang, `c++_static`) as `libsimpsons.so` for a `NativeActivity`
(`android/AndroidManifest.xml`, no Java code), with the generated code and the recorded SPU code compiled for
arm64 on the PC. `scripts\android.cmd` does it all: shaderc from the NDK's sources (`ndk-build`, once), CMake
with the NDK toolchain, then `aapt2` for the manifest, the library added to the zip, `zipalign` and `apksigner`
with a key made on the PC (`data\android`). There is no Gradle. The APK holds the recompiled game, so like
`simpsons.exe` it is built from the user's copy and never distributed.

What differs from Windows, all behind `#ifdef _WIN32` in the same files:

| Part | Windows | Android |
|---|---|---|
| Guest memory | `VirtualAlloc` reserve and commit | `mmap(PROT_NONE)` and `mprotect`; a bitmap answers "committed?" |
| Threads | `CreateThread`, 256 MB reserved stacks | `pthread_create` with 256 MB stacks |
| Faults | vectored exception handler, DbgHelp stack walk | `sigaction` for SIGSEGV/SIGBUS/SIGILL/SIGFPE, `_Unwind_Backtrace` and `dladdr` |
| Sleeps | high-resolution waitable timer | `clock_nanosleep` |
| Window | Win32 window, Vulkan Win32 surface | the activity's `ANativeWindow`, Vulkan Android surface; identity pre-transform, so the system turns the picture |
| Sound | WASAPI, 7.1 | AAudio, low-latency shared stream, stereo downmix |
| Controller | XInput or the keyboard | key and motion events from the glue: face buttons by position (A = cross), sticks, triggers, D-pad as keys or hat |
| Profiler, `--watch-write` | yes | not done |

The SPU code already had NEON paths for its byte shuffles (`spu_ops.h`, `tbl`), so nothing x86 is left. The
game folder goes in `Android/data/space.joustech.simpsonsrecomp/files/game` (the app's own folder: no storage
permission, and `adb push` can fill it); saves and caches go to `files/data`, the log to `files/log.txt`, and
extra options, one per line, can go in `files/options.txt`. `adb push` cannot make folders below the app's folder
on Android 13 ("secure_mkdirs failed"), so `-Action PushGame` starts the app once (it makes its folder) and
streams the game through `tar` over `adb exec-in`: 11 GB in about 8 minutes.

First run on the Thor (Adreno 740, Android 13): Vulkan comes up with BC textures and D24S8, the Fox and Gracie
Films movies play, and the intro runs at 29.7–29.9 flips/s; the SPU mixer was late for 4 of 1857 audio blocks. Losing the window (home button, screen off) ends the
game for now: the swapchain is not rebuilt for a new window.

Points: a Vulkan vertex shader that draws points must write `gl_PointSize`, or the size is undefined. NVIDIA
drew them at 1 pixel; the Adreno 740 drew them huge, so every debris or dust particle became a screen-sized
square of its texture (stripes and black blocks when something breaks). The vertex program now writes
`SET_POINT_SIZE` (or its own point size output), and fragment programs take `gl_PointCoord` for the texture
coordinates `SET_POINT_SPRITE_CONTROL` picks. The validation layer for Android (Khronos release
`android-binaries`) loads from the APK's `lib/arm64-v8a` with `SIMPSONS_VK_VALIDATION=1` in `options.txt`.
