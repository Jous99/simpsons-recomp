// LV2 SPU thread groups: the system calls that create, start and join SPU threads, bind them to event queues
// and talk to them (mailboxes, signals, local store), plus sys_spu_image_import from sysPrxForUser.
//
// Thread ids follow LV2: bits 0..23 are the group id, bits 24..31 the thread's position in the group.
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>

#include "hle.h"
#include "runtime.h"
#include "spu.h"

namespace rt {

namespace {

using spu::Group;
using spu::Thread;

constexpr uint32_t kSegmentCopy = 1, kSegmentFill = 2, kSegmentInfo = 4;
constexpr uint64_t kGroupRunKey = 0xFFFFFFFF53505500ull;  // SYS_SPU_THREAD_GROUP_EVENT_RUN_KEY
constexpr uint32_t kSegmentSize = 0x18;                    // sizeof(sys_spu_segment)

std::mutex g_groups_lock;
std::map<uint32_t, std::shared_ptr<Group>> g_groups;  // by id & 0xFFFFFF
uint32_t g_next_group = 0x04000100;

std::shared_ptr<Group> find_group(uint32_t id) {
    std::lock_guard lock(g_groups_lock);
    auto it = g_groups.find(id & 0xFFFFFF);
    return it == g_groups.end() ? nullptr : it->second;
}

// The thread and its group (the group keeps the thread alive).
std::pair<Thread*, std::shared_ptr<Group>> find_thread(uint32_t id) {
    auto group = find_group(id);
    if (!group) return {nullptr, nullptr};
    std::lock_guard lock(group->lock);
    uint32_t index = id >> 24;
    if (index >= group->threads.size()) return {nullptr, nullptr};
    return {group->threads[index].get(), group};
}

void join_host_threads(Group& g) {
    for (auto& t : g.threads)
        if (t->host.joinable()) t->host.join();
}

void deploy(Thread& t) {
    t.foreign_write = true;  // the dispatcher forgets what it knew about the old contents
    std::memset(t.ls, 0, sizeof(t.ls));
    for (const auto& seg : t.segments) {
        if (seg.type == kSegmentCopy) {
            std::memcpy(&t.ls[seg.ls], ppu::host(seg.addr), seg.size);
        } else if (seg.type == kSegmentFill) {
            for (uint32_t i = 0; i + 4 <= seg.size; i += 4) t.set_ls32(seg.ls + i, seg.addr);
        }
    }
}

void reset(Thread& t) {
    std::memset(t.gpr, 0, sizeof(t.gpr));
    for (int i = 0; i < 4; i++) t.gpr[3 + i].u64[1] = t.args[i];
    t.pc = t.entry;
    t.srr0 = 0;
    std::lock_guard lock(t.lock);
    t.in_mbox.clear();
    t.out_mbox_valid = false;
    t.signal_valid[0] = t.signal_valid[1] = false;
    t.event_mask = t.events = 0;
    t.dec_running = false;
    t.tag_mask = t.tag_update = 0;
    t.atomic_stat_valid = false;
    t.stall_stat = 0;
    for (auto& l : t.pending_list) l.active = false;
    t.reserved = false;
    t.stop = false;
    t.exited = false;
    t.exit_status = 0;
}

uint32_t group_create(uint32_t out_id, uint32_t num, int32_t prio, uint32_t attr) {
    if (!num || num > 6) return CELL_EINVAL;
    auto g = std::make_shared<Group>();
    g->max_num = num;
    g->prio = prio;
    if (attr) {
        g->name = guest_string(ppu::read32(attr + 4), ppu::read32(attr));
        g->type = static_cast<int32_t>(ppu::read32(attr + 8));
    }
    {
        std::lock_guard lock(g_groups_lock);
        g->id = g_next_group++;
        g_groups[g->id & 0xFFFFFF] = g;
    }
    ppu::write32(out_id, g->id);
    log("sys_spu_thread_group_create(\"%s\", num=%u, prio=%d, type=0x%x) -> 0x%x", g->name.c_str(), num, prio,
        g->type, g->id);
    return CELL_OK;
}

uint32_t thread_initialize(uint32_t out_id, uint32_t group_id, uint32_t spu_num, uint32_t img, uint32_t attr,
                           uint32_t arg) {
    auto g = find_group(group_id);
    if (!g) return CELL_ESRCH;
    if (!img || !attr || !arg) return 0x8001000D;  // CELL_EFAULT
    auto t = std::make_unique<Thread>();
    t->group = g.get();
    t->name = guest_string(ppu::read32(attr), ppu::read32(attr + 4));
    t->entry = ppu::read32(img + 4);
    uint32_t segs = ppu::read32(img + 8);
    int32_t nsegs = static_cast<int32_t>(ppu::read32(img + 12));
    if (nsegs <= 0 || nsegs > 0x20) return CELL_EINVAL;
    for (int32_t i = 0; i < nsegs; i++) {
        uint32_t s = segs + kSegmentSize * i;
        spu::Segment seg{static_cast<int32_t>(ppu::read32(s)), ppu::read32(s + 4), ppu::read32(s + 8),
                         ppu::read32(s + 16)};
        if (seg.type != kSegmentInfo && (seg.ls >= spu::kLocalStoreSize || seg.size > spu::kLocalStoreSize - seg.ls))
            return CELL_EINVAL;
        t->segments.push_back(seg);
    }
    for (int i = 0; i < 4; i++) t->args[i] = ppu::read64(arg + 8 * i);

    std::lock_guard lock(g->lock);
    if (g->state != Group::kNotInitialized) return CELL_EBUSY;
    t->index = static_cast<uint32_t>(g->threads.size());
    t->id = (t->index << 24) | (g->id & 0xFFFFFF);
    log("sys_spu_thread_initialize(group 0x%x \"%s\", spu %u, thread \"%s\") -> 0x%x: entry 0x%05x, %d segments, "
        "args 0x%llx 0x%llx 0x%llx 0x%llx",
        g->id, g->name.c_str(), spu_num, t->name.c_str(), t->id, t->entry, nsegs,
        static_cast<unsigned long long>(t->args[0]), static_cast<unsigned long long>(t->args[1]),
        static_cast<unsigned long long>(t->args[2]), static_cast<unsigned long long>(t->args[3]));
    ppu::write32(out_id, t->id);
    g->threads.push_back(std::move(t));
    if (g->threads.size() == g->max_num) g->state = Group::kInitialized;
    return CELL_OK;
}

uint32_t group_start(uint32_t id) {
    auto g = find_group(id);
    if (!g) return CELL_ESRCH;
    uint32_t run_queue;
    {
        std::lock_guard lock(g->lock);
        if (g->state != Group::kInitialized) return CELL_ESTAT;
        join_host_threads(*g);
        g->state = Group::kRunning;
        g->running = static_cast<uint32_t>(g->threads.size());
        g->terminating = false;
        g->join_cause = 0;
        g->exit_status = 0;
        run_queue = g->run_queue;
        for (auto& t : g->threads) {
            deploy(*t);
            reset(*t);
        }
        for (auto& t : g->threads) {
            Thread* raw = t.get();
            t->host = std::thread([raw] { spu::thread_main(*raw); });
        }
    }
    log("sys_spu_thread_group_start(0x%x \"%s\"): %zu threads", g->id, g->name.c_str(), g->threads.size());
    if (run_queue) event_queue_send(run_queue, kGroupRunKey, g->id, 0, 0);
    return CELL_OK;
}

uint32_t group_join(uint32_t id, uint32_t cause_out, uint32_t status_out) {
    auto g = find_group(id);
    if (!g) return CELL_ESRCH;
    std::unique_lock lock(g->lock);
    if (g->state == Group::kNotInitialized) return CELL_ESTAT;
    g->cv.wait(lock, [&] { return g->state != Group::kRunning; });
    join_host_threads(*g);
    if (cause_out) ppu::write32(cause_out, g->join_cause);
    if (status_out) ppu::write32(status_out, static_cast<uint32_t>(g->exit_status));
    // A group that ended can be started again.
    g->state = Group::kInitialized;
    log("sys_spu_thread_group_join(0x%x \"%s\"): cause %u, status 0x%x", g->id, g->name.c_str(), g->join_cause,
        g->exit_status);
    return CELL_OK;
}

uint32_t group_terminate(uint32_t id, int32_t value) {
    auto g = find_group(id);
    if (!g) return CELL_ESRCH;
    {
        std::lock_guard lock(g->lock);
        if (g->state != Group::kRunning) return CELL_ESTAT;
    }
    log("sys_spu_thread_group_terminate(0x%x \"%s\", %d)", g->id, g->name.c_str(), value);
    g->stop_all(Group::kJoinTerminated, value);
    return CELL_OK;
}

uint32_t group_destroy(uint32_t id) {
    auto g = find_group(id);
    if (!g) return CELL_ESRCH;
    {
        std::lock_guard lock(g->lock);
        if (g->state == Group::kRunning) return CELL_EBUSY;
        join_host_threads(*g);
    }
    std::lock_guard lock(g_groups_lock);
    g_groups.erase(id & 0xFFFFFF);
    return CELL_OK;
}

uint32_t connect_event_all_threads(uint32_t id, uint32_t queue, uint64_t req, uint32_t spup_out) {
    auto g = find_group(id);
    if (!g) return CELL_ESRCH;
    if (!req) return CELL_EINVAL;
    std::lock_guard lock(g->lock);
    for (uint32_t port = 0; port < 64; port++) {
        if (!(req & (1ull << port))) continue;
        bool free = true;
        for (auto& t : g->threads) free = free && !t->spup[port];
        if (!free) continue;
        for (auto& t : g->threads) t->spup[port] = queue;
        ppu::write8(spup_out, static_cast<uint8_t>(port));
        return CELL_OK;
    }
    return 0x80010022;  // CELL_EISCONN
}

void sys_spu_image_import(ppu::Context& ctx) {
    // sys_spu_image_import(sys_spu_image* img, u32 src, u32 type): builds the segment list of an SPU ELF in memory.
    uint32_t img = arg32(ctx, 0), src = arg32(ctx, 1), type = arg32(ctx, 2);
    if (ppu::read32(src) != 0x7F454C46 || ppu::read8(src + 4) != 1 || ppu::read16(src + 0x12) != 0x17) {
        log("sys_spu_image_import(0x%x): not a 32-bit SPU ELF", src);
        ctx.r[3] = CELL_ENOEXEC;
        return;
    }
    uint32_t entry = ppu::read32(src + 0x18), phoff = ppu::read32(src + 0x1C);
    uint32_t phentsize = ppu::read16(src + 0x2A), phnum = ppu::read16(src + 0x2C);
    std::vector<spu::Segment> segs;
    for (uint32_t i = 0; i < phnum; i++) {
        uint32_t ph = src + phoff + phentsize * i;
        uint32_t p_type = ppu::read32(ph), offset = ppu::read32(ph + 4), vaddr = ppu::read32(ph + 8);
        uint32_t filesz = ppu::read32(ph + 16), memsz = ppu::read32(ph + 20);
        if (p_type == 1) {
            if (filesz) segs.push_back({kSegmentCopy, vaddr, filesz, src + offset});
            if (memsz > filesz) segs.push_back({kSegmentFill, vaddr + filesz, memsz - filesz, 0});
        } else if (p_type == 4) {
            segs.push_back({kSegmentInfo, 0, 0x20, src + offset + 0x14});
        } else {
            ctx.r[3] = CELL_ENOEXEC;
            return;
        }
    }
    uint32_t table = alloc_system(static_cast<uint32_t>(segs.size()) * kSegmentSize, 16);
    for (size_t i = 0; i < segs.size(); i++) {
        uint32_t s = table + kSegmentSize * static_cast<uint32_t>(i);
        ppu::write32(s, static_cast<uint32_t>(segs[i].type));
        ppu::write32(s + 4, segs[i].ls);
        ppu::write32(s + 8, segs[i].size);
        ppu::write32(s + 12, 0);
        ppu::write64(s + 16, uint64_t{segs[i].addr} << 32);  // u32 addr in the first half of the u64 slot
    }
    ppu::write32(img, 0);  // SYS_SPU_IMAGE_TYPE_USER
    ppu::write32(img + 4, entry);
    ppu::write32(img + 8, table);
    ppu::write32(img + 12, static_cast<uint32_t>(segs.size()));
    log("sys_spu_image_import(src=0x%x, type=%u): entry 0x%05x, %zu segments", src, type, entry, segs.size());
    ctx.r[3] = CELL_OK;
}

}  // namespace

bool spu_syscall(ppu::Context& ctx, uint64_t n) {
    auto result = [&](uint32_t v) { ctx.r[3] = v; };
    switch (n) {
    case 169:  // sys_spu_initialize(max_usable_spu, max_raw_spu)
        result(CELL_OK);
        return true;
    case 170:  // sys_spu_thread_group_create(u32* id, num, prio, attr*)
        result(group_create(arg32(ctx, 0), arg32(ctx, 1), static_cast<int32_t>(ctx.r[5]), arg32(ctx, 3)));
        return true;
    case 171: result(group_destroy(arg32(ctx, 0))); return true;
    case 172:  // sys_spu_thread_initialize(u32* thread, group, spu_num, img*, attr*, arg*)
        result(thread_initialize(arg32(ctx, 0), arg32(ctx, 1), arg32(ctx, 2), arg32(ctx, 3), arg32(ctx, 4),
                                 arg32(ctx, 5)));
        return true;
    case 173: result(group_start(arg32(ctx, 0))); return true;
    case 174: case 175: case 176:  // suspend, resume, yield
        log("sys_spu_thread_group syscall %llu (0x%x) is not supported: ignored", static_cast<unsigned long long>(n),
            arg32(ctx, 0));
        result(CELL_OK);
        return true;
    case 177: result(group_terminate(arg32(ctx, 0), static_cast<int32_t>(ctx.r[4]))); return true;
    case 178: result(group_join(arg32(ctx, 0), arg32(ctx, 1), arg32(ctx, 2))); return true;
    case 179: result(find_group(arg32(ctx, 0)) ? CELL_OK : CELL_ESRCH); return true;  // set_priority
    case 180: {  // sys_spu_thread_group_get_priority(id, s32* prio)
        auto g = find_group(arg32(ctx, 0));
        if (!g) { result(CELL_ESRCH); return true; }
        ppu::write32(arg32(ctx, 1), static_cast<uint32_t>(g->prio));
        result(CELL_OK);
        return true;
    }
    case 165: {  // sys_spu_thread_get_exit_status(id, s32* status)
        auto [t, g] = find_thread(arg32(ctx, 0));
        if (!t) { result(CELL_ESRCH); return true; }
        std::lock_guard lock(g->lock);
        if (!t->exited) { result(CELL_ESTAT); return true; }
        ppu::write32(arg32(ctx, 1), t->exit_status);
        result(CELL_OK);
        return true;
    }
    case 166: {  // sys_spu_thread_set_argument(id, arg*)
        auto [t, g] = find_thread(arg32(ctx, 0));
        if (!t) { result(CELL_ESRCH); return true; }
        for (int i = 0; i < 4; i++) t->args[i] = ppu::read64(arg32(ctx, 1) + 8 * i);
        result(CELL_OK);
        return true;
    }
    case 181: case 182: {  // sys_spu_thread_write_ls(id, lsa, u64 value, type), read_ls(id, lsa, u64* value, type)
        auto [t, g] = find_thread(arg32(ctx, 0));
        if (!t) { result(CELL_ESRCH); return true; }
        uint32_t lsa = arg32(ctx, 1), type = arg32(ctx, 3);
        if ((type != 1 && type != 2 && type != 4 && type != 8) || lsa % type || lsa >= spu::kLocalStoreSize) {
            result(CELL_EINVAL);
            return true;
        }
        if (n == 181) {
            t->foreign_write = true;
            uint64_t v = ctx.r[5];
            for (uint32_t i = 0; i < type; i++) t->ls[lsa + i] = static_cast<uint8_t>(v >> (8 * (type - 1 - i)));
        } else {
            uint64_t v = 0;
            for (uint32_t i = 0; i < type; i++) v = v << 8 | t->ls[lsa + i];
            ppu::write64(arg32(ctx, 2), v);
        }
        result(CELL_OK);
        return true;
    }
    case 184: {  // sys_spu_thread_write_snr(id, number, value)
        auto [t, g] = find_thread(arg32(ctx, 0));
        uint32_t number = arg32(ctx, 1), value = arg32(ctx, 2);
        if (!t) { result(CELL_ESRCH); return true; }
        if (number > 1) { result(CELL_EINVAL); return true; }
        {
            std::lock_guard lock(t->lock);
            if ((t->snr_config >> number) & 1 && t->signal_valid[number]) t->signal[number] |= value;
            else t->signal[number] = value;
            t->signal_valid[number] = true;
        }
        t->cv.notify_all();
        result(CELL_OK);
        return true;
    }
    case 185: case 186: {  // sys_spu_thread_group_connect_event(id, eq, et), disconnect_event(id, et)
        auto g = find_group(arg32(ctx, 0));
        if (!g) { result(CELL_ESRCH); return true; }
        uint32_t et = n == 185 ? arg32(ctx, 2) : arg32(ctx, 1);
        if (et == 1) {
            std::lock_guard lock(g->lock);
            g->run_queue = n == 185 ? arg32(ctx, 1) : 0;
        } else {
            log("sys_spu_thread_group_connect_event: event type %u is not supported", et);
        }
        result(CELL_OK);
        return true;
    }
    case 187: case 188: {  // sys_spu_thread_set_spu_cfg(id, u64 value), get_spu_cfg(id, u64* value)
        auto [t, g] = find_thread(arg32(ctx, 0));
        if (!t) { result(CELL_ESRCH); return true; }
        std::lock_guard lock(t->lock);
        if (n == 187) {
            if (ctx.r[4] > 3) { result(CELL_EINVAL); return true; }
            t->snr_config = ctx.r[4];
        } else {
            ppu::write64(arg32(ctx, 1), t->snr_config);
        }
        result(CELL_OK);
        return true;
    }
    case 190: {  // sys_spu_thread_write_spu_mb(id, value)
        auto [t, g] = find_thread(arg32(ctx, 0));
        if (!t) { result(CELL_ESRCH); return true; }
        {
            std::lock_guard lock(t->lock);
            if (t->in_mbox.size() >= 4) t->in_mbox.back() = arg32(ctx, 1);
            else t->in_mbox.push_back(arg32(ctx, 1));
        }
        t->cv.notify_all();
        result(CELL_OK);
        return true;
    }
    case 191: case 192: {  // sys_spu_thread_connect_event(id, eq, et, spup), disconnect_event(id, et, spup)
        auto [t, g] = find_thread(arg32(ctx, 0));
        if (!t) { result(CELL_ESRCH); return true; }
        uint32_t et = n == 191 ? arg32(ctx, 2) : arg32(ctx, 1);
        uint32_t spup = n == 191 ? arg32(ctx, 3) : arg32(ctx, 2);
        if (et != 1 || spup > 63) { result(CELL_EINVAL); return true; }
        std::lock_guard lock(g->lock);
        if (n == 191) {
            if (t->spup[spup]) { result(0x80010022); return true; }  // CELL_EISCONN
            t->spup[spup] = arg32(ctx, 1);
            log("sys_spu_thread_connect_event(0x%x, queue 0x%x, port %u)", t->id, arg32(ctx, 1), spup);
        } else {
            if (!t->spup[spup]) { result(CELL_ENOTCONN); return true; }
            t->spup[spup] = 0;
        }
        result(CELL_OK);
        return true;
    }
    case 193: {  // sys_spu_thread_bind_queue(id, spuq, spuq_num)
        auto [t, g] = find_thread(arg32(ctx, 0));
        if (!t) { result(CELL_ESRCH); return true; }
        std::lock_guard lock(g->lock);
        uint32_t num = arg32(ctx, 2);
        for (uint32_t i = 0; i < t->spuq_count; i++)
            if (t->spuq[i].num == num) { result(CELL_EBUSY); return true; }
        if (t->spuq_count == 32) { result(0x80010019); return true; }  // CELL_EAGAIN-like: no free slot
        t->spuq[t->spuq_count++] = {num, arg32(ctx, 1)};
        log("sys_spu_thread_bind_queue(0x%x, queue 0x%x, number 0x%x)", t->id, arg32(ctx, 1), num);
        result(CELL_OK);
        return true;
    }
    case 194: {  // sys_spu_thread_unbind_queue(id, spuq_num)
        auto [t, g] = find_thread(arg32(ctx, 0));
        if (!t) { result(CELL_ESRCH); return true; }
        std::lock_guard lock(g->lock);
        for (uint32_t i = 0; i < t->spuq_count; i++) {
            if (t->spuq[i].num == arg32(ctx, 1)) {
                t->spuq[i] = t->spuq[--t->spuq_count];
                result(CELL_OK);
                return true;
            }
        }
        result(CELL_ESRCH);
        return true;
    }
    case 251:  // sys_spu_thread_group_connect_event_all_threads(id, eq, u64 req, u8* spup)
        result(connect_event_all_threads(arg32(ctx, 0), arg32(ctx, 1), ctx.r[5], arg32(ctx, 3)));
        return true;
    case 252: {  // sys_spu_thread_group_disconnect_event_all_threads(id, u8 spup)
        auto g = find_group(arg32(ctx, 0));
        if (!g) { result(CELL_ESRCH); return true; }
        std::lock_guard lock(g->lock);
        for (auto& t : g->threads) t->spup[arg32(ctx, 1) & 63] = 0;
        result(CELL_OK);
        return true;
    }
    }
    return false;
}

void dump_spu_threads() {
    std::vector<std::shared_ptr<Group>> groups;
    {
        std::lock_guard lock(g_groups_lock);
        for (auto& [id, g] : g_groups) groups.push_back(g);
    }
    for (auto& g : groups) {
        std::lock_guard lock(g->lock);
        if (g->state != Group::kRunning) continue;
        for (auto& t : g->threads) {
            if (t->exited) continue;
            int32_t w = t->waiting_on;
            char what[32] = "running";
            if (w >= 0x1000) std::snprintf(what, sizeof(what), "in stop 0x%x", w - 0x1000);
            else if (w >= 0) std::snprintf(what, sizeof(what), "reading channel %d", w);
            std::fprintf(stderr, "spu thread %s/%s (0x%x): pc 0x%05x, %s, ~%llu instructions\n", g->name.c_str(),
                         t->name.c_str(), t->id, t->pc, what, static_cast<unsigned long long>(t->executed.load()));
            std::fprintf(stderr, "    getllar %llu, putllc %llu ok / %llu failed, reservation 0x%08x%s\n",
                         static_cast<unsigned long long>(t->getllar_count.load()),
                         static_cast<unsigned long long>(t->putllc_ok.load()),
                         static_cast<unsigned long long>(t->putllc_fail.load()), t->raddr,
                         t->reserved ? "" : " (none)");
        }
    }
}

void register_spu() { hle_register("sys_spu_image_import", sys_spu_image_import); }

}  // namespace rt
