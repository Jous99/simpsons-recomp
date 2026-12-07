// cellGcmSys: set-up of the RSX (video memory, I/O mapping, command buffer, control register, labels) and the
// display flip.
//
// There is no renderer yet: a host thread reads the command buffer and carries out only the commands that the game
// uses to follow the RSX's progress (see rsx_thread), and every flip completes at once at 60 Hz.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#include "hle.h"

namespace rt {

namespace {

constexpr uint32_t kLocalSize = 0x0F900000;        // 249 MB of video memory are left to the game
constexpr uint32_t kDefaultBufferSize = 32 * 1024;  // the default command buffer at the start of the I/O area
constexpr uint32_t CELL_GCM_ERROR_FAILURE = 0x802100FF;

struct Gcm {
    std::mutex lock;
    uint32_t io_address = 0, io_size = 0;
    // I/O offset -> main memory address, in 1 MB pages (0 = not mapped).
    uint32_t io_to_ea[4096] = {};
    uint32_t context_pointer = 0;  // the game's CellGcmContextData* variable
    uint32_t context = 0;          // the default CellGcmContextData {begin, end, current, callback}
    uint32_t control = 0;          // CellGcmControl {put, get, ref}
    uint32_t labels = 0;           // 256 labels of 16 bytes
    uint32_t config = 0;
    std::atomic<uint32_t> flip_status{0};
    uint64_t flips = 0;
    std::chrono::steady_clock::time_point next_frame{};
    bool initialised = false;
};

Gcm g_gcm;

bool map_io(uint32_t ea, uint32_t io, uint32_t size) {
    if ((ea | io | size) & 0xFFFFF) return false;
    for (uint32_t i = 0; i < size >> 20; i++) g_gcm.io_to_ea[(io >> 20) + i] = ea + (i << 20);
    return true;
}

// The callback that libgcm's inline functions call when the command buffer is full: with nothing to execute the
// commands, the buffer simply starts over.
void command_buffer_callback(ppu::Context& ctx) {  // (CellGcmContextData*, u32 words needed)
    uint32_t c = arg32(ctx, 0);
    static int calls = 0;
    if (++calls <= 5)
        log("command buffer callback: context 0x%08x {begin 0x%08x, end 0x%08x, current 0x%08x}, %u words", c,
            ppu::read32(c), ppu::read32(c + 4), ppu::read32(c + 8), arg32(ctx, 1));
    ppu::write32(c + 8, ppu::read32(c));
    ctx.r[3] = CELL_OK;
}

// --- Command processor --------------------------------------------------------------------------------
//
// Reads the command buffer from get to put like the RSX front end does. It follows jumps, calls and returns and
// carries out the commands the game uses to track the RSX: the reference value (control register "ref") and
// semaphores (labels). Drawing commands are skipped.

constexpr uint32_t NV406E_SET_REFERENCE = 0x0050;
constexpr uint32_t NV406E_SEMAPHORE_OFFSET = 0x0064;
constexpr uint32_t NV406E_SEMAPHORE_ACQUIRE = 0x0068;
constexpr uint32_t NV406E_SEMAPHORE_RELEASE = 0x006C;
constexpr uint32_t NV4097_SET_SEMAPHORE_OFFSET = 0x1D6C;
constexpr uint32_t NV4097_BACK_END_WRITE_SEMAPHORE_RELEASE = 0x1D70;
constexpr uint32_t NV4097_TEXTURE_READ_SEMAPHORE_RELEASE = 0x1D74;

// Main memory address of an I/O offset (0 if it is not mapped).
uint32_t io_address(uint32_t offset) {
    uint32_t page = g_gcm.io_to_ea[(offset >> 20) & 0xFFF];
    return page ? page + (offset & 0xFFFFF) : 0;
}

struct Fifo {
    uint32_t semaphore_offset = 0;      // NV406E
    uint32_t back_semaphore_offset = 0; // NV4097
    uint32_t call_return = 0xFFFFFFFF;
    uint64_t methods = 0;
};

void execute_method(Fifo& f, uint32_t method, uint32_t arg) {
    f.methods++;
    switch (method) {
    case NV406E_SET_REFERENCE: ppu::write32(g_gcm.control + 8, arg); break;
    case NV406E_SEMAPHORE_OFFSET: f.semaphore_offset = arg; break;
    case NV406E_SEMAPHORE_ACQUIRE: {
        // Waits for the PPU to write the label; gives up after a second rather than hang the game for good.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (ppu::read32(g_gcm.labels + f.semaphore_offset) != arg) {
            if (std::chrono::steady_clock::now() > deadline) {
                log("RSX: semaphore acquire at label offset 0x%x (want 0x%x) timed out", f.semaphore_offset, arg);
                break;
            }
            std::this_thread::yield();
        }
        break;
    }
    case NV406E_SEMAPHORE_RELEASE: ppu::write32(g_gcm.labels + f.semaphore_offset, arg); break;
    case NV4097_SET_SEMAPHORE_OFFSET: f.back_semaphore_offset = arg; break;
    case NV4097_BACK_END_WRITE_SEMAPHORE_RELEASE:
        // The back end swaps the red and blue bytes of the value it writes.
        ppu::write32(g_gcm.labels + f.back_semaphore_offset,
                     (arg & 0xFF00FF00) | ((arg & 0xFF) << 16) | ((arg >> 16) & 0xFF));
        break;
    case NV4097_TEXTURE_READ_SEMAPHORE_RELEASE: ppu::write32(g_gcm.labels + f.back_semaphore_offset, arg); break;
    default: break;
    }
}

void rsx_thread() {
    Fifo f;
    uint32_t reported_bad = 0xFFFFFFFF;
    for (;;) {
        uint32_t put = ppu::read32(g_gcm.control);
        uint32_t get = ppu::read32(g_gcm.control + 4);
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
            f.call_return = get + 4;
            next = cmd & 0xFFFFFFFC;
        } else if (cmd == 0x00020000) {                   // return
            next = f.call_return;
            f.call_return = 0xFFFFFFFF;
        } else if (cmd != 0) {
            uint32_t count = (cmd >> 18) & 0x7FF;
            uint32_t method = cmd & 0xFFFC;
            bool same_method = (cmd & 0x40000000) != 0;
            // The arguments must already be in memory: the game moves put past them only once written.
            for (uint32_t i = 0; i < count; i++) {
                uint32_t a = io_address(get + 4 + 4 * i);
                execute_method(f, same_method ? method : method + 4 * i, a ? ppu::read32(a) : 0);
            }
            next = get + 4 + 4 * count;
        }
        ppu::write32(g_gcm.control + 4, next);
    }
}

