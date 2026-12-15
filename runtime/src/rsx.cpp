// RSX command processor. See rsx.h.
//
// The FIFO holds method headers {bits 18..28 count, bits 2..15 method (subchannel included), bit 30 "same
// method"}, jumps, calls and returns. Every method write lands in the register file; the methods that do
// something (clears, copies, flips, semaphores) act when written. Drawing is not done yet: draw calls are
// counted so the survey shows what the game asks for.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "rsx.h"
#include "runtime.h"

namespace rsx {

uint32_t g_io_to_ea[4096];

namespace {

using rt::log;

// Methods (byte offsets; bits 13..15 are the subchannel).
enum : uint32_t {
    NV406E_SET_REFERENCE = 0x0050,
    NV406E_SEMAPHORE_OFFSET = 0x0064,
    NV406E_SEMAPHORE_ACQUIRE = 0x0068,
    NV406E_SEMAPHORE_RELEASE = 0x006C,
    NV4097_SET_CONTEXT_DMA_COLOR_B = 0x018C,
    NV4097_SET_CONTEXT_DMA_COLOR_A = 0x0194,
    NV4097_SET_CONTEXT_DMA_ZETA = 0x0198,
    NV4097_SET_CONTEXT_DMA_COLOR_C = 0x01B4,
    NV4097_SET_CONTEXT_DMA_COLOR_D = 0x01B8,
    NV4097_SET_SURFACE_CLIP_HORIZONTAL = 0x0200,
    NV4097_SET_SURFACE_CLIP_VERTICAL = 0x0204,
    NV4097_SET_SURFACE_FORMAT = 0x0208,
    NV4097_SET_SURFACE_PITCH_A = 0x020C,
    NV4097_SET_SURFACE_COLOR_AOFFSET = 0x0210,
    NV4097_SET_SURFACE_ZETA_OFFSET = 0x0214,
    NV4097_SET_SURFACE_COLOR_BOFFSET = 0x0218,
    NV4097_SET_SURFACE_PITCH_B = 0x021C,
    NV4097_SET_SURFACE_COLOR_TARGET = 0x0220,
    NV4097_SET_SURFACE_PITCH_Z = 0x022C,
    NV4097_SET_SURFACE_PITCH_C = 0x0280,
    NV4097_SET_SURFACE_PITCH_D = 0x0284,
    NV4097_SET_SURFACE_COLOR_COFFSET = 0x0288,
    NV4097_SET_SURFACE_COLOR_DOFFSET = 0x028C,
    NV4097_SET_SCISSOR_HORIZONTAL = 0x08C0,
    NV4097_SET_SCISSOR_VERTICAL = 0x08C4,
    NV4097_SET_SHADER_PROGRAM = 0x08E4,
    NV4097_SET_TRANSFORM_PROGRAM = 0x0B80,  // 32 words
    NV4097_SET_VERTEX_DATA_ARRAY_OFFSET = 0x1680,  // 16 of each
    NV4097_SET_VERTEX_DATA_ARRAY_FORMAT = 0x1740,
    NV4097_SET_BEGIN_END = 0x1808,
    NV4097_DRAW_ARRAYS = 0x1814,
    NV4097_INLINE_ARRAY = 0x1818,
    NV4097_SET_INDEX_ARRAY_ADDRESS = 0x181C,
    NV4097_SET_INDEX_ARRAY_DMA = 0x1820,
    NV4097_DRAW_INDEX_ARRAY = 0x1824,
    NV4097_SET_TEXTURE_OFFSET = 0x1A00,  // 16 textures, 0x20 apart
    NV4097_SET_TEXTURE_FORMAT = 0x1A04,
    NV4097_SET_TEXTURE_CONTROL0 = 0x1A0C,
    NV4097_SET_TEXTURE_IMAGE_RECT = 0x1A18,
    NV4097_SET_SHADER_CONTROL = 0x1D60,
    NV4097_SET_TRANSFORM_PROGRAM_LOAD = 0x1E9C,
    NV4097_SET_TRANSFORM_PROGRAM_START = 0x1EA0,
    NV4097_SET_TRANSFORM_CONSTANT_LOAD = 0x1EFC,
    NV4097_SET_TRANSFORM_CONSTANT = 0x1F00,  // 32 words
    NV4097_SET_VERTEX_ATTRIB_INPUT_MASK = 0x1FF0,
    NV4097_SET_BLEND_ENABLE = 0x0310,
    NV4097_SET_DEPTH_TEST_ENABLE = 0x0A74,
    NV4097_SET_SEMAPHORE_OFFSET = 0x1D6C,
    NV4097_BACK_END_WRITE_SEMAPHORE_RELEASE = 0x1D70,
    NV4097_TEXTURE_READ_SEMAPHORE_RELEASE = 0x1D74,
    NV4097_SET_ZSTENCIL_CLEAR_VALUE = 0x1D8C,
    NV4097_SET_COLOR_CLEAR_VALUE = 0x1D90,
    NV4097_CLEAR_SURFACE = 0x1D94,
    NV0039_SET_CONTEXT_DMA_BUFFER_IN = 0x2184,
    NV0039_SET_CONTEXT_DMA_BUFFER_OUT = 0x2188,
    NV0039_OFFSET_IN = 0x230C,
    NV0039_OFFSET_OUT = 0x2310,
    NV0039_PITCH_IN = 0x2314,
    NV0039_PITCH_OUT = 0x2318,
    NV0039_LINE_LENGTH_IN = 0x231C,
    NV0039_LINE_COUNT = 0x2320,
    NV0039_FORMAT = 0x2324,
    NV0039_BUFFER_NOTIFY = 0x2328,
    NV3062_SET_CONTEXT_DMA_IMAGE_DESTIN = 0x6188,
    NV3062_SET_COLOR_FORMAT = 0x6300,
    NV3062_SET_PITCH = 0x6304,  // source pitch in the low 16 bits, destination pitch in the high 16
    NV3062_SET_OFFSET_DESTIN = 0x630C,
    NV3089_SET_CONTEXT_DMA_IMAGE = 0xC184,
    NV3089_SET_COLOR_FORMAT = 0xC300,
    NV3089_IMAGE_OUT_POINT = 0xC310,  // x in the low 16 bits, y in the high 16
    NV3089_IMAGE_OUT_SIZE = 0xC314,   // width in the low 16 bits, height in the high 16
    NV3089_DS_DX = 0xC318,            // 12.20 fixed point
    NV3089_DT_DY = 0xC31C,
    NV3089_IMAGE_IN_SIZE = 0xC400,
    NV3089_IMAGE_IN_FORMAT = 0xC404,  // pitch in the low 16 bits
    NV3089_IMAGE_IN_OFFSET = 0xC408,
    NV3089_IMAGE_IN = 0xC40C,         // starts the transfer
    NV308A_POINT = 0xA304,     // x in the low 16 bits, y in the high 16
    NV308A_COLOR = 0xA400,     // up to 1792 words of pixels
    GCM_FLIP_COMMAND = 0xFEAC,
};

constexpr uint32_t kDmaLocal = 0xFEED0000, kDmaMain = 0xFEED0001;  // CELL_GCM_CONTEXT_DMA_MEMORY_*

struct State {
    Setup setup{};
    uint32_t regs[0x4000] = {};                     // by method / 4
    std::atomic<uint64_t> counts[0x4000] = {};      // how often each method was written
    uint32_t call_return = 0xFFFFFFFF;
    DisplayBuffer display[8];
    std::atomic<uint32_t> flip_status{0};
    std::atomic<uint64_t> flips{0};
    std::atomic<uint64_t> draws{0}, clears{0}, copies{0};
    std::chrono::steady_clock::time_point next_vblank{};

