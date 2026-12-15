// Shared declarations of the runtime that hosts the recompiled game.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "ppu/context.h"

namespace rt {

// --- Logging -----------------------------------------------------------------------------------

void log(const char* fmt, ...);
[[noreturn]] void fatal(const char* fmt, ...);
// Prints the host call stack, with guest function names (sub_XXXXXXXX) where symbols are available.
// Host call stack of the current thread, or of `thread` (a suspended host thread handle) at `context`.
void print_backtrace(const void* context = nullptr, void* thread = nullptr);
// Name of the host function at `pc` ("module!function" or "sub_XXXXXXXX"); with `guest`, also the guest
// instruction of a recompiled function (0 if unknown).
std::string describe_code_address(uint64_t pc, uint32_t* guest);
// --profile <seconds>: sample every registered host thread and print where they spend their time.
extern int g_profile_seconds;
void profile_register_current_thread(const std::string& name);
void profile_start();
// The calling thread interprets guest code (SPU) whose program counter is at `pc`: sample it too.
void profile_set_guest_pc(const uint32_t* pc);
// Prints the host call stack of every running guest thread (the recompiled functions show as sub_XXXXXXXX).
void dump_threads();
// Memory printed by every thread dump (--peek "[*]address[+offset][:length]").
extern std::vector<std::string> g_peeks;
// Guest address whose 4 bytes get a hardware write breakpoint in every PPU thread (--watch-write).
extern uint32_t g_watch_write;
// How many times each system call and system library function has been called.
void count_syscall(uint64_t n);
void print_call_stats();

// --- Guest memory ------------------------------------------------------------------------------

// Fixed regions of the guest address space (same layout as the PS3 user process).
constexpr uint32_t kUserMemory = 0x30000000;   // sys_memory_allocate / sys_mmapper
constexpr uint32_t kUserMemorySize = 0x10000000;
constexpr uint32_t kRsxLocal = 0xC0000000;     // RSX video memory (256 MB)
constexpr uint32_t kRsxLocalSize = 0x10000000;
constexpr uint32_t kStacks = 0xD0000000;       // PPU thread stacks
constexpr uint32_t kStacksSize = 0x10000000;
constexpr uint32_t kSystem = 0x40000000;       // runtime-owned data visible to the guest (TLS, RSX control...)
constexpr uint32_t kSystemSize = 0x10000000;

void memory_init();
// Makes [addr, addr + size) readable and writable. Pages already committed stay as they are.
void commit(uint32_t addr, uint32_t size);
bool is_committed(uint32_t addr);

// Simple bump allocators over a region; `align` must be a power of two.
uint32_t alloc_user(uint32_t size, uint32_t align);     // kUserMemory
uint32_t alloc_stack(uint32_t size);                    // kStacks, returns the bottom of the stack
uint32_t alloc_system(uint32_t size, uint32_t align);   // kSystem
uint32_t user_memory_used();

// --- Guest program ---------------------------------------------------------------------------------

struct Program {
    uint32_t entry_opd = 0;
    uint32_t tls_image = 0;      // guest address of the TLS initialisation image
    uint32_t tls_filesz = 0;
    uint32_t tls_memsz = 0;
    int32_t primary_priority = 1001;
    uint32_t primary_stack_size = 0x100000;
    uint32_t malloc_page_size = 0x100000;
    uint32_t sdk_version = 0;
};

Program load_program(const std::filesystem::path& elf);
extern Program g_program;

// --- PPU threads ---------------------------------------------------------------------------------

struct Thread;

// Creates a guest thread that will run the function described by the descriptor at `opd` with `arg` in r3.
// Returns its id. The thread starts immediately unless `start` is false.
uint64_t create_thread(uint32_t opd, uint64_t arg, int32_t priority, uint32_t stack_size, bool joinable,
                       const std::string& name, bool start = true);
void start_thread(uint64_t id);
// Waits for a joinable thread and returns its exit value; false if there is no such thread.
bool join_thread(uint64_t id, uint64_t& exit_value);
// Ends the calling guest thread (unwinds the host stack back to the thread entry).
[[noreturn]] void exit_thread(uint64_t value);
uint64_t current_thread_id();
const char* current_thread_name();
// Names the calling host thread in the log when it is not a PPU thread (SPU threads, system services).
void set_host_thread_name(const std::string& name);
// Sound output (hle_cell_audio.cpp): master volume 0..1, output on or off, WAV file of everything played.
extern float g_audio_volume;
// PS3 system language (CELL_SYSUTIL_LANG_*) the game reads: 1 English (default), 2 French, 3 Spanish, 5 Italian...
extern int g_language;
// --language <code>: en, es, fr, it, de, nl, pt, ru, ja; -1 for an unknown code.
int language_from_code(const char* code);
extern bool g_audio_enabled;
extern std::string g_audio_dump;
// Sleeps with sub-millisecond accuracy (a high-resolution waitable timer): Sleep() and std::this_thread sleeps
// round up to the 1 ms timer tick and often last 1-2 ms, which breaks the game's frame limiter (it sleeps 0.5 ms
// at a time until the frame time is up).
void sleep_us(uint64_t microseconds);
void sleep_until(std::chrono::steady_clock::time_point when);
// Allocates and initialises a TLS block for a new thread; returns the value for r13.
uint64_t setup_tls();

// Runs the main thread and returns when the process exits.
void run_main_thread();
[[noreturn]] void exit_process(int status);

// Calls a guest function given its descriptor (callbacks registered by the game). r3..r10 hold `args`.
uint64_t call_guest(ppu::Context& ctx, uint32_t opd, std::initializer_list<uint64_t> args);

// --- System calls and libraries ---------------------------------------------------------------------

void lv2_syscall(ppu::Context& ctx);
void hle_init();
void hle_dispatch(ppu::Context& ctx, uint32_t nid);
// Sends an event to the event queue created with `key` (used by system services such as cellAudio).
bool event_queue_send_by_key(uint64_t key, uint64_t source, uint64_t d1, uint64_t d2, uint64_t d3);
// Kernel event queues and event flags, for the SPU threads.
struct QueueEvent {
    uint64_t source, data1, data2, data3;
};
uint32_t event_queue_send(uint32_t queue, uint64_t source, uint64_t d1, uint64_t d2, uint64_t d3);
// Takes the oldest event. Returns CELL_OK, CELL_ESRCH (no such queue), CELL_EBUSY (empty and `wait` is false)
// or CELL_ECANCELED (`stop` became true while waiting).
uint32_t event_queue_receive(uint32_t queue, QueueEvent& e, const std::atomic<bool>* stop, bool wait);
uint32_t event_flag_set(uint32_t id, uint64_t bits);
// SPU thread group system calls (lv2_spu.cpp); false if `n` is not one of them.
bool spu_syscall(ppu::Context& ctx, uint64_t n);
// Prints where every running SPU thread is (part of dump_threads).
void dump_spu_threads();
// Input: when above 0, the pad presses START and cross in turns every so many seconds (unattended test runs).
extern int g_autopress_seconds;
extern int g_autopress_stop_seconds;  // --autopress-stop: no more presses after this many seconds
// Runs the host function registered at guest code address `addr`, if there is one.
bool call_host_function(ppu::Context& ctx, uint32_t addr);
const char* nid_name(uint32_t nid);

// Directory with the game (the folder that contains PS3_GAME) and the writable data directory.
extern std::filesystem::path g_game_dir;
extern std::filesystem::path g_data_dir;
std::filesystem::path host_path(const std::string& guest_path);

// --- Arguments and results -------------------------------------------------------------------------

inline uint32_t arg32(const ppu::Context& ctx, int n) { return static_cast<uint32_t>(ctx.r[3 + n]); }
inline uint64_t arg64(const ppu::Context& ctx, int n) { return ctx.r[3 + n]; }
inline std::string guest_string(uint32_t addr, size_t max = 1024) {
    std::string s;
    if (!addr) return s;
    for (size_t i = 0; i < max; i++) {
        char c = static_cast<char>(ppu::read8(addr + i));
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

// Error codes shared by the system calls and libraries.
constexpr uint32_t CELL_OK = 0;
constexpr uint32_t CELL_EAGAIN = 0x80010001;
constexpr uint32_t CELL_EINVAL = 0x80010002;
constexpr uint32_t CELL_ENOSYS = 0x80010003;
constexpr uint32_t CELL_ENOMEM = 0x80010004;
constexpr uint32_t CELL_ESRCH = 0x80010005;
constexpr uint32_t CELL_ENOENT = 0x80010006;
constexpr uint32_t CELL_EDEADLK = 0x80010008;
constexpr uint32_t CELL_EPERM = 0x80010009;
constexpr uint32_t CELL_EBUSY = 0x8001000A;
constexpr uint32_t CELL_ETIMEDOUT = 0x8001000B;
constexpr uint32_t CELL_EEXIST = 0x80010014;
constexpr uint32_t CELL_EBADF = 0x8001002A;
constexpr uint32_t CELL_EIO = 0x8001002B;
constexpr uint32_t CELL_ENOTCONN = 0x80010016;
constexpr uint32_t CELL_ECANCELED = 0x80010013;
constexpr uint32_t CELL_ENOEXEC = 0x80010007;
constexpr uint32_t CELL_ESTAT = 0x8001000F;

}  // namespace rt
