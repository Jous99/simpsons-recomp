// PPU threads (one host thread each), calls into guest code, and diagnostics for faults and traps.
#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <unwind.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "rsx.h"
#include "runtime.h"

namespace rt {

uint32_t g_watch_write = 0;

struct Thread {
    uint64_t id = 0;
    std::string name;
    std::unique_ptr<ppu::Context> ctx;
    uint32_t entry = 0;
    bool joinable = false;
    bool started = false;
    bool done = false;
    uint64_t exit_value = 0;
#ifdef _WIN32
    HANDLE handle = nullptr;
#else
    pthread_t handle{};
#endif
};

namespace {

struct ThreadExit {
    uint64_t value;
};

std::mutex g_threads_lock;
std::condition_variable g_threads_cv;
std::map<uint64_t, std::shared_ptr<Thread>> g_threads;
std::atomic<uint64_t> g_next_id{0x01000000};
thread_local Thread* t_current = nullptr;
thread_local std::string t_host_name;  // name of a host thread that is not a PPU thread (SPU threads, services)

std::mutex g_log_lock;
std::mutex g_sym_lock;
bool g_symbols = false;

// Host stacks are large: guest calls nest on the host stack, one host frame per guest frame.
constexpr size_t kHostStack = 256u << 20;

#ifdef _WIN32
// --watch-write: a hardware write breakpoint (debug register 0) on 4 bytes of guest memory, in this thread.
void arm_watch() {
    if (!g_watch_write) return;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    c.Dr0 = reinterpret_cast<DWORD64>(ppu::host(g_watch_write & ~3u));
    c.Dr7 = 1 | (1 << 16) | (3 << 18);  // local enable, break on write, 4 bytes
    if (!SetThreadContext(GetCurrentThread(), &c)) log("--watch-write: cannot set the debug registers (%lu)", GetLastError());
}

#else
void arm_watch() {
    if (g_watch_write) log("--watch-write is only done on Windows");
}
#endif

#ifdef _WIN32
DWORD WINAPI thread_main(void* param) {
#else
void* thread_main(void* param) {
#endif
    auto* th = static_cast<Thread*>(param);
    t_current = th;
    arm_watch();
    profile_register_current_thread(th->name);
    ppu::Context& ctx = *th->ctx;
    try {
        ppu::call_indirect(ctx, th->entry);
        th->exit_value = ctx.r[3];
    } catch (const ThreadExit& e) {
        th->exit_value = e.value;
    }
    log("thread ends (exit value 0x%llx)", static_cast<unsigned long long>(th->exit_value));
    {
        std::lock_guard lock(g_threads_lock);
        th->done = true;
    }
    g_threads_cv.notify_all();
    return 0;
}

// The guest registers as last stored (the generated code may still hold newer values in host registers).
void print_guest_registers() {
    if (!t_current) return;
    const ppu::Context& g = *t_current->ctx;
    for (int i = 0; i < 32; i += 4)
        std::fprintf(stderr, "  r%-2d %016llx  r%-2d %016llx  r%-2d %016llx  r%-2d %016llx\n", i,
                     static_cast<unsigned long long>(g.r[i]), i + 1, static_cast<unsigned long long>(g.r[i + 1]), i + 2,
                     static_cast<unsigned long long>(g.r[i + 2]), i + 3, static_cast<unsigned long long>(g.r[i + 3]));
    std::fprintf(stderr, "  lr %08llx  ctr %08llx\n", static_cast<unsigned long long>(g.lr),
                 static_cast<unsigned long long>(g.ctr));
}

#ifdef _WIN32
LONG CALLBACK fault_handler(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD* rec = info->ExceptionRecord;
    switch (rec->ExceptionCode) {
    case EXCEPTION_SINGLE_STEP:
        if (info->ContextRecord->Dr6 & 1) {
            static std::atomic<int> hits{0};
            if (hits++ < 400) {
                uint32_t a = g_watch_write & ~3u;
                log("watched write: 0x%08x now holds %08x", a, ppu::read32(a));
                print_backtrace(info->ContextRecord);
            }
            info->ContextRecord->Dr6 = 0;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    case EXCEPTION_ACCESS_VIOLATION: {
        auto addr = static_cast<uint8_t*>(reinterpret_cast<void*>(rec->ExceptionInformation[1]));
        const char* kind = rec->ExceptionInformation[0] == 1 ? "write" : rec->ExceptionInformation[0] == 8 ? "execute" : "read";
        if (addr >= ppu::g_base && addr < ppu::g_base + 0x100000000ULL) {
            log("FAULT: guest %s at unmapped address 0x%08llx", kind, static_cast<unsigned long long>(addr - ppu::g_base));
        } else {
            log("FAULT: host %s at %p (not guest memory)", kind, addr);
        }
        break;
    }
    case EXCEPTION_STACK_OVERFLOW: log("FAULT: host stack overflow (guest recursion too deep?)"); break;
    case EXCEPTION_ILLEGAL_INSTRUCTION: log("FAULT: illegal host instruction"); break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO: log("FAULT: integer division by zero"); break;
    default: return EXCEPTION_CONTINUE_SEARCH;  // C++ exceptions and the like
    }
    print_guest_registers();
    print_backtrace(info->ContextRecord);
    exit_process(1);
}
#else
void fault_handler(int sig, siginfo_t* info, void*) {
    auto addr = static_cast<uint8_t*>(info->si_addr);
    if (sig == SIGSEGV || sig == SIGBUS) {
        if (addr >= ppu::g_base && addr < ppu::g_base + 0x100000000ULL)
            log("FAULT: guest access at unmapped address 0x%08llx", static_cast<unsigned long long>(addr - ppu::g_base));
        else
            log("FAULT: host access at %p (not guest memory)", static_cast<void*>(addr));
    } else {
        log("FAULT: signal %d at %p", sig, static_cast<void*>(addr));
    }
    print_guest_registers();
    print_backtrace();
    exit_process(1);
}
#endif

uint32_t function_code(uint32_t opd) { return ppu::read32(opd); }
uint32_t function_toc(uint32_t opd) { return ppu::read32(opd + 4); }

std::shared_ptr<Thread> new_thread(uint32_t opd, uint64_t arg, uint32_t stack_size, bool joinable,
                                   const std::string& name) {
    auto th = std::make_shared<Thread>();
    th->id = g_next_id++;
    th->name = name;
    th->joinable = joinable;
    th->entry = function_code(opd);
    th->ctx = std::make_unique<ppu::Context>();
    ppu::Context& ctx = *th->ctx;
    stack_size = std::max<uint32_t>((stack_size + 0xFFFF) & ~0xFFFFu, 0x10000);
    uint32_t stack = alloc_stack(stack_size);
    if (!stack) fatal("out of guest stack space creating thread %s", name.c_str());
    ctx.r[1] = stack + stack_size - 0x70;
    ctx.r[2] = function_toc(opd);
    ctx.r[3] = arg;
    ctx.r[13] = setup_tls();
    ctx.lr = 0;
    ctx.vscr = 0x10000;  // NJ: non-Java mode
    std::lock_guard lock(g_threads_lock);
    g_threads[th->id] = th;
    return th;
}

void launch(Thread& th) {
    th.started = true;
#ifdef _WIN32
    th.handle = CreateThread(nullptr, kHostStack, thread_main, &th, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!th.handle) fatal("cannot create host thread for %s (error %lu)", th.name.c_str(), GetLastError());
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kHostStack);  // reserved, touched as it grows
    int err = pthread_create(&th.handle, &attr, thread_main, &th);
    pthread_attr_destroy(&attr);
    if (err) fatal("cannot create host thread for %s (error %d)", th.name.c_str(), err);
    pthread_setname_np(th.handle, th.name.substr(0, 15).c_str());
#endif
}

}  // namespace

// --- Logging -----------------------------------------------------------------------------------

void log(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard lock(g_log_lock);
    std::fprintf(stderr, "[%s] %s\n", current_thread_name(), buf);
}

void fatal(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log("FATAL: %s", buf);
    print_backtrace();
    exit_process(1);
}

// The guest address in the "/* XXXXXXXX ... */" comment of line `n` of a generated source file (0 if none).
uint32_t guest_address_of_line(const char* file, uint32_t n) {
    std::FILE* f = std::fopen(file, "rb");
    if (!f) return 0;
    static char buf[1 << 16];
    uint32_t addr = 0;
    uint32_t current = 1;
    while (std::fgets(buf, sizeof(buf), f)) {
        if (current == n) {
            const char* c = std::strstr(buf, "/* ");
            if (c) addr = static_cast<uint32_t>(std::strtoul(c + 3, nullptr, 16));
            break;
        }
        if (std::strchr(buf, '\n')) current++;
    }
    std::fclose(f);
    return addr;
}

#ifdef _WIN32
void print_backtrace(const void* context, void* thread) {
    std::lock_guard lock(g_sym_lock);
    HANDLE process = GetCurrentProcess();
    if (!g_symbols) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        g_symbols = SymInitialize(process, nullptr, TRUE);
    }
    CONTEXT ctx;
    if (context) ctx = *static_cast<const CONTEXT*>(context);
    else RtlCaptureContext(&ctx);

