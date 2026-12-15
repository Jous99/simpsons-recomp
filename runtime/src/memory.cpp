// Guest memory: one 4 GB reservation; regions are committed as the game and the runtime need them.
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <sys/mman.h>
#endif

#include <mutex>

#include "runtime.h"

namespace ppu {
uint8_t* g_base = nullptr;
}

namespace rt {

namespace {

constexpr uint64_t kAddressSpace = 0x100000000ULL;
constexpr uint32_t kPage = 0x1000;

std::mutex g_lock;
uint32_t g_user_next = kUserMemory;
uint32_t g_stack_next = kStacks;
uint32_t g_system_next = kSystem;

#ifndef _WIN32
// POSIX has no query for "committed": one bit per guest page (128 KB).
std::mutex g_committed_lock;
uint64_t g_committed[(kAddressSpace / kPage) / 64];
#endif

uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

uint32_t bump(uint32_t& next, uint32_t base, uint32_t limit, uint32_t size, uint32_t align, const char* what) {
    std::lock_guard lock(g_lock);
    uint32_t addr = align_up(next, align);
    if (uint64_t{addr} + size > uint64_t{base} + limit) return 0;
    next = addr + size;
    commit(addr, size);
    (void)what;
    return addr;
}

}  // namespace

void memory_init() {
#ifdef _WIN32
    void* p = VirtualAlloc(nullptr, kAddressSpace, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) fatal("cannot reserve 4 GB of address space for guest memory (error %lu)", GetLastError());
#else
    void* p = mmap(nullptr, kAddressSpace, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) fatal("cannot reserve 4 GB of address space for guest memory (error %d)", errno);
#endif
    ppu::g_base = static_cast<uint8_t*>(p);
    log("guest memory at host %p", p);
}

void commit(uint32_t addr, uint32_t size) {
    if (!size) return;
    uint64_t start = addr & ~uint64_t{kPage - 1};
    uint64_t end = (uint64_t{addr} + size + kPage - 1) & ~uint64_t{kPage - 1};
#ifdef _WIN32
    if (!VirtualAlloc(ppu::g_base + start, end - start, MEM_COMMIT, PAGE_READWRITE))
        fatal("cannot commit guest memory 0x%llx-0x%llx (error %lu)", start, end, GetLastError());
#else
    if (mprotect(ppu::g_base + start, end - start, PROT_READ | PROT_WRITE))
        fatal("cannot commit guest memory 0x%llx-0x%llx (error %d)", start, end, errno);
    std::lock_guard lock(g_committed_lock);
    for (uint64_t page = start / kPage; page < end / kPage; page++) g_committed[page / 64] |= 1ull << (page % 64);
#endif
}

bool is_committed(uint32_t addr) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(ppu::g_base + addr, &info, sizeof(info))) return false;
    return info.State == MEM_COMMIT;
#else
    std::lock_guard lock(g_committed_lock);
    uint32_t page = addr / kPage;
    return (g_committed[page / 64] >> (page % 64)) & 1;
#endif
}

uint32_t alloc_user(uint32_t size, uint32_t align) {
    return bump(g_user_next, kUserMemory, kUserMemorySize, size, align, "user");
}

uint32_t alloc_stack(uint32_t size) {
    // A free 64 KB gap below every stack catches overflows as faults.
    uint32_t addr = bump(g_stack_next, kStacks, kStacksSize, size + 0x10000, 0x10000, "stack");
    return addr ? addr + 0x10000 : 0;
}

uint32_t alloc_system(uint32_t size, uint32_t align) {
    return bump(g_system_next, kSystem, kSystemSize, size, align, "system");
}

uint32_t user_memory_used() {
    std::lock_guard lock(g_lock);
    return g_user_next - kUserMemory;
}

}  // namespace rt
