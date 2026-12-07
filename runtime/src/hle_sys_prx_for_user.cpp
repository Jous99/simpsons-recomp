// sysPrxForUser: TLS, threads, lightweight mutexes, process exit.
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>

#include "hle.h"

namespace rt {

namespace {

// Lightweight mutexes live in guest memory (sys_lwmutex_t); the waiting is done on host objects keyed by the
// guest address. Layout: u32 owner, u32 waiter, u32 attribute, u32 recursive_count, u32 sleep_queue, u32 pad.
struct LwMutex {
    std::condition_variable cv;
    uint64_t owner = 0;
    uint32_t count = 0;
    bool recursive = false;
};

std::mutex g_lw_lock;
std::map<uint32_t, std::shared_ptr<LwMutex>> g_lwmutexes;

std::shared_ptr<LwMutex> lwmutex(uint32_t addr) {
    auto it = g_lwmutexes.find(addr);
    if (it != g_lwmutexes.end()) return it->second;
    // A mutex the game set up without sys_lwmutex_create (static initialiser): read its attribute.
    auto m = std::make_shared<LwMutex>();
    m->recursive = (ppu::read32(addr + 8) & 0x10) != 0;
    g_lwmutexes[addr] = m;
    return m;
}

void sys_lwmutex_create(ppu::Context& ctx) {  // (lwmutex*, attr* {u32 protocol, u32 recursive, char name[8]})
    uint32_t addr = arg32(ctx, 0), attr = arg32(ctx, 1);
    uint32_t protocol = ppu::read32(attr), recursive = ppu::read32(attr + 4);
    ppu::write32(addr, 0);
    ppu::write32(addr + 4, 0);
    ppu::write32(addr + 8, protocol | recursive);
    ppu::write32(addr + 12, 0);
    ppu::write32(addr + 16, 0);
    auto m = std::make_shared<LwMutex>();
    m->recursive = recursive == 0x10;  // SYS_SYNC_RECURSIVE
    std::lock_guard lock(g_lw_lock);
    g_lwmutexes[addr] = m;
    ctx.r[3] = CELL_OK;
}

void sys_lwmutex_destroy(ppu::Context& ctx) {
    std::lock_guard lock(g_lw_lock);
    g_lwmutexes.erase(arg32(ctx, 0));
    ctx.r[3] = CELL_OK;
}

void sys_lwmutex_lock(ppu::Context& ctx) {  // (lwmutex*, u64 timeout)
    uint32_t addr = arg32(ctx, 0);
    uint64_t timeout = ctx.r[4], self = current_thread_id();
    std::unique_lock lock(g_lw_lock);
    auto m = lwmutex(addr);
    if (m->owner == self) {
        if (!m->recursive) { ctx.r[3] = CELL_EDEADLK; return; }
        m->count++;
        ppu::write32(addr + 12, m->count);
        ctx.r[3] = CELL_OK;
        return;
    }
    auto free = [&] { return m->owner == 0; };
    if (timeout) {
        if (!m->cv.wait_for(lock, std::chrono::microseconds(timeout), free)) { ctx.r[3] = CELL_ETIMEDOUT; return; }
    } else {
        m->cv.wait(lock, free);
    }
    m->owner = self;
    m->count = 1;
    ppu::write32(addr, static_cast<uint32_t>(self));
    ppu::write32(addr + 12, 1);
    ctx.r[3] = CELL_OK;
}

void sys_lwmutex_unlock(ppu::Context& ctx) {
    uint32_t addr = arg32(ctx, 0);
    std::lock_guard lock(g_lw_lock);
    auto m = lwmutex(addr);
    if (m->owner != current_thread_id()) { ctx.r[3] = CELL_EPERM; return; }
    if (--m->count == 0) {
        m->owner = 0;
        ppu::write32(addr, 0);
        m->cv.notify_one();
    }
    ppu::write32(addr + 12, m->count);
    ctx.r[3] = CELL_OK;
}

void sys_initialize_tls(ppu::Context& ctx) {  // (thread id, tls image, image size, memory size)
    if (arg32(ctx, 1)) {
        g_program.tls_image = arg32(ctx, 1);
        g_program.tls_filesz = arg32(ctx, 2);
        g_program.tls_memsz = arg32(ctx, 3);
    }
    ctx.r[13] = setup_tls();
    log("sys_initialize_tls: r13 = 0x%08llx", static_cast<unsigned long long>(ctx.r[13]));
    ctx.r[3] = CELL_OK;
}

// (u64* id, u32 entry descriptor, u64 arg, s32 priority, u32 stack size, u64 flags, const char* name)
void sys_ppu_thread_create(ppu::Context& ctx) {
    std::string name = guest_string(arg32(ctx, 6), 31);
    uint64_t id = create_thread(arg32(ctx, 1), ctx.r[5], static_cast<int32_t>(ctx.r[6]), arg32(ctx, 4),
                                ctx.r[8] & 1, name.empty() ? "ppu" : name);
    ppu::write64(arg32(ctx, 0), id);
    ctx.r[3] = CELL_OK;
}

void sys_ppu_thread_exit(ppu::Context& ctx) { exit_thread(ctx.r[3]); }

void sys_ppu_thread_get_id(ppu::Context& ctx) {
    ppu::write64(arg32(ctx, 0), current_thread_id());
    ctx.r[3] = CELL_OK;
}

void sys_time_get_system_time(ppu::Context& ctx) {
    static const auto start = std::chrono::steady_clock::now();
    ctx.r[3] = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
}

void sys_process_exit(ppu::Context& ctx) {
    log("guest called sys_process_exit(%d)", static_cast<int32_t>(ctx.r[3]));
    exit_process(static_cast<int32_t>(ctx.r[3]));
}

}  // namespace

void register_sys_prx_for_user() {
    hle_register("sys_lwmutex_create", sys_lwmutex_create);
    hle_register("sys_lwmutex_destroy", sys_lwmutex_destroy);
    hle_register("sys_lwmutex_lock", sys_lwmutex_lock);
    hle_register("sys_lwmutex_unlock", sys_lwmutex_unlock);
    hle_register("sys_initialize_tls", sys_initialize_tls);
    hle_register("sys_ppu_thread_create", sys_ppu_thread_create);
    hle_register("sys_ppu_thread_exit", sys_ppu_thread_exit);
    hle_register("sys_ppu_thread_get_id", sys_ppu_thread_get_id);
    hle_register("sys_time_get_system_time", sys_time_get_system_time);
    hle_register("sys_process_exit", sys_process_exit);
}

}  // namespace rt
