// VMX (AltiVec) helpers for recompiled code.
//
// A V128 holds its 16 bytes in guest (big-endian) order: byte 0 is the most significant byte of element 0.
// That makes loads, stores and all byte permutes (vperm, vsldoi, splats, merges) plain byte copies; the
// arithmetic helpers read and write each element with a byte swap. Floating point helpers follow the Cell's
// default non-Java mode: denormal inputs and results are flushed to zero.
#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "ppu/context.h"

namespace ppu {

// --- Element access ----------------------------------------------------------------------------

inline uint32_t u32(const V128& v, int i) { uint32_t x; std::memcpy(&x, v.b + 4 * i, 4); return __builtin_bswap32(x); }
inline uint16_t u16(const V128& v, int i) { uint16_t x; std::memcpy(&x, v.b + 2 * i, 2); return __builtin_bswap16(x); }
inline int32_t s32(const V128& v, int i) { return static_cast<int32_t>(u32(v, i)); }
inline int16_t s16(const V128& v, int i) { return static_cast<int16_t>(u16(v, i)); }
inline float f32(const V128& v, int i) { return std::bit_cast<float>(u32(v, i)); }

inline void set_u32(V128& v, int i, uint32_t x) { x = __builtin_bswap32(x); std::memcpy(v.b + 4 * i, &x, 4); }
inline void set_u16(V128& v, int i, uint16_t x) { x = __builtin_bswap16(x); std::memcpy(v.b + 2 * i, &x, 2); }
inline void set_f32(V128& v, int i, float x) { set_u32(v, i, std::bit_cast<uint32_t>(x)); }

inline float ftz(float x) { return std::fpclassify(x) == FP_SUBNORMAL ? std::copysign(0.0f, x) : x; }

template <class Op>
inline V128 map_f32(const V128& a, Op op) {
    V128 r;
    for (int i = 0; i < 4; i++) set_f32(r, i, ftz(op(ftz(f32(a, i)))));
    return r;
}

template <class Op>
inline V128 map2_f32(const V128& a, const V128& b, Op op) {
    V128 r;
    for (int i = 0; i < 4; i++) set_f32(r, i, ftz(op(ftz(f32(a, i)), ftz(f32(b, i)))));
    return r;
}

template <class Op>
inline V128 map2_u32(const V128& a, const V128& b, Op op) {
    V128 r;
    for (int i = 0; i < 4; i++) set_u32(r, i, op(u32(a, i), u32(b, i)));
    return r;
}

template <class Op>
inline V128 map2_u16(const V128& a, const V128& b, Op op) {
    V128 r;
    for (int i = 0; i < 8; i++) set_u16(r, i, op(u16(a, i), u16(b, i)));
    return r;
}

template <class Op>
inline V128 map2_u8(const V128& a, const V128& b, Op op) {
    V128 r;
    for (int i = 0; i < 16; i++) r.b[i] = op(a.b[i], b.b[i]);
    return r;
}

// --- Loads and stores --------------------------------------------------------------------------

inline V128 lvx(uint64_t ea) { V128 r; std::memcpy(r.b, host(ea & ~uint64_t{15}), 16); return r; }
inline void stvx(uint64_t ea, const V128& v) { std::memcpy(host(ea & ~uint64_t{15}), v.b, 16); }

// lvebx/lvehx/lvewx: the addressed element lands in its natural position; loading the whole aligned
// quadword gives the same bytes there (the rest of the register is undefined).
inline V128 lve(uint64_t ea) { return lvx(ea); }

inline void stvebx(uint64_t ea, const V128& v) { write8(ea, v.b[ea & 15]); }
inline void stvehx(uint64_t ea, const V128& v) { ea &= ~uint64_t{1}; std::memcpy(host(ea), v.b + (ea & 15), 2); }
inline void stvewx(uint64_t ea, const V128& v) { ea &= ~uint64_t{3}; std::memcpy(host(ea), v.b + (ea & 15), 4); }

inline V128 lvsl(uint64_t ea) {
    V128 r;
    for (int i = 0; i < 16; i++) r.b[i] = static_cast<uint8_t>((ea & 15) + i);
    return r;
}

inline V128 lvsr(uint64_t ea) {
    V128 r;
    for (int i = 0; i < 16; i++) r.b[i] = static_cast<uint8_t>(16 - (ea & 15) + i);
    return r;
}

// Cell-specific unaligned loads/stores: lvlx/stvlx cover from ea to the end of its quadword (left part of
// the register), lvrx/stvrx from the start of the quadword up to ea (right part of the register).
inline V128 lvlx(uint64_t ea) {
    V128 r{};
    unsigned sh = ea & 15;
    std::memcpy(r.b, host(ea), 16 - sh);
    return r;
}

inline V128 lvrx(uint64_t ea) {
    V128 r{};
    unsigned sh = ea & 15;
    if (sh) std::memcpy(r.b + 16 - sh, host(ea & ~uint64_t{15}), sh);
    return r;
}

inline void stvlx(uint64_t ea, const V128& v) { std::memcpy(host(ea), v.b, 16 - (ea & 15)); }

inline void stvrx(uint64_t ea, const V128& v) {
    unsigned sh = ea & 15;
    if (sh) std::memcpy(host(ea & ~uint64_t{15}), v.b + 16 - sh, sh);
}

// --- Logic and permutes ------------------------------------------------------------------------

inline V128 vand(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x & y); }); }
inline V128 vandc(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x & ~y); }); }
inline V128 vor(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x | y); }); }
inline V128 vnor(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(~(x | y)); }); }
inline V128 vxor(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x ^ y); }); }

