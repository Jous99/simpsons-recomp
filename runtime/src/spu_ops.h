// SPU instruction semantics, shared by the interpreter (spu_interpreter.cpp) and the code spu-recomp generates
// from recorded SPU programs, so both run exactly the same operations.
//
// The semantics follow the Cell BE SPU ISA, with RPCS3's interpreter as the reference for the details (register
// layout, shuffle masks, float conversions, the reciprocal estimate tables).
//
// Single precision float: the SPU has no NaN, infinity or denormals. Operations here use host floats and flush
// denormal results to zero; add, multiply and fused multiply-add treat the maximum exponent as the SPU's extended
// range and saturate instead of producing infinity or NaN (see spu_add).
//
// Every handler takes the thread and the instruction word and returns kNext (go on with the next instruction),
// kBranch (t.pc holds the next instruction) or kStop (the thread ends). Handlers that read t.pc (relative branches,
// links, pc-relative loads and stores, stop and channel instructions) need it set to the instruction's address.
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>

#include "runtime.h"
#include "spu.h"

// Byte shuffles use pshufb (SSSE3) and blendv (SSE4.1) on x86-64, which the build enables for the SPU code
// (x86-64-v2), and tbl on ARM64. Other targets take the per-byte code.
#if defined(__SSE4_1__)
#include <smmintrin.h>
#define SPU_SIMD_SSE 1
#elif defined(__aarch64__)
#include <arm_neon.h>
#define SPU_SIMD_NEON 1
#endif

