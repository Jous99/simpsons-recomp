// The SPU dispatcher: runs compiled units (spu_recompiled.h) where the local store holds the code they were made
// from, the interpreter elsewhere, and records the code the interpreter runs for spu-recomp.
//
// Per thread, `state[pc / 4]` caches what to run at pc: a unit, "interpret", or "unknown" (look again). A cached
// answer depends on the contents of some granules of the local store (the unit's code, or the region recorded
// at pc); those granules are marked in Thread::code_mark, and a write to one of them (Thread::note_ls_write) makes
// the dispatcher forget every answer that depended on it before it runs anything else.
#include "spu_recompiled.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_set>
#include <vector>

#include "runtime.h"
#include "spu.h"
#include "spu_analysis.h"

namespace spu {

#ifndef SIMPSONS_SPU_UNITS
const CompiledTable g_compiled_units = {nullptr, 0};
#endif

namespace {

using rt::log;

constexpr int kStop = 2;
constexpr int32_t kUnknown = -1, kInterpret = -2;
constexpr uint32_t kSlice = 256;  // taken branches in compiled code between checks of the dispatcher

bool env_flag(const char* name, bool fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
}

// What the compiled table says, indexed for the dispatcher. Built once.
struct Index {
    std::vector<std::vector<uint32_t>> by_entry;      // pc / 4 -> units that can be entered there
    std::vector<std::vector<uint32_t>> unit_granules;  // unit -> granules its code is in
    std::vector<std::vector<uint32_t>> granule_units;  // granule -> units with code in it

    Index() : by_entry(kLocalStoreSize / 4), unit_granules(g_compiled_units.count), granule_units(kGranules) {
        uint64_t insns = 0;
        for (uint32_t u = 0; u < g_compiled_units.count; u++) {
            const CompiledUnit& cu = g_compiled_units.units[u];
            for (uint32_t i = 0; i < cu.entry_count; i++) by_entry[(cu.entries[i] & 0x3fffc) / 4].push_back(u);
            auto& gs = unit_granules[u];
            for (uint32_t r = 0; r < cu.run_count; r++) {
                uint32_t first = cu.runs[2 * r], n = cu.runs[2 * r + 1];
                insns += n;
                for (uint32_t g = first / kGranule; g <= (first + 4 * n - 4) / kGranule; g++)
                    if (gs.empty() || gs.back() != g) gs.push_back(g);
            }
            for (uint32_t g : gs) granule_units[g].push_back(u);
        }
        if (g_compiled_units.count)
            log("SPU: %u compiled units (%llu instructions)", g_compiled_units.count,
                static_cast<unsigned long long>(insns));
    }
};

const Index& index() {
    static const Index i;
    return i;
}

// The record file (<data>/spu_cache/records.bin), shared by every SPU thread.
struct Recorder {
    bool enabled = env_flag("SIMPSONS_SPU_RECORD", true);
    std::mutex lock;
    std::unordered_set<uint64_t> known;  // key(entry, hash) of every region in the file
    std::FILE* file = nullptr;
    uint32_t added = 0;

    static uint64_t key(uint32_t entry, uint64_t hash) { return hash ^ (uint64_t{entry} * 0x9e3779b97f4a7c15ull); }

    Recorder() {
        if (!enabled) return;
        if (rt::g_data_dir.empty()) { enabled = false; return; }
        std::filesystem::path dir = rt::g_data_dir / "spu_cache";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::filesystem::path path = dir / "records.bin";
        uint32_t loaded = 0;
        if (std::FILE* f = std::fopen(path.string().c_str(), "rb")) {
            uint32_t head[4];
            uint64_t hash;
            while (std::fread(head, 4, 4, f) == 4 && std::fread(&hash, 8, 1, f) == 1 && head[0] == kRecordMagic) {
                if (std::fseek(f, static_cast<long>(head[2]) * 8, SEEK_CUR) != 0) break;
                known.insert(key(head[1], hash));
                loaded++;
            }
            std::fclose(f);
        }
        file = std::fopen(path.string().c_str(), "ab");
        if (!file) {
            log("SPU: cannot write %s: not recording SPU code", path.string().c_str());
            enabled = false;
            return;
        }
        log("SPU: recording SPU code in %s (%u regions there)", path.string().c_str(), loaded);
    }

