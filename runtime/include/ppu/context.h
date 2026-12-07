// PPU state and guest memory access for recompiled code.
//
// Every recompiled guest function has the signature `void sub_XXXXXXXX(ppu::Context&)`. Guest memory is a
// single host region of 4 GB starting at ppu::g_base; a guest address is an offset into it. The PS3 is
// big-endian, so every memory access swaps bytes; registers are kept in host order.
#pragma once

#include <bit>
#include <cstdint>
#include <cstring>

namespace ppu {

struct alignas(16) V128 {
    uint8_t b[16];
};

struct Context {
    uint64_t r[32];   // general purpose registers
    double f[32];     // floating point registers
    V128 v[32];       // vector registers (VMX)
    uint64_t lr;
    uint64_t ctr;
    uint8_t cr[32];   // one byte per condition register bit: field n is cr[4n+0..3] = LT, GT, EQ, SO
    uint8_t xer_so;
    uint8_t xer_ov;
    uint8_t xer_ca;
    uint32_t fpscr;
    uint32_t vscr;
    uint32_t vrsave;
    // lwarx/ldarx reservation.
    uint32_t reserve_addr;
    uint64_t reserve_value;
    bool reserve_valid;
};

using Function = void (*)(Context&);

// Host address of guest address 0. Set by the runtime before any guest code runs.
extern uint8_t* g_base;

inline uint8_t* host(uint64_t addr) { return g_base + static_cast<uint32_t>(addr); }

// --- Memory ------------------------------------------------------------------------------------

inline uint8_t read8(uint64_t a) { return *host(a); }
inline uint16_t read16(uint64_t a) { uint16_t v; std::memcpy(&v, host(a), 2); return __builtin_bswap16(v); }
inline uint32_t read32(uint64_t a) { uint32_t v; std::memcpy(&v, host(a), 4); return __builtin_bswap32(v); }
inline uint64_t read64(uint64_t a) { uint64_t v; std::memcpy(&v, host(a), 8); return __builtin_bswap64(v); }

inline void write8(uint64_t a, uint8_t v) { *host(a) = v; }
inline void write16(uint64_t a, uint16_t v) { v = __builtin_bswap16(v); std::memcpy(host(a), &v, 2); }
inline void write32(uint64_t a, uint32_t v) { v = __builtin_bswap32(v); std::memcpy(host(a), &v, 4); }
inline void write64(uint64_t a, uint64_t v) { v = __builtin_bswap64(v); std::memcpy(host(a), &v, 8); }

inline double read_f32(uint64_t a) { return std::bit_cast<float>(read32(a)); }
inline double read_f64(uint64_t a) { return std::bit_cast<double>(read64(a)); }
inline void write_f32(uint64_t a, double v) { write32(a, std::bit_cast<uint32_t>(static_cast<float>(v))); }
inline void write_f64(uint64_t a, double v) { write64(a, std::bit_cast<uint64_t>(v)); }

// --- Integer helpers ---------------------------------------------------------------------------

// Low 32 bits copied into both halves, as the 32-bit rotate instructions see them.
inline uint64_t dup32(uint32_t x) { return (uint64_t{x} << 32) | x; }

inline uint64_t rotl64(uint64_t x, unsigned n) { return std::rotl(x, static_cast<int>(n & 63)); }
inline uint32_t rotl32(uint32_t x, unsigned n) { return std::rotl(x, static_cast<int>(n & 31)); }

// a + b + carry_in, returning the sum and setting carry to the carry out.
inline uint64_t add_carry(uint64_t a, uint64_t b, uint64_t carry_in, uint8_t& carry) {
    uint64_t s1, s2;
    bool c1 = __builtin_add_overflow(a, b, &s1);
    bool c2 = __builtin_add_overflow(s1, carry_in, &s2);
    carry = c1 || c2;
    return s2;
}

inline uint64_t mulh64(int64_t a, int64_t b) { return static_cast<uint64_t>((__int128{a} * b) >> 64); }
inline uint64_t mulhu64(uint64_t a, uint64_t b) {
    return static_cast<uint64_t>((static_cast<unsigned __int128>(a) * b) >> 64);
}

inline uint64_t cntlz32(uint32_t x) { return x ? __builtin_clz(x) : 32; }
inline uint64_t cntlz64(uint64_t x) { return x ? __builtin_clzll(x) : 64; }

// Shift right algebraic with the carry rule of sraw/srawi/srad/sradi: CA is set when the source is negative
// and any 1 bits were shifted out.
inline uint64_t sraw(Context& ctx, uint64_t rs, unsigned n) {
    int32_t s = static_cast<int32_t>(rs);
    if (n > 31) {
        ctx.xer_ca = s < 0;
        return static_cast<uint64_t>(static_cast<int64_t>(s >> 31));
    }
    int32_t r = s >> n;
    ctx.xer_ca = s < 0 && (static_cast<uint32_t>(s) & ((1u << n) - 1)) != 0;
    return static_cast<uint64_t>(static_cast<int64_t>(r));
}

inline uint64_t srad(Context& ctx, uint64_t rs, unsigned n) {
    int64_t s = static_cast<int64_t>(rs);
    if (n > 63) {
        ctx.xer_ca = s < 0;
        return static_cast<uint64_t>(s >> 63);
    }
    int64_t r = s >> n;
    ctx.xer_ca = s < 0 && n != 0 && (static_cast<uint64_t>(s) & ((uint64_t{1} << n) - 1)) != 0;
    return static_cast<uint64_t>(r);
}

inline uint64_t divw(uint64_t a, uint64_t b) {
    int32_t x = static_cast<int32_t>(a), y = static_cast<int32_t>(b);
    if (y == 0 || (x == INT32_MIN && y == -1)) return 0;
    return static_cast<uint32_t>(x / y);
}
inline uint64_t divwu(uint64_t a, uint64_t b) {
    uint32_t x = static_cast<uint32_t>(a), y = static_cast<uint32_t>(b);
    return y ? x / y : 0;
}
inline uint64_t divd(uint64_t a, uint64_t b) {
    int64_t x = static_cast<int64_t>(a), y = static_cast<int64_t>(b);
    if (y == 0 || (x == INT64_MIN && y == -1)) return 0;
    return static_cast<uint64_t>(x / y);
}
inline uint64_t divdu(uint64_t a, uint64_t b) { return b ? a / b : 0; }

// --- Condition register ------------------------------------------------------------------------

inline void set_cr_signed(Context& ctx, unsigned field, int64_t a, int64_t b) {
    uint8_t* c = &ctx.cr[field * 4];
    c[0] = a < b;
    c[1] = a > b;
    c[2] = a == b;
    c[3] = ctx.xer_so;
}

inline void set_cr_unsigned(Context& ctx, unsigned field, uint64_t a, uint64_t b) {
    uint8_t* c = &ctx.cr[field * 4];
    c[0] = a < b;
    c[1] = a > b;
    c[2] = a == b;
    c[3] = ctx.xer_so;
}

inline void set_cr0(Context& ctx, uint64_t result) { set_cr_signed(ctx, 0, static_cast<int64_t>(result), 0); }

inline uint32_t get_cr(const Context& ctx) {
    uint32_t v = 0;
    for (int i = 0; i < 32; i++) v |= uint32_t{ctx.cr[i] & 1u} << (31 - i);
    return v;
}

inline void set_cr_fields(Context& ctx, uint32_t value, unsigned field_mask) {
    for (int f = 0; f < 8; f++) {
        if (field_mask & (0x80u >> f)) {
            for (int b = 0; b < 4; b++) ctx.cr[f * 4 + b] = (value >> (31 - (f * 4 + b))) & 1;
        }
    }
}

inline uint64_t get_xer(const Context& ctx) {
    return (uint64_t{ctx.xer_so} << 31) | (uint64_t{ctx.xer_ov} << 30) | (uint64_t{ctx.xer_ca} << 29);
}

inline void set_xer(Context& ctx, uint64_t v) {
    ctx.xer_so = (v >> 31) & 1;
    ctx.xer_ov = (v >> 30) & 1;
    ctx.xer_ca = (v >> 29) & 1;
}

// --- Reservations (lwarx/stwcx., ldarx/stdcx.) ---------------------------------------------------

inline uint64_t lwarx(Context& ctx, uint64_t a) {
    uint32_t raw = __atomic_load_n(reinterpret_cast<uint32_t*>(host(a)), __ATOMIC_ACQUIRE);
    ctx.reserve_addr = static_cast<uint32_t>(a);
    ctx.reserve_value = raw;
    ctx.reserve_valid = true;
    return __builtin_bswap32(raw);
}

inline uint64_t ldarx(Context& ctx, uint64_t a) {
    uint64_t raw = __atomic_load_n(reinterpret_cast<uint64_t*>(host(a)), __ATOMIC_ACQUIRE);
    ctx.reserve_addr = static_cast<uint32_t>(a);
    ctx.reserve_value = raw;
    ctx.reserve_valid = true;
    return __builtin_bswap64(raw);
}

// The store succeeds if the reserved word still holds the value read by lwarx (compare-and-swap).
inline void stwcx(Context& ctx, uint64_t a, uint64_t v) {
    bool ok = false;
    if (ctx.reserve_valid && ctx.reserve_addr == static_cast<uint32_t>(a)) {
        uint32_t expected = static_cast<uint32_t>(ctx.reserve_value);
        ok = __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(host(a)), &expected,
                                         __builtin_bswap32(static_cast<uint32_t>(v)), false, __ATOMIC_SEQ_CST,
                                         __ATOMIC_SEQ_CST);
    }
    ctx.reserve_valid = false;
    ctx.cr[0] = 0;
    ctx.cr[1] = 0;
    ctx.cr[2] = ok;
    ctx.cr[3] = ctx.xer_so;
}