    // Transform (vertex) program memory: 512 instructions of 4 words, and 468 constants of 4 floats. The
    // methods write them one word at a time from the load positions.
    uint32_t vp[512 * 4] = {};
    uint32_t vp_word = 0;
    uint32_t constants[468 * 4] = {};
    uint32_t constant_word = 0;
    // The draw being built between SET_BEGIN_END(primitive) and SET_BEGIN_END(0).
    uint32_t primitive = 0;
    uint32_t array_ranges = 0, index_ranges = 0, inline_words = 0;
    std::vector<DrawRange> ranges;
    uint64_t constants_version = 0;
};

State g;

uint32_t reg(uint32_t method) { return g.regs[method >> 2]; }

// Guest address of a surface or buffer given its context DMA and offset (0 if unknown).
uint32_t address(uint32_t dma, uint32_t offset) {
    if (dma == kDmaLocal || (dma & 0xFFFFFFF0) == 0x66600000) return g.setup.local + offset;  // also 0x6660420F...
    if (dma == kDmaMain) return io_address(offset);
    return g.setup.local + offset;  // the game's own DMA objects all point at local memory so far
}

uint32_t bytes_per_pixel(uint32_t color_format) {
    switch (color_format) {
    case 1: case 2: case 3: return 2;         // X1R5G5B5 (two forms), R5G6B5
    case 9: return 1;                         // B8
    case 0xA: return 2;                       // G8B8
    case 0xB: return 8;                       // F_W16Z16Y16X16
    case 0xC: return 16;                      // F_W32Z32Y32X32
    default: return 4;                        // X8R8G8B8, A8R8G8B8, F_X32, X8B8G8R8, A8B8G8R8
    }
}

void clear_surface(uint32_t mask) {
    g.clears++;
    uint32_t format = reg(NV4097_SET_SURFACE_FORMAT);
    uint32_t color_format = format & 0x1F, depth_format = (format >> 5) & 7, type = (format >> 8) & 0xF;
    uint32_t ch = reg(NV4097_SET_SURFACE_CLIP_HORIZONTAL), cv = reg(NV4097_SET_SURFACE_CLIP_VERTICAL);
    uint32_t sh = reg(NV4097_SET_SCISSOR_HORIZONTAL), sv = reg(NV4097_SET_SCISSOR_VERTICAL);
    uint32_t x0 = std::max(ch & 0xFFFF, sh & 0xFFFF), y0 = std::max(cv & 0xFFFF, sv & 0xFFFF);
    uint32_t x1 = std::min((ch & 0xFFFF) + (ch >> 16), (sh & 0xFFFF) + (sh >> 16));
    uint32_t y1 = std::min((cv & 0xFFFF) + (cv >> 16), (sv & 0xFFFF) + (sv >> 16));
    if (x0 >= x1 || y0 >= y1) return;
    if (type == 2) {  // swizzled surfaces are cleared when drawing exists
        static bool reported = false;
        if (!reported) log("RSX: clear of a swizzled surface is not done yet");
        reported = true;
        return;
    }

    if (mask & 0xF0) {
        static const uint32_t targets[4][3] = {
            {NV4097_SET_SURFACE_COLOR_AOFFSET, NV4097_SET_SURFACE_PITCH_A, NV4097_SET_CONTEXT_DMA_COLOR_A},
            {NV4097_SET_SURFACE_COLOR_BOFFSET, NV4097_SET_SURFACE_PITCH_B, NV4097_SET_CONTEXT_DMA_COLOR_B},
            {NV4097_SET_SURFACE_COLOR_COFFSET, NV4097_SET_SURFACE_PITCH_C, NV4097_SET_CONTEXT_DMA_COLOR_C},
            {NV4097_SET_SURFACE_COLOR_DOFFSET, NV4097_SET_SURFACE_PITCH_D, NV4097_SET_CONTEXT_DMA_COLOR_D},
        };
        uint32_t target = reg(NV4097_SET_SURFACE_COLOR_TARGET);
        uint32_t used = target == 1 ? 1 : target == 2 ? 2 : target == 0x13 ? 3 : target == 0x17 ? 7 : target == 0x1F ? 15 : 0;
        uint32_t value = reg(NV4097_SET_COLOR_CLEAR_VALUE);  // A8R8G8B8
        uint32_t keep = 0;
        if (!(mask & 0x10)) keep |= 0x00FF0000;
        if (!(mask & 0x20)) keep |= 0x0000FF00;
        if (!(mask & 0x40)) keep |= 0x000000FF;
        if (!(mask & 0x80)) keep |= 0xFF000000;
        uint32_t bpp = bytes_per_pixel(color_format);
        for (int t = 0; t < 4; t++) {
            if (!(used & (1u << t))) continue;
            uint32_t base = address(reg(targets[t][2]), reg(targets[t][0])), pitch = reg(targets[t][1]);
            if (!base || pitch < x1 * bpp) continue;
            for (uint32_t y = y0; y < y1; y++) {
                uint32_t row = base + y * pitch;
                if (bpp == 4) {
                    for (uint32_t x = x0; x < x1; x++) {
                        uint32_t a = row + 4 * x;
                        uint32_t v = keep ? (ppu::read32(a) & keep) | (value & ~keep) : value;
                        ppu::write32(a, v);
                    }
                } else if (bpp == 2) {
                    // R5G6B5 from the 8-bit channels.
                    uint16_t v = static_cast<uint16_t>(((value >> 8) & 0xF800) | ((value >> 5) & 0x07E0) | ((value >> 3) & 0x001F));
                    for (uint32_t x = x0; x < x1; x++) ppu::write16(row + 2 * x, v);
                } else if (bpp == 1) {
                    for (uint32_t x = x0; x < x1; x++) ppu::write8(row + x, static_cast<uint8_t>(value));
                }
            }
        }
    }
    if ((mask & 3) && depth_format) {
        uint32_t base = address(reg(NV4097_SET_CONTEXT_DMA_ZETA), reg(NV4097_SET_SURFACE_ZETA_OFFSET));
        uint32_t pitch = reg(NV4097_SET_SURFACE_PITCH_Z), value = reg(NV4097_SET_ZSTENCIL_CLEAR_VALUE);
        bool z24s8 = depth_format == 2;
        if (base && pitch >= x1 * (z24s8 ? 4u : 2u)) {
            for (uint32_t y = y0; y < y1; y++) {
                uint32_t row = base + y * pitch;
                for (uint32_t x = x0; x < x1; x++) {
                    if (!z24s8) {
                        if (mask & 1) ppu::write16(row + 2 * x, static_cast<uint16_t>(value));
                        continue;
                    }
                    uint32_t a = row + 4 * x, old = ppu::read32(a);
                    uint32_t keep = ((mask & 1) ? 0 : 0xFFFFFF00) | ((mask & 2) ? 0 : 0xFF);
                    ppu::write32(a, (old & keep) | (value & ~keep));
                }
            }
        }
    }
}

// NV0039: copies `line count` lines of `line length` bytes between two buffers.
void copy_buffer() {
    g.copies++;
    uint32_t in = address(reg(NV0039_SET_CONTEXT_DMA_BUFFER_IN), reg(NV0039_OFFSET_IN));
    uint32_t out = address(reg(NV0039_SET_CONTEXT_DMA_BUFFER_OUT), reg(NV0039_OFFSET_OUT));
    int32_t pitch_in = static_cast<int32_t>(reg(NV0039_PITCH_IN)), pitch_out = static_cast<int32_t>(reg(NV0039_PITCH_OUT));
    uint32_t length = reg(NV0039_LINE_LENGTH_IN), lines = reg(NV0039_LINE_COUNT);
    uint32_t format = reg(NV0039_FORMAT);
    if (!in || !out) return;
    if (format != 0x101) {  // byte formats other than 1:1 are not used yet
        static bool reported = false;
        if (!reported) log("RSX: NV0039 copy with format 0x%x is not supported", format);
        reported = true;
        return;
    }
    for (uint32_t i = 0; i < lines; i++)
        std::memmove(ppu::host(out + pitch_out * static_cast<int32_t>(i)), ppu::host(in + pitch_in * static_cast<int32_t>(i)), length);
}

// NV308A: the CPU writes pixels into memory through the command buffer, into the NV3062 destination. The game
// patches the constants of its fragment programs this way (millions of words in the first minutes of play);
// without it the lit scenes came out black.
void inline_pixel(uint32_t index, uint32_t value) {
    uint32_t format = reg(NV3062_SET_COLOR_FORMAT);
    if (format != 0xA && format != 0xB) {  // A8R8G8B8, Y32: one pixel per word; R5G6B5 (4) is not used yet
        static bool reported = false;
        if (!reported) log("RSX: NV308A pixels in format 0x%x are not supported", format);
        reported = true;
        return;
    }
    uint32_t point = reg(NV308A_POINT);
    uint32_t x = (point & 0xFFFF) + index, y = point >> 16, pitch = reg(NV3062_SET_PITCH) >> 16;
    uint32_t dst = address(reg(NV3062_SET_CONTEXT_DMA_IMAGE_DESTIN), reg(NV3062_SET_OFFSET_DESTIN) + y * pitch + x * 4);
    if (dst) ppu::write32(dst, value);
}

// NV3089: copies a rectangle into the NV3062 destination. The game copies its colour targets A and B into textures
// every frame (in strips at most 1024 pixels wide) for the post-processing pass; the renderer does it on the GPU
// when the source is a render target. Only 1:1 copies of 32-bit pixels so far.
void blit() {
    g.copies++;
    uint32_t in_size = reg(NV3089_IMAGE_IN_SIZE), out_size = reg(NV3089_IMAGE_OUT_SIZE), out_point = reg(NV3089_IMAGE_OUT_POINT);
    uint32_t width = std::min(in_size & 0xFFFF, out_size & 0xFFFF), height = std::min(in_size >> 16, out_size >> 16);
    uint32_t format = reg(NV3062_SET_COLOR_FORMAT);
    if (reg(NV3089_DS_DX) != 0x100000 || reg(NV3089_DT_DY) != 0x100000 || (format != 0xA && format != 0xB)) {
        static bool reported = false;
        if (!reported) log("RSX: NV3089 copy with scaling or format 0x%x is not supported", format);
        reported = true;
        return;
    }
    uint32_t src_pitch = reg(NV3089_IMAGE_IN_FORMAT) & 0xFFFF, dst_pitch = reg(NV3062_SET_PITCH) >> 16;
    uint32_t src = address(reg(NV3089_SET_CONTEXT_DMA_IMAGE), reg(NV3089_IMAGE_IN_OFFSET));
    uint32_t dst = address(reg(NV3062_SET_CONTEXT_DMA_IMAGE_DESTIN), reg(NV3062_SET_OFFSET_DESTIN)) +
                   (out_point >> 16) * dst_pitch + (out_point & 0xFFFF) * 4;
    if (!src || !dst || !width || !height) return;
    if (renderer_active() && renderer_copy(src, src_pitch, dst, dst_pitch, width, height)) return;
    for (uint32_t y = 0; y < height; y++) std::memmove(ppu::host(dst + y * dst_pitch), ppu::host(src + y * src_pitch), width * 4);
}

void flip(uint32_t id) {
    // Display at 60 Hz.
    using clock = std::chrono::steady_clock;
    constexpr auto kFrame = std::chrono::microseconds(16667);
    auto now = clock::now();
    if (g.next_vblank > now) rt::sleep_until(g.next_vblank);
    g.next_vblank = std::max(g.next_vblank, now) + kFrame;

    uint64_t n = ++g.flips;
    const DisplayBuffer& d = g.display[id & 7];
    if (renderer_active()) renderer_flip(g.setup.local + d.offset, d.width, d.height, d.pitch, n);
    else if (d.width && d.pitch) present(ppu::host(g.setup.local + d.offset), d.width, d.height, d.pitch, n);
    if (n <= 3 || n % 600 == 0) {
        static clock::time_point last_report = now;
        static uint64_t last_flips = 0;
        double seconds = std::chrono::duration<double>(now - last_report).count();
        log("RSX: flip %llu (buffer %u), %.1f flips/s, %llu clears, %llu draws, %llu copies so far",
            static_cast<unsigned long long>(n), id, seconds > 0 ? static_cast<double>(n - last_flips) / seconds : 0.0,
            static_cast<unsigned long long>(g.clears.load()), static_cast<unsigned long long>(g.draws.load()),
            static_cast<unsigned long long>(g.copies.load()));
        last_report = now;
        last_flips = n;
    }
    // libgcm's "wait for flip" waits for label 1 to be 0.
    std::memset(ppu::host(g.setup.labels + 0x10), 0, 16);
    g.flip_status = 0;
}

GpuState gpu_state() { return {g.regs, g.vp, g.constants, g.constants_version}; }

// --- Draw survey: logs each new combination of programs and formats, and can save the programs to files ---

std::string g_shader_dir;
std::vector<std::string> g_seen_draws;

uint64_t fnv1a(const void* data, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// Words of the vertex program that starts at `start`, up to the instruction with the end bit (d3 bit 0).
std::vector<uint32_t> vertex_program(uint32_t start) {
    std::vector<uint32_t> words;
    for (uint32_t i = start; i < 512; i++) {
        words.insert(words.end(), &g.vp[i * 4], &g.vp[i * 4 + 4]);
        if (g.vp[i * 4 + 3] & 1) break;
    }
    return words;
}

// Bytes of the fragment program at `addr` as stored (big-endian words with swapped halves), up to the
// instruction with the end bit, inline constants included.
std::vector<uint8_t> fragment_program(uint32_t addr) {
    std::vector<uint8_t> bytes;
    auto word = [&](uint32_t a) { uint32_t v = ppu::read32(a); return (v << 16) | (v >> 16); };
    for (uint32_t at = addr; at < addr + 0x10000;) {
        uint32_t dst = word(at);
        bool constant = false;
        for (int i = 1; i < 4; i++) constant |= (word(at + 4 * i) & 3) == 2;
        uint32_t size = constant ? 32 : 16;
        const uint8_t* p = ppu::host(at);
        bytes.insert(bytes.end(), p, p + size);
        at += size;
        if (dst & 1) break;
    }
    return bytes;
}

void save_file(const char* name, const void* data, size_t n) {
    std::string path = g_shader_dir + "/" + name;
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(data, 1, n, f);
        std::fclose(f);
    }
}

void survey_draw() {
    char key[1024];
    int n = 0;
    uint32_t fp = reg(NV4097_SET_SHADER_PROGRAM);
    uint32_t fp_addr = (fp & 3) == 2 ? io_address(fp & ~3u) : g.setup.local + (fp & ~3u);
    uint32_t vp_start = reg(NV4097_SET_TRANSFORM_PROGRAM_START);
    std::vector<uint32_t> vpw = vertex_program(vp_start);
    std::vector<uint8_t> fpb = fragment_program(fp_addr);
    uint64_t vh = fnv1a(vpw.data(), vpw.size() * 4), fh = fnv1a(fpb.data(), fpb.size());
    n += std::snprintf(key + n, sizeof(key) - n, "prim %u %s vp %016llx (%zu) fp %016llx (%zu, ctl 0x%x) in 0x%x",
                       g.primitive, g.index_ranges ? "indexed" : g.inline_words ? "inline" : "arrays",
                       static_cast<unsigned long long>(vh), vpw.size() / 4, static_cast<unsigned long long>(fh),
                       fpb.size() / 16, reg(NV4097_SET_SHADER_CONTROL), reg(NV4097_SET_VERTEX_ATTRIB_INPUT_MASK));
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t f = reg(NV4097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * i);
        if ((f >> 4) & 0xF) n += std::snprintf(key + n, sizeof(key) - n, " a%u:%x", i, f & 0xFFFF);
    }
    if (g.index_ranges) n += std::snprintf(key + n, sizeof(key) - n, " idx:%x", reg(NV4097_SET_INDEX_ARRAY_DMA));
    for (uint32_t i = 0; i < 16; i++) {
        if (!(reg(NV4097_SET_TEXTURE_CONTROL0 + 0x20 * i) >> 31)) continue;
        uint32_t f = reg(NV4097_SET_TEXTURE_FORMAT + 0x20 * i), rect = reg(NV4097_SET_TEXTURE_IMAGE_RECT + 0x20 * i);
        n += std::snprintf(key + n, sizeof(key) - n, " t%u:%02x/%ux%u", i, (f >> 8) & 0xFF, rect >> 16, rect & 0xFFFF);
    }
    n += std::snprintf(key + n, sizeof(key) - n, " blend %u depth %u", reg(NV4097_SET_BLEND_ENABLE),
                       reg(NV4097_SET_DEPTH_TEST_ENABLE));
    std::string k = key;
    if (std::find(g_seen_draws.begin(), g_seen_draws.end(), k) != g_seen_draws.end()) return;
    g_seen_draws.push_back(k);
    if (g_seen_draws.size() <= 400) log("RSX draw: %s", key);
    char name[64];
    std::snprintf(name, sizeof(name), "vp_%016llx.bin", static_cast<unsigned long long>(vh));
    save_file(name, vpw.data(), vpw.size() * 4);
    std::snprintf(name, sizeof(name), "fp_%016llx.bin", static_cast<unsigned long long>(fh));
    save_file(name, fpb.data(), fpb.size());
}

void execute(uint32_t method, uint32_t arg) {
    if (method >= NV4097_SET_TRANSFORM_PROGRAM && method < NV4097_SET_TRANSFORM_PROGRAM + 0x80) {
        if (g.vp_word < 512 * 4) g.vp[g.vp_word++] = arg;
    } else if (method >= NV4097_SET_TRANSFORM_CONSTANT && method < NV4097_SET_TRANSFORM_CONSTANT + 0x80) {
        if (g.constant_word < 468 * 4) g.constants[g.constant_word++] = arg;
        g.constants_version++;
    }
    g.regs[method >> 2] = arg;
    g.counts[method >> 2].fetch_add(1, std::memory_order_relaxed);
    switch (method) {
    case NV406E_SET_REFERENCE: ppu::write32(g.setup.control + 8, arg); break;
    case NV406E_SEMAPHORE_ACQUIRE: {
        // Waits for the PPU to write the label; gives up after a second rather than hang the game for good.
        uint32_t offset = reg(NV406E_SEMAPHORE_OFFSET);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (ppu::read32(g.setup.labels + offset) != arg) {
            if (std::chrono::steady_clock::now() > deadline) {
                log("RSX: semaphore acquire at label offset 0x%x (want 0x%x) timed out", offset, arg);
                break;
            }
            std::this_thread::yield();
        }
        break;
    }
    case NV406E_SEMAPHORE_RELEASE: ppu::write32(g.setup.labels + reg(NV406E_SEMAPHORE_OFFSET), arg); break;
    case NV4097_BACK_END_WRITE_SEMAPHORE_RELEASE:
        // The back end swaps the red and blue bytes of the value it writes.
        ppu::write32(g.setup.labels + reg(NV4097_SET_SEMAPHORE_OFFSET),
                     (arg & 0xFF00FF00) | ((arg & 0xFF) << 16) | ((arg >> 16) & 0xFF));
        break;
    case NV4097_TEXTURE_READ_SEMAPHORE_RELEASE: ppu::write32(g.setup.labels + reg(NV4097_SET_SEMAPHORE_OFFSET), arg); break;
    case NV4097_CLEAR_SURFACE:
        if (renderer_active()) {
            g.clears++;
            renderer_clear(gpu_state(), arg);
        } else {
            clear_surface(arg);
        }
        break;
    case NV4097_SET_TRANSFORM_PROGRAM_LOAD: g.vp_word = (arg & 511) * 4; break;
    case NV4097_SET_TRANSFORM_CONSTANT_LOAD: g.constant_word = arg < 468 ? arg * 4 : 468 * 4; break;
    case NV4097_DRAW_ARRAYS:
        g.array_ranges++;
        g.ranges.push_back({arg & 0xFFFFFF, (arg >> 24) + 1});
        break;
    case NV4097_DRAW_INDEX_ARRAY:
        g.index_ranges++;
        g.ranges.push_back({arg & 0xFFFFFF, (arg >> 24) + 1});
        break;
    case NV4097_INLINE_ARRAY: g.inline_words++; break;
    case NV4097_SET_BEGIN_END:
        if (arg != 0) {
            g.primitive = arg;
            g.array_ranges = g.index_ranges = g.inline_words = 0;
            g.ranges.clear();
            break;
        }
        g.draws++;
        if (!g_shader_dir.empty()) survey_draw();
        if (renderer_active()) {
            if (g.inline_words) {
                static bool reported = false;
                if (!reported) log("RSX: inline vertex arrays are not drawn yet");
                reported = true;
            } else if (!g.ranges.empty()) {
                DrawCall d{g.primitive, g.index_ranges != 0, g.ranges.data(), g.ranges.size()};
                renderer_draw(gpu_state(), d);
            }
        }
        break;
    case NV0039_BUFFER_NOTIFY: copy_buffer(); break;
    case GCM_FLIP_COMMAND: flip(arg); break;
    case NV3089_IMAGE_IN: blit(); break;
    default:
        if (method >= NV308A_COLOR && method < NV308A_COLOR + 1792 * 4) inline_pixel((method - NV308A_COLOR) / 4, arg);
        break;
    }
}

void fifo_thread() {
    rt::set_host_thread_name("rsx");
    uint32_t reported_bad = 0xFFFFFFFF;
    const uint32_t control = g.setup.control;
    for (;;) {
        uint32_t put = ppu::read32(control);
        uint32_t get = ppu::read32(control + 4);
        if (get == put) {
            // rt::sleep_us, not sleep_for: on Windows sleep_for(200 us) lasts 1 to 2 ms, and the game waits
            // for the RSX (labels, flips) several times a frame.
            rt::sleep_us(100);
            continue;
        }
        uint32_t addr = io_address(get);
        if (!addr) {
            if (reported_bad != get) log("RSX: get 0x%08x is not mapped", get);
            reported_bad = get;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        uint32_t cmd = ppu::read32(addr);
        uint32_t next = get + 4;
        if ((cmd & 0xE0000003) == 0x20000000) {         // old jump
            next = cmd & 0x1FFFFFFC;
        } else if ((cmd & 3) == 1) {                      // jump
            next = cmd & 0xFFFFFFFC;
        } else if ((cmd & 3) == 2) {                      // call
            g.call_return = get + 4;
            next = cmd & 0xFFFFFFFC;
        } else if (cmd == 0x00020000) {                   // return
            next = g.call_return;
            g.call_return = 0xFFFFFFFF;
        } else if (cmd != 0) {
            uint32_t count = (cmd >> 18) & 0x7FF;
            uint32_t method = cmd & 0xFFFC;
            bool same_method = (cmd & 0x40000000) != 0;
            // The arguments must already be in memory: the game moves put past them only once written.
            for (uint32_t i = 0; i < count; i++) {
                uint32_t a = io_address(get + 4 + 4 * i);
                execute(same_method ? method : (method + 4 * i) & 0xFFFC, a ? ppu::read32(a) : 0);
            }
            next = get + 4 + 4 * count;
        }
        ppu::write32(control + 4, next);
    }
}

}  // namespace

uint32_t surface_address(uint32_t dma, uint32_t offset) { return address(dma, offset); }

uint32_t location_address(uint32_t location, uint32_t offset) {
    if (location == 0) return g.setup.local + offset;
    if (location == 1) return io_address(offset);
    return 0;
}

uint32_t io_address(uint32_t offset) {
    uint32_t page = g_io_to_ea[(offset >> 20) & 0xFFF];
    return page ? page + (offset & 0xFFFFF) : 0;
}

void start(const Setup& setup) {
    g.setup = setup;
    // Power-on scissor: the whole 4096x4096 range.
    g.regs[NV4097_SET_SCISSOR_HORIZONTAL >> 2] = 4096u << 16;
    g.regs[NV4097_SET_SCISSOR_VERTICAL >> 2] = 4096u << 16;
    // Power-on depth clear value: the far plane (depth 0xFFFFFF, stencil 0), as in RPCS3. The game never sets it;
    // with 0 every depth-tested draw of its levels failed and the world stayed black.
    g.regs[0x1D8C >> 2] = 0xFFFFFF00;  // NV4097_SET_ZSTENCIL_CLEAR_VALUE
    std::thread(fifo_thread).detach();
}

void set_survey_dir(const char* dir) {
    g_shader_dir = dir;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
}

void set_display_buffer(uint32_t id, const DisplayBuffer& buffer) { g.display[id & 7] = buffer; }
uint32_t flip_status() { return g.flip_status; }
void reset_flip_status() { g.flip_status = 1; }
uint64_t flips() { return g.flips; }

void dump_stats() {
    renderer_stats();
    struct Entry { uint32_t method; uint64_t count; };
    std::vector<Entry> entries;
    for (uint32_t i = 0; i < 0x4000; i++)
        if (uint64_t c = g.counts[i].load(std::memory_order_relaxed)) entries.push_back({i << 2, c});
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.count > b.count; });
    std::fprintf(stderr, "--- RSX: %llu flips, %llu clears, %llu draws, %llu copies; methods written ---\n",
                 static_cast<unsigned long long>(g.flips.load()), static_cast<unsigned long long>(g.clears.load()),
                 static_cast<unsigned long long>(g.draws.load()), static_cast<unsigned long long>(g.copies.load()));
    for (const auto& e : entries)
        std::fprintf(stderr, "  0x%04x %10llu  (last 0x%08x)\n", e.method, static_cast<unsigned long long>(e.count),
                     g.regs[e.method >> 2]);
}

}  // namespace rsx