    STACKFRAME64 frame{};
    frame.AddrPC.Offset = ctx.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = ctx.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = ctx.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;

    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(storage);
    std::fprintf(stderr, "  host call stack (innermost first):\n");
    for (int i = 0; i < 48; i++) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread ? thread : GetCurrentThread(), &frame, &ctx, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
            break;
        if (!frame.AddrPC.Offset) break;
        std::memset(storage, 0, sizeof(storage));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        // In generated code a source line is one guest instruction, and it starts with the guest address.
        // Return addresses (outer frames) point after the call, so look up the byte before them.
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD line_disp = 0;
        uint32_t guest = 0;
        if (g_symbols && SymGetLineFromAddr64(process, frame.AddrPC.Offset - (i ? 1 : 0), &line_disp, &line))
            guest = guest_address_of_line(line.FileName, line.LineNumber);
        if (g_symbols && SymFromAddr(process, frame.AddrPC.Offset, &disp, sym) && guest)
            std::fprintf(stderr, "    %2d  %s+0x%llx  (guest 0x%08x)\n", i, sym->Name, static_cast<unsigned long long>(disp), guest);
        else if (g_symbols && SymFromAddr(process, frame.AddrPC.Offset, &disp, sym))
            std::fprintf(stderr, "    %2d  %s+0x%llx\n", i, sym->Name, static_cast<unsigned long long>(disp));
        else
            std::fprintf(stderr, "    %2d  %p\n", i, reinterpret_cast<void*>(frame.AddrPC.Offset));
    }
    std::fflush(stderr);
}