inline void stdcx(Context& ctx, uint64_t a, uint64_t v) {
    bool ok = false;
    if (ctx.reserve_valid && ctx.reserve_addr == static_cast<uint32_t>(a)) {
        uint64_t expected = ctx.reserve_value;
        ok = __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(host(a)), &expected, __builtin_bswap64(v),
                                         false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    ctx.reserve_valid = false;
    ctx.cr[0] = 0;
    ctx.cr[1] = 0;
    ctx.cr[2] = ok;
    ctx.cr[3] = ctx.xer_so;
}

inline void sync() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

// dcbz clears one 128-byte cache line.
inline void dcbz(uint64_t a) { std::memset(host(a & ~uint64_t{127}), 0, 128); }

// --- Provided by the runtime -------------------------------------------------------------------

// Calls the recompiled function whose code starts at `addr` (bctrl, function pointers).
void call_indirect(Context& ctx, uint64_t addr);
// LV2 system call; the number is in r11.
void syscall(Context& ctx);
// Imported system library function, identified by its NID.
void hle_call(Context& ctx, uint32_t nid);
// Value of the time base register.
uint64_t timebase();
// tw/twi/td/tdi whose condition held.
void trap(Context& ctx, uint32_t addr);
// An instruction the recompiler does not translate yet.
[[noreturn]] void unimplemented(Context& ctx, uint32_t addr, uint32_t insn);
// A branch to an address that is neither inside the current function nor the start of another.
[[noreturn]] void unresolved_branch(Context& ctx, uint32_t addr, uint32_t target);

// Function table emitted by the recompiler, sorted by address.
struct FunctionEntry {
    uint32_t addr;
    Function fn;
};
extern const FunctionEntry g_functions[];
extern const uint32_t g_function_count;

}  // namespace ppu
