// SPU threads: the state of one SPU (local store, registers, channels) and the interpreter that runs it.
//
// Registers are kept the way RPCS3 keeps them: the 16 bytes of a quadword in reverse order, so the
// "preferred slot" (big-endian word 0) is u32[3] and element-wise operations work on native integers. The
// local store keeps the big-endian byte order of the hardware; quadword loads and stores reverse the bytes.
//
// Each SPU thread runs on its own host thread. DMA is done at once when the command is written, so every tag
// group is always complete.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace spu {

constexpr uint32_t kLocalStoreSize = 0x40000;

union alignas(16) Reg {
    uint8_t u8[16];
    int8_t s8[16];
    uint16_t u16[8];
    int16_t s16[8];
    uint32_t u32[4];
    int32_t s32[4];
    uint64_t u64[2];
    int64_t s64[2];
    float f[4];
    double d[2];

    static Reg from32(uint32_t v) {  // the same word in every slot
        Reg r;
        r.u32[0] = r.u32[1] = r.u32[2] = r.u32[3] = v;
        return r;
    }
    static Reg from32r(uint32_t v) {  // the word in the preferred slot, zero elsewhere
        Reg r{};
        r.u32[3] = v;
        return r;
    }
};

struct Group;
struct CodeState;  // the dispatcher's view of the local store (spu_recompiled.cpp)

constexpr uint32_t kGranule = 128;  // unit of local store write tracking
constexpr uint32_t kGranules = kLocalStoreSize / kGranule;

// A segment of an SPU image (sys_spu_segment): what to put in the local store when the group starts.
struct Segment {
    int32_t type;  // 1 copy, 2 fill, 4 info
    uint32_t ls, size, addr;
};

// Stop codes of the LV2 SPU thread ABI (stop instruction).
enum : uint32_t {
    kStopYield = 0x100,
    kStopGroupExit = 0x101,
    kStopThreadExit = 0x102,
    kStopReceiveEvent = 0x110,
    kStopTryReceiveEvent = 0x111,
};

struct Thread {
    Group* group = nullptr;
    uint32_t id = 0;     // (index << 24) | group id bits
    uint32_t index = 0;  // position in the group
    std::string name;

    alignas(64) uint8_t ls[kLocalStoreSize];
    Reg gpr[128];
    uint32_t pc = 0;
    uint32_t srr0 = 0;

    // Channels shared with other threads (mailboxes, signals): `lock` and `cv`.
    std::mutex lock;
    std::condition_variable cv;
    std::deque<uint32_t> in_mbox;  // up to 4 entries, written by the PPU and by LV2 for SPU system calls
    bool out_mbox_valid = false;
    uint32_t out_mbox = 0;
    uint32_t signal[2] = {};
    bool signal_valid[2] = {};
    uint64_t snr_config = 0;  // bit n set: signal n ORs new values in instead of replacing them

    // Channels only this thread uses.
    uint32_t event_mask = 0;
    uint32_t events = 0;        // pending events that were not acknowledged
    uint32_t dec_value = 0;     // decrementer: value written, and the time base when it was written
    uint64_t dec_start = 0;
    bool dec_running = false;
    uint32_t tag_mask = 0;
    uint32_t tag_update = 0;
    bool atomic_stat_valid = false;
    uint32_t atomic_stat = 0;
    uint32_t stall_stat = 0;
    struct { uint32_t lsa, eal, eah, size, tag; } mfc = {};
    struct PendingList { bool active; uint32_t cmd, lsa, list, size, eah; } pending_list[32] = {};

    // Lock-line reservation (getllar / putllc).
    uint32_t raddr = 0;
    bool reserved = false;
    alignas(64) uint8_t rdata[128];

    // LV2 bindings.
    uint32_t spup[64] = {};                   // SPU port -> event queue id (sys_spu_thread_connect_event)
    struct { uint32_t num, queue; } spuq[32]; // SPU queue number -> event queue id (sys_spu_thread_bind_queue)
    uint32_t spuq_count = 0;

    // Image and arguments given to sys_spu_thread_initialize.
    uint32_t entry = 0;
    std::vector<Segment> segments;
    uint64_t args[4] = {};

    // Run state.
    std::thread host;
    std::atomic<uint64_t> executed{0};    // instructions run (updated every 64K)
    uint64_t icount = 0;                  // instructions run since `executed` was last updated