std::string describe_code_address(uint64_t pc, uint32_t* guest) {
    std::lock_guard lock(g_sym_lock);
    HANDLE process = GetCurrentProcess();
    if (!g_symbols) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        g_symbols = SymInitialize(process, nullptr, TRUE);
    }
    if (guest) {
        *guest = 0;
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD line_disp = 0;
        if (g_symbols && SymGetLineFromAddr64(process, pc, &line_disp, &line))
            *guest = guest_address_of_line(line.FileName, line.LineNumber);
    }
    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256] = {};
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(storage);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (g_symbols && SymFromAddr(process, pc, &disp, sym)) {
        std::string name = sym->Name;
        if (name.rfind("sub_", 0) == 0) return name;
        IMAGEHLP_MODULE64 mod{};
        mod.SizeOfStruct = sizeof(mod);
        if (SymGetModuleInfo64(process, pc, &mod) && _stricmp(mod.ModuleName, "simpsons") != 0)
            return std::string(mod.ModuleName) + "!" + name;
        return name;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(pc));
    return buf;
}
#else
// Function names only (no line tables are read here, so no guest addresses).
std::string describe_code_address(uint64_t pc, uint32_t* guest) {
    if (guest) *guest = 0;
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_sname) return info.dli_sname;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(pc));
    return buf;
}

void print_backtrace(const void*, void*) {
    struct State { int n = 0; };
    State st;
    std::fprintf(stderr, "  host call stack (innermost first):\n");
    _Unwind_Backtrace([](_Unwind_Context* c, void* arg) -> _Unwind_Reason_Code {
        auto& st = *static_cast<State*>(arg);
        uintptr_t pc = _Unwind_GetIP(c);
        if (!pc || st.n >= 48) return _URC_END_OF_STACK;
        std::fprintf(stderr, "    %2d  %s\n", st.n++, describe_code_address(pc, nullptr).c_str());
        return _URC_NO_REASON;
    }, &st);
    std::fflush(stderr);
}
#endif

// --- Threads -----------------------------------------------------------------------------------