namespace spu::ops {


using u128 = unsigned __int128;
using rt::log;

// Handler results.
constexpr int kNext = 0, kBranch = 1, kStop = 2;

using Handler = int (*)(Thread&, uint32_t);

// Fields.
inline uint32_t f_rt(uint32_t op) { return op & 0x7f; }
inline uint32_t f_ra(uint32_t op) { return (op >> 7) & 0x7f; }
inline uint32_t f_rb(uint32_t op) { return (op >> 14) & 0x7f; }
inline uint32_t f_rt4(uint32_t op) { return (op >> 21) & 0x7f; }
inline uint32_t f_i7(uint32_t op) { return (op >> 14) & 0x7f; }
inline uint32_t f_i8(uint32_t op) { return (op >> 14) & 0xff; }
inline int32_t f_si10(uint32_t op) { return static_cast<int32_t>(op << 8) >> 22; }
inline uint32_t f_i16(uint32_t op) { return (op >> 7) & 0xffff; }
inline int32_t f_si16(uint32_t op) { return static_cast<int32_t>(op << 9) >> 16; }
inline uint32_t f_i18(uint32_t op) { return (op >> 7) & 0x3ffff; }

inline uint32_t branch_target(uint32_t pc, uint32_t imm = 0) { return (pc + (imm << 2)) & 0x3fffc; }
inline uint32_t ls_target(uint32_t pc, uint32_t imm = 0) { return (pc + (imm << 2)) & 0x3fff0; }

inline u128 to128(const Reg& r) { return (u128{r.u64[1]} << 64) | r.u64[0]; }
inline Reg from128(u128 v) {
    Reg r;
    r.u64[0] = static_cast<uint64_t>(v);
    r.u64[1] = static_cast<uint64_t>(v >> 64);
    return r;
}
inline u128 rotl128(u128 v, unsigned n) { n &= 127; return n ? (v << n) | (v >> (128 - n)) : v; }

#define RT t.gpr[f_rt(op)]
#define RA t.gpr[f_ra(op)]
#define RB t.gpr[f_rb(op)]
#define RC t.gpr[op & 0x7f]
#define RT4 t.gpr[f_rt4(op)]

// Element-wise helpers: `expr` sees a, b (and c) and the index i.
// Handlers are inlined into run(), which dispatches with computed gotos (see there).
#define OP(name) [[gnu::always_inline]] inline int name(Thread& t, uint32_t op)
#define WORDS(expr)                                \
    {                                              \
        const Reg a = RA, b = RB;                  \
        Reg r;                                     \
        for (int i = 0; i < 4; i++) r.u32[i] = (expr); \
        (void)a; (void)b;                          \
        RT = r;                                    \
        return kNext;                              \
    }
#define HALVES(expr)                               \
    {                                              \
        const Reg a = RA, b = RB;                  \
        Reg r;                                     \
        for (int i = 0; i < 8; i++) r.u16[i] = static_cast<uint16_t>(expr); \
        (void)a; (void)b;                          \
        RT = r;                                    \
        return kNext;                              \
    }
#define BYTES(expr)                                \
    {                                              \
        const Reg a = RA, b = RB;                  \
        Reg r;                                     \
        for (int i = 0; i < 16; i++) r.u8[i] = static_cast<uint8_t>(expr); \
        (void)a; (void)b;                          \
        RT = r;                                    \
        return kNext;                              \
    }
#define FLOATS(expr)                               \
    {                                              \
        const Reg a = RA, b = RB;                  \
        Reg r;                                     \
        for (int i = 0; i < 4; i++) r.f[i] = flush(expr); \
        RT = r;                                    \
        return kNext;                              \
    }
#define DOUBLES(expr)                              \
    {                                              \
        const Reg a = RA, b = RB, c = RT;          \
        Reg r;                                     \
        for (int i = 0; i < 2; i++) r.d[i] = (expr); \
        (void)c;                                   \
        RT = r;                                    \
        return kNext;                              \
    }

inline float flush(float v) {
    uint32_t bits = std::bit_cast<uint32_t>(v);
    return (bits & 0x7f800000) == 0 ? std::bit_cast<float>(bits & 0x80000000) : v;
}
inline float in(float v) { return flush(v); }  // denormal inputs count as zero

// Comparable value of an SPU float: denormals are zero, the maximum exponent is a large finite number.
inline float cmp_value(float v) {
    uint32_t bits = std::bit_cast<uint32_t>(v);
    if ((bits & 0x7f800000) == 0) return 0.0f;
    if ((bits & 0x7f800000) == 0x7f800000) bits &= ~0x00800000u;
    return std::bit_cast<float>(bits);
}

// The SPU's single precision has no infinities or NaNs: exponent 255 is an extended range of finite values (up to
// about 2^129), results beyond it saturate to the largest magnitude, and results below 2^-126 are zero. On the host,
// 0 * FREST(0) would be NaN and a large product infinity; game code (EA's audio mixer, for one) relies on the SPU
// behaviour. Ordinary operands and results take the host path; the rest are computed in double precision.
inline double spu_to_double(float v) {
    uint32_t bits = std::bit_cast<uint32_t>(v);
    uint32_t e = (bits >> 23) & 0xff;
    if (e == 0) return 0.0;
    double m = 1.0 + static_cast<double>(bits & 0x7fffff) * 0x1p-23;
    double d = std::ldexp(m, static_cast<int>(e) - 127);
    return (bits & 0x80000000) ? -d : d;
}

inline float spu_from_double(double d) {
    double m = std::fabs(d);
    if (!(m >= 0x1p-126)) return 0.0f;  // underflow (and NaN, which cannot come from SPU operands)
    uint32_t sign = d < 0 ? 0x80000000u : 0;
    int e;
    m = std::frexp(m, &e);  // m in [0.5, 1)
    int biased = e - 1 + 127;
    if (biased > 255) return std::bit_cast<float>(sign | 0x7fffffffu);
    uint32_t frac = static_cast<uint32_t>((m * 2.0 - 1.0) * 0x1p23);  // truncated: the SPU rounds toward zero
    return std::bit_cast<float>(sign | (static_cast<uint32_t>(biased) << 23) | frac);
}

inline bool ordinary(float v) { return (std::bit_cast<uint32_t>(v) & 0x7f800000) != 0x7f800000; }

inline float spu_add(float a, float b) {
    a = flush(a), b = flush(b);
    if (ordinary(a) && ordinary(b)) {
        float r = a + b;
        if (ordinary(r)) return flush(r);
    }
    return spu_from_double(spu_to_double(a) + spu_to_double(b));
}
inline float spu_mul(float a, float b) {
    a = flush(a), b = flush(b);
    if (ordinary(a) && ordinary(b)) {
        float r = a * b;
        if (ordinary(r)) return flush(r);
    }
    return spu_from_double(spu_to_double(a) * spu_to_double(b));
}
inline float spu_fma(float a, float b, float c) {  // a * b + c
    a = flush(a), b = flush(b), c = flush(c);
    if (ordinary(a) && ordinary(b) && ordinary(c)) {
        float r = static_cast<float>(static_cast<double>(a) * b + c);
        if (ordinary(r)) return flush(r);
    }
    return spu_from_double(spu_to_double(a) * spu_to_double(b) + spu_to_double(c));
}

// Fast paths for four lanes at once: when every operand and result is an ordinary SPU float (exponent 1 to 254,
// or an exact zero), the host result is the SPU result. The checks are branch-free so that the compiler
// vectorises them; any other lane sends the whole operation to the exact per-lane code above.
[[gnu::always_inline]] inline bool plain4(const Reg& v) {
    bool ok = true;
    for (int i = 0; i < 4; i++) {
        uint32_t e = v.u32[i] & 0x7f800000u;
        ok &= (e != 0x7f800000u) & ((e != 0) | ((v.u32[i] & 0x7fffffffu) == 0));
    }
    return ok;
}

// a * b + c with the sign of c flipped (FMS) or the result negated (FNMS). The product of two floats is exact in
// double precision, so this rounds once to double and once to float; std::fma has no instruction on baseline
// x86-64 and ends up as a slow library call.
template <bool kNegC, bool kNegR>
[[gnu::always_inline]] inline int fma4(Thread& t, uint32_t op, const Reg& a, const Reg& b, const Reg& c, Reg& out) {
    Reg r;
    for (int i = 0; i < 4; i++) {
        double d = static_cast<double>(a.f[i]) * b.f[i] + (kNegC ? -static_cast<double>(c.f[i]) : c.f[i]);
        r.f[i] = static_cast<float>(d);
    }
    if (!(plain4(a) & plain4(b) & plain4(c) & plain4(r))) [[unlikely]] {
        for (int i = 0; i < 4; i++) r.f[i] = spu_fma(a.f[i], b.f[i], kNegC ? -c.f[i] : c.f[i]);
    }
    if (kNegR)
        for (int i = 0; i < 4; i++) r.u32[i] ^= 0x80000000u;
    out = r;
    return 0;
}

inline uint32_t mask(bool c) { return c ? 0xffffffffu : 0; }

inline const uint32_t frest_fraction[32] = {
    0x7FFBE0, 0x7F87A6, 0x70EF72, 0x708B40, 0x638B12, 0x633AEA, 0x5792C4, 0x574AA0,
    0x4CCA7E, 0x4C9262, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E4, 0x31F1D2,
    0x2AA9BE, 0x2A85AC, 0x23D59A, 0x23BD8E, 0x1D8576, 0x1D8576, 0x17AD5A, 0x17AD5A,
    0x124543, 0x124543, 0x0D392D, 0x0D392D, 0x08851A, 0x08851A, 0x041D07, 0x041D07};
inline const uint32_t frsqest_fraction[64] = {
    0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
    0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
    0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
    0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
    0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
    0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
    0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
    0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA};

// Exponent tables of the estimates, as formulas: 1/x maps exponent e to 253 - e, 1/sqrt(x) to 190 - (e+1)/2.
inline uint32_t frest_exponent(uint32_t e) { return e == 0 ? 0x7F800000 : e >= 253 ? 0 : (253 - e) << 23; }
inline uint32_t frsqest_exponent(uint32_t e) { return e == 0 ? 0x7F800000 : (190 - (e + 1) / 2) << 23; }

inline uint8_t shuffle_byte(const Reg& a, const Reg& b, uint8_t c) {
    if ((c & 0xc0) == 0x80) return 0x00;
    if ((c & 0xe0) == 0xc0) return 0xff;
    if ((c & 0xe0) == 0xe0) return 0x80;
    uint32_t k = ~c & 0x1f;  // byte k of {rb, ra} in the reversed layout
    return k < 16 ? b.u8[k] : a.u8[k - 16];
}

// --- Control ---------------------------------------------------------------------------------------------

OP(UNK) {
    log("unknown SPU instruction 0x%08x at 0x%05x", op, t.pc);
    return kStop;
}

OP(STOP) {
    t.waiting_on = static_cast<int32_t>(0x1000 + (op & 0x3fff));
    bool ok = t.stop_and_signal(op & 0x3fff);
    t.waiting_on = -1;
    if (!ok) return kStop;
    t.pc += 4;
    return kBranch;
}

OP(STOPD) {
    log("stopd at 0x%05x", t.pc);
    return kStop;
}

OP(NOP) { return kNext; }

OP(MFSPR) { RT = Reg{}; return kNext; }

OP(RDCH) {
    uint32_t v = 0;
    t.waiting_on = static_cast<int32_t>(f_ra(op));
    bool ok = t.read_channel(f_ra(op), v);
    t.waiting_on = -1;
    if (!ok) return kStop;
    RT = Reg::from32r(v);
    return kNext;
}

OP(RCHCNT) { RT = Reg::from32r(t.channel_count(f_ra(op))); return kNext; }

OP(WRCH) { return t.write_channel(f_ra(op), RT.u32[3]) ? kNext : kStop; }

inline int halt(Thread& t, uint32_t op) {
    log("halt instruction 0x%08x at 0x%05x: the thread ends", op, t.pc);
    return kStop;
}

OP(HEQ) { return RA.s32[3] == RB.s32[3] ? halt(t, op) : kNext; }
OP(HEQI) { return RA.s32[3] == f_si10(op) ? halt(t, op) : kNext; }
OP(HGT) { return RA.s32[3] > RB.s32[3] ? halt(t, op) : kNext; }
OP(HGTI) { return RA.s32[3] > f_si10(op) ? halt(t, op) : kNext; }
OP(HLGT) { return RA.u32[3] > RB.u32[3] ? halt(t, op) : kNext; }
OP(HLGTI) { return RA.u32[3] > static_cast<uint32_t>(f_si10(op)) ? halt(t, op) : kNext; }

// --- Branches ---------------------------------------------------------------------------------------------

OP(BR) { t.pc = branch_target(t.pc, f_i16(op)); return kBranch; }
OP(BRA) { t.pc = branch_target(0, f_i16(op)); return kBranch; }
OP(BRSL) {
    uint32_t target = branch_target(t.pc, f_i16(op));
    RT = Reg::from32r(branch_target(t.pc + 4));
    t.pc = target;
    return kBranch;
}
OP(BRASL) {
    uint32_t target = branch_target(0, f_i16(op));
    RT = Reg::from32r(branch_target(t.pc + 4));
    t.pc = target;
    return kBranch;
}
OP(BRZ) { if (RT.u32[3] == 0) { t.pc = branch_target(t.pc, f_i16(op)); return kBranch; } return kNext; }
OP(BRNZ) { if (RT.u32[3] != 0) { t.pc = branch_target(t.pc, f_i16(op)); return kBranch; } return kNext; }
OP(BRHZ) { if (RT.u16[6] == 0) { t.pc = branch_target(t.pc, f_i16(op)); return kBranch; } return kNext; }
OP(BRHNZ) { if (RT.u16[6] != 0) { t.pc = branch_target(t.pc, f_i16(op)); return kBranch; } return kNext; }
OP(BI) { t.pc = branch_target(RA.u32[3]); return kBranch; }
OP(BISL) {
    uint32_t target = branch_target(RA.u32[3]);
    RT = Reg::from32r(branch_target(t.pc + 4));
    t.pc = target;
    return kBranch;
}
OP(BISLED) {
    uint32_t target = branch_target(RA.u32[3]);
    RT = Reg::from32r(branch_target(t.pc + 4));
    if (t.channel_count(0)) {  // an event is pending
        t.pc = target;
        return kBranch;
    }
    return kNext;
}
OP(IRET) { t.pc = t.srr0; return kBranch; }
OP(BIZ) { if (RT.u32[3] == 0) { t.pc = branch_target(RA.u32[3]); return kBranch; } return kNext; }
OP(BINZ) { if (RT.u32[3] != 0) { t.pc = branch_target(RA.u32[3]); return kBranch; } return kNext; }
OP(BIHZ) { if (RT.u16[6] == 0) { t.pc = branch_target(RA.u32[3]); return kBranch; } return kNext; }
OP(BIHNZ) { if (RT.u16[6] != 0) { t.pc = branch_target(RA.u32[3]); return kBranch; } return kNext; }

// --- Loads and stores -------------------------------------------------------------------------------------

OP(LQD) { RT = t.load_qw(static_cast<uint32_t>(RA.s32[3] + f_si10(op) * 16)); return kNext; }
OP(LQX) { RT = t.load_qw(RA.u32[3] + RB.u32[3]); return kNext; }
OP(LQA) { RT = t.load_qw(ls_target(0, f_i16(op))); return kNext; }
OP(LQR) { RT = t.load_qw(ls_target(t.pc, f_i16(op))); return kNext; }
OP(STQD) { t.store_qw(static_cast<uint32_t>(RA.s32[3] + f_si10(op) * 16), RT); return kNext; }
OP(STQX) { t.store_qw(RA.u32[3] + RB.u32[3], RT); return kNext; }
OP(STQA) { t.store_qw(ls_target(0, f_i16(op)), RT); return kNext; }
OP(STQR) { t.store_qw(ls_target(t.pc, f_i16(op)), RT); return kNext; }

// Masks for inserting a byte, halfword, word or doubleword into a quadword (generate controls).
inline Reg insert_mask(uint32_t addr, int size) {
    Reg r;
    r.u64[0] = 0x18191A1B1C1D1E1Full;
    r.u64[1] = 0x1011121314151617ull;
    uint32_t t = ~addr & 0xf;
    switch (size) {
    case 1: r.u8[t] = 0x03; break;
    case 2: r.u16[t >> 1] = 0x0203; break;
    case 4: r.u32[t >> 2] = 0x00010203; break;
    case 8: r.u64[t >> 3] = 0x0001020304050607ull; break;
    }
    return r;
}
OP(CBD) { RT = insert_mask(f_i7(op) + RA.u32[3], 1); return kNext; }
OP(CHD) { RT = insert_mask(f_i7(op) + RA.u32[3], 2); return kNext; }
OP(CWD) { RT = insert_mask(f_i7(op) + RA.u32[3], 4); return kNext; }
OP(CDD) { RT = insert_mask(f_i7(op) + RA.u32[3], 8); return kNext; }
OP(CBX) { RT = insert_mask(RB.u32[3] + RA.u32[3], 1); return kNext; }
OP(CHX) { RT = insert_mask(RB.u32[3] + RA.u32[3], 2); return kNext; }
OP(CWX) { RT = insert_mask(RB.u32[3] + RA.u32[3], 4); return kNext; }
OP(CDX) { RT = insert_mask(RB.u32[3] + RA.u32[3], 8); return kNext; }

// --- Immediates -----------------------------------------------------------------------------------------

OP(IL) { RT = Reg::from32(static_cast<uint32_t>(f_si16(op))); return kNext; }
OP(ILH) { RT = Reg::from32(f_i16(op) * 0x10001u); return kNext; }
OP(ILHU) { RT = Reg::from32(f_i16(op) << 16); return kNext; }
OP(ILA) { RT = Reg::from32(f_i18(op)); return kNext; }
OP(IOHL) { Reg r = RT; for (auto& w : r.u32) w |= f_i16(op); RT = r; return kNext; }
OP(FSMBI) {
    Reg r;
    for (int i = 0; i < 16; i++) r.u8[i] = (f_i16(op) >> i) & 1 ? 0xff : 0;
    RT = r;
    return kNext;
}

// --- Integer arithmetic -----------------------------------------------------------------------------------

OP(A) WORDS(a.u32[i] + b.u32[i])
OP(AH) HALVES(a.u16[i] + b.u16[i])
OP(AI) WORDS(a.u32[i] + static_cast<uint32_t>(f_si10(op)))
OP(AHI) HALVES(a.u16[i] + f_si10(op))
OP(SF) WORDS(b.u32[i] - a.u32[i])
OP(SFH) HALVES(b.u16[i] - a.u16[i])
OP(SFI) WORDS(static_cast<uint32_t>(f_si10(op)) - a.u32[i])
OP(SFHI) HALVES(f_si10(op) - a.u16[i])
OP(CG) WORDS(a.u32[i] + b.u32[i] < a.u32[i] ? 1u : 0u)
OP(BG) WORDS(b.u32[i] >= a.u32[i] ? 1u : 0u)
OP(ADDX) {
    const Reg a = RA, b = RB, c = RT;
    Reg r;
    for (int i = 0; i < 4; i++) r.u32[i] = a.u32[i] + b.u32[i] + (c.u32[i] & 1);
    RT = r;
    return kNext;
}
OP(SFX) {
    const Reg a = RA, b = RB, c = RT;
    Reg r;
    for (int i = 0; i < 4; i++) r.u32[i] = b.u32[i] - a.u32[i] - (1 - (c.u32[i] & 1));
    RT = r;
    return kNext;
}
OP(CGX) {
    const Reg a = RA, b = RB, c = RT;
    Reg r;
    for (int i = 0; i < 4; i++) r.u32[i] = static_cast<uint32_t>((uint64_t{a.u32[i]} + b.u32[i] + (c.u32[i] & 1)) >> 32);
    RT = r;
    return kNext;
}
OP(BGX) {
    const Reg a = RA, b = RB, c = RT;
    Reg r;
    for (int i = 0; i < 4; i++) r.u32[i] = (c.u32[i] & 1) ? (b.u32[i] >= a.u32[i]) : (b.u32[i] > a.u32[i]);
    RT = r;
    return kNext;
}
OP(MPY) WORDS(static_cast<uint32_t>(int32_t{a.s16[2 * i]} * b.s16[2 * i]))
OP(MPYU) WORDS(uint32_t{a.u16[2 * i]} * b.u16[2 * i])
OP(MPYI) WORDS(static_cast<uint32_t>(int32_t{a.s16[2 * i]} * f_si10(op)))
OP(MPYUI) WORDS(uint32_t{a.u16[2 * i]} * (static_cast<uint32_t>(f_si10(op)) & 0xffff))
OP(MPYH) WORDS((uint32_t{a.u16[2 * i + 1]} * b.u16[2 * i]) << 16)
OP(MPYS) WORDS(static_cast<uint32_t>((int32_t{a.s16[2 * i]} * b.s16[2 * i]) >> 16))
OP(MPYHH) WORDS(static_cast<uint32_t>(int32_t{a.s16[2 * i + 1]} * b.s16[2 * i + 1]))
OP(MPYHHU) WORDS(uint32_t{a.u16[2 * i + 1]} * b.u16[2 * i + 1])
OP(MPYHHA) {
    const Reg a = RA, b = RB;
    Reg r = RT;
    for (int i = 0; i < 4; i++) r.u32[i] += static_cast<uint32_t>(int32_t{a.s16[2 * i + 1]} * b.s16[2 * i + 1]);
    RT = r;
    return kNext;
}
OP(MPYHHAU) {
    const Reg a = RA, b = RB;
    Reg r = RT;
    for (int i = 0; i < 4; i++) r.u32[i] += uint32_t{a.u16[2 * i + 1]} * b.u16[2 * i + 1];
    RT = r;
    return kNext;
}
OP(MPYA) {
    const Reg a = RA, b = RB, c = RC;
    Reg r;
    for (int i = 0; i < 4; i++) r.u32[i] = static_cast<uint32_t>(int32_t{a.s16[2 * i]} * b.s16[2 * i]) + c.u32[i];
    RT4 = r;
    return kNext;
}
OP(CLZ) WORDS(static_cast<uint32_t>(std::countl_zero(a.u32[i])))
OP(CNTB) BYTES(std::popcount(a.u8[i]))
OP(XSBH) HALVES(static_cast<int16_t>(static_cast<int8_t>(a.u8[2 * i])))
OP(XSHW) WORDS(static_cast<uint32_t>(static_cast<int32_t>(a.s16[2 * i])))
OP(XSWD) {
    const Reg a = RA;
    Reg r;
    for (int i = 0; i < 2; i++) r.s64[i] = a.s32[2 * i];
    RT = r;
    return kNext;
}
OP(AVGB) BYTES((a.u8[i] + b.u8[i] + 1) >> 1)
OP(ABSDB) BYTES(a.u8[i] > b.u8[i] ? a.u8[i] - b.u8[i] : b.u8[i] - a.u8[i])
OP(SUMB) {
    const Reg a = RA, b = RB;
    Reg r;
    for (int i = 0; i < 4; i++) {
        r.u16[2 * i] = static_cast<uint16_t>(a.u8[4 * i] + a.u8[4 * i + 1] + a.u8[4 * i + 2] + a.u8[4 * i + 3]);
        r.u16[2 * i + 1] = static_cast<uint16_t>(b.u8[4 * i] + b.u8[4 * i + 1] + b.u8[4 * i + 2] + b.u8[4 * i + 3]);
    }
    RT = r;
    return kNext;
}

// --- Logic ----------------------------------------------------------------------------------------------

OP(AND) WORDS(a.u32[i] & b.u32[i])
OP(OR) WORDS(a.u32[i] | b.u32[i])
OP(XOR) WORDS(a.u32[i] ^ b.u32[i])
OP(NAND) WORDS(~(a.u32[i] & b.u32[i]))
OP(NOR) WORDS(~(a.u32[i] | b.u32[i]))
OP(ANDC) WORDS(a.u32[i] & ~b.u32[i])
OP(ORC) WORDS(a.u32[i] | ~b.u32[i])
OP(EQV) WORDS(~(a.u32[i] ^ b.u32[i]))
OP(ANDI) WORDS(a.u32[i] & static_cast<uint32_t>(f_si10(op)))
OP(ORI) WORDS(a.u32[i] | static_cast<uint32_t>(f_si10(op)))
OP(XORI) WORDS(a.u32[i] ^ static_cast<uint32_t>(f_si10(op)))
OP(ANDHI) HALVES(a.u16[i] & f_si10(op))
OP(ORHI) HALVES(a.u16[i] | f_si10(op))
OP(XORHI) HALVES(a.u16[i] ^ f_si10(op))
OP(ANDBI) BYTES(a.u8[i] & f_i8(op))
OP(ORBI) BYTES(a.u8[i] | f_i8(op))
OP(XORBI) BYTES(a.u8[i] ^ f_i8(op))
OP(ORX) { const Reg a = RA; RT = Reg::from32r(a.u32[0] | a.u32[1] | a.u32[2] | a.u32[3]); return kNext; }
OP(SELB) {
    const Reg a = RA, b = RB, c = RC;
    Reg r;
    for (int i = 0; i < 2; i++) r.u64[i] = (c.u64[i] & b.u64[i]) | (~c.u64[i] & a.u64[i]);
    RT4 = r;
    return kNext;
}
[[gnu::always_inline]] inline Reg shuffle(const Reg& a, const Reg& b, const Reg& c) {
    Reg r;
#if SPU_SIMD_SSE
    const __m128i A = _mm_load_si128(reinterpret_cast<const __m128i*>(a.u8));
    const __m128i B = _mm_load_si128(reinterpret_cast<const __m128i*>(b.u8));
    const __m128i C = _mm_load_si128(reinterpret_cast<const __m128i*>(c.u8));
    const __m128i ones = _mm_set1_epi8(-1), zero = _mm_setzero_si128();
    __m128i idx = _mm_andnot_si128(C, _mm_set1_epi8(0x0f));  // ~c & 15
    __m128i use_a = _mm_cmpeq_epi8(_mm_and_si128(C, _mm_set1_epi8(0x10)), zero);
    __m128i v = _mm_blendv_epi8(_mm_shuffle_epi8(B, idx), _mm_shuffle_epi8(A, idx), use_a);
    __m128i sel40 = _mm_cmpeq_epi8(_mm_and_si128(C, _mm_set1_epi8(0x40)), _mm_set1_epi8(0x40));
    __m128i sel20 = _mm_cmpeq_epi8(_mm_and_si128(C, _mm_set1_epi8(0x20)), _mm_set1_epi8(0x20));
    __m128i special = _mm_and_si128(sel40, _mm_or_si128(_mm_xor_si128(sel20, ones), _mm_set1_epi8(static_cast<char>(0x80))));
    v = _mm_blendv_epi8(v, special, C);  // the top bit of c picks the constant
    _mm_store_si128(reinterpret_cast<__m128i*>(r.u8), v);
#elif SPU_SIMD_NEON
    uint8x16x2_t table = {{vld1q_u8(b.u8), vld1q_u8(a.u8)}};
    uint8x16_t C = vld1q_u8(c.u8);
    uint8x16_t v = vqtbl2q_u8(table, vandq_u8(vmvnq_u8(C), vdupq_n_u8(0x1f)));
    uint8x16_t sel40 = vtstq_u8(C, vdupq_n_u8(0x40)), sel20 = vtstq_u8(C, vdupq_n_u8(0x20));
    uint8x16_t special = vandq_u8(sel40, vorrq_u8(vmvnq_u8(sel20), vdupq_n_u8(0x80)));
    vst1q_u8(r.u8, vbslq_u8(vtstq_u8(C, vdupq_n_u8(0x80)), special, v));
#else
    for (int i = 0; i < 16; i++) r.u8[i] = shuffle_byte(a, b, c.u8[i]);
#endif
    return r;
}
OP(SHUFB) {
    const Reg a = RA, b = RB, c = RC;
    RT4 = shuffle(a, b, c);
    return kNext;
}

// --- Compares -------------------------------------------------------------------------------------------

OP(CEQ) WORDS(mask(a.u32[i] == b.u32[i]))
OP(CEQH) HALVES(a.u16[i] == b.u16[i] ? 0xffff : 0)
OP(CEQB) BYTES(a.u8[i] == b.u8[i] ? 0xff : 0)
OP(CEQI) WORDS(mask(a.s32[i] == f_si10(op)))
OP(CEQHI) HALVES(a.s16[i] == static_cast<int16_t>(f_si10(op)) ? 0xffff : 0)
OP(CEQBI) BYTES(a.u8[i] == static_cast<uint8_t>(f_i8(op)) ? 0xff : 0)
OP(CGT) WORDS(mask(a.s32[i] > b.s32[i]))
OP(CGTH) HALVES(a.s16[i] > b.s16[i] ? 0xffff : 0)
OP(CGTB) BYTES(a.s8[i] > b.s8[i] ? 0xff : 0)
OP(CGTI) WORDS(mask(a.s32[i] > f_si10(op)))
OP(CGTHI) HALVES(a.s16[i] > static_cast<int16_t>(f_si10(op)) ? 0xffff : 0)
OP(CGTBI) BYTES(a.s8[i] > static_cast<int8_t>(f_i8(op)) ? 0xff : 0)
OP(CLGT) WORDS(mask(a.u32[i] > b.u32[i]))
OP(CLGTH) HALVES(a.u16[i] > b.u16[i] ? 0xffff : 0)
OP(CLGTB) BYTES(a.u8[i] > b.u8[i] ? 0xff : 0)
OP(CLGTI) WORDS(mask(a.u32[i] > static_cast<uint32_t>(f_si10(op))))
OP(CLGTHI) HALVES(a.u16[i] > static_cast<uint16_t>(f_si10(op)) ? 0xffff : 0)
OP(CLGTBI) BYTES(a.u8[i] > static_cast<uint8_t>(f_i8(op)) ? 0xff : 0)

// --- Shifts and rotates -----------------------------------------------------------------------------------

OP(SHL) WORDS((b.u32[i] & 63) < 32 ? a.u32[i] << (b.u32[i] & 63) : 0u)
OP(SHLH) HALVES((b.u16[i] & 31) < 16 ? a.u16[i] << (b.u16[i] & 31) : 0)
OP(SHLI) WORDS((f_i7(op) & 63) < 32 ? a.u32[i] << (f_i7(op) & 63) : 0u)
OP(SHLHI) HALVES((f_i7(op) & 31) < 16 ? a.u16[i] << (f_i7(op) & 31) : 0)
OP(ROT) WORDS(std::rotl(a.u32[i], static_cast<int>(b.u32[i] & 31)))
OP(ROTH) HALVES(std::rotl(a.u16[i], static_cast<int>(b.u16[i] & 15)))
OP(ROTI) WORDS(std::rotl(a.u32[i], static_cast<int>(f_i7(op) & 31)))
OP(ROTHI) HALVES(std::rotl(a.u16[i], static_cast<int>(f_i7(op) & 15)))
OP(ROTM) WORDS(((0 - b.u32[i]) & 63) < 32 ? a.u32[i] >> ((0 - b.u32[i]) & 63) : 0u)
OP(ROTHM) HALVES(((0 - b.u16[i]) & 31) < 16 ? a.u16[i] >> ((0 - b.u16[i]) & 31) : 0)
OP(ROTMI) WORDS(((0 - f_i7(op)) & 63) < 32 ? a.u32[i] >> ((0 - f_i7(op)) & 63) : 0u)
OP(ROTHMI) HALVES(((0 - f_i7(op)) & 31) < 16 ? a.u16[i] >> ((0 - f_i7(op)) & 31) : 0)
OP(ROTMA) WORDS(static_cast<uint32_t>(a.s32[i] >> std::min<uint32_t>((0 - b.u32[i]) & 63, 31)))
OP(ROTMAH) HALVES(a.s16[i] >> std::min<uint32_t>((0 - b.u16[i]) & 31, 15))
OP(ROTMAI) WORDS(static_cast<uint32_t>(a.s32[i] >> std::min<uint32_t>((0 - f_i7(op)) & 63, 31)))
OP(ROTMAHI) HALVES(a.s16[i] >> std::min<uint32_t>((0 - f_i7(op)) & 31, 15))

// Quadword forms: in the reversed layout the register as a 128-bit integer is its big-endian value.
// Byte moves within a quadword: result byte i (reversed layout) is source byte i + delta, or zero outside 0..15
// (kRotate: modulo 16 instead).
template <bool kRotate>
[[gnu::always_inline]] inline Reg move_bytes(const Reg& a, int32_t delta) {
    Reg r;
#if SPU_SIMD_SSE
    const __m128i iota = _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    __m128i idx = _mm_add_epi8(iota, _mm_set1_epi8(static_cast<char>(delta)));
    if (kRotate) idx = _mm_and_si128(idx, _mm_set1_epi8(0x0f));
    else idx = _mm_or_si128(idx, _mm_cmpgt_epi8(idx, _mm_set1_epi8(15)));  // >15 or negative: bit 7 zeroes
    __m128i v = _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(a.u8)), idx);
    _mm_store_si128(reinterpret_cast<__m128i*>(r.u8), v);
