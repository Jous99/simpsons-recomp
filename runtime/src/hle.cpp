// System library functions (HLE): dispatch by NID, plus the functions that need more than "return CELL_OK".
#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>

#include "hle.h"

namespace rt {

namespace {

struct NidName {
    uint32_t nid;
    const char* name;
};

constexpr NidName kNames[] = {
#include "nid_table.inc"
};

std::unordered_map<uint32_t, HleFunction> g_functions;
std::mutex g_report_lock;
std::set<uint32_t> g_reported;

}  // namespace

const char* nid_name(uint32_t nid) {
    for (const NidName& n : kNames)
        if (n.nid == nid) return n.name;
    return nullptr;
}

void hle_register(const char* name, HleFunction fn) {
    for (const NidName& n : kNames) {
        if (std::strcmp(n.name, name) == 0) {
            g_functions[n.nid] = fn;
            return;
        }
    }
    fatal("HLE function %s is not in tools/nid_names.txt", name);
}

// --- Call statistics (printed with the thread dump) ---
namespace {
std::atomic<uint64_t> g_syscall_counts[1024];
std::mutex g_stats_lock;
std::map<uint32_t, uint64_t> g_hle_counts;
}  // namespace

void count_syscall(uint64_t n) {
    if (n < 1024) g_syscall_counts[n].fetch_add(1, std::memory_order_relaxed);
}

void print_call_stats() {
    std::fprintf(stderr, "--- system calls so far ---\n");
    for (uint32_t i = 0; i < 1024; i++)
        if (uint64_t c = g_syscall_counts[i].load()) std::fprintf(stderr, "  syscall %-4u %llu\n", i, static_cast<unsigned long long>(c));
    std::lock_guard lock(g_stats_lock);
    for (auto& [nid, c] : g_hle_counts) {
        const char* name = nid_name(nid);
        std::fprintf(stderr, "  %-40s %llu\n", name ? name : "?", static_cast<unsigned long long>(c));
    }
}

void hle_dispatch(ppu::Context& ctx, uint32_t nid) {
    {
        std::lock_guard lock(g_stats_lock);
        g_hle_counts[nid]++;
    }
    auto it = g_functions.find(nid);
    if (it != g_functions.end()) {
        it->second(ctx);
        return;
    }
    {
        std::lock_guard lock(g_report_lock);
        if (g_reported.insert(nid).second) {
            const char* name = nid_name(nid);
            log("%s (NID 0x%08x) not implemented: returning CELL_OK", name ? name : "unknown function", nid);
        }
    }
    ctx.r[3] = CELL_OK;
}

// Host functions get the code addresses 0x1000, 0x1004, ...: nothing is mapped there and no recompiled function
// starts there.
namespace {
constexpr uint32_t kHostFunctionBase = 0x1000;
constexpr uint32_t kMaxHostFunctions = 256;
HleFunction g_host_functions[kMaxHostFunctions];
std::atomic<uint32_t> g_host_function_count{0};
}  // namespace

uint32_t host_function(HleFunction fn) {
    uint32_t i = g_host_function_count.fetch_add(1);
    if (i >= kMaxHostFunctions) fatal("too many host functions");
    g_host_functions[i] = fn;
    return kHostFunctionBase + 4 * i;
}

uint32_t host_function_descriptor(uint32_t opd, HleFunction fn) {
    ppu::write32(opd, host_function(fn));
    ppu::write32(opd + 4, 0);
    return opd;
}

bool call_host_function(ppu::Context& ctx, uint32_t addr) {
    if (addr < kHostFunctionBase || addr >= kHostFunctionBase + 4 * g_host_function_count.load()) return false;
    g_host_functions[(addr - kHostFunctionBase) / 4](ctx);
    return true;
}

void hle_init() {
    register_sys_prx_for_user();
    register_cell_fs();
    register_misc();
    register_cell_gcm();
    register_cell_audio();
    register_cell_pad();
    register_cell_game();
    register_cell_save_data();
    register_spu();
    log("%zu system functions implemented", g_functions.size());
}

}  // namespace rt