inline V128 vsel(const V128& a, const V128& b, const V128& c) {
    V128 r;
    for (int i = 0; i < 16; i++) r.b[i] = static_cast<uint8_t>((a.b[i] & ~c.b[i]) | (b.b[i] & c.b[i]));
    return r;
}

inline V128 vperm(const V128& a, const V128& b, const V128& c) {
    uint8_t both[32];
    std::memcpy(both, a.b, 16);
    std::memcpy(both + 16, b.b, 16);
    V128 r;
    for (int i = 0; i < 16; i++) r.b[i] = both[c.b[i] & 31];
    return r;
}

inline V128 vsldoi(const V128& a, const V128& b, unsigned sh) {
    uint8_t both[32];
    std::memcpy(both, a.b, 16);
    std::memcpy(both + 16, b.b, 16);
    V128 r;
    std::memcpy(r.b, both + (sh & 15), 16);
    return r;
}

inline V128 vspltb(const V128& b, unsigned i) { V128 r; std::memset(r.b, b.b[i & 15], 16); return r; }
inline V128 vsplth(const V128& b, unsigned i) { V128 r; for (int k = 0; k < 8; k++) std::memcpy(r.b + 2 * k, b.b + 2 * (i & 7), 2); return r; }
inline V128 vspltw(const V128& b, unsigned i) { V128 r; for (int k = 0; k < 4; k++) std::memcpy(r.b + 4 * k, b.b + 4 * (i & 3), 4); return r; }

inline V128 vspltisb(int v) { V128 r; std::memset(r.b, static_cast<uint8_t>(v), 16); return r; }
inline V128 vspltish(int v) { V128 r; for (int k = 0; k < 8; k++) set_u16(r, k, static_cast<uint16_t>(v)); return r; }
inline V128 vspltisw(int v) { V128 r; for (int k = 0; k < 4; k++) set_u32(r, k, static_cast<uint32_t>(v)); return r; }

// Merges interleave elements of the high (first) or low (second) halves of a and b.
inline V128 vmrg(const V128& a, const V128& b, unsigned size, bool low) {
    V128 r;
    unsigned half = low ? 8 : 0;
    for (unsigned k = 0; k < 8 / size; k++) {
        std::memcpy(r.b + 2 * k * size, a.b + half + k * size, size);
        std::memcpy(r.b + 2 * k * size + size, b.b + half + k * size, size);
    }
    return r;
}

// Whole-register shifts: vsl/vsr by bits (0-7, from the last byte of b), vslo/vsro by octets.
inline V128 vslo(const V128& a, const V128& b) {
    unsigned n = (b.b[15] >> 3) & 15;
    V128 r{};
    std::memcpy(r.b, a.b + n, 16 - n);
    return r;
}

inline V128 vsro(const V128& a, const V128& b) {
    unsigned n = (b.b[15] >> 3) & 15;
    V128 r{};
    std::memcpy(r.b + n, a.b, 16 - n);
    return r;
}