#elif SPU_SIMD_NEON
    const uint8x16_t iota = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    uint8x16_t idx = vaddq_u8(iota, vdupq_n_u8(static_cast<uint8_t>(delta)));
    if (kRotate) idx = vandq_u8(idx, vdupq_n_u8(0x0f));  // otherwise out-of-range indices give zero
    vst1q_u8(r.u8, vqtbl1q_u8(vld1q_u8(a.u8), idx));
#else
    for (int i = 0; i < 16; i++) {
        int k = i + delta;
        r.u8[i] = kRotate ? a.u8[k & 15] : (k >= 0 && k < 16 ? a.u8[k] : 0);
    }
#endif
    return r;
}
inline int qw_rotate_bytes(Thread& t, uint32_t op, uint32_t n) { RT = move_bytes<true>(RA, -static_cast<int32_t>(n & 15)); return kNext; }
inline int qw_shift_left_bytes(Thread& t, uint32_t op, uint32_t n) {
    n &= 31;
    if (n >= 16) RT = Reg{};
    else RT = move_bytes<false>(RA, -static_cast<int32_t>(n));
    return kNext;
}
inline int qw_shift_right_bytes(Thread& t, uint32_t op, uint32_t n) {  // n = (0 - count) & 31
    n &= 31;
    if (n >= 16) RT = Reg{};
    else RT = move_bytes<false>(RA, static_cast<int32_t>(n));
    return kNext;
}
OP(ROTQBY) { return qw_rotate_bytes(t, op, RB.u32[3]); }
OP(ROTQBYI) { return qw_rotate_bytes(t, op, f_i7(op)); }
OP(ROTQBYBI) { return qw_rotate_bytes(t, op, RB.u32[3] >> 3); }
OP(SHLQBY) { return qw_shift_left_bytes(t, op, RB.u32[3]); }
OP(SHLQBYI) { return qw_shift_left_bytes(t, op, f_i7(op)); }
OP(SHLQBYBI) { return qw_shift_left_bytes(t, op, RB.u32[3] >> 3); }
OP(ROTQMBY) { return qw_shift_right_bytes(t, op, 0 - RB.u32[3]); }
OP(ROTQMBYI) { return qw_shift_right_bytes(t, op, 0 - f_i7(op)); }
OP(ROTQMBYBI) { return qw_shift_right_bytes(t, op, 0 - (RB.u32[3] >> 3)); }
OP(ROTQBI) { RT = from128(rotl128(to128(RA), RB.u32[3] & 7)); return kNext; }
OP(ROTQBII) { RT = from128(rotl128(to128(RA), f_i7(op) & 7)); return kNext; }
OP(SHLQBI) { RT = from128(to128(RA) << (RB.u32[3] & 7)); return kNext; }
OP(SHLQBII) { RT = from128(to128(RA) << (f_i7(op) & 7)); return kNext; }
OP(ROTQMBI) { RT = from128(to128(RA) >> ((0 - RB.u32[3]) & 7)); return kNext; }
OP(ROTQMBII) { RT = from128(to128(RA) >> ((0 - f_i7(op)) & 7)); return kNext; }

