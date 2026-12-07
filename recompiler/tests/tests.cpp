// Tests for the recompiler's helpers and for the runtime helpers that the generated code calls.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

#include "ppu/context.h"
#include "ppu/fpu.h"
#include "ppu/vmx.h"
#include "translate.hpp"

namespace ppu {
uint8_t* g_base = nullptr;
}

namespace {

int failures = 0;

#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

void test_rotate_mask() {
    using recomp::rotate_mask;
    CHECK(rotate_mask(0, 63) == ~0ULL);
    CHECK(rotate_mask(48, 63) == 0xFFFFULL);
    CHECK(rotate_mask(0, 0) == 0x8000000000000000ULL);
    CHECK(rotate_mask(32 + 16, 32 + 31) == 0xFFFFULL);           // rlwinm rA,rS,0,16,31
    CHECK(rotate_mask(32 + 0, 32 + 31) == 0xFFFFFFFFULL);        // clrldi rA,rS,32
    CHECK(rotate_mask(32 + 31, 32 + 0) == 0xFFFFFFFF80000001ULL);  // wrapping mask, mb > me
}

void test_rlwinm_semantics() {
    // rlwinm r3,r4,8,0,31 (rotlwi 8) on 0x12345678 -> 0x34567812, upper half cleared by the mask.
    uint64_t r = ppu::dup32(ppu::rotl32(0x12345678u, 8)) & recomp::rotate_mask(32, 63);
    CHECK(r == 0x34567812ULL);
    // With a wrapping mask the rotated copy in the upper half shows through.
    uint64_t w = ppu::dup32(ppu::rotl32(0x80000001u, 0)) & recomp::rotate_mask(32 + 31, 32 + 0);
    CHECK(w == 0x8000000180000001ULL);
}

void test_carry() {
    uint8_t ca = 0;
    CHECK(ppu::add_carry(~0ULL, 1, 0, ca) == 0 && ca == 1);
    CHECK(ppu::add_carry(1, 2, 0, ca) == 3 && ca == 0);
    CHECK(ppu::add_carry(~0ULL, 0, 1, ca) == 0 && ca == 1);
    // subfic r3,r4,0 with r4 = 0: 0 - 0 = 0 and CA = 1 (no borrow).
    CHECK(ppu::add_carry(~0ULL, 0, 1, ca) == 0 && ca == 1);
    // subfc with ra > rb borrows: CA = 0.
    CHECK(ppu::add_carry(~5ULL, 3, 1, ca) == uint64_t(-2) && ca == 0);
}

void test_shifts() {
    ppu::Context ctx{};
    CHECK(ppu::sraw(ctx, 0xFFFFFFF1u, 4) == uint64_t(-1) && ctx.xer_ca == 1);   // -15 >> 4, bits lost
    CHECK(ppu::sraw(ctx, 0xFFFFFFF0u, 4) == uint64_t(-1) && ctx.xer_ca == 0);   // -16 >> 4, exact
    CHECK(ppu::sraw(ctx, 0x40u, 3) == 8 && ctx.xer_ca == 0);
    CHECK(ppu::sraw(ctx, 0x80000000u, 40) == uint64_t(-1) && ctx.xer_ca == 1);
    CHECK(ppu::srad(ctx, uint64_t(-3), 1) == uint64_t(-2) && ctx.xer_ca == 1);
    CHECK(ppu::srad(ctx, 8, 0) == 8 && ctx.xer_ca == 0);
}

void test_divide() {
    CHECK(ppu::divw(uint64_t(-7), 2) == uint32_t(-3));
    CHECK(ppu::divw(1, 0) == 0);
    CHECK(ppu::divw(0x80000000u, uint64_t(-1)) == 0);
    CHECK(ppu::divwu(7, 2) == 3);
    CHECK(ppu::divd(uint64_t(-9), 3) == uint64_t(-3));
    CHECK(ppu::mulhu64(~0ULL, 2) == 1);
    CHECK(ppu::mulh64(-1, 2) == ~0ULL);
}

void test_cr() {
    ppu::Context ctx{};
    ppu::set_cr_signed(ctx, 7, -1, 0);
    CHECK(ctx.cr[28] == 1 && ctx.cr[29] == 0 && ctx.cr[30] == 0);
    ppu::set_cr_unsigned(ctx, 0, uint64_t(-1), 0);
    CHECK(ctx.cr[0] == 0 && ctx.cr[1] == 1);
    ppu::set_cr_fields(ctx, 0x12345678u, 0xFF);
    CHECK(ppu::get_cr(ctx) == 0x12345678u);
    ppu::set_cr_fields(ctx, 0xF0000000u, 0x80);
    CHECK(ppu::get_cr(ctx) == 0xF2345678u);
    ppu::set_xer(ctx, 0xE0000000u);
    CHECK(ctx.xer_so && ctx.xer_ov && ctx.xer_ca && ppu::get_xer(ctx) == 0xE0000000u);
}

void test_memory() {
    std::vector<uint8_t> mem(256);
    ppu::g_base = mem.data();
    ppu::write32(0x10, 0x11223344);
    CHECK(mem[0x10] == 0x11 && mem[0x13] == 0x44);
    CHECK(ppu::read32(0x10) == 0x11223344);
    CHECK(ppu::read16(0x12) == 0x3344);
    ppu::write64(0x20, 0x0102030405060708ULL);
    CHECK(ppu::read64(0x20) == 0x0102030405060708ULL && mem[0x20] == 1);
    ppu::write_f32(0x30, 1.5);
    CHECK(ppu::read32(0x30) == 0x3FC00000u && ppu::read_f32(0x30) == 1.5);

    ppu::Context ctx{};
    CHECK(ppu::lwarx(ctx, 0x10) == 0x11223344);
    ppu::stwcx(ctx, 0x10, 0xAABBCCDD);
    CHECK(ctx.cr[2] == 1 && ppu::read32(0x10) == 0xAABBCCDDu);
    ppu::stwcx(ctx, 0x10, 0);  // no reservation any more
    CHECK(ctx.cr[2] == 0 && ppu::read32(0x10) == 0xAABBCCDDu);
    ppu::g_base = nullptr;
}

uint64_t bits(double d) { return std::bit_cast<uint64_t>(d); }

void test_fpu() {
    CHECK(ppu::to_single(0.1) == double(0.1f));
    CHECK(bits(ppu::fctiw(3.7, true)) == 3);
    CHECK(bits(ppu::fctiw(3.5, false)) == 4);            // round to nearest even
    CHECK(bits(ppu::fctiw(2.5, false)) == 2);
    CHECK(bits(ppu::fctiw(-1.0, true)) == 0xFFFFFFFFu);  // low word only
    CHECK(bits(ppu::fctiw(1e20, true)) == 0x7FFFFFFFu);
    CHECK(bits(ppu::fctiw(-1e20, true)) == 0x80000000u);
    CHECK(bits(ppu::fctiw(NAN, true)) == 0x80000000u);
    CHECK(bits(ppu::fctid(-2.9, true)) == uint64_t(-2));
    CHECK(bits(ppu::fctid(1e30, true)) == 0x7FFFFFFFFFFFFFFFULL);
    CHECK(ppu::fcfid(std::bit_cast<double>(uint64_t(-5))) == -5.0);
    CHECK(ppu::fsel(0.0, 1.0, 2.0) == 2.0 && ppu::fsel(-0.5, 1.0, 2.0) == 1.0 && ppu::fsel(NAN, 1.0, 2.0) == 1.0);

    ppu::Context ctx{};
    ppu::fcmp(ctx, 1, 1.0, 2.0);
    CHECK(ctx.cr[4] == 1 && ctx.cr[5] == 0 && ctx.cr[6] == 0 && ctx.cr[7] == 0);
    ppu::fcmp(ctx, 1, NAN, 2.0);
    CHECK(ctx.cr[4] == 0 && ctx.cr[5] == 0 && ctx.cr[6] == 0 && ctx.cr[7] == 1);

    ppu::mtfsf(ctx, 0x01, std::bit_cast<double>(uint64_t{0x3}));  // field 7: rounding mode bits
    CHECK(ctx.fpscr == 0x3);
    CHECK(bits(ppu::mffs(ctx)) == 0x3);
    ppu::mtfsfi(ctx, 0, 0x9);
    CHECK(ctx.fpscr == 0x90000003u);
    ppu::mtfsb(ctx, 0, false);
    CHECK(ctx.fpscr == 0x10000003u);
}

ppu::V128 words(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    ppu::V128 v;
    ppu::set_u32(v, 0, a);
    ppu::set_u32(v, 1, b);
    ppu::set_u32(v, 2, c);
    ppu::set_u32(v, 3, d);
    return v;
}

ppu::V128 floats(float a, float b, float c, float d) {
    return words(std::bit_cast<uint32_t>(a), std::bit_cast<uint32_t>(b), std::bit_cast<uint32_t>(c),
                 std::bit_cast<uint32_t>(d));
}

bool same(const ppu::V128& x, const ppu::V128& y) { return std::memcmp(x.b, y.b, 16) == 0; }

void test_vmx_memory() {
    std::vector<uint8_t> mem(64);
    for (int i = 0; i < 64; i++) mem[i] = uint8_t(i);
    ppu::g_base = mem.data();

    ppu::V128 v = ppu::lvx(0x13);  // aligned down to 0x10
    CHECK(v.b[0] == 0x10 && v.b[15] == 0x1F && ppu::u32(v, 0) == 0x10111213u);
    ppu::stvx(0x20, v);
    CHECK(mem[0x20] == 0x10 && mem[0x2F] == 0x1F);

    ppu::V128 sl = ppu::lvsl(0x13);
    CHECK(sl.b[0] == 3 && sl.b[15] == 18);
    ppu::V128 sr = ppu::lvsr(0x13);
    CHECK(sr.b[0] == 13 && sr.b[15] == 28);

    // lvlx at ea + lvrx at ea + 16, OR'ed, is the unaligned quadword at ea.
    for (int i = 0; i < 64; i++) mem[i] = uint8_t(i);
    ppu::V128 left = ppu::lvlx(0x13), right = ppu::lvrx(0x23);
    ppu::V128 un = ppu::vor(left, right);
    for (int i = 0; i < 16; i++) CHECK(un.b[i] == 0x13 + i);
    CHECK(same(ppu::lvrx(0x20), ppu::V128{}));

    ppu::V128 ones = ppu::vspltisb(-1);
    ppu::stvlx(0x13, ones);
    CHECK(mem[0x12] == 0x12 && mem[0x13] == 0xFF && mem[0x1F] == 0xFF && mem[0x20] == 0x20);
    ppu::stvrx(0x23, ones);
    CHECK(mem[0x1F] == 0xFF && mem[0x20] == 0xFF && mem[0x22] == 0xFF && mem[0x23] == 0x23);

    ppu::V128 w = words(0x11223344, 0x55667788, 0x99AABBCC, 0xDDEEFF00);
    ppu::stvewx(0x34, w);  // element 1 (offset 4 within the quadword)
    CHECK(ppu::read32(0x34) == 0x55667788u);
    ppu::g_base = nullptr;
}

void test_vmx_permutes() {
    ppu::V128 a = words(0x00010203, 0x04050607, 0x08090A0B, 0x0C0D0E0F);
    ppu::V128 b = words(0x10111213, 0x14151617, 0x18191A1B, 0x1C1D1E1F);
    ppu::V128 rev = words(0x1F1E1D1C, 0x1B1A1918, 0x17161514, 0x13121110);
    CHECK(same(ppu::vperm(a, b, rev), rev));
    CHECK(same(ppu::vsldoi(a, b, 4), words(0x04050607, 0x08090A0B, 0x0C0D0E0F, 0x10111213)));
    CHECK(same(ppu::vspltw(a, 2), words(0x08090A0B, 0x08090A0B, 0x08090A0B, 0x08090A0B)));
    CHECK(same(ppu::vsplth(a, 1), words(0x02030203, 0x02030203, 0x02030203, 0x02030203)));
    CHECK(same(ppu::vspltisw(-2), words(0xFFFFFFFE, 0xFFFFFFFE, 0xFFFFFFFE, 0xFFFFFFFE)));
    CHECK(same(ppu::vmrg(a, b, 4, false), words(0x00010203, 0x10111213, 0x04050607, 0x14151617)));
    CHECK(same(ppu::vmrg(a, b, 4, true), words(0x08090A0B, 0x18191A1B, 0x0C0D0E0F, 0x1C1D1E1F)));
    CHECK(same(ppu::vmrg(a, b, 1, false), words(0x00100111, 0x02120313, 0x04140515, 0x06160717)));
    CHECK(same(ppu::vsel(a, b, words(0xFFFFFFFF, 0, 0xFFFF0000, 0)),
               words(0x10111213, 0x04050607, 0x18190A0B, 0x0C0D0E0F)));
    ppu::V128 by8 = words(0, 0, 0, 8 * 3);  // vslo/vsro take the octet count from the last byte
    CHECK(same(ppu::vslo(a, by8), words(0x03040506, 0x0708090A, 0x0B0C0D0E, 0x0F000000)));
    CHECK(same(ppu::vsro(a, by8), words(0x00000000, 0x01020304, 0x05060708, 0x090A0B0C)));
    CHECK(same(ppu::vsl(words(0x80000000, 0, 0, 1), words(0, 0, 0, 1)), words(0, 0, 0, 2)));
    CHECK(same(ppu::vpkuwum(a, b), words(0x02030607, 0x0A0B0E0F, 0x12131617, 0x1A1B1E1F)));
    CHECK(same(ppu::vupksh(words(0xFFFE0001, 0, 0, 0), false), words(0xFFFFFFFE, 1, 0, 0)));
}

void test_vmx_arith() {
    ppu::Context ctx{};
    ppu::V128 x = floats(1.0f, 2.0f, -3.0f, 0.5f), y = floats(4.0f, 0.5f, 3.0f, 0.25f);
    CHECK(same(ppu::vaddfp(x, y), floats(5.0f, 2.5f, 0.0f, 0.75f)));
    CHECK(same(ppu::vmaddfp(x, y, y), floats(8.0f, 1.5f, -6.0f, 0.375f)));  // x * y + y
    CHECK(same(ppu::vnmsubfp(x, y, y), floats(-0.0f, -0.5f, 12.0f, 0.125f)));  // -(x * y - y)
    CHECK(same(ppu::vmaxfp(x, y), floats(4.0f, 2.0f, 3.0f, 0.5f)));

    // Denormals are flushed to zero (non-Java mode).
    float tiny = std::numeric_limits<float>::denorm_min();
    ppu::V128 d = ppu::vaddfp(floats(tiny, 0, 0, 0), floats(0, 0, 0, 0));
    CHECK(ppu::u32(d, 0) == 0);

    CHECK(same(ppu::vcfsx(words(uint32_t(-8), 8, 3, 0), 2), floats(-2.0f, 2.0f, 0.75f, 0.0f)));
    CHECK(same(ppu::vctsxs(ctx, floats(1.5f, -1.5f, 3e9f, -3e9f), 0),
               words(1, uint32_t(-1), 0x7FFFFFFF, 0x80000000)));
    CHECK(ctx.vscr & 1);  // saturated
    ctx.vscr = 0;
    CHECK(same(ppu::vctuxs(ctx, floats(2.5f, -0.25f, 0, 0), 1), words(5, 0, 0, 0)) && ctx.vscr == 0);
    CHECK(same(ppu::vctuxs(ctx, floats(-0.5f, 0, 0, 0), 1), words(0, 0, 0, 0)) && ctx.vscr == 1);  // -1 saturates

    CHECK(same(ppu::vsumsws(ctx, words(1, 2, 3, 4), words(0, 0, 0, 10)), words(0, 0, 0, 20)));
    CHECK(same(ppu::vadduhm(words(0xFFFF0001, 0, 0, 0), words(0x00010001, 0, 0, 0)), words(0x00000002, 0, 0, 0)));
    CHECK(same(ppu::vsraw(words(0x80000000, 16, 0, 0), words(4, 2, 0, 0)), words(0xF8000000, 4, 0, 0)));

    ppu::V128 eq = ppu::vcmpeqfp(x, x);
    ppu::vcmp_record(ctx, eq);
    CHECK(ctx.cr[24] == 1 && ctx.cr[26] == 0);
    ppu::V128 gt = ppu::vcmpgtfp(x, y);
    CHECK(same(gt, words(0, 0xFFFFFFFF, 0, 0xFFFFFFFF)));
    ppu::vcmp_record(ctx, gt);
    CHECK(ctx.cr[24] == 0 && ctx.cr[26] == 0);
    ppu::V128 bounds = ppu::vcmpbfp(floats(0.5f, 2.0f, -2.0f, 0), floats(1.0f, 1.0f, 1.0f, 1.0f));
    CHECK(same(bounds, words(0, 0x80000000, 0x40000000, 0)));
    ppu::vcmpbfp_record(ctx, bounds);
    CHECK(ctx.cr[26] == 0);
    CHECK(same(ppu::vcmpgtuh(words(0x00020001, 0, 0, 0), words(0x00010002, 0, 0, 0)), words(0xFFFF0000, 0, 0, 0)));
}

}  // namespace

int main() {
    test_rotate_mask();
    test_rlwinm_semantics();
    test_carry();
    test_shifts();
    test_divide();
    test_cr();
    test_memory();
    test_fpu();
    test_vmx_memory();
    test_vmx_permutes();
    test_vmx_arith();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("all tests passed");
    return 0;
}
