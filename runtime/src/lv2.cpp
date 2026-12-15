// LV2 kernel system calls (sc instruction, number in r11, arguments in r3..r10, result in r3).
//
// The game links its own libc, so memory, threads, synchronisation and time all arrive here. Kernel objects
// share one lock; each object has its own condition variable for waiters.
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <time.h>
#endif
#include <thread>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "runtime.h"

namespace rt {

namespace {

using Clock = std::chrono::steady_clock;

std::mutex g_sync;  // protects every kernel object below

struct Object {
    virtual ~Object() = default;
    std::condition_variable cv;
};

struct Mutex : Object {
    uint64_t owner = 0;
    uint32_t count = 0;
    bool recursive = false;
};

struct Cond : Object {
    uint32_t mutex_id = 0;
    uint64_t signals = 0;  // generation counter: waiters wake when it changes
};

struct Semaphore : Object {
    int32_t value = 0;
    int32_t max = 0;
};

struct EventFlag : Object {
    uint64_t pattern = 0;
};

struct Event {
    uint64_t source, data1, data2, data3;
};

struct EventQueue : Object {
    uint64_t key = 0;  // a name other processes and the system use to find the queue (0 = none)
    std::deque<Event> events;
};

struct EventPort : Object {
    uint64_t name = 0;
    uint32_t queue = 0;
};

struct SharedMemory : Object {
    uint32_t size = 0;
};

std::map<uint32_t, std::shared_ptr<Object>> g_objects;
uint32_t g_next_object = 0x40000100;

template <class T>
uint32_t add_object(std::shared_ptr<T> obj) {
    uint32_t id = g_next_object++;
    g_objects[id] = std::move(obj);
    return id;
}

template <class T>
std::shared_ptr<T> get_object(uint32_t id) {
    auto it = g_objects.find(id);
    return it == g_objects.end() ? nullptr : std::dynamic_pointer_cast<T>(it->second);
}

// Waits on `obj` until `ready()` or the timeout (microseconds, 0 = forever). Returns false on timeout.
template <class Pred>
bool wait_for(std::unique_lock<std::mutex>& lock, Object& obj, uint64_t timeout_us, Pred ready) {
    if (!timeout_us) {
        obj.cv.wait(lock, ready);
        return true;
    }
    return obj.cv.wait_until(lock, Clock::now() + std::chrono::microseconds(timeout_us), ready);
}

bool lock_mutex(std::unique_lock<std::mutex>& lock, Mutex& m, uint64_t timeout_us, uint32_t& error) {
    uint64_t self = current_thread_id();
    if (m.owner == self) {
        if (!m.recursive) { error = CELL_EDEADLK; return false; }
        m.count++;
        return true;
    }
    if (!wait_for(lock, m, timeout_us, [&] { return m.owner == 0; })) { error = CELL_ETIMEDOUT; return false; }
    m.owner = self;
    m.count = 1;
    return true;
}

std::set<uint64_t> g_reported;

void unknown(ppu::Context& ctx, uint64_t n) {
    {
        std::lock_guard lock(g_sync);
        if (!g_reported.insert(n).second) { ctx.r[3] = CELL_OK; return; }
    }
    log("syscall %llu not implemented (r3=0x%llx r4=0x%llx r5=0x%llx r6=0x%llx): returning CELL_OK",
        static_cast<unsigned long long>(n), static_cast<unsigned long long>(ctx.r[3]),
        static_cast<unsigned long long>(ctx.r[4]), static_cast<unsigned long long>(ctx.r[5]),
        static_cast<unsigned long long>(ctx.r[6]));
    ctx.r[3] = CELL_OK;
}

constexpr uint32_t kUserMemoryTotal = 0x0D500000;  // what a game sees on a retail PS3 (213 MB)

}  // namespace

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

void sleep_us(uint64_t us) {
    if (us == 0) {
        std::this_thread::yield();
        return;
    }
#ifndef _WIN32
    timespec ts{static_cast<time_t>(us / 1000000), static_cast<long>(us % 1000000 * 1000)};
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts) == EINTR) {}
#else
    // One timer per thread, made on first use (Windows 10 1803+; plain Sleep before that).
    thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>(us * 10);  // relative, in 100 ns units
        if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
            WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
    Sleep(static_cast<DWORD>((us + 999) / 1000));
#endif
}