uint64_t create_thread(uint32_t opd, uint64_t arg, int32_t priority, uint32_t stack_size, bool joinable,
                       const std::string& name, bool start) {
    auto th = new_thread(opd, arg, stack_size, joinable, name);
    log("thread %s (0x%llx) created: entry 0x%08x, arg 0x%llx, priority %d, stack %u KB%s", name.c_str(),
        static_cast<unsigned long long>(th->id), th->entry, static_cast<unsigned long long>(arg), priority,
        stack_size >> 10, joinable ? ", joinable" : "");
    if (start) launch(*th);
    return th->id;
}

void start_thread(uint64_t id) {
    std::shared_ptr<Thread> th;
    {
        std::lock_guard lock(g_threads_lock);
        auto it = g_threads.find(id);
        if (it == g_threads.end()) return;
        th = it->second;
    }
    if (!th->started) launch(*th);
}

bool join_thread(uint64_t id, uint64_t& exit_value) {
    std::unique_lock lock(g_threads_lock);
    auto it = g_threads.find(id);
    if (it == g_threads.end()) return false;
    auto th = it->second;
    g_threads_cv.wait(lock, [&] { return th->done; });
    exit_value = th->exit_value;
    return true;
}

void exit_thread(uint64_t value) { throw ThreadExit{value}; }

uint64_t current_thread_id() { return t_current ? t_current->id : 0; }
const char* current_thread_name() {
    if (t_current) return t_current->name.c_str();
    return t_host_name.empty() ? "host" : t_host_name.c_str();
}

void set_host_thread_name(const std::string& name) {
    t_host_name = name;
    profile_register_current_thread(name);
}

uint64_t setup_tls() {
    if (!g_program.tls_memsz) return 0;
    uint32_t block = alloc_system(0x30 + g_program.tls_memsz, 0x100);
    if (!block) fatal("out of system memory for TLS");
    std::memcpy(ppu::host(block + 0x30), ppu::host(g_program.tls_image), g_program.tls_filesz);
    return block + 0x7030;  // r13 points 0x7000 past the start of the TLS data
}

void run_main_thread() {
#ifdef _WIN32
    AddVectoredExceptionHandler(1, fault_handler);
#else
    struct sigaction sa{};
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO;
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE}) sigaction(sig, &sa, nullptr);
#endif

    // Arguments: argv = { "/app_home/EBOOT.BIN", nullptr }, envp = { nullptr }.
    uint32_t strings = alloc_system(0x100, 16);
    const char path[] = "/app_home/EBOOT.BIN";
    std::memcpy(ppu::host(strings + 0x20), path, sizeof(path));
    ppu::write32(strings, strings + 0x20);
    ppu::write32(strings + 4, 0);
    ppu::write32(strings + 8, 0);

    auto th = new_thread(g_program.entry_opd, 1, g_program.primary_stack_size, true, "main");
    ppu::Context& ctx = *th->ctx;
    ctx.r[13] = 0;  // sys_initialize_tls sets it up for the main thread
    ctx.r[3] = 1;
    ctx.r[4] = strings;
    ctx.r[5] = strings + 8;
    ctx.r[6] = 0;
    ctx.r[7] = th->id;
    ctx.r[8] = g_program.tls_image;
    ctx.r[9] = g_program.tls_filesz;
    ctx.r[10] = g_program.tls_memsz;
    ctx.r[11] = g_program.entry_opd;
    ctx.r[12] = g_program.malloc_page_size;
    log("starting main thread at 0x%08x (TOC 0x%08llx)", th->entry, static_cast<unsigned long long>(ctx.r[2]));
    launch(*th);

    uint64_t value = 0;
    join_thread(th->id, value);
    log("main thread returned 0x%llx", static_cast<unsigned long long>(value));
    exit_process(static_cast<int>(value));
}

std::vector<std::string> g_peeks;

// One --peek: "[*]address[+offset][:length]"; "*" reads the address as a pointer first (numbers in C syntax).
static void print_peek(const std::string& spec) {
    const char* p = spec.c_str();
    bool deref = *p == '*';
    if (deref) p++;
    char* end = nullptr;
    uint32_t addr = static_cast<uint32_t>(std::strtoul(p, &end, 0));
    if (deref) addr = ppu::read32(addr);
    if (*end == '+') addr += static_cast<uint32_t>(std::strtoul(end + 1, &end, 0));
    uint32_t length = *end == ':' ? static_cast<uint32_t>(std::strtoul(end + 1, nullptr, 0)) : 64;
    std::fprintf(stderr, "peek %s = 0x%08x:\n", spec.c_str(), addr);
    for (uint32_t i = 0; i < length; i += 16) {
        std::fprintf(stderr, "  %08x:", addr + i);
        for (uint32_t j = i; j < i + 16 && j < length; j += 4) std::fprintf(stderr, " %08x", ppu::read32(addr + j));
        std::fprintf(stderr, "\n");
    }
}