// --- Gather and form select masks -------------------------------------------------------------------------

OP(GB) {
    const Reg a = RA;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (a.u32[i] & 1) << i;
    RT = Reg::from32r(v);
    return kNext;
}
OP(GBH) {
    const Reg a = RA;
    uint32_t v = 0;
    for (int i = 0; i < 8; i++) v |= (a.u16[i] & 1u) << i;
    RT = Reg::from32r(v);
    return kNext;
}
OP(GBB) {
    const Reg a = RA;
    uint32_t v = 0;
    for (int i = 0; i < 16; i++) v |= (a.u8[i] & 1u) << i;
    RT = Reg::from32r(v);
    return kNext;
}
OP(FSM) { uint32_t bits = RA.u32[3]; Reg r; for (int i = 0; i < 4; i++) r.u32[i] = mask((bits >> i) & 1); RT = r; return kNext; }
OP(FSMH) { uint32_t bits = RA.u32[3]; Reg r; for (int i = 0; i < 8; i++) r.u16[i] = (bits >> i) & 1 ? 0xffff : 0; RT = r; return kNext; }
OP(FSMB) { uint32_t bits = RA.u32[3]; Reg r; for (int i = 0; i < 16; i++) r.u8[i] = (bits >> i) & 1 ? 0xff : 0; RT = r; return kNext; }

