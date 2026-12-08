// Tests for the SPU interpreter and the MFC: small hand-assembled SPU programs and DMA/atomic sequences, checked
// against values worked out from the SPU ISA. The rest of the runtime is replaced by the stubs at the end.
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "runtime.h"
#include "spu.h"
#include "spu_ops.h"

namespace {

int failures = 0;

#define CHECK(expr)                                                                       \
    do {                                                                                  \
        if (!(expr)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            failures++;                                                                   \
        }                                                                                 \
    } while (0)

// Instruction encodings (see the decoder table in spu_interpreter.cpp).
uint32_t rr(uint32_t op11, uint32_t rt, uint32_t ra, uint32_t rb) { return op11 << 21 | rb << 14 | ra << 7 | rt; }
uint32_t rrr(uint32_t op4, uint32_t rt, uint32_t ra, uint32_t rb, uint32_t rc) {
    return op4 << 28 | rt << 21 | rb << 14 | ra << 7 | rc;
}
uint32_t ri7(uint32_t op11, uint32_t rt, uint32_t ra, uint32_t i7) { return op11 << 21 | (i7 & 0x7f) << 14 | ra << 7 | rt; }
uint32_t ri8(uint32_t op10, uint32_t rt, uint32_t ra, uint32_t i8) { return op10 << 22 | (i8 & 0xff) << 14 | ra << 7 | rt; }
uint32_t ri10(uint32_t op8, uint32_t rt, uint32_t ra, int32_t i10) {
    return op8 << 24 | (static_cast<uint32_t>(i10) & 0x3ff) << 14 | ra << 7 | rt;
}
uint32_t ri16(uint32_t op9, uint32_t rt, int32_t i16) { return op9 << 23 | (static_cast<uint32_t>(i16) & 0xffff) << 7 | rt; }

spu::Reg be_bytes(std::initializer_list<int> bytes) {
    spu::Reg r{};
    int i = 0;
    for (int b : bytes) r.u8[15 - i++] = static_cast<uint8_t>(b);
    return r;
}

bool same(const spu::Reg& a, const spu::Reg& b) { return std::memcmp(&a, &b, 16) == 0; }

struct Fixture {
    spu::Group group;
    spu::Thread* t;
    Fixture() {
        group.threads.push_back(std::make_unique<spu::Thread>());
        t = group.threads[0].get();
        t->group = &group;
        std::memset(t->ls, 0, sizeof(t->ls));
        std::memset(t->gpr, 0, sizeof(t->gpr));
    }
    void load(const std::vector<uint32_t>& program) {
        for (size_t i = 0; i < program.size(); i++) t->set_ls32(static_cast<uint32_t>(4 * i), program[i]);
        t->pc = 0;
    }
};

void test_interpreter() {
    Fixture f;
    spu::Thread& t = *f.t;
    // r7: shuffle control; r9: bytes 00..0f.
    t.gpr[7] = be_bytes({0x10, 0x11, 0x12, 0x13, 0x00, 0x01, 0x02, 0x03, 0x80, 0xC0, 0xE0, 0x1F, 0x04, 0x05, 0x06, 0x07});
    t.gpr[9] = be_bytes({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15});
    f.load({
        ri16(0x81, 3, -5),                     // 00 il r3, -5
        ri16(0x82, 4, 0x1234),                 // 04 ilhu r4, 0x1234
        ri16(0xc1, 4, 0x5678),                 // 08 iohl r4, 0x5678
        rr(0xc0, 5, 3, 4),                     // 0c a r5, r3, r4
        rrr(0xb, 6, 4, 3, 7),                  // 10 shufb r6, r4, r3, r7
        ri7(0x1fc, 8, 9, 3),                   // 14 rotqbyi r8, r9, 3
        ri7(0x1fb, 10, 9, 4),                  // 18 shlqbii r10, r9, 4
        ri7(0x1fd, 11, 9, 0x7e),               // 1c rotqmbyi r11, r9, -2
        rr(0x240, 12, 3, 4),                   // 20 cgt r12, r3, r4
        rr(0x2c0, 13, 3, 4),                   // 24 clgt r13, r3, r4
        ri16(0x81, 20, 10),                    // 28 il r20, 10
        ri16(0x81, 21, 0),                     // 2c il r21, 0
        ri10(0x1c, 21, 21, 3),                 // 30 ai r21, r21, 3
        ri10(0x1c, 20, 20, -1),                // 34 ai r20, r20, -1
        ri16(0x42, 20, -2),                    // 38 brnz r20, 0x30
        ri16(0x81, 22, 0),                     // 3c il r22, 0
        ri10(0x24, 9, 22, 16),                 // 40 stqd r9, 0x100(r22)
        ri10(0x34, 23, 22, 16),                // 44 lqd r23, 0x100(r22)
        ri16(0x82, 24, 0x3FC0),                // 48 ilhu r24, 0x3fc0 (1.5f)
        rr(0x2c4, 25, 24, 24),                 // 4c fa r25, r24, r24
        ri8(0x1d8, 26, 25, 173),               // 50 cflts r26, r25, 173
        ri8(0x1da, 27, 26, 155),               // 54 csflt r27, r26, 155
        ri16(0x81, 30, 0),                     // 58 il r30, 0
        ri16(0x66, 0, 3),                      // 5c brsl r0, 0x68
        ri16(0x66, 0, 2),                      // 60 brsl r0, 0x68
        0x00003fff,                            // 64 stop 0x3fff (ends the thread)
        ri10(0x1c, 30, 30, 1),                 // 68 ai r30, r30, 1
        rr(0x1a8, 0, 0, 0),                    // 6c bi r0
    });
    spu::run(t);

    CHECK(t.pc == 0x64);
    CHECK(t.exit_status == 0x3fff);
    CHECK(t.gpr[3].u32[3] == 0xFFFFFFFB && t.gpr[3].u32[0] == 0xFFFFFFFB);
    CHECK(t.gpr[4].u32[3] == 0x12345678);
    CHECK(t.gpr[5].u32[2] == 0x12345673);
    CHECK(same(t.gpr[6], be_bytes({0xFF, 0xFF, 0xFF, 0xFB, 0x12, 0x34, 0x56, 0x78, 0x00, 0xFF, 0x80, 0xFB, 0x12, 0x34,
                                   0x56, 0x78})));
    CHECK(same(t.gpr[8], be_bytes({3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2})));
    CHECK(same(t.gpr[10], be_bytes({0x00, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xA0, 0xB0, 0xC0, 0xD0,
                                    0xE0, 0xF0})));
    CHECK(same(t.gpr[11], be_bytes({0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13})));
    CHECK(t.gpr[12].u32[3] == 0);
    CHECK(t.gpr[13].u32[3] == 0xFFFFFFFF);
    CHECK(t.gpr[21].u32[3] == 30);
    CHECK(same(t.gpr[23], t.gpr[9]));
    CHECK(t.ls[0x100] == 0 && t.ls[0x101] == 1 && t.ls[0x10f] == 15);  // the local store is big-endian
    CHECK(t.gpr[25].u32[3] == 0x40400000);                             // 3.0f
    CHECK(t.gpr[26].u32[3] == 3);
    CHECK(t.gpr[27].u32[3] == 0x40400000);
    CHECK(t.gpr[30].u32[3] == 2);
}

// The SPU has no infinities or NaNs: 0 * FREST(0) is 0, overflow saturates, exponent 255 is a finite range.
void test_float_range() {
    Fixture f;
    spu::Thread& t = *f.t;
    f.load({
        ri16(0x81, 40, 0),         // il r40, 0
        rr(0x1b8, 41, 40, 0),      // frest r41, r40       (maximum exponent)
        rr(0x2c6, 42, 41, 40),     // fm r42, r41, r40     (0, not NaN)
        ri16(0x82, 43, 0x7f00),    // ilhu r43, 0x7f00     (2^127)
        rr(0x2c6, 44, 43, 43),     // fm r44, r43, r43     (saturates)
        rr(0x2c4, 45, 43, 43),     // fa r45, r43, r43     (2^128: exponent 255, finite)
        ri16(0x82, 46, 0x3fc0),    // ilhu r46, 0x3fc0     (1.5)
        rrr(0xe, 47, 41, 40, 46),  // fma r47, r41, r40, r46  (0 * max + 1.5)
        rr(0x2c5, 48, 45, 43),     // fs r48, r45, r43     (2^128 - 2^127 = 2^127)
        0x00003fff,                // stop
    });
    spu::run(t);
    CHECK(t.gpr[42].u32[3] == 0);
    CHECK(t.gpr[44].u32[3] == 0x7fffffff);
    CHECK(t.gpr[45].u32[3] == 0x7f800000);
    CHECK(t.gpr[47].u32[3] == 0x3fc00000);
    CHECK(t.gpr[48].u32[3] == 0x7f000000);
}

// Guest memory for the MFC tests.
alignas(128) uint8_t g_memory[0x4000];

void command(spu::Thread& t, uint32_t cmd, uint32_t lsa, uint32_t ea, uint32_t size) {
    t.write_channel(16, lsa);   // MFC_LSA
    t.write_channel(18, ea);    // MFC_EAL
    t.write_channel(19, size);  // MFC_Size
    t.write_channel(20, 0);     // MFC_TagID
    t.write_channel(21, cmd);   // MFC_Cmd
}

uint32_t atomic_stat(spu::Thread& t) {
    uint32_t v = 0;
    t.read_channel(27, v);  // MFC_RdAtomicStat
    return v;
}

void test_mfc() {
    Fixture f;
    spu::Thread& t = *f.t;
    for (int i = 0; i < 256; i++) g_memory[0x1000 + i] = static_cast<uint8_t>(i);

    // get, put
    command(t, 0x40, 0x200, 0x1000, 32);
    CHECK(t.ls[0x200] == 0 && t.ls[0x21f] == 31);
    t.ls[0x300] = 0xAB;
    command(t, 0x20, 0x300, 0x2000, 16);
    CHECK(g_memory[0x2000] == 0xAB);

    // getllar / putllc: success, then failure without a reservation, then failure after a change
    command(t, 0xD0, 0x400, 0x1080, 128);
    CHECK(atomic_stat(t) == 4);
    CHECK(t.ls[0x400] == 0x80);
    t.ls[0x400] = 0x55;
    command(t, 0xB4, 0x400, 0x1080, 128);
    CHECK(atomic_stat(t) == 0);
    CHECK(g_memory[0x1080] == 0x55);
    command(t, 0xB4, 0x400, 0x1080, 128);
    CHECK(atomic_stat(t) == 1);
    command(t, 0xD0, 0x400, 0x1080, 128);
    g_memory[0x10F0] ^= 1;  // someone else writes to the line
    t.ls[0x401] = 0x66;
    command(t, 0xB4, 0x400, 0x1080, 128);
    CHECK(atomic_stat(t) == 1);
    CHECK(g_memory[0x1081] == 0x81);  // nothing written

    // DMA list: two elements of 16 bytes, the first with stall-and-notify
    t.set_ls32(0x800, 0x80000010);
    t.set_ls32(0x804, 0x1000);
    t.set_ls32(0x808, 0x00000010);
    t.set_ls32(0x80C, 0x1040);
    std::memset(&t.ls[0x900], 0, 32);
    command(t, 0x44, 0x900, 0x800, 16);
    CHECK(t.ls[0x900] == 0x00 && t.ls[0x910] == 0x00);  // second element waits for the acknowledgement
    uint32_t stall = 0;
    t.read_channel(25, stall);  // MFC_RdListStallStat
    CHECK(stall == 1);
    t.write_channel(26, 0);  // MFC_WrListStallAck
    CHECK(t.ls[0x910] == 0x40);
}

// The vector byte shuffles against the per-byte definitions, on pseudo-random inputs.
void test_byte_moves() {
    uint64_t seed = 0x243f6a8885a308d3ull;
    auto next = [&] { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return seed >> 32; };
    auto fill = [&](spu::Reg& r) { for (auto& w : r.u32) w = static_cast<uint32_t>(next()); };
    for (int iter = 0; iter < 2000; iter++) {
        spu::Reg a, b, c, want;
        fill(a), fill(b), fill(c);
        for (int i = 0; i < 16; i++) want.u8[i] = spu::ops::shuffle_byte(a, b, c.u8[i]);
        CHECK(same(spu::ops::shuffle(a, b, c), want));
        int n = static_cast<int>(next() % 16);
        for (int i = 0; i < 16; i++) want.u8[i] = a.u8[(i - n) & 15];
        CHECK(same(spu::ops::move_bytes<true>(a, -n), want));
        for (int i = 0; i < 16; i++) want.u8[i] = i >= n ? a.u8[i - n] : 0;
        CHECK(same(spu::ops::move_bytes<false>(a, -n), want));
        for (int i = 0; i < 16; i++) want.u8[i] = i + n < 16 ? a.u8[i + n] : 0;
        CHECK(same(spu::ops::move_bytes<false>(a, n), want));
    }
}

// fa, fs, fm, fma, fms, fnms (vector fast path) against the per-lane SPU float definitions.
void test_float_lanes() {
    auto t = std::make_unique<spu::Thread>();
    uint64_t seed = 0x13198a2e03707344ull;
    auto next = [&] { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return static_cast<uint32_t>(seed >> 32); };
    auto value = [&] {  // mostly ordinary floats, sometimes zero, denormal or the maximum exponent
        uint32_t v = next(), kind = next() % 16;
        if (kind == 0) return v & 0x80000000u;
        if (kind == 1) return v & 0x807fffffu;
        if (kind == 2) return v | 0x7f800000u;
        return (v & 0x807fffffu) | ((100 + next() % 56) << 23);
    };
    using namespace spu::ops;
    for (int iter = 0; iter < 20000; iter++) {
        for (int r = 1; r <= 3; r++)
            for (auto& w : t->gpr[r].u32) w = value();
        const spu::Reg a = t->gpr[1], b = t->gpr[2], c = t->gpr[3];
        auto lanes = [&](auto f) { spu::Reg r; for (int i = 0; i < 4; i++) r.f[i] = f(a.f[i], b.f[i], c.f[i]); return r; };
        FA(*t, rr(0x2c4, 4, 1, 2));
        CHECK(same(t->gpr[4], lanes([](float x, float y, float) { return spu_add(x, y); })));
        FS(*t, rr(0x2c5, 4, 1, 2));
        CHECK(same(t->gpr[4], lanes([](float x, float y, float) { return spu_add(x, -y); })));
        FM(*t, rr(0x2c6, 4, 1, 2));
        CHECK(same(t->gpr[4], lanes([](float x, float y, float) { return spu_mul(x, y); })));
        FMA(*t, rrr(0xe, 4, 1, 2, 3));
        CHECK(same(t->gpr[4], lanes([](float x, float y, float z) { return spu_fma(x, y, z); })));
        FMS(*t, rrr(0xf, 4, 1, 2, 3));
        CHECK(same(t->gpr[4], lanes([](float x, float y, float z) { return spu_fma(x, y, -z); })));
        FNMS(*t, rrr(0xd, 4, 1, 2, 3));
        CHECK(same(t->gpr[4], lanes([](float x, float y, float z) { return -spu_fma(x, y, -z); })));
        if (failures) break;
    }
}

}  // namespace

int run_spu_tests() {
    test_float_lanes();
    test_byte_moves();
    test_interpreter();
    test_float_range();
    test_mfc();
    return failures;
}

// --- Stubs for the parts of the runtime the SPU code calls ---------------------------------------------------

namespace ppu {
uint8_t* g_base = g_memory;
uint64_t timebase() { return 0; }
}  // namespace ppu

namespace rt {
void log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fputs("  [spu] ", stderr);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
}
std::filesystem::path g_data_dir;  // empty: the dispatcher records nothing
void set_host_thread_name(const std::string&) {}
void profile_set_guest_pc(const uint32_t*) {}
uint32_t event_queue_send(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t) { return CELL_ESRCH; }
uint32_t event_queue_receive(uint32_t, QueueEvent&, const std::atomic<bool>*, bool) { return CELL_ESRCH; }
uint32_t event_flag_set(uint32_t, uint64_t) { return CELL_ESRCH; }
}  // namespace rt
