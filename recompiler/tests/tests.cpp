// Tests for the recompiler's helpers and for the runtime helpers that the generated code calls.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "ppu/context.h"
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

}  // namespace

int main() {
    test_rotate_mask();
    test_rlwinm_semantics();
    test_carry();
    test_shifts();
    test_divide();
    test_cr();
    test_memory();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("all tests passed");
    return 0;
}
