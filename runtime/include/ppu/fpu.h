// Floating point helpers for recompiled code (PPU FPU, IEEE double registers).
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>

#include "ppu/context.h"

namespace ppu {

// Single precision instructions compute in double and round the result to single.
inline double to_single(double x) { return static_cast<double>(static_cast<float>(x)); }

// fcmpu/fcmpo: CR field gets LT, GT, EQ, and UN (unordered) instead of SO.
inline void fcmp(Context& ctx, unsigned field, double a, double b) {
    uint8_t* c = &ctx.cr[field * 4];
    bool unordered = std::isnan(a) || std::isnan(b);
    c[0] = !unordered && a < b;
    c[1] = !unordered && a > b;
    c[2] = !unordered && a == b;
    c[3] = unordered;
}

// Record forms (Rc = 1) copy FPSCR[FX, FEX, VX, OX] into CR1.
inline void fp_record(Context& ctx) {
    for (int i = 0; i < 4; i++) ctx.cr[4 + i] = (ctx.fpscr >> (31 - i)) & 1;
}

inline double fsel(double a, double b, double c) { return a >= 0.0 ? c : b; }

// fctiw/fctiwz: convert to a saturated 32-bit integer, stored in the low word of the register.
inline double fctiw(double x, bool truncate) {
    int32_t r;
    if (std::isnan(x)) {
        r = INT32_MIN;
    } else {
        double v = truncate ? std::trunc(x) : std::nearbyint(x);
        r = v >= 2147483647.0 ? INT32_MAX : v <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(v);
    }
    return std::bit_cast<double>(static_cast<uint64_t>(static_cast<uint32_t>(r)));
}

// fctid/fctidz: convert to a saturated 64-bit integer.
inline double fctid(double x, bool truncate) {
    int64_t r;
    if (std::isnan(x)) {
        r = INT64_MIN;
    } else {
        double v = truncate ? std::trunc(x) : std::nearbyint(x);
        r = v >= 9223372036854775808.0 ? INT64_MAX : v < -9223372036854775808.0 ? INT64_MIN : static_cast<int64_t>(v);
    }
    return std::bit_cast<double>(static_cast<uint64_t>(r));
}

inline double fcfid(double x) { return static_cast<double>(std::bit_cast<int64_t>(x)); }

inline double mffs(const Context& ctx) { return std::bit_cast<double>(static_cast<uint64_t>(ctx.fpscr)); }

// mtfsf: replace the FPSCR fields selected by `fields` (bit 7 = field 0) with those of the source.
inline void mtfsf(Context& ctx, unsigned fields, double source) {
    uint32_t value = static_cast<uint32_t>(std::bit_cast<uint64_t>(source));
    uint32_t mask = 0;
    for (int f = 0; f < 8; f++)
        if (fields & (0x80u >> f)) mask |= 0xF0000000u >> (f * 4);
    ctx.fpscr = (ctx.fpscr & ~mask) | (value & mask);
}

inline void mtfsfi(Context& ctx, unsigned field, unsigned imm) {
    uint32_t shift = 28 - field * 4;
    ctx.fpscr = (ctx.fpscr & ~(0xFu << shift)) | ((imm & 0xF) << shift);
}

inline void mtfsb(Context& ctx, unsigned bit, bool value) {
    uint32_t m = 0x80000000u >> bit;
    ctx.fpscr = value ? (ctx.fpscr | m) : (ctx.fpscr & ~m);
}

inline void mcrfs(Context& ctx, unsigned crf, unsigned field) {
    for (int i = 0; i < 4; i++) ctx.cr[crf * 4 + i] = (ctx.fpscr >> (31 - (field * 4 + i))) & 1;
}

}  // namespace ppu