// --- Single precision ---------------------------------------------------------------------------------------

// Four lanes of a + b (kSub: a - b, kMul: a * b), exact SPU results.
template <int kKind>
[[gnu::always_inline]] inline int arith4(Thread& t, uint32_t op) {
    const Reg a = RA, b = RB;
    Reg r;
    for (int i = 0; i < 4; i++) r.f[i] = kKind == 2 ? a.f[i] * b.f[i] : kKind == 1 ? a.f[i] - b.f[i] : a.f[i] + b.f[i];
    if (!(plain4(a) & plain4(b) & plain4(r))) [[unlikely]] {
        for (int i = 0; i < 4; i++)
            r.f[i] = kKind == 2 ? spu_mul(a.f[i], b.f[i]) : spu_add(a.f[i], kKind == 1 ? -b.f[i] : b.f[i]);
    }
    RT = r;
    return kNext;
}
OP(FA) { return arith4<0>(t, op); }
OP(FS) { return arith4<1>(t, op); }
OP(FM) { return arith4<2>(t, op); }
OP(FMA) { const Reg a = RA, b = RB, c = RC; return fma4<false, false>(t, op, a, b, c, RT4); }
OP(FMS) { const Reg a = RA, b = RB, c = RC; return fma4<true, false>(t, op, a, b, c, RT4); }
OP(FNMS) { const Reg a = RA, b = RB, c = RC; return fma4<true, true>(t, op, a, b, c, RT4); }