    // Recompiled code (spu_recompiled.cpp). code_mark[g] is non-zero when the dispatcher relies on the contents
    // of granule g (compiled code it checked, or code it recorded); a write there sets code_dirty and queues g,
    // and the dispatcher forgets what depended on it before it runs anything else. Other threads that write this
    // local store (the PPU, DMA from another SPU) set foreign_write instead, which makes it forget everything.
    uint8_t code_mark[kGranules] = {};
    bool code_dirty = false;
    std::vector<uint32_t> dirty_granules;
    std::atomic<bool> foreign_write{false};
    uint32_t slice = 0;  // taken branches left in compiled code before it returns to the dispatcher
    struct CodeStateDeleter { void operator()(CodeState* c) const; };
    std::unique_ptr<CodeState, CodeStateDeleter> code;
    std::atomic<int32_t> waiting_on{-1};
    std::atomic<uint64_t> putllc_ok{0}, putllc_fail{0}, getllar_count{0};  // channel being read (or 0x1000 + stop code), -1 when running
    std::atomic<bool> stop{false};  // set to end the thread (group exit, terminate)
    bool exited = false;            // the thread ended (protected by the group lock)
    uint32_t exit_status = 0;

    // Big-endian local store access.
    uint32_t ls32(uint32_t a) const { uint32_t v; std::memcpy(&v, &ls[a & 0x3fffc], 4); return __builtin_bswap32(v); }
    void set_ls32(uint32_t a, uint32_t v) { v = __builtin_bswap32(v); std::memcpy(&ls[a & 0x3fffc], &v, 4); }
    // Quadword access: two byte-swapped 64-bit halves (the register keeps the bytes in reverse order).
    [[gnu::always_inline]] Reg load_qw(uint32_t a) const {
        const uint8_t* p = &ls[a & 0x3fff0];
        uint64_t hi, lo;
        std::memcpy(&hi, p, 8);
        std::memcpy(&lo, p + 8, 8);
        Reg r;
        r.u64[1] = __builtin_bswap64(hi);
        r.u64[0] = __builtin_bswap64(lo);
        return r;
    }
    [[gnu::always_inline]] void store_qw(uint32_t a, const Reg& r) {
        if (code_mark[(a & 0x3fff0) / kGranule]) [[unlikely]] note_ls_write(a & 0x3fff0, 16);
        uint8_t* p = &ls[a & 0x3fff0];
        uint64_t hi = __builtin_bswap64(r.u64[1]), lo = __builtin_bswap64(r.u64[0]);
        std::memcpy(p, &hi, 8);
        std::memcpy(p + 8, &lo, 8);
    }

    // Tells the dispatcher that this thread wrote `size` bytes of its own local store at `a` (wrapping around).
    [[gnu::noinline]] void note_ls_write(uint32_t a, uint32_t size) {
        if (size == 0) return;
        if (size >= kLocalStoreSize) size = kLocalStoreSize;
        uint32_t first = (a & 0x3ffff) / kGranule, n = ((a & (kGranule - 1)) + size + kGranule - 1) / kGranule;
        for (uint32_t i = 0; i < n && i < kGranules; i++) {
            uint32_t g = (first + i) % kGranules;
            if (code_mark[g]) {
                code_mark[g] = 0;
                dirty_granules.push_back(g);
                code_dirty = true;
            }
        }
    }

    // Channel instructions (spu_thread.cpp). read_channel and write_channel return false when the thread
    // must stop instead of continuing.
    bool read_channel(uint32_t ch, uint32_t& value);
    bool write_channel(uint32_t ch, uint32_t value);
    uint32_t channel_count(uint32_t ch);
    // Returns false when the thread ends.
    bool stop_and_signal(uint32_t code);
};

// An SPU thread group (sys_spu_thread_group_create). Its threads start and end together.
struct Group {
    enum State { kNotInitialized, kInitialized, kRunning, kStopped };
    enum : uint32_t { kJoinGroupExit = 1, kJoinAllThreadsExit = 2, kJoinTerminated = 4 };

    uint32_t id = 0;
    std::string name;
    uint32_t max_num = 0;
    int32_t prio = 0;
    int32_t type = 0;
    std::vector<std::unique_ptr<Thread>> threads;  // in initialisation order; thread id bits 24..31

    std::mutex lock;  // everything below
    std::condition_variable cv;
    State state = kNotInitialized;
    uint32_t running = 0;  // threads that did not end yet
    bool terminating = false;
    uint32_t join_cause = 0;
    int32_t exit_status = 0;
    uint32_t run_queue = 0;  // sys_spu_thread_group_connect_event(SYS_SPU_THREAD_GROUP_EVENT_RUN)

    // Ends every thread of the group (group exit or terminate); the first caller decides the cause.
    void stop_all(uint32_t cause, int32_t status);
};

// Runs the thread from `pc` until it stops: compiled code where spu-recomp produced it and the local store still
// holds that code, the interpreter elsewhere (spu_recompiled.cpp).
void run(Thread& t);

// The interpreter (spu_interpreter.cpp): kBlock stops after one taken branch. Returns 1 (kBranch) or 2 (kStop).
template <bool kBlock>
int interpret(Thread& t);

// Runs the thread on the calling host thread until it ends, then tells its group (spu_thread.cpp).
void thread_main(Thread& t);

}  // namespace spu