inline V128 vsl(const V128& a, const V128& b) {
    unsigned n = b.b[15] & 7;
    V128 r;
    for (int i = 0; i < 16; i++) r.b[i] = static_cast<uint8_t>((a.b[i] << n) | (n && i < 15 ? a.b[i + 1] >> (8 - n) : 0));
    return r;
}

inline V128 vsr(const V128& a, const V128& b) {
    unsigned n = b.b[15] & 7;
    V128 r;
    for (int i = 0; i < 16; i++) r.b[i] = static_cast<uint8_t>((a.b[i] >> n) | (n && i > 0 ? a.b[i - 1] << (8 - n) : 0));
    return r;
}

// --- Integer arithmetic ------------------------------------------------------------------------

inline V128 vaddubm(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x + y); }); }
inline V128 vadduhm(const V128& a, const V128& b) { return map2_u16(a, b, [](uint16_t x, uint16_t y) { return uint16_t(x + y); }); }
inline V128 vadduwm(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return x + y; }); }
inline V128 vsububm(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x - y); }); }
inline V128 vsubuhm(const V128& a, const V128& b) { return map2_u16(a, b, [](uint16_t x, uint16_t y) { return uint16_t(x - y); }); }
inline V128 vsubuwm(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return x - y; }); }

inline int32_t sat32(Context& ctx, int64_t v) {
    if (v > INT32_MAX) { ctx.vscr |= 1; return INT32_MAX; }
    if (v < INT32_MIN) { ctx.vscr |= 1; return INT32_MIN; }
    return static_cast<int32_t>(v);
}

inline V128 vaddsws(Context& ctx, const V128& a, const V128& b) {
    V128 r;
    for (int i = 0; i < 4; i++) set_u32(r, i, static_cast<uint32_t>(sat32(ctx, int64_t{s32(a, i)} + s32(b, i))));
    return r;
}

inline V128 vsubsws(Context& ctx, const V128& a, const V128& b) {
    V128 r;
    for (int i = 0; i < 4; i++) set_u32(r, i, static_cast<uint32_t>(sat32(ctx, int64_t{s32(a, i)} - s32(b, i))));
    return r;
}

// vsumsws: element 3 = saturate(sum of a's elements + b[3]); the others are zero.
inline V128 vsumsws(Context& ctx, const V128& a, const V128& b) {
    int64_t sum = s32(b, 3);
    for (int i = 0; i < 4; i++) sum += s32(a, i);
    V128 r{};
    set_u32(r, 3, static_cast<uint32_t>(sat32(ctx, sum)));
    return r;
}

inline V128 vmaxsw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return int32_t(x) > int32_t(y) ? x : y; }); }
inline V128 vminsw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return int32_t(x) < int32_t(y) ? x : y; }); }
inline V128 vmaxuw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return x > y ? x : y; }); }
inline V128 vminuw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return x < y ? x : y; }); }

inline V128 vslw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return x << (y & 31); }); }
inline V128 vsrw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return x >> (y & 31); }); }
inline V128 vsraw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return uint32_t(int32_t(x) >> (y & 31)); }); }
inline V128 vrlw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return std::rotl(x, int(y & 31)); }); }
inline V128 vslh(const V128& a, const V128& b) { return map2_u16(a, b, [](uint16_t x, uint16_t y) { return uint16_t(x << (y & 15)); }); }
inline V128 vsrh(const V128& a, const V128& b) { return map2_u16(a, b, [](uint16_t x, uint16_t y) { return uint16_t(x >> (y & 15)); }); }
inline V128 vsrah(const V128& a, const V128& b) { return map2_u16(a, b, [](uint16_t x, uint16_t y) { return uint16_t(int16_t(x) >> (y & 15)); }); }
inline V128 vslb(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x << (y & 7)); }); }
inline V128 vsrb(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x >> (y & 7)); }); }
inline V128 vsrab(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(int8_t(x) >> (y & 7)); }); }

// Packs keep the low half of each element: a's elements first, then b's.
inline V128 vpkuwum(const V128& a, const V128& b) {
    V128 r;
    for (int i = 0; i < 4; i++) { set_u16(r, i, static_cast<uint16_t>(u32(a, i))); set_u16(r, i + 4, static_cast<uint16_t>(u32(b, i))); }
    return r;
}

inline V128 vpkuhum(const V128& a, const V128& b) {
    V128 r;
    for (int i = 0; i < 8; i++) { r.b[i] = static_cast<uint8_t>(u16(a, i)); r.b[i + 8] = static_cast<uint8_t>(u16(b, i)); }
    return r;
}