OP(FCEQ) WORDS(mask(cmp_value(a.f[i]) == cmp_value(b.f[i])))
OP(FCMEQ) WORDS(mask(std::fabs(cmp_value(a.f[i])) == std::fabs(cmp_value(b.f[i]))))
OP(FCGT) WORDS(mask(cmp_value(a.f[i]) > cmp_value(b.f[i])))
OP(FCMGT) WORDS(mask(std::fabs(cmp_value(a.f[i])) > std::fabs(cmp_value(b.f[i]))))
OP(FREST) {
    const Reg a = RA;
    Reg r;
    for (int i = 0; i < 4; i++) {
        uint32_t v = a.u32[i];
        r.u32[i] = frest_fraction[(v >> 18) & 0x1f] | frest_exponent((v >> 23) & 0xff) | (v & 0x80000000);
    }
    RT = r;
    return kNext;
}
OP(FRSQEST) {
    const Reg a = RA;
    Reg r;
    for (int i = 0; i < 4; i++) {
        uint32_t v = a.u32[i];
        r.u32[i] = frsqest_fraction[(v >> 18) & 0x3f] | frsqest_exponent((v >> 23) & 0xff);
    }
    RT = r;
    return kNext;
}
OP(FI) {
    // Interpolates the estimate in rb (base and step from its fraction) with the low fraction bits of ra.
    const Reg a = RA, b = RB;
    Reg r;
    for (int i = 0; i < 4; i++) {
        float base = std::bit_cast<float>((b.u32[i] & 0x007ffc00) | 0x3f800000);
        float step = static_cast<float>(b.u32[i] & 0x3ff) * std::exp2(-13.0f);
        float y = static_cast<float>(a.u32[i] & 0x7ffff) * std::exp2(-19.0f);
        uint32_t frac = std::bit_cast<uint32_t>(base - step * y) & ~0xff800000u;
        r.u32[i] = (b.u32[i] & 0xff800000) | frac;
    }
    RT = r;
    return kNext;
}
OP(CSFLT) WORDS(std::bit_cast<uint32_t>(std::ldexp(static_cast<float>(a.s32[i]), static_cast<int>(f_i8(op)) - 155)))
OP(CUFLT) WORDS(std::bit_cast<uint32_t>(std::ldexp(static_cast<float>(a.u32[i]), static_cast<int>(f_i8(op)) - 155)))
inline uint32_t to_signed(float f, int scale) {
    uint32_t bits = std::bit_cast<uint32_t>(f);
    if ((bits & 0x7f800000) == 0x7f800000) return (bits >> 31) ? 0x80000000u : 0x7fffffffu;
    double v = std::ldexp(static_cast<double>(f), scale);
    if (v >= 2147483648.0) return 0x7fffffff;
    if (v <= -2147483648.0) return 0x80000000;
    return static_cast<uint32_t>(static_cast<int32_t>(v));
}
inline uint32_t to_unsigned(float f, int scale) {
    uint32_t bits = std::bit_cast<uint32_t>(f);
    if (bits >> 31) return 0;
    if ((bits & 0x7f800000) == 0x7f800000) return 0xffffffffu;
    double v = std::ldexp(static_cast<double>(f), scale);
    if (v >= 4294967296.0) return 0xffffffff;
    return static_cast<uint32_t>(v);
}
OP(CFLTS) WORDS(to_signed(a.f[i], 173 - static_cast<int>(f_i8(op))))
OP(CFLTU) WORDS(to_unsigned(a.f[i], 173 - static_cast<int>(f_i8(op))))
OP(FSCRRD) { RT = Reg{}; return kNext; }
OP(FSCRWR) { return kNext; }
OP(FESD) {
    const Reg a = RA;
    Reg r;
    r.d[0] = a.f[1];
    r.d[1] = a.f[3];
    RT = r;
    return kNext;
}
OP(FRDS) {
    const Reg a = RA;
    Reg r{};
    r.f[1] = static_cast<float>(a.d[0]);
    r.f[3] = static_cast<float>(a.d[1]);
    RT = r;
    return kNext;
}

