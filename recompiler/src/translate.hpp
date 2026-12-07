// PowerPC 64 (Cell PPU) to C++ translation, one guest function at a time.
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>

#include "elf.hpp"

namespace recomp {

struct Function {
    uint32_t start;
    uint32_t end;  // one past the last instruction
};

struct Program {
    const Elf* elf;
    std::set<uint32_t> starts;              // start address of every known function
    std::map<uint32_t, uint32_t> stubs;     // import trampoline address -> NID
};

struct Stats {
    uint64_t instructions = 0;
    uint64_t padding = 0;                   // zero words between functions
    uint64_t translated = 0;
    uint64_t jump_tables = 0;               // switch tables recovered after a bctr
    uint64_t table_words = 0;               // words of those tables
    uint64_t indirect_jumps = 0;            // other bctr without link: tail calls through CTR, unknown switches
    uint64_t unresolved_branches = 0;
    std::map<std::string, uint64_t> missing;  // untranslated instruction kind -> count
};

std::string function_name(uint32_t addr);

// Appends the C++ definition of `fn` to `out`.
void translate_function(const Program& program, const Function& fn, std::string& out, Stats& stats);

// Builds the 64-bit mask with bits mb..me set (bit 0 is the most significant), wrapping when mb > me.
uint64_t rotate_mask(unsigned mb, unsigned me);

}  // namespace recomp