// Unpacks sign-extend the high (first) or low (second) half of b.
inline V128 vupksh(const V128& b, bool low) {
    V128 r;
    for (int i = 0; i < 4; i++) set_u32(r, i, static_cast<uint32_t>(int32_t{s16(b, i + (low ? 4 : 0))}));
    return r;
}

inline V128 vupksb(const V128& b, bool low) {
    V128 r;
    for (int i = 0; i < 8; i++) set_u16(r, i, static_cast<uint16_t>(int16_t{static_cast<int8_t>(b.b[i + (low ? 8 : 0)])}));
    return r;
}

// --- Floating point ----------------------------------------------------------------------------

inline V128 vaddfp(const V128& a, const V128& b) { return map2_f32(a, b, [](float x, float y) { return x + y; }); }
inline V128 vsubfp(const V128& a, const V128& b) { return map2_f32(a, b, [](float x, float y) { return x - y; }); }
inline V128 vmaxfp(const V128& a, const V128& b) { return map2_f32(a, b, [](float x, float y) { return x > y ? x : y; }); }
inline V128 vminfp(const V128& a, const V128& b) { return map2_f32(a, b, [](float x, float y) { return x < y ? x : y; }); }

// vmaddfp: a * c + b, fused. vnmsubfp: -(a * c - b), fused.
inline V128 vmaddfp(const V128& a, const V128& b, const V128& c) {
    V128 r;
    for (int i = 0; i < 4; i++) set_f32(r, i, ftz(std::fma(ftz(f32(a, i)), ftz(f32(c, i)), ftz(f32(b, i)))));
    return r;
}

inline V128 vnmsubfp(const V128& a, const V128& b, const V128& c) {
    V128 r;
    for (int i = 0; i < 4; i++) set_f32(r, i, ftz(-std::fma(ftz(f32(a, i)), ftz(f32(c, i)), -ftz(f32(b, i)))));
    return r;
}

inline V128 vrefp(const V128& b) { return map_f32(b, [](float x) { return 1.0f / x; }); }
inline V128 vrsqrtefp(const V128& b) { return map_f32(b, [](float x) { return 1.0f / std::sqrt(x); }); }
inline V128 vexptefp(const V128& b) { return map_f32(b, [](float x) { return std::exp2(x); }); }
inline V128 vlogefp(const V128& b) { return map_f32(b, [](float x) { return std::log2(x); }); }
inline V128 vrfin(const V128& b) { return map_f32(b, [](float x) { return std::nearbyint(x); }); }
inline V128 vrfiz(const V128& b) { return map_f32(b, [](float x) { return std::trunc(x); }); }
inline V128 vrfip(const V128& b) { return map_f32(b, [](float x) { return std::ceil(x); }); }
inline V128 vrfim(const V128& b) { return map_f32(b, [](float x) { return std::floor(x); }); }

// Integer <-> float conversions, scaled by 2^-uimm and 2^uimm.
inline V128 vcfsx(const V128& b, unsigned uimm) {
    V128 r;
    for (int i = 0; i < 4; i++) set_f32(r, i, std::ldexp(static_cast<float>(s32(b, i)), -int(uimm)));
    return r;
}

inline V128 vcfux(const V128& b, unsigned uimm) {
    V128 r;
    for (int i = 0; i < 4; i++) set_f32(r, i, std::ldexp(static_cast<float>(u32(b, i)), -int(uimm)));
    return r;
}

inline V128 vctsxs(Context& ctx, const V128& b, unsigned uimm) {
    V128 r;
    for (int i = 0; i < 4; i++) {
        double x = std::ldexp(static_cast<double>(ftz(f32(b, i))), int(uimm));
        int32_t v;
        if (std::isnan(x)) v = 0;
        else if (x >= 2147483647.0) { v = INT32_MAX; ctx.vscr |= 1; }
        else if (x < -2147483648.0) { v = INT32_MIN; ctx.vscr |= 1; }
        else v = static_cast<int32_t>(std::trunc(x));
        set_u32(r, i, static_cast<uint32_t>(v));
    }
    return r;
}

