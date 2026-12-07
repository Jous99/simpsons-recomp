// SPU code compiled ahead of time by spu-recomp, and the record file it is made from.
//
// The runtime records every region of SPU code the interpreter runs (spu_analysis.h) in
// <data>/spu_cache/records.bin. spu-recomp merges the regions that agree where they overlap into *units* and
// writes one C++ function per unit; the build compiles them into the game when the records exist. At run time a
// unit is used only while the local store holds exactly the code it was made from (same hash), so a job module
// that is not the recorded one runs on the interpreter.
//
// Record file: a sequence of records, each {u32 magic 'SPUR', u32 entry, u32 count, u32 reserved, u64 hash}
// followed by `count` pairs {u32 address, u32 instruction word}, little-endian.
#pragma once

#include <cstdint>

namespace spu {

struct Thread;

constexpr uint32_t kRecordMagic = 0x52555053;  // "SPUR"

// One unit of compiled code. fn runs from t.pc (one of `entries`) until it leaves the unit or the thread stops,
// and returns 1 (t.pc holds where to go on) or 2 (the thread ends).
struct CompiledUnit {
    int (*fn)(Thread& t);
    uint64_t hash;           // region_hash of the unit's instructions
    const uint32_t* runs;    // {first address, instruction count} pairs, in address order
    uint32_t run_count;
    const uint32_t* words;   // the instructions of the runs, one after the other
    const uint32_t* entries; // addresses where fn may be entered, sorted
    uint32_t entry_count;
};

struct CompiledTable {
    const CompiledUnit* units;
    uint32_t count;
};

// The units compiled into this build: spu-recomp's table (generated/spu/spu_units.cpp) when the build has one
// (SIMPSONS_SPU_UNITS), none otherwise.
extern const CompiledTable g_compiled_units;

}  // namespace spu