void sleep_until(std::chrono::steady_clock::time_point when) {
    auto now = std::chrono::steady_clock::now();
    if (when > now) sleep_us(std::chrono::duration_cast<std::chrono::microseconds>(when - now).count() + 1);
}

bool event_queue_send_by_key(uint64_t key, uint64_t source, uint64_t d1, uint64_t d2, uint64_t d3) {
    std::lock_guard lock(g_sync);
    for (auto& [id, obj] : g_objects) {
        auto q = std::dynamic_pointer_cast<EventQueue>(obj);
        if (q && q->key == key) {
            q->events.push_back({source, d1, d2, d3});
            q->cv.notify_one();
            return true;
        }
    }
    return false;
}

uint32_t event_queue_send(uint32_t queue, uint64_t source, uint64_t d1, uint64_t d2, uint64_t d3) {
    std::lock_guard lock(g_sync);
    auto q = get_object<EventQueue>(queue);
    if (!q) return CELL_ESRCH;
    q->events.push_back({source, d1, d2, d3});
    q->cv.notify_one();
    return CELL_OK;
}

uint32_t event_queue_receive(uint32_t queue, QueueEvent& e, const std::atomic<bool>* stop, bool wait) {
    std::unique_lock lock(g_sync);
    auto q = get_object<EventQueue>(queue);
    if (!q) return CELL_ESRCH;
    while (q->events.empty()) {
        if (!wait) return CELL_EBUSY;
        if (stop && stop->load()) return CELL_ECANCELED;
        // Wake up now and then to see `stop`, or the queue being destroyed.
        q->cv.wait_for(lock, std::chrono::milliseconds(20));
        if (!get_object<EventQueue>(queue)) return CELL_ESRCH;
    }
    Event ev = q->events.front();
    q->events.pop_front();
    e = {ev.source, ev.data1, ev.data2, ev.data3};
    return CELL_OK;
}

uint32_t event_flag_set(uint32_t id, uint64_t bits) {
    std::lock_guard lock(g_sync);
    auto f = get_object<EventFlag>(id);
    if (!f) return CELL_ESRCH;
    f->pattern |= bits;
    f->cv.notify_all();
    return CELL_OK;
}

