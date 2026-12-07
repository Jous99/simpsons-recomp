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
| `EBOOT.ELF` (decrypted) SHA-256 | to be recorded |
| SDK version (`PT_PROC_PARAM`) | to be recorded |
| Imported libraries / functions | to be recorded |
| Embedded SPU programs | to be recorded |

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
| `runtime/spu/` | SPU interpreter, channels, MFC DMA, then SPU recompiler |
| `runtime/hle/` | One file per imported library, functions registered by NID |
| `runtime/rsx/` | GCM command parser, RSX state, shader translation, Vulkan backend |
| `android/` | Gradle project, `NativeActivity` or `GameActivity`, input, audio (AAudio), file access to the user's dump |
| `generated/` | Output of `ppu-recomp`. Derived from the game: ignored by git, never committed |

Code adapted from RPCS3 keeps its license headers and a note of the RPCS3 commit it came from.

## 3. Milestones

1. **Inventory.** Run `ps3_elf_inspect.py` on the decrypted executable and its `.sprx` modules. Record the
   imported libraries and function count, the SPU programs and the SDK version in section 0. This sizes the
   HLE and SPU work.
2. **Recompiler, first pass.** Function discovery and the integer/branch/load-store subset. Every unknown
   instruction becomes a call to a trap that logs its address, so the output always compiles.
3. **Boot on Windows.** Runtime with memory, PPU threads, LV2 syscalls and stubs for every imported function.
   Goal: reach `main` and log the first calls into the system libraries.
4. **VMX and FPU** coverage, checked against an interpreter on the same inputs.
5. **SPU interpreter** and the `sysSpu`/`cellSpurs` paths the game uses.
6. **RSX.** Command parser and Vulkan backend on Windows until the first frame.
7. **Android.** Same runtime built with the NDK; first frame on the Thor.
8. **Performance**: SPU recompilation, shader cache, frame pacing.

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
