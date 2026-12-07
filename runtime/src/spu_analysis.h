// SPU code analysis shared by the runtime (which records the SPU code the game runs) and spu-recomp (which turns
// the records into C++).
//
// The game's SPU kernel loads its job modules into local store by DMA, so SPU code is identified by its contents,
// not by a file: a *region* is the code reachable from one entry point by following the control flow (fall
// through, direct branches, the return point of calls), and its hash covers the address and the word of every
// instruction in it. Code with the same hash at the same addresses is the same code.
#pragma once

#include <cstdint>
#include <vector>

namespace spu {

// How an instruction affects the control flow.
enum class Flow : uint8_t {
    kNext,         // falls through
    kBranch,       // direct branch (br, bra): goes to `target` only
    kCondBranch,   // direct conditional branch (brz, brnz, brhz, brhnz): `target` or falls through
    kCall,         // direct call (brsl, brasl): goes to `target`, returns to the next instruction
    kIndirect,     // bi, iret: goes somewhere only known at run time
    kIndirectCall, // bisl, and the conditional indirect branches (biz, binz, bihz, bihnz, bisled): may fall through
    kStop,         // stop: ends the thread or continues with the next instruction
    kEnd,          // stopd, an unknown instruction: never continues
};

struct FlowInfo {
    Flow flow;
    uint32_t target;  // for direct branches and calls
};

FlowInfo flow_of(uint32_t op, uint32_t pc);

// FNV-1a over (address, word) pairs, in increasing address order.
constexpr uint64_t kHashStart = 0xcbf29ce484222325ull;
inline uint64_t hash_add(uint64_t h, uint32_t addr, uint32_t word) {
    uint64_t v = (uint64_t{addr} << 32) | word;
    for (int i = 0; i < 8; i++) {
        h ^= (v >> (8 * i)) & 0xff;
        h *= 0x100000001b3ull;
    }
    return h;
}

// The region reachable from `entry` in a local store image (big-endian words): the addresses of its instructions,
// sorted. Stops following a path at kMaxRegion instructions.
constexpr uint32_t kMaxRegion = 16384;
std::vector<uint32_t> discover(const uint8_t* ls, uint32_t entry);

// The hash of the instructions at `addrs` (sorted) in a local store image.
uint64_t region_hash(const uint8_t* ls, const std::vector<uint32_t>& addrs);

inline uint32_t ls_word(const uint8_t* ls, uint32_t a) {
    a &= 0x3fffc;
    return (uint32_t{ls[a]} << 24) | (uint32_t{ls[a + 1]} << 16) | (uint32_t{ls[a + 2]} << 8) | ls[a + 3];
}

}  // namespace spu