void _cellGcmInitBody(ppu::Context& ctx) {  // (CellGcmContextData** context, u32 cmdSize, u32 ioSize, u32 ioAddress)
    uint32_t context_pointer = arg32(ctx, 0), cmd_size = arg32(ctx, 1), io_size = arg32(ctx, 2), io = arg32(ctx, 3);
    log("_cellGcmInitBody(cmdSize 0x%x, ioSize 0x%x, ioAddress 0x%08x)", cmd_size, io_size, io);
    std::lock_guard lock(g_gcm.lock);
    if (g_gcm.initialised) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    if (!map_io(io, 0, io_size)) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    commit(kRsxLocal, kLocalSize);
    g_gcm.io_address = io;
    g_gcm.io_size = io_size;

    uint32_t sys = alloc_system(0x3000, 0x1000);
    g_gcm.context = sys;
    g_gcm.control = sys + 0x1000;
    g_gcm.labels = sys + 0x2000;
    g_gcm.config = sys + 0x100;

    // The first 4 KB of the I/O area are reserved; the default buffer ends 4 bytes early to leave room for a jump.
    ppu::write32(g_gcm.context, io + 4096);
    ppu::write32(g_gcm.context + 4, io + kDefaultBufferSize - 4);
    ppu::write32(g_gcm.context + 8, io + 4096);
    ppu::write32(g_gcm.context + 12, host_function_descriptor(g_gcm.context + 0x40, command_buffer_callback));
    ppu::write32(g_gcm.control, 4096);
    ppu::write32(g_gcm.control + 4, 4096);
    ppu::write32(g_gcm.control + 8, 0xFFFFFFFF);

    // CellGcmConfig: localAddress, ioAddress, localSize, ioSize, memoryFrequency, coreFrequency.
    ppu::write32(g_gcm.config, kRsxLocal);
    ppu::write32(g_gcm.config + 4, io);
    ppu::write32(g_gcm.config + 8, kLocalSize);
    ppu::write32(g_gcm.config + 12, io_size);
    ppu::write32(g_gcm.config + 16, 650000000);
    ppu::write32(g_gcm.config + 20, 500000000);

    g_gcm.context_pointer = context_pointer;
    ppu::write32(context_pointer, g_gcm.context);
    g_gcm.initialised = true;
    std::thread(rsx_thread).detach();
    ctx.r[3] = CELL_OK;
}