inline V128 vctuxs(Context& ctx, const V128& b, unsigned uimm) {
    V128 r;
    for (int i = 0; i < 4; i++) {
        double x = std::ldexp(static_cast<double>(ftz(f32(b, i))), int(uimm));
        uint32_t v;
        if (std::isnan(x)) v = 0;
        else if (x >= 4294967295.0) { v = UINT32_MAX; ctx.vscr |= 1; }
        else if (x < 0.0) { v = 0; if (x <= -1.0) ctx.vscr |= 1; }
        else v = static_cast<uint32_t>(std::trunc(x));
        set_u32(r, i, v);
    }
    return r;
}

// --- Compares ----------------------------------------------------------------------------------

template <class Pred>
inline V128 vcmp_f32(const V128& a, const V128& b, Pred pred) {
    V128 r;
    for (int i = 0; i < 4; i++) set_u32(r, i, pred(ftz(f32(a, i)), ftz(f32(b, i))) ? ~0u : 0u);
    return r;
}

inline V128 vcmpeqfp(const V128& a, const V128& b) { return vcmp_f32(a, b, [](float x, float y) { return x == y; }); }
inline V128 vcmpgtfp(const V128& a, const V128& b) { return vcmp_f32(a, b, [](float x, float y) { return x > y; }); }
inline V128 vcmpgefp(const V128& a, const V128& b) { return vcmp_f32(a, b, [](float x, float y) { return x >= y; }); }

// vcmpbfp: bit 0 set when a > b, bit 1 set when a < -b (out of bounds); NaNs set both.
inline V128 vcmpbfp(const V128& a, const V128& b) {
    V128 r;
    for (int i = 0; i < 4; i++) {
        float x = ftz(f32(a, i)), y = ftz(f32(b, i));
        bool nan = std::isnan(x) || std::isnan(y);
        uint32_t v = (nan || !(x <= y) ? 0x80000000u : 0) | (nan || !(x >= -y) ? 0x40000000u : 0);
        set_u32(r, i, v);
    }
    return r;
}

inline V128 vcmpequb(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x == y ? 0xFF : 0); }); }
inline V128 vcmpequh(const V128& a, const V128& b) { return map2_u16(a, b, [](uint16_t x, uint16_t y) { return uint16_t(x == y ? 0xFFFF : 0); }); }
inline V128 vcmpequw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return x == y ? ~0u : 0u; }); }
inline V128 vcmpgtub(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(x > y ? 0xFF : 0); }); }
inline V128 vcmpgtuh(const V128& a, const V128& b) { return map2_u16(a, b, [](uint16_t x, uint16_t y) { return uint16_t(x > y ? 0xFFFF : 0); }); }
inline V128 vcmpgtuw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return x > y ? ~0u : 0u; }); }
inline V128 vcmpgtsb(const V128& a, const V128& b) { return map2_u8(a, b, [](uint8_t x, uint8_t y) { return uint8_t(int8_t(x) > int8_t(y) ? 0xFF : 0); }); }
inline V128 vcmpgtsh(const V128& a, const V128& b) { return map2_u16(a, b, [](uint16_t x, uint16_t y) { return uint16_t(int16_t(x) > int16_t(y) ? 0xFFFF : 0); }); }
inline V128 vcmpgtsw(const V128& a, const V128& b) { return map2_u32(a, b, [](uint32_t x, uint32_t y) { return int32_t(x) > int32_t(y) ? ~0u : 0u; }); }

// Record forms set CR6: bit 0 when every element compared true, bit 2 when every element compared false.
inline void vcmp_record(Context& ctx, const V128& r) {
    bool all = true, none = true;
    for (uint8_t b : r.b) { all = all && b == 0xFF; none = none && b == 0; }
    ctx.cr[24] = all;
    ctx.cr[25] = 0;
    ctx.cr[26] = none;
    ctx.cr[27] = 0;
}

// vcmpbfp. sets only CR6 bit 2, when every element is within bounds.
inline void vcmpbfp_record(Context& ctx, const V128& r) {
    bool in = true;
    for (uint8_t b : r.b) in = in && b == 0;
    ctx.cr[24] = 0;
    ctx.cr[25] = 0;
    ctx.cr[26] = in;
    ctx.cr[27] = 0;
}

// --- VSCR --------------------------------------------------------------------------------------

inline V128 mfvscr(const Context& ctx) { V128 r{}; set_u32(r, 3, ctx.vscr); return r; }
inline void mtvscr(Context& ctx, const V128& b) { ctx.vscr = u32(b, 3); }

}  // namespace ppu