void dump_threads() {
    for (const auto& spec : g_peeks) print_peek(spec);
    std::vector<std::shared_ptr<Thread>> threads;
    {
        std::lock_guard lock(g_threads_lock);
        for (auto& [id, th] : g_threads)
            if (th->started && !th->done) threads.push_back(th);
    }
    std::fprintf(stderr, "--- %zu running guest threads ---\n", threads.size());
#ifndef _WIN32
    for (auto& th : threads)
        std::fprintf(stderr, "thread %s (0x%llx), guest lr 0x%08llx\n", th->name.c_str(),
                     static_cast<unsigned long long>(th->id), static_cast<unsigned long long>(th->ctx->lr));
#else
    for (auto& th : threads) {
        if (SuspendThread(th->handle) == static_cast<DWORD>(-1)) {
            std::fprintf(stderr, "thread %s (0x%llx): cannot suspend it (error %lu)\n", th->name.c_str(),
                         static_cast<unsigned long long>(th->id), GetLastError());
            continue;
        }
        CONTEXT c{};
        c.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(th->handle, &c)) {
            std::fprintf(stderr, "thread %s (0x%llx), guest lr 0x%08llx:\n", th->name.c_str(),
                         static_cast<unsigned long long>(th->id), static_cast<unsigned long long>(th->ctx->lr));
            print_backtrace(&c, th->handle);
        } else {
            std::fprintf(stderr, "thread %s (0x%llx): no context (error %lu)\n", th->name.c_str(),
                         static_cast<unsigned long long>(th->id), GetLastError());
        }
        ResumeThread(th->handle);
    }
#endif
    dump_spu_threads();
    rsx::dump_stats();
    print_call_stats();
}

void exit_process(int status) {
    log("process exit (%d)", status);
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(status);
}

uint64_t call_guest(ppu::Context& ctx, uint32_t opd, std::initializer_list<uint64_t> args) {
    auto copy = std::make_unique<ppu::Context>(ctx);
    copy->r[1] = (ctx.r[1] - 0x400) & ~uint64_t{15};
    copy->r[2] = function_toc(opd);
    int n = 3;
    for (uint64_t a : args) copy->r[n++] = a;
    copy->lr = 0;
    ppu::call_indirect(*copy, function_code(opd));
    return copy->r[3];
}

}  // namespace rt

// --- Hooks called by the generated code --------------------------------------------------------------

namespace ppu {

void call_indirect(Context& ctx, uint64_t addr) {
    uint32_t a = static_cast<uint32_t>(addr);
    if (rt::call_host_function(ctx, a)) return;
    const FunctionEntry* begin = g_functions;
    const FunctionEntry* end = g_functions + g_function_count;
    const FunctionEntry* it = std::lower_bound(begin, end, a, [](const FunctionEntry& e, uint32_t v) { return e.addr < v; });
    if (it == end || it->addr != a) rt::fatal("indirect call to 0x%08x, which is not the start of a known function", a);
    it->fn(ctx);
}

void syscall(Context& ctx) { rt::lv2_syscall(ctx); }

// The real import stub stores the caller's TOC at 40(r1) and the caller reloads r2 from there after the call.
void hle_call(Context& ctx, uint32_t nid) {
    write64(ctx.r[1] + 40, ctx.r[2]);
    rt::hle_dispatch(ctx, nid);
}

uint64_t timebase() {
    // The PS3 time base runs at 79.8 MHz.
    static const auto start = std::chrono::steady_clock::now();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    return static_cast<uint64_t>(static_cast<double>(ns) * 0.0798);
}

void trap(Context&, uint32_t addr) { rt::fatal("trap instruction at 0x%08x", addr); }

void unimplemented(Context&, uint32_t addr, uint32_t insn) {
    rt::fatal("untranslated instruction 0x%08x at 0x%08x", insn, addr);
}

void unresolved_branch(Context&, uint32_t addr, uint32_t target) {
    rt::fatal("branch from 0x%08x to 0x%08x, which is outside any known function", addr, target);
}

}  // namespace ppu
