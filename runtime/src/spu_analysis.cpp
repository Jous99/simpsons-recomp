#include "spu_analysis.h"

#include <algorithm>
#include <cstring>

#include "spu_decode.h"

namespace spu {

namespace {

enum Kind : uint8_t { kOther, kBr, kBra, kBrz, kBrsl, kBrasl, kBi, kBiCond, kStopInsn, kEndInsn };

struct Kinds {
    Kind kind[256] = {};
    Kinds() {
        const Decoder& d = decoder();
        for (unsigned h = 0; h < d.count; h++) {
            auto is = [&](const char* n) { return std::strcmp(d.names[h], n) == 0; };
            if (is("BR")) kind[h] = kBr;
            else if (is("BRA")) kind[h] = kBra;
            else if (is("BRZ") || is("BRNZ") || is("BRHZ") || is("BRHNZ")) kind[h] = kBrz;
            else if (is("BRSL")) kind[h] = kBrsl;
            else if (is("BRASL")) kind[h] = kBrasl;
            else if (is("BI") || is("IRET")) kind[h] = kBi;
            else if (is("BISL") || is("BISLED") || is("BIZ") || is("BINZ") || is("BIHZ") || is("BIHNZ")) kind[h] = kBiCond;
            else if (is("STOP")) kind[h] = kStopInsn;
            else if (is("STOPD") || is("UNK")) kind[h] = kEndInsn;
        }
    }
};

const Kinds& kinds() {
    static const Kinds k;
    return k;
}

uint32_t rel_target(uint32_t op, uint32_t pc) {
    int32_t si16 = static_cast<int32_t>(op << 9) >> 16;
    return (pc + static_cast<uint32_t>(si16 << 2)) & 0x3fffc;
}
uint32_t abs_target(uint32_t op) { return (((op >> 7) & 0xffff) << 2) & 0x3fffc; }

}  // namespace

FlowInfo flow_of(uint32_t op, uint32_t pc) {
    switch (kinds().kind[decoder().handler(op)]) {
    case kBr: return {Flow::kBranch, rel_target(op, pc)};
    case kBra: return {Flow::kBranch, abs_target(op)};
    case kBrz: return {Flow::kCondBranch, rel_target(op, pc)};
    case kBrsl: return {Flow::kCall, rel_target(op, pc)};
    case kBrasl: return {Flow::kCall, abs_target(op)};
    case kBi: return {Flow::kIndirect, 0};
    case kBiCond: return {Flow::kIndirectCall, 0};
    case kStopInsn: return {Flow::kStop, 0};
    case kEndInsn: return {Flow::kEnd, 0};
    default: return {Flow::kNext, 0};
    }
}

std::vector<uint32_t> discover(const uint8_t* ls, uint32_t entry) {
    std::vector<uint8_t> seen(0x10000);
    std::vector<uint32_t> work{entry & 0x3fffc}, out;
    while (!work.empty() && out.size() < kMaxRegion) {
        uint32_t a = work.back();
        work.pop_back();
        if (seen[a >> 2]) continue;
        seen[a >> 2] = 1;
        out.push_back(a);
        FlowInfo f = flow_of(ls_word(ls, a), a);
        uint32_t next = a + 4;
        bool falls = next < 0x40000;
        switch (f.flow) {
        case Flow::kNext: case Flow::kCall: case Flow::kIndirectCall: case Flow::kStop: break;
        case Flow::kBranch: falls = false; work.push_back(f.target); break;
        case Flow::kCondBranch: work.push_back(f.target); break;
        case Flow::kIndirect: case Flow::kEnd: falls = false; break;
        }
        if (falls) work.push_back(next);
    }
    std::sort(out.begin(), out.end());
    return out;
}

uint64_t region_hash(const uint8_t* ls, const std::vector<uint32_t>& addrs) {
    uint64_t h = kHashStart;
    for (uint32_t a : addrs) h = hash_add(h, a, ls_word(ls, a));
    return h;
}

}  // namespace spu