void cellGcmSetDefaultCommandBuffer(ppu::Context& ctx) {
    ppu::write32(g_gcm.context_pointer, g_gcm.context);
}

void cellGcmGetConfiguration(ppu::Context& ctx) {
    std::memcpy(ppu::host(arg32(ctx, 0)), ppu::host(g_gcm.config), 24);
}

void cellGcmGetControlRegister(ppu::Context& ctx) { ctx.r[3] = g_gcm.control; }

void cellGcmGetLabelAddress(ppu::Context& ctx) { ctx.r[3] = g_gcm.labels + 0x10 * (ctx.r[3] & 0xFF); }

void cellGcmAddressToOffset(ppu::Context& ctx) {  // (address, u32* offset)
    uint32_t addr = arg32(ctx, 0);
    uint32_t offset = 0xFFFFFFFF;
    if (addr >= kRsxLocal && addr < kRsxLocal + kLocalSize) {
        offset = addr - kRsxLocal;
    } else {
        std::lock_guard lock(g_gcm.lock);
        for (uint32_t i = 0; i < 4096; i++) {
            uint32_t ea = g_gcm.io_to_ea[i];
            if (ea && addr >= ea && addr - ea < 0x100000) { offset = (i << 20) + (addr - ea); break; }
        }
    }
    if (offset == 0xFFFFFFFF) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    ppu::write32(arg32(ctx, 1), offset);
    ctx.r[3] = CELL_OK;
}

void cellGcmMapMainMemory(ppu::Context& ctx) {  // (ea, size, u32* offset)
    uint32_t ea = arg32(ctx, 0), size = arg32(ctx, 1);
    std::lock_guard lock(g_gcm.lock);
    // The first free run of I/O pages that is large enough.
    uint32_t pages = size >> 20, run = 0;
    for (uint32_t i = 0; i < 4096; i++) {
        run = g_gcm.io_to_ea[i] ? 0 : run + 1;
        if (pages && run == pages) {
            uint32_t io = (i + 1 - pages) << 20;
            if (!map_io(ea, io, size)) break;
            ppu::write32(arg32(ctx, 2), io);
            log("cellGcmMapMainMemory(0x%08x, 0x%x) -> I/O offset 0x%08x", ea, size, io);
            ctx.r[3] = CELL_OK;
            return;
        }
    }
    ctx.r[3] = CELL_GCM_ERROR_FAILURE;
}

// Tiled surfaces need one of these pitches.
void cellGcmGetTiledPitchSize(ppu::Context& ctx) {
    static constexpr uint32_t kPitches[] = {
        0x0200, 0x0300, 0x0400, 0x0500, 0x0600, 0x0700, 0x0800, 0x0A00, 0x0C00, 0x0D00, 0x0E00, 0x1000,
        0x1400, 0x1800, 0x1A00, 0x1C00, 0x2000, 0x2800, 0x3000, 0x3400, 0x3800, 0x4000, 0x5000, 0x6000,
        0x6800, 0x7000, 0x8000, 0xA000, 0xC000, 0xD000, 0xE000, 0x10000};
    uint32_t size = arg32(ctx, 0);
    ctx.r[3] = 0;
    for (uint32_t p : kPitches) {
        if (p >= size) { ctx.r[3] = p; break; }
    }
}

