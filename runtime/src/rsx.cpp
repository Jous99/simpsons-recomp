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
#include <thread>
#include <vector>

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
    NV4097_SET_BEGIN_END = 0x1808,
    NV4097_DRAW_ARRAYS = 0x1814,
    NV4097_DRAW_INDEX_ARRAY = 0x1824,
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

void flip(uint32_t id) {
    // Display at 60 Hz.
    using clock = std::chrono::steady_clock;
    constexpr auto kFrame = std::chrono::microseconds(16667);
    auto now = clock::now();
    if (g.next_vblank > now) std::this_thread::sleep_until(g.next_vblank);
    g.next_vblank = std::max(g.next_vblank, now) + kFrame;

    uint64_t n = ++g.flips;
    const DisplayBuffer& d = g.display[id & 7];
    if (d.width && d.pitch) present(ppu::host(g.setup.local + d.offset), d.width, d.height, d.pitch, n);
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

void execute(uint32_t method, uint32_t arg) {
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
    case NV4097_CLEAR_SURFACE: clear_surface(arg); break;
    case NV4097_SET_BEGIN_END:
        if (arg == 0) g.draws++;
        break;
    case NV0039_BUFFER_NOTIFY: copy_buffer(); break;
    case GCM_FLIP_COMMAND: flip(arg); break;
    default: break;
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
            std::this_thread::sleep_for(std::chrono::microseconds(200));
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

uint32_t io_address(uint32_t offset) {
    uint32_t page = g_io_to_ea[(offset >> 20) & 0xFFF];
    return page ? page + (offset & 0xFFFFF) : 0;
}

void start(const Setup& setup) {
    g.setup = setup;
    // Power-on scissor: the whole 4096x4096 range.
    g.regs[NV4097_SET_SCISSOR_HORIZONTAL >> 2] = 4096u << 16;
    g.regs[NV4097_SET_SCISSOR_VERTICAL >> 2] = 4096u << 16;
    std::thread(fifo_thread).detach();
}

void set_display_buffer(uint32_t id, const DisplayBuffer& buffer) { g.display[id & 7] = buffer; }
uint32_t flip_status() { return g.flip_status; }
void reset_flip_status() { g.flip_status = 1; }
uint64_t flips() { return g.flips; }

void dump_stats() {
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