// --- Double precision -------------------------------------------------------------------------------------

OP(DFA) DOUBLES(a.d[i] + b.d[i])
OP(DFS) DOUBLES(a.d[i] - b.d[i])
OP(DFM) DOUBLES(a.d[i] * b.d[i])
OP(DFMA) DOUBLES(std::fma(a.d[i], b.d[i], c.d[i]))
OP(DFMS) DOUBLES(std::fma(a.d[i], b.d[i], -c.d[i]))
OP(DFNMS) DOUBLES(-std::fma(a.d[i], b.d[i], -c.d[i]))
OP(DFNMA) DOUBLES(-std::fma(a.d[i], b.d[i], c.d[i]))
inline int dcompare(Thread& t, uint32_t op, int kind) {
    const Reg a = RA, b = RB;
    Reg r;
    for (int i = 0; i < 2; i++) {
        double x = a.d[i], y = b.d[i];
        if (kind & 2) { x = std::fabs(x); y = std::fabs(y); }
        r.u64[i] = ((kind & 1) ? x > y : x == y) ? ~0ull : 0;
    }
    RT = r;
    return kNext;
}
OP(DFCEQ) { return dcompare(t, op, 0); }
OP(DFCGT) { return dcompare(t, op, 1); }
OP(DFCMEQ) { return dcompare(t, op, 2); }
OP(DFCMGT) { return dcompare(t, op, 3); }
OP(DFTSV) {
    const Reg a = RA;
    uint32_t classes = f_i7(op);
    Reg r;
    for (int i = 0; i < 2; i++) {
        double x = a.d[i];
        bool neg = std::signbit(x);
        bool hit = false;
        switch (std::fpclassify(x)) {
        case FP_NAN: hit = classes & 0x40; break;
        case FP_INFINITE: hit = classes & (neg ? 0x10 : 0x20); break;
        case FP_ZERO: hit = classes & (neg ? 0x04 : 0x08); break;
        case FP_SUBNORMAL: hit = classes & (neg ? 0x01 : 0x02); break;
        default: break;
        }
        r.u64[i] = hit ? ~0ull : 0;
    }
    RT = r;
    return kNext;
}

#undef OP
#undef WORDS
#undef HALVES
#undef BYTES
#undef FLOATS
#undef DOUBLES
#undef RT
#undef RA
#undef RB
#undef RC
#undef RT4

}  // namespace spu::ops
