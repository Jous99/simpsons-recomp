// SPU channels (rdch, wrch, rchcnt), the MFC (DMA, lock-line atomics, lists) and the LV2 stop codes.
//
// DMA runs when the command is written, so tag groups are always complete. Lock-line atomics compare data
// (like the PPU's lwarx/stwcx. here): putllc succeeds if the 128-byte line still holds what getllar read. The
// write is done 8 bytes at a time with compare-and-swap, so a PPU store that lands in between makes it fail.
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif
#include <thread>

#include <algorithm>
#include <chrono>
#include <cstdio>

#include "runtime.h"
#include "spu.h"

namespace spu {

namespace {

using rt::log;

enum Channel : uint32_t {
    SPU_RdEventStat = 0, SPU_WrEventMask = 1, SPU_WrEventAck = 2, SPU_RdSigNotify1 = 3, SPU_RdSigNotify2 = 4,
    SPU_WrDec = 7, SPU_RdDec = 8, MFC_WrMSSyncReq = 9, SPU_RdEventMask = 11, MFC_RdTagMask = 12,
    SPU_RdMachStat = 13, SPU_WrSRR0 = 14, SPU_RdSRR0 = 15, MFC_LSA = 16, MFC_EAH = 17, MFC_EAL = 18, MFC_Size = 19,
    MFC_TagID = 20, MFC_Cmd = 21, MFC_WrTagMask = 22, MFC_WrTagUpdate = 23, MFC_RdTagStat = 24,
    MFC_RdListStallStat = 25, MFC_WrListStallAck = 26, MFC_RdAtomicStat = 27, SPU_WrOutMbox = 28,
    SPU_RdInMbox = 29, SPU_WrOutIntrMbox = 30, SPU_Set_Bkmk_Tag = 69, SPU_PM_Start_Ev = 70, SPU_PM_Stop_Ev = 71,
};

enum Event : uint32_t {
    kEventLR = 0x400, kEventS1 = 0x200, kEventS2 = 0x100, kEventTM = 0x20, kEventMB = 0x10, kEventSN = 0x2,
};

constexpr uint64_t kUserEventKey = 0xFFFFFFFF53505501ull;  // SYS_SPU_THREAD_EVENT_USER_KEY

// The local stores of the threads of a group appear to each other at 0xF0000000 + spu * 0x100000.
constexpr uint32_t kThreadBase = 0xF0000000, kThreadOffset = 0x100000;

std::mutex g_reservation_lock;  // serialises lock-line atomics between SPU threads

uint64_t load64(const uint8_t* p) { return __atomic_load_n(reinterpret_cast<const uint64_t*>(p), __ATOMIC_SEQ_CST); }

const char* channel_name(uint32_t ch) {
    static char buf[16];
    std::snprintf(buf, sizeof(buf), "ch%u", ch);
    return buf;
}

// Pending events; called with t.lock held.
uint32_t collect_events(Thread& t) {
    if (t.reserved) {
        const uint8_t* line = ppu::host(t.raddr);
        for (int i = 0; i < 16; i++) {
            uint64_t v = load64(line + 8 * i), r;
            std::memcpy(&r, &t.rdata[8 * i], 8);
            if (v != r) {
                t.reserved = false;
                t.events |= kEventLR;
                break;
            }
        }
    }
    if (t.dec_running && static_cast<int64_t>(t.dec_value) - static_cast<int64_t>(ppu::timebase() - t.dec_start) < 0) {
        t.dec_running = false;
        t.events |= kEventTM;
    }
    uint32_t ev = t.events;
    if (t.signal_valid[0]) ev |= kEventS1;
    if (t.signal_valid[1]) ev |= kEventS2;
    if (!t.in_mbox.empty()) ev |= kEventMB;
    if (t.stall_stat) ev |= kEventSN;
    return ev;
}

// Waits on the thread's channels until `ready()`. Returns false if the thread must stop. `poll` wakes up now and
// then for conditions nobody signals (memory changes, the decrementer).
template <class Pred>
bool wait_channel(Thread& t, std::unique_lock<std::mutex>& lock, bool poll, Pred ready) {
    int spins = 0;
    while (!ready()) {
        if (t.stop) return false;
        if (poll && spins < 64) {
            spins++;
            lock.unlock();
            std::this_thread::yield();
            lock.lock();
            continue;
        }
        t.cv.wait_for(lock, std::chrono::milliseconds(poll ? 1 : 20));
    }
    return true;
}

// Host pointer for a DMA to or from `ea`, or nullptr if nothing is mapped there.
uint8_t* dma_target(Thread& t, uint32_t ea, uint32_t size) {
    if (ea >= kThreadBase && ea < kThreadBase + 6 * kThreadOffset) {
        uint32_t spu = (ea - kThreadBase) / kThreadOffset, offset = (ea - kThreadBase) % kThreadOffset;
        if (spu < t.group->threads.size() && offset + size <= kLocalStoreSize)
            return t.group->threads[spu]->ls + offset;
        return nullptr;
    }
    if (ea >= 0xE0000000) return nullptr;
    return ppu::host(ea);
}

void send_signal(Thread& t, uint32_t ea, uint32_t value) {
    if (ea >= kThreadBase && ea < kThreadBase + 6 * kThreadOffset) {
        uint32_t spu = (ea - kThreadBase) / kThreadOffset, offset = (ea - kThreadBase) % kThreadOffset;
        if (spu < t.group->threads.size() && (offset == 0x5400C || offset == 0x5C00C)) {
            Thread& target = *t.group->threads[spu];
            int n = offset == 0x5400C ? 0 : 1;
            {
                std::lock_guard lock(target.lock);
                if ((target.snr_config >> n) & 1 && target.signal_valid[n]) target.signal[n] |= value;
                else target.signal[n] = value;
                target.signal_valid[n] = true;
            }
            target.cv.notify_all();
            return;
        }
    }
    log("sndsig to 0x%08x (value 0x%x) is not supported", ea, value);
}

bool dma(Thread& t, bool get, uint32_t lsa, uint32_t ea, uint32_t size) {
    if (!size) return true;
    uint8_t* mem = dma_target(t, ea, size);
    if (!mem) {
        log("DMA %s of 0x%x bytes at 0x%08x (LS 0x%05x): nothing mapped there", get ? "get" : "put", size, ea, lsa);
        return false;
    }
    lsa &= 0x3ffff;
    if (!get && ea >= kThreadBase && ea < kThreadBase + 6 * kThreadOffset) {
        // A put into an SPU's local store: tell its dispatcher (this thread's own works the same way).
        uint32_t spu = (ea - kThreadBase) / kThreadOffset;
        if (spu < t.group->threads.size()) t.group->threads[spu]->foreign_write = true;
    }
    // The local store wraps around.
    while (size) {
        uint32_t chunk = std::min(size, kLocalStoreSize - lsa);
        if (get) t.note_ls_write(lsa, chunk);
        if (get) std::memcpy(&t.ls[lsa], mem, chunk);
        else std::memcpy(mem, &t.ls[lsa], chunk);
        mem += chunk;
        size -= chunk;
        lsa = (lsa + chunk) & 0x3ffff;
    }
    return true;
}

// Runs a DMA list from element `list` (LS address) until it ends or reaches an element with the stall-and-notify
// bit, which stops it until the program acknowledges the stall.
bool run_list(Thread& t, Thread::PendingList& l, uint32_t tag) {
    bool get = (l.cmd & 0xF0) == 0x40;
    while (l.size >= 8) {
        uint32_t word0 = t.ls32(l.list), eal = t.ls32(l.list + 4);
        uint32_t ts = word0 & 0x7FFF;
        bool stall = word0 & 0x80000000;
        if (!dma(t, get, (l.lsa & 0x3fff0) | (ts < 16 ? (eal & 0xf) : 0), eal, ts)) return false;
        l.lsa = (l.lsa + ((ts + 15) & ~15u)) & 0x3ffff;
        l.list = (l.list + 8) & 0x3fff8;
        l.size -= 8;
        if (stall) {
            l.active = l.size >= 8;
            std::lock_guard lock(t.lock);
            t.stall_stat |= 1u << tag;
            return true;
        }
    }
    l.active = false;
    return true;
}

bool getllar(Thread& t, uint32_t lsa, uint32_t ea) {
    uint32_t line = ea & ~127u;
    {
        std::lock_guard lock(g_reservation_lock);
        const uint8_t* p = ppu::host(line);
        for (int i = 0; i < 16; i++) {
            uint64_t v = load64(p + 8 * i);
            std::memcpy(&t.rdata[8 * i], &v, 8);
        }
    }
    t.note_ls_write(lsa & 0x3ff80, 128);
    std::memcpy(&t.ls[lsa & 0x3ff80], t.rdata, 128);
    t.getllar_count++;
    std::lock_guard lock(t.lock);
    t.raddr = line;
    t.reserved = true;
    t.atomic_stat = 4;  // MFC_GETLLAR_SUCCESS
    t.atomic_stat_valid = true;
    return true;
}

// Writes the line 8 bytes at a time; each part must still hold `expect`. On a mismatch the parts already written
// are put back and the result is false.
bool write_line(uint8_t* p, const uint8_t* expect, const uint8_t* data, bool conditional) {
    int done = 0;
    for (; done < 16; done++) {
        uint64_t want, value;
        std::memcpy(&want, expect + 8 * done, 8);
        std::memcpy(&value, data + 8 * done, 8);
        auto* word = reinterpret_cast<uint64_t*>(p + 8 * done);
        if (!conditional) {
            __atomic_store_n(word, value, __ATOMIC_SEQ_CST);
            continue;
        }
        if (want == value) {
            if (load64(p + 8 * done) != want) break;
            continue;
        }
        if (!__atomic_compare_exchange_n(word, &want, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) break;
    }
    if (done == 16) return true;
    for (int i = 0; i < done; i++) {
        uint64_t want, value;
        std::memcpy(&want, expect + 8 * i, 8);
        std::memcpy(&value, data + 8 * i, 8);
        if (want != value)
            __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(p + 8 * i), &value, want, false, __ATOMIC_SEQ_CST,
                                        __ATOMIC_SEQ_CST);
    }
    return false;
}

bool putllc(Thread& t, uint32_t lsa, uint32_t ea) {
    uint32_t line = ea & ~127u;
    bool ok = false;
    {
        std::unique_lock own(t.lock);
        bool reserved = t.reserved && t.raddr == line;
        t.reserved = false;
        own.unlock();
        if (reserved) {
            std::lock_guard lock(g_reservation_lock);
            ok = write_line(ppu::host(line), t.rdata, &t.ls[lsa & 0x3ff80], true);
        }
    }
    std::lock_guard lock(t.lock);
    (ok ? t.putllc_ok : t.putllc_fail)++;
    t.atomic_stat = ok ? 0 : 1;  // MFC_PUTLLC_SUCCESS / FAILURE
    t.atomic_stat_valid = true;
    return true;
}

bool putlluc(Thread& t, uint32_t lsa, uint32_t ea, bool queued) {
    uint32_t line = ea & ~127u;
    {
        std::lock_guard lock(g_reservation_lock);
        write_line(ppu::host(line), nullptr, &t.ls[lsa & 0x3ff80], false);
    }
    std::lock_guard lock(t.lock);
    if (t.reserved && t.raddr == line) {
        t.reserved = false;
        t.events |= kEventLR;
    }
    if (!queued) {
        t.atomic_stat = 2;  // MFC_PUTLLUC_SUCCESS
        t.atomic_stat_valid = true;
    }
    return true;
}

bool mfc_command(Thread& t, uint32_t cmd) {
    uint32_t lsa = t.mfc.lsa, ea = t.mfc.eal, size = t.mfc.size, tag = t.mfc.tag & 31;
    switch (cmd) {
    case 0x20: case 0x21: case 0x22: case 0x28: case 0x29: case 0x2A: case 0x30: case 0x31: case 0x32:  // put
        return dma(t, false, lsa, ea, size);
    case 0x40: case 0x41: case 0x42: case 0x48: case 0x49: case 0x4A:  // get
        return dma(t, true, lsa, ea, size);
    case 0x24: case 0x25: case 0x26: case 0x34: case 0x35: case 0x36:  // put list
    case 0x44: case 0x45: case 0x46: {                                 // get list
        auto& l = t.pending_list[tag];
        if (l.active) log("DMA list on tag %u while another one is stalled", tag);
        l = {true, cmd, lsa, ea & 0x3fff8, size & 0x7fff8, t.mfc.eah};
        return run_list(t, l, tag);
    }
    case 0xD0: return getllar(t, lsa, ea);
    case 0xB4: return putllc(t, lsa, ea);
    case 0xB0: return putlluc(t, lsa, ea, false);
    case 0xB8: return putlluc(t, lsa, ea, true);
    case 0xA0: case 0xA1: case 0xA2:  // sndsig: the value is the word at the LS address
        send_signal(t, ea, t.ls32(lsa & 0x3fffc));
        return true;
    case 0xC0: case 0xC8: case 0xCC:  // barrier, eieio, sync
        return true;
    }
    log("MFC command 0x%x is not supported (lsa 0x%x, ea 0x%x, size 0x%x)", cmd, lsa, ea, size);
    return false;
}

uint32_t pending_tags(const Thread& t) {
    uint32_t mask = 0;
    for (uint32_t i = 0; i < 32; i++)
        if (t.pending_list[i].active) mask |= 1u << i;
    return mask;
}

// SPU_WrOutIntrMbox for an LV2 SPU thread: the value encodes a system call (send or throw an event, set an event
// flag bit); its argument is in the outbound mailbox and the result goes to the inbound mailbox.
bool out_intr_mbox(Thread& t, uint32_t value) {
    uint32_t code = value >> 24, data;
    {
        std::lock_guard lock(t.lock);
        if (!t.out_mbox_valid) {
            log("SPU_WrOutIntrMbox(0x%x): the outbound mailbox is empty", value);
            return false;
        }
        data = t.out_mbox;
        t.out_mbox_valid = false;
    }
    bool reply = true;
    uint32_t res;
    if (code < 128) {  // sys_spu_thread_send_event (0..63) / throw_event (64..127)
        uint32_t port = code & 63;
        uint32_t queue;
        {
            std::lock_guard lock(t.group->lock);
            queue = t.spup[port];
        }
        res = queue ? rt::event_queue_send(queue, kUserEventKey, t.id, (uint64_t{port} << 32) | (value & 0xFFFFFF),
                                           data)
                    : rt::CELL_ENOTCONN;
        if (res) res = rt::CELL_ENOTCONN;
        reply = code < 64;
    } else if (code == 128 || code == 192) {  // sys_event_flag_set_bit (impatient: no reply)
        res = rt::event_flag_set(data, 1ull << (value & 63));
        reply = code == 128;
    } else {
        log("SPU_WrOutIntrMbox: unknown value 0x%x (mailbox 0x%x)", value, data);
        return false;
    }
    if (reply) {
        std::lock_guard lock(t.lock);
        t.in_mbox.clear();
        t.in_mbox.push_back(res);
    }
    return true;
}

}  // namespace

bool Thread::read_channel(uint32_t ch, uint32_t& value) {
    std::unique_lock l(lock);
    switch (ch) {
    case SPU_RdEventStat: {
        uint32_t ev = 0;
        if (!wait_channel(*this, l, true, [&] { return (ev = collect_events(*this) & event_mask) != 0; })) return false;
        value = ev;
        return true;
    }
    case SPU_RdSigNotify1: case SPU_RdSigNotify2: {
        int n = ch == SPU_RdSigNotify1 ? 0 : 1;
        if (!wait_channel(*this, l, false, [&] { return signal_valid[n]; })) return false;
        value = signal[n];
        signal_valid[n] = false;
        signal[n] = 0;
        return true;
    }
    case SPU_RdDec: value = dec_value - static_cast<uint32_t>(ppu::timebase() - dec_start); return true;
    case SPU_RdEventMask: value = event_mask; return true;
    case MFC_RdTagMask: value = tag_mask; return true;
    case SPU_RdMachStat: value = 0; return true;
    case SPU_RdSRR0: value = srr0; return true;
    case MFC_RdTagStat: {
        uint32_t done = tag_mask & ~pending_tags(*this);
        if (tag_update == 2 && done != tag_mask)
            log("MFC_RdTagStat: waiting for all of 0x%x but tags 0x%x are stalled lists", tag_mask, pending_tags(*this));
        value = done;
        return true;
    }
    case MFC_RdListStallStat:
        if (!wait_channel(*this, l, false, [&] { return stall_stat != 0; })) return false;
        value = stall_stat;
        stall_stat = 0;
        return true;
    case MFC_RdAtomicStat:
        value = atomic_stat;
        atomic_stat_valid = false;
        return true;
    case SPU_RdInMbox:
        if (!wait_channel(*this, l, false, [&] { return !in_mbox.empty(); })) return false;
        value = in_mbox.front();
        in_mbox.pop_front();
        return true;
    }
    log("rdch %s is not supported", channel_name(ch));
    value = 0;
    return true;
}

bool Thread::write_channel(uint32_t ch, uint32_t value) {
    switch (ch) {
    case SPU_WrEventMask: { std::lock_guard l(lock); event_mask = value; return true; }
    case SPU_WrEventAck: { std::lock_guard l(lock); events &= ~value; return true; }
    case SPU_WrDec: {
        std::lock_guard l(lock);
        dec_value = value;
        dec_start = ppu::timebase();
        dec_running = true;
        events &= ~kEventTM;
        return true;
    }
    case MFC_WrMSSyncReq: return true;
    case SPU_WrSRR0: srr0 = value & 0x3fffc; return true;
    case MFC_LSA: mfc.lsa = value; return true;
    case MFC_EAH: mfc.eah = value; return true;
    case MFC_EAL: mfc.eal = value; return true;
    case MFC_Size: mfc.size = value & 0xffff; return true;
    case MFC_TagID: mfc.tag = value & 0x1f; return true;
    case MFC_Cmd: return mfc_command(*this, value & 0xff);
    case MFC_WrTagMask: tag_mask = value; return true;
    case MFC_WrTagUpdate: tag_update = value; return true;
    case MFC_WrListStallAck: {
        uint32_t tag = value & 31;
        {
            std::lock_guard l(lock);
            stall_stat &= ~(1u << tag);
        }
        if (pending_list[tag].active) return run_list(*this, pending_list[tag], tag);
        return true;
    }
    case SPU_WrOutMbox: {
        std::lock_guard l(lock);
        if (out_mbox_valid) log("SPU_WrOutMbox(0x%x): the mailbox was full (0x%x)", value, out_mbox);
        out_mbox = value;
        out_mbox_valid = true;
        return true;
    }
    case SPU_WrOutIntrMbox: return out_intr_mbox(*this, value);
    case SPU_Set_Bkmk_Tag: case SPU_PM_Start_Ev: case SPU_PM_Stop_Ev: return true;
    }
    log("wrch %s (0x%x) is not supported", channel_name(ch), value);
    return true;
}

uint32_t Thread::channel_count(uint32_t ch) {
    std::lock_guard l(lock);
    switch (ch) {
    case SPU_RdEventStat: return (collect_events(*this) & event_mask) ? 1 : 0;
    case SPU_RdSigNotify1: return signal_valid[0] ? 1 : 0;
    case SPU_RdSigNotify2: return signal_valid[1] ? 1 : 0;
    case MFC_Cmd: return 16;
    case MFC_RdListStallStat: return stall_stat ? 1 : 0;
    case MFC_RdAtomicStat: return atomic_stat_valid ? 1 : 0;
    case SPU_WrOutMbox: return out_mbox_valid ? 0 : 1;
    case SPU_RdInMbox: return static_cast<uint32_t>(in_mbox.size());
    }
    return 1;
}

bool Thread::stop_and_signal(uint32_t code) {
    auto take_out_mbox = [&](uint32_t& v) {
        std::lock_guard l(lock);
        v = out_mbox;
        bool ok = out_mbox_valid;
        out_mbox_valid = false;
        return ok;
    };
    switch (code) {
    case 0x001:
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return true;
    case kStopYield:
        std::this_thread::yield();
        return true;
    case kStopReceiveEvent: case kStopTryReceiveEvent: {
        uint32_t num = 0;
        if (!take_out_mbox(num)) log("sys_spu_thread_receive_event: the outbound mailbox is empty");
        uint32_t queue = 0;
        {
            std::lock_guard l(group->lock);
            for (uint32_t i = 0; i < spuq_count; i++)
                if (spuq[i].num == num) queue = spuq[i].queue;
        }
        rt::QueueEvent e{};
        uint32_t res = queue ? rt::event_queue_receive(queue, e, &stop, code == kStopReceiveEvent) : rt::CELL_EINVAL;
        if (res == rt::CELL_ECANCELED) return false;
        if (res == rt::CELL_ESRCH) res = rt::CELL_EINVAL;
        std::lock_guard l(lock);
        in_mbox.clear();
        in_mbox.push_back(res);
        if (res == rt::CELL_OK) {
            in_mbox.push_back(static_cast<uint32_t>(e.data1));
            in_mbox.push_back(static_cast<uint32_t>(e.data2));
            in_mbox.push_back(static_cast<uint32_t>(e.data3));
        }
        return true;
    }
    case kStopGroupExit: {
        uint32_t status = 0;
        take_out_mbox(status);
        log("sys_spu_thread_group_exit(%d)", static_cast<int32_t>(status));
        group->stop_all(Group::kJoinGroupExit, static_cast<int32_t>(status));
        return false;
    }
    case kStopThreadExit: {
        uint32_t status = 0;
        take_out_mbox(status);
        std::lock_guard l(group->lock);
        exit_status = status;
        return false;
    }
    }
    log("stop 0x%x at 0x%05x is not an LV2 stop code: the thread ends", code, pc);
    std::lock_guard l(group->lock);
    exit_status = code;
    return false;
}

void Group::stop_all(uint32_t cause, int32_t status) {
    std::lock_guard l(lock);
    if (terminating) return;
    terminating = true;
    join_cause = cause;
    exit_status = status;
    for (auto& t : threads) {
        t->stop = true;
        std::lock_guard tl(t->lock);
        t->cv.notify_all();
    }
}

void thread_main(Thread& t) {
    rt::set_host_thread_name(t.group->name + "/" + t.name);
    rt::profile_set_guest_pc(&t.pc);
    auto cpu_seconds = [] {
#ifdef _WIN32
        FILETIME created, exited, kernel, user;
        if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0.0;
        return ((uint64_t{user.dwHighDateTime} << 32 | user.dwLowDateTime) +
                (uint64_t{kernel.dwHighDateTime} << 32 | kernel.dwLowDateTime)) * 1e-7;
#else
        timespec ts{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
    };
    double cpu_start = cpu_seconds();
    run(t);
    // The CPU time makes a benchmark of threads that always run the same code (the video decoder's).
    log("SPU thread 0x%x ends at 0x%05x (status 0x%x, %llu instructions, %.2f s of CPU)", t.id, t.pc, t.exit_status,
        static_cast<unsigned long long>(t.executed.load()), cpu_seconds() - cpu_start);
    std::lock_guard l(t.group->lock);
    t.exited = true;
    if (--t.group->running == 0) {
        if (!t.group->terminating) t.group->join_cause = Group::kJoinAllThreadsExit;
        t.group->state = Group::kStopped;
        t.group->cv.notify_all();
    }
}

}  // namespace spu