void cellGcmSetDisplayBuffer(ppu::Context& ctx) {  // (id, offset, pitch, width, height)
    log("cellGcmSetDisplayBuffer(%u): offset 0x%08x, pitch %u, %ux%u", arg32(ctx, 0), arg32(ctx, 1), arg32(ctx, 2),
        arg32(ctx, 3), arg32(ctx, 4));
    ctx.r[3] = CELL_OK;
}

void cellGcmGetFlipStatus(ppu::Context& ctx) { ctx.r[3] = g_gcm.flip_status.load(); }
void cellGcmResetFlipStatus(ppu::Context& ctx) { g_gcm.flip_status = 1; }  // CELL_GCM_DISPLAY_FLIP_STATUS_WAITING

// The flip happens at once, paced to 60 frames per second.
void cellGcmSetFlip(ppu::Context& ctx) {  // (CellGcmContextData*, buffer id)
    using clock = std::chrono::steady_clock;
    constexpr auto kFrame = std::chrono::microseconds(16667);
    auto now = clock::now();
    if (g_gcm.next_frame > now) std::this_thread::sleep_until(g_gcm.next_frame);
    g_gcm.next_frame = std::max(g_gcm.next_frame, now) + kFrame;
    if (++g_gcm.flips <= 3 || g_gcm.flips % 600 == 0) {
        static clock::time_point last_report = now;
        static uint64_t last_flips = 0;
        double seconds = std::chrono::duration<double>(now - last_report).count();
        log("flip %llu (buffer %u), %.1f flips/s", static_cast<unsigned long long>(g_gcm.flips), arg32(ctx, 1),
            seconds > 0 ? static_cast<double>(g_gcm.flips - last_flips) / seconds : 0.0);
        last_report = now;
        last_flips = g_gcm.flips;
    }
    g_gcm.flip_status = 0;  // CELL_GCM_DISPLAY_FLIP_STATUS_DONE
    ctx.r[3] = CELL_OK;
}

void return_ok(ppu::Context& ctx) { ctx.r[3] = CELL_OK; }
void return_void(ppu::Context& ctx) {}

}  // namespace

void register_cell_gcm() {
    hle_register("_cellGcmInitBody", _cellGcmInitBody);
    hle_register("cellGcmSetDefaultCommandBuffer", cellGcmSetDefaultCommandBuffer);
    hle_register("cellGcmGetConfiguration", cellGcmGetConfiguration);
    hle_register("cellGcmGetControlRegister", cellGcmGetControlRegister);
    hle_register("cellGcmGetLabelAddress", cellGcmGetLabelAddress);
    hle_register("cellGcmAddressToOffset", cellGcmAddressToOffset);
    hle_register("cellGcmMapMainMemory", cellGcmMapMainMemory);
    hle_register("cellGcmGetTiledPitchSize", cellGcmGetTiledPitchSize);
    hle_register("cellGcmSetDisplayBuffer", cellGcmSetDisplayBuffer);
    hle_register("cellGcmGetFlipStatus", cellGcmGetFlipStatus);
    hle_register("cellGcmResetFlipStatus", cellGcmResetFlipStatus);
    hle_register("cellGcmSetFlip", cellGcmSetFlip);
    // Nothing to do without an RSX: tiles, Z-cull, flip mode, user commands and handlers.
    hle_register("_cellGcmFunc15", return_ok);
    hle_register("cellGcmSetTile", return_ok);
    hle_register("cellGcmSetInvalidateTile", return_ok);
    hle_register("cellGcmSetZcull", return_ok);
    hle_register("cellGcmSetFlipMode", return_void);
    hle_register("cellGcmSetWaitFlip", return_void);
    hle_register("cellGcmSetUserHandler", return_void);
    hle_register("cellGcmSetUserCommand", return_void);
}

}  // namespace rt