    void record(const uint8_t* ls, uint32_t entry, const std::vector<uint32_t>& addrs, uint64_t hash) {
        std::lock_guard l(lock);
        if (!known.insert(key(entry, hash)).second) return;
        uint32_t head[4] = {kRecordMagic, entry, static_cast<uint32_t>(addrs.size()), 0};
        std::vector<uint32_t> body;
        body.reserve(addrs.size() * 2);
        for (uint32_t a : addrs) {
            body.push_back(a);
            body.push_back(ls_word(ls, a));
        }
        std::fwrite(head, 4, 4, file);
        std::fwrite(&hash, 8, 1, file);
        std::fwrite(body.data(), 4, body.size(), file);
        std::fflush(file);
        added++;
    }
};

Recorder& recorder() {
    static Recorder r;
    return r;
}

}  // namespace

struct CodeState {
    std::vector<int32_t> state = std::vector<int32_t>(kLocalStoreSize / 4, kUnknown);
    std::vector<uint8_t> unit_ok = std::vector<uint8_t>(g_compiled_units.count);  // the unit's code is in place
    std::vector<std::vector<uint32_t>> granule_pcs = std::vector<std::vector<uint32_t>>(kGranules);
    std::vector<uint32_t> region_granules;  // scratch

    // state[pc] stays valid until one of `granules` changes.
    void depend(Thread& t, uint32_t pc, const std::vector<uint32_t>& granules) {
        for (uint32_t g : granules) {
            t.code_mark[g] = 1;
            granule_pcs[g].push_back(pc);
        }
    }

    void forget_all(Thread& t) {
        std::fill(state.begin(), state.end(), kUnknown);
        std::fill(unit_ok.begin(), unit_ok.end(), 0);
        for (auto& v : granule_pcs) v.clear();
        std::memset(t.code_mark, 0, sizeof t.code_mark);
        t.dirty_granules.clear();
        t.code_dirty = false;
    }

    void forget_dirty(Thread& t) {
        const Index& ix = index();
        for (uint32_t g : t.dirty_granules) {
            for (uint32_t pc : granule_pcs[g]) state[pc / 4] = kUnknown;
            granule_pcs[g].clear();
            for (uint32_t u : ix.granule_units[g]) unit_ok[u] = 0;
        }
        t.dirty_granules.clear();
        t.code_dirty = false;
    }

    bool unit_in_place(const Thread& t, uint32_t u) {
        if (unit_ok[u]) return true;
        const CompiledUnit& cu = g_compiled_units.units[u];
        const uint32_t* w = cu.words;
        for (uint32_t r = 0; r < cu.run_count; r++) {
            uint32_t a = cu.runs[2 * r], n = cu.runs[2 * r + 1];
            for (uint32_t i = 0; i < n; i++, a += 4)
                if (t.ls32(a) != *w++) return false;
        }
        unit_ok[u] = 1;
        return true;
    }

    // Decides what runs at pc, and records the region there when it has no compiled code.
    int32_t resolve(Thread& t, uint32_t pc) {
        const Index& ix = index();
        const auto& cands = ix.by_entry[pc / 4];
        for (uint32_t u : cands) {
            if (!unit_in_place(t, u)) continue;
            depend(t, pc, ix.unit_granules[u]);
            return state[pc / 4] = static_cast<int32_t>(u);
        }
        Recorder& rec = recorder();
        if (rec.enabled) {
            std::vector<uint32_t> addrs = discover(t.ls, pc);
            rec.record(t.ls, pc, addrs, region_hash(t.ls, addrs));
            region_granules.clear();
            for (uint32_t a : addrs)
                if (region_granules.empty() || region_granules.back() != a / kGranule) region_granules.push_back(a / kGranule);
            depend(t, pc, region_granules);
        }
        // A unit that is not in place now may be once its code is loaded.
        for (uint32_t u : cands) depend(t, pc, ix.unit_granules[u]);
        return state[pc / 4] = kInterpret;
    }
};

void Thread::CodeStateDeleter::operator()(CodeState* c) const { delete c; }

void run(Thread& t) {
    static const bool interpreter_only = env_flag("SIMPSONS_SPU_INTERPRETER", false);
    if (interpreter_only) {
        interpret<false>(t);
        t.executed += t.icount;
        t.icount = 0;
        return;
    }
    if (!t.code) t.code = std::unique_ptr<CodeState, Thread::CodeStateDeleter>(new CodeState);
    CodeState& cs = *t.code;
    const CompiledUnit* units = g_compiled_units.units;
    for (;;) {
        if (t.foreign_write.load(std::memory_order_relaxed)) [[unlikely]] {
            t.foreign_write = false;
            cs.forget_all(t);
        }
        if (t.code_dirty) [[unlikely]] cs.forget_dirty(t);
        uint32_t pc = t.pc & 0x3fffc;
        t.pc = pc;
        int32_t s = cs.state[pc / 4];
        if (s == kUnknown || (s >= 0 && !cs.unit_ok[s])) [[unlikely]] s = cs.resolve(t, pc);
        int r;
        if (s >= 0) {
            t.slice = kSlice;
            r = units[s].fn(t);
        } else {
            r = interpret<true>(t);
        }
        if (t.icount >= 0x10000) {
            t.executed += t.icount;
            t.icount = 0;
        }
        if (r == kStop || t.stop.load(std::memory_order_relaxed)) break;
    }
    t.executed += t.icount;
    t.icount = 0;
}

}  // namespace spu