void lv2_syscall(ppu::Context& ctx) {
    uint64_t n = ctx.r[11];
    uint32_t& r3 = *reinterpret_cast<uint32_t*>(&ctx.r[3]);  // low word; the high word is cleared below
    auto result = [&](uint32_t v) { ctx.r[3] = v; };
    (void)r3;
    count_syscall(n);

    if (n >= 150 && n < 260 && spu_syscall(ctx, n)) return;

    switch (n) {
    // --- Process ---
    case 1: result(0x01000500); return;  // sys_process_getpid
    case 22: case 3:                     // sys_process_exit
        log("guest called sys_process_exit(%d)", static_cast<int32_t>(ctx.r[3]));
        exit_process(static_cast<int32_t>(ctx.r[3]));
    case 25:  // sys_process_get_sdk_version(pid, u32* version)
        ppu::write32(arg32(ctx, 1), g_program.sdk_version);
        result(CELL_OK);
        return;

    // --- PPU threads ---
    case 41: exit_thread(ctx.r[3]);  // _sys_ppu_thread_exit
    case 43: std::this_thread::yield(); result(CELL_OK); return;  // sys_ppu_thread_yield
    case 44: {  // sys_ppu_thread_join(id, u64* exit_value)
        uint64_t value = 0;
        if (!join_thread(ctx.r[3], value)) { result(CELL_ESRCH); return; }
        if (arg32(ctx, 1)) ppu::write64(arg32(ctx, 1), value);
        result(CELL_OK);
        return;
    }
    case 45: case 47: result(CELL_OK); return;  // detach, set_priority
    case 48: ppu::write32(arg32(ctx, 1), 1001); result(CELL_OK); return;  // get_priority
    case 52: {  // _sys_ppu_thread_create(u64* id, {u32 entry_opd, u32 tls}*, u64 arg, u64, s32 prio, u32 stack, u64 flags, char* name)
        uint32_t param = arg32(ctx, 1);
        uint32_t opd = ppu::read32(param);
        std::string name = guest_string(arg32(ctx, 7), 31);
        uint64_t id = create_thread(opd, ctx.r[5], static_cast<int32_t>(ctx.r[7]), arg32(ctx, 5), ctx.r[9] & 1,
                                    name.empty() ? "ppu" : name, false);
        ppu::write64(arg32(ctx, 0), id);
        result(CELL_OK);
        return;
    }
    case 53: start_thread(ctx.r[3]); result(CELL_OK); return;  // sys_ppu_thread_start
    case 56: result(CELL_OK); return;                           // sys_ppu_thread_rename

    // --- Mutexes and condition variables ---
    case 100: {  // sys_mutex_create(u32* id, attr*): attr = {u32 protocol, u32 recursive, ...}
        auto m = std::make_shared<Mutex>();
        m->recursive = ppu::read32(arg32(ctx, 1) + 4) == 0x10;  // SYS_SYNC_RECURSIVE
        std::lock_guard lock(g_sync);
        ppu::write32(arg32(ctx, 0), add_object(m));
        result(CELL_OK);
        return;
    }
    case 101: { std::lock_guard lock(g_sync); g_objects.erase(arg32(ctx, 0)); result(CELL_OK); return; }
    case 102: case 103: {  // sys_mutex_lock(id, timeout), sys_mutex_trylock(id)
        std::unique_lock lock(g_sync);
        auto m = get_object<Mutex>(arg32(ctx, 0));
        if (!m) { result(CELL_ESRCH); return; }
        if (n == 103 && m->owner && m->owner != current_thread_id()) { result(CELL_EBUSY); return; }
        uint32_t error = 0;
        result(lock_mutex(lock, *m, n == 102 ? ctx.r[4] : 0, error) ? CELL_OK : error);
        return;
    }
    case 104: {  // sys_mutex_unlock(id)
        std::unique_lock lock(g_sync);
        auto m = get_object<Mutex>(arg32(ctx, 0));
        if (!m) { result(CELL_ESRCH); return; }
        if (m->owner != current_thread_id()) { result(CELL_EPERM); return; }
        if (--m->count == 0) { m->owner = 0; m->cv.notify_all(); }
        result(CELL_OK);
        return;
    }
    case 105: {  // sys_cond_create(u32* id, u32 mutex_id, attr*)
        auto c = std::make_shared<Cond>();
        c->mutex_id = arg32(ctx, 1);
        std::lock_guard lock(g_sync);
        ppu::write32(arg32(ctx, 0), add_object(c));
        result(CELL_OK);
        return;
    }
    case 106: { std::lock_guard lock(g_sync); g_objects.erase(arg32(ctx, 0)); result(CELL_OK); return; }
    case 107: {  // sys_cond_wait(id, timeout)
        std::unique_lock lock(g_sync);
        auto c = get_object<Cond>(arg32(ctx, 0));
        auto m = c ? get_object<Mutex>(c->mutex_id) : nullptr;
        if (!c || !m) { result(CELL_ESRCH); return; }
        if (m->owner != current_thread_id()) { result(CELL_EPERM); return; }
        uint32_t count = m->count;
        m->owner = 0;
        m->count = 0;
        m->cv.notify_all();
        uint64_t generation = c->signals;
        bool ok = wait_for(lock, *c, ctx.r[4], [&] { return c->signals != generation; });
        m->cv.wait(lock, [&] { return m->owner == 0; });
        m->owner = current_thread_id();
        m->count = count;
        result(ok ? CELL_OK : CELL_ETIMEDOUT);
        return;
    }
    case 108: case 109: case 110: {  // sys_cond_signal, signal_all, signal_to
        std::lock_guard lock(g_sync);
        auto c = get_object<Cond>(arg32(ctx, 0));
        if (!c) { result(CELL_ESRCH); return; }
        c->signals++;
        if (n == 108) c->cv.notify_one(); else c->cv.notify_all();
        result(CELL_OK);
        return;
    }

    // --- Semaphores ---
    case 90: {  // sys_semaphore_create(u32* id, attr*, s32 initial, s32 max)
        auto s = std::make_shared<Semaphore>();
        s->value = static_cast<int32_t>(ctx.r[5]);
        s->max = static_cast<int32_t>(ctx.r[6]);
        std::lock_guard lock(g_sync);
        ppu::write32(arg32(ctx, 0), add_object(s));
        result(CELL_OK);
        return;
    }
    case 91: { std::lock_guard lock(g_sync); g_objects.erase(arg32(ctx, 0)); result(CELL_OK); return; }
    case 92: case 93: {  // sys_semaphore_wait(id, timeout), trywait(id)
        std::unique_lock lock(g_sync);
        auto s = get_object<Semaphore>(arg32(ctx, 0));
        if (!s) { result(CELL_ESRCH); return; }
        if (n == 93 && s->value <= 0) { result(CELL_EBUSY); return; }
        if (!wait_for(lock, *s, n == 92 ? ctx.r[4] : 0, [&] { return s->value > 0; })) { result(CELL_ETIMEDOUT); return; }
        s->value--;
        result(CELL_OK);
        return;
    }
    case 94: {  // sys_semaphore_post(id, count)
        std::lock_guard lock(g_sync);
        auto s = get_object<Semaphore>(arg32(ctx, 0));
        if (!s) { result(CELL_ESRCH); return; }
        s->value += static_cast<int32_t>(ctx.r[4]);
        s->cv.notify_all();
        result(CELL_OK);
        return;
    }
    case 114: {  // sys_semaphore_get_value(id, s32* value)
        std::lock_guard lock(g_sync);
        auto s = get_object<Semaphore>(arg32(ctx, 0));
        if (!s) { result(CELL_ESRCH); return; }
        ppu::write32(arg32(ctx, 1), static_cast<uint32_t>(s->value));
        result(CELL_OK);
        return;
    }

    // --- Event flags ---
    case 82: {  // sys_event_flag_create(u32* id, attr*, u64 init)
        auto f = std::make_shared<EventFlag>();
        f->pattern = ctx.r[5];
        std::lock_guard lock(g_sync);
        ppu::write32(arg32(ctx, 0), add_object(f));
        result(CELL_OK);
        return;
    }
    case 83: { std::lock_guard lock(g_sync); g_objects.erase(arg32(ctx, 0)); result(CELL_OK); return; }
    case 85: case 86: {  // sys_event_flag_wait(id, bits, mode, u64* result, timeout), trywait(id, bits, mode, u64* result)
        std::unique_lock lock(g_sync);
        auto f = get_object<EventFlag>(arg32(ctx, 0));
        if (!f) { result(CELL_ESRCH); return; }
        uint64_t bits = ctx.r[4];
        uint32_t mode = arg32(ctx, 2);
        auto ok = [&] { return (mode & 0x2) ? (f->pattern & bits) != 0 : (f->pattern & bits) == bits; };
        if (n == 86 && !ok()) { result(CELL_EBUSY); return; }
        if (!wait_for(lock, *f, n == 85 ? ctx.r[7] : 0, ok)) { result(CELL_ETIMEDOUT); return; }
        if (arg32(ctx, 3)) ppu::write64(arg32(ctx, 3), f->pattern);
        if (mode & 0x20) f->pattern = 0;            // SYS_EVENT_FLAG_WAIT_CLEAR_ALL
        else if (mode & 0x10) f->pattern &= ~bits;  // SYS_EVENT_FLAG_WAIT_CLEAR
        result(CELL_OK);
        return;
    }
    case 87: {  // sys_event_flag_set(id, bits)
        std::lock_guard lock(g_sync);
        auto f = get_object<EventFlag>(arg32(ctx, 0));
        if (!f) { result(CELL_ESRCH); return; }
        f->pattern |= ctx.r[4];
        f->cv.notify_all();
        result(CELL_OK);
        return;
    }
    case 118: {  // sys_event_flag_clear(id, bits): keeps only the bits given
        std::lock_guard lock(g_sync);
        auto f = get_object<EventFlag>(arg32(ctx, 0));
        if (!f) { result(CELL_ESRCH); return; }
        f->pattern &= ctx.r[4];
        result(CELL_OK);
        return;
    }
    case 139: {  // sys_event_flag_get(id, u64* bits)
        std::lock_guard lock(g_sync);
        auto f = get_object<EventFlag>(arg32(ctx, 0));
        if (!f) { result(CELL_ESRCH); return; }
        ppu::write64(arg32(ctx, 1), f->pattern);
        result(CELL_OK);
        return;
    }

    // --- Event queues and ports ---
    case 128: {  // sys_event_queue_create(u32* id, attr*, u64 key, s32 size)
        auto q = std::make_shared<EventQueue>();
        q->key = ctx.r[5];
        std::lock_guard lock(g_sync);
        ppu::write32(arg32(ctx, 0), add_object(q));
        result(CELL_OK);
        return;
    }
    case 129: { std::lock_guard lock(g_sync); g_objects.erase(arg32(ctx, 0)); result(CELL_OK); return; }
    case 130: {  // sys_event_queue_receive(id, event*, timeout): the event comes back in r4..r7
        std::unique_lock lock(g_sync);
        auto q = get_object<EventQueue>(arg32(ctx, 0));
        if (!q) { result(CELL_ESRCH); return; }
        if (!wait_for(lock, *q, ctx.r[5], [&] { return !q->events.empty(); })) { result(CELL_ETIMEDOUT); return; }
        Event e = q->events.front();
        q->events.pop_front();
        ctx.r[4] = e.source;
        ctx.r[5] = e.data1;
        ctx.r[6] = e.data2;
        ctx.r[7] = e.data3;
        result(CELL_OK);
        return;
    }
    case 131: {  // sys_event_queue_tryreceive(id, event array*, s32 size, s32* number)
        std::lock_guard lock(g_sync);
        auto q = get_object<EventQueue>(arg32(ctx, 0));
        if (!q) { result(CELL_ESRCH); return; }
        uint32_t out = arg32(ctx, 1);
        int32_t count = 0, size = static_cast<int32_t>(ctx.r[5]);
        while (count < size && !q->events.empty()) {
            Event e = q->events.front();
            q->events.pop_front();
            ppu::write64(out + 32 * count, e.source);
            ppu::write64(out + 32 * count + 8, e.data1);
            ppu::write64(out + 32 * count + 16, e.data2);
            ppu::write64(out + 32 * count + 24, e.data3);
            count++;
        }
        ppu::write32(arg32(ctx, 3), static_cast<uint32_t>(count));
        result(CELL_OK);
        return;
    }
    case 133: {  // sys_event_queue_drain(id)
        std::lock_guard lock(g_sync);
        if (auto q = get_object<EventQueue>(arg32(ctx, 0))) q->events.clear();
        result(CELL_OK);
        return;
    }
    case 134: {  // sys_event_port_create(u32* id, s32 type, u64 name)
        auto p = std::make_shared<EventPort>();
        std::lock_guard lock(g_sync);
        uint32_t id = add_object(p);
        p->name = ctx.r[5] ? ctx.r[5] : (uint64_t{0xFFFFFFFF} << 32 | id);
        ppu::write32(arg32(ctx, 0), id);
        result(CELL_OK);
        return;
    }
    case 135: { std::lock_guard lock(g_sync); g_objects.erase(arg32(ctx, 0)); result(CELL_OK); return; }
    case 136: {  // sys_event_port_connect_local(port, queue)
        std::lock_guard lock(g_sync);
        auto p = get_object<EventPort>(arg32(ctx, 0));
        if (!p) { result(CELL_ESRCH); return; }
        p->queue = arg32(ctx, 1);
        result(CELL_OK);
        return;
    }
    case 137: {  // sys_event_port_disconnect(port)
        std::lock_guard lock(g_sync);
        if (auto p = get_object<EventPort>(arg32(ctx, 0))) p->queue = 0;
        result(CELL_OK);
        return;
    }
    case 138: {  // sys_event_port_send(port, d1, d2, d3)
        std::lock_guard lock(g_sync);
        auto p = get_object<EventPort>(arg32(ctx, 0));
        if (!p) { result(CELL_ESRCH); return; }
        auto q = get_object<EventQueue>(p->queue);
        if (!q) { result(0x80010016); return; }  // CELL_ENOTCONN
        q->events.push_back({p->name, ctx.r[4], ctx.r[5], ctx.r[6]});
        q->cv.notify_one();
        result(CELL_OK);
        return;
    }

    // --- Time ---
    case 141: sleep_us(ctx.r[3]); result(CELL_OK); return;  // sys_timer_usleep
    case 142: std::this_thread::sleep_for(std::chrono::seconds(ctx.r[3])); result(CELL_OK); return;           // sys_timer_sleep
    case 144:  // sys_time_get_timezone(s32* timezone, s32* summertime)
        ppu::write32(arg32(ctx, 0), 0);
        ppu::write32(arg32(ctx, 1), 0);
        result(CELL_OK);
        return;
    case 145: {  // sys_time_get_current_time(s64* sec, s64* nsec)
        auto now = std::chrono::system_clock::now().time_since_epoch();
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
        ppu::write64(arg32(ctx, 0), static_cast<uint64_t>(ns / 1000000000));
        ppu::write64(arg32(ctx, 1), static_cast<uint64_t>(ns % 1000000000));
        result(CELL_OK);
        return;
    }
    case 147: ctx.r[3] = 79800000; return;  // sys_time_get_timebase_frequency

    // --- Memory ---
    case 348: case 350: {  // sys_memory_allocate(size, flags, u32* addr) / _from_container(size, cid, flags, u32* addr)
        uint32_t size = arg32(ctx, 0);
        uint32_t flags = n == 348 ? arg32(ctx, 1) : arg32(ctx, 2);
        uint32_t out = n == 348 ? arg32(ctx, 2) : arg32(ctx, 3);
        uint32_t align = (flags & 0x200) ? 0x10000 : 0x100000;  // SYS_MEMORY_PAGE_SIZE_64K : 1M
        uint32_t addr = alloc_user(size, align);
        if (!addr) { result(CELL_ENOMEM); return; }
        ppu::write32(out, addr);
        log("sys_memory_allocate(0x%x) -> 0x%08x", size, addr);
        result(CELL_OK);
        return;
    }
    case 349: result(CELL_OK); return;  // sys_memory_free: memory is not reused yet
    case 352: {  // sys_memory_get_user_memory_size(info*): {u32 total, u32 available}
        uint32_t info = arg32(ctx, 0);
        ppu::write32(info, kUserMemoryTotal);
        ppu::write32(info + 4, kUserMemoryTotal - user_memory_used());
        result(CELL_OK);
        return;
    }
    case 324: case 341: {  // sys_memory_container_create(u32* cid, size)
        std::lock_guard lock(g_sync);
        ppu::write32(arg32(ctx, 0), add_object(std::make_shared<SharedMemory>()));
        result(CELL_OK);
        return;
    }
    case 325: result(CELL_OK); return;  // sys_memory_container_destroy
    case 330: {  // sys_mmapper_allocate_address(size, flags, alignment, u32* addr)
        uint32_t addr = alloc_user(arg32(ctx, 0), std::max<uint32_t>(arg32(ctx, 2), 0x10000));
        if (!addr) { result(CELL_ENOMEM); return; }
        ppu::write32(arg32(ctx, 3), addr);
        result(CELL_OK);
        return;
    }
    case 332: {  // sys_mmapper_allocate_shared_memory(u64 key, size, flags, u32* mem_id)
        auto m = std::make_shared<SharedMemory>();
        m->size = arg32(ctx, 1);
        std::lock_guard lock(g_sync);
        ppu::write32(arg32(ctx, 3), add_object(m));
        result(CELL_OK);
        return;
    }
    case 334: {  // sys_mmapper_map_shared_memory(addr, mem_id, flags)
        std::shared_ptr<SharedMemory> m;
        { std::lock_guard lock(g_sync); m = get_object<SharedMemory>(arg32(ctx, 1)); }
        if (!m) { result(CELL_ESRCH); return; }
        commit(arg32(ctx, 0), m->size);
        result(CELL_OK);
        return;
    }
    case 337: {  // sys_mmapper_search_and_map(start, mem_id, flags, u32* addr)
        std::shared_ptr<SharedMemory> m;
        { std::lock_guard lock(g_sync); m = get_object<SharedMemory>(arg32(ctx, 1)); }
        if (!m) { result(CELL_ESRCH); return; }
        uint32_t addr = alloc_user(m->size, 0x10000);
        if (!addr) { result(CELL_ENOMEM); return; }
        ppu::write32(arg32(ctx, 3), addr);
        result(CELL_OK);
        return;
    }
    case 329: case 331: case 335: result(CELL_OK); return;  // free shared memory / address, unmap

    // --- TTY ---
    case 403: {  // sys_tty_write(ch, buf, len, u32* written)
        uint32_t len = arg32(ctx, 2);
        std::string text(reinterpret_cast<const char*>(ppu::host(arg32(ctx, 1))), len);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
        if (!text.empty()) log("tty: %s", text.c_str());
        if (arg32(ctx, 3)) ppu::write32(arg32(ctx, 3), len);
        result(CELL_OK);
        return;
    }
    }
    unknown(ctx, n);
}

}  // namespace rt
