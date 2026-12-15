// cellGcmSys: set-up of the RSX (video memory, I/O mapping, command buffer, control register, labels) and the
// display flip.
//
// The RSX itself (command processor, flips, window) is in rsx.cpp; flips and waits for flips are queued here as
// commands in the game's command buffer, as libgcm does.
#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#include "hle.h"
#include "rsx.h"

namespace rt {

namespace {

constexpr uint32_t kLocalSize = 0x0F900000;        // 249 MB of video memory are left to the game
constexpr uint32_t kDefaultBufferSize = 32 * 1024;  // the default command buffer at the start of the I/O area
constexpr uint32_t CELL_GCM_ERROR_FAILURE = 0x802100FF;

struct Gcm {
    std::mutex lock;
    uint32_t io_address = 0, io_size = 0;
    uint32_t context_pointer = 0;  // the game's CellGcmContextData* variable
    uint32_t context = 0;          // the default CellGcmContextData {begin, end, current, callback}
    uint32_t control = 0;          // CellGcmControl {put, get, ref}
    uint32_t labels = 0;           // 256 labels of 16 bytes
    uint32_t config = 0;
    bool initialised = false;
};

Gcm g_gcm;

bool map_io(uint32_t ea, uint32_t io, uint32_t size) {
    if ((ea | io | size) & 0xFFFFF) return false;
    for (uint32_t i = 0; i < size >> 20; i++) rsx::g_io_to_ea[(io >> 20) + i] = ea + (i << 20);
    return true;
}

uint32_t io_offset_of_default(uint32_t addr) { return addr - g_gcm.io_address; }

// The callback that libgcm's inline functions call when the default command buffer is full: the commands written
// so far are handed to the RSX, followed by a jump back to the start of the buffer, and once the RSX has caught
// up the game writes from the start again.
void command_buffer_callback(ppu::Context& ctx) {  // (CellGcmContextData*, u32 words needed)
    uint32_t c = arg32(ctx, 0);
    uint32_t begin = ppu::read32(c), current = ppu::read32(c + 8);
    uint32_t begin_offset = io_offset_of_default(begin);
    ppu::write32(current, 0x20000000 | begin_offset);  // old jump
    ppu::write32(g_gcm.control, begin_offset);          // put
    while (ppu::read32(g_gcm.control + 4) != begin_offset) std::this_thread::yield();
    ppu::write32(c + 8, begin);
    ctx.r[3] = CELL_OK;
}

// Makes room for `words` words in a command buffer, like libgcm's inline functions do.
void reserve(ppu::Context& ctx, uint32_t context, uint32_t words) {
    if (ppu::read32(context + 8) + 4 * words >= ppu::read32(context + 4))
        call_guest(ctx, ppu::read32(context + 12), {context, words});
}

// Writes a method with its arguments at the context's current position; the RSX sees it when put moves past it
// (moved by the game, or here for the default context).
void emit(ppu::Context& ctx, uint32_t context, uint32_t method, std::initializer_list<uint32_t> args) {
    uint32_t words = 1 + static_cast<uint32_t>(args.size());
    reserve(ctx, context, words);
    uint32_t at = ppu::read32(context + 8);
    ppu::write32(at, static_cast<uint32_t>(args.size()) << 18 | method);
    uint32_t i = 1;
    for (uint32_t a : args) ppu::write32(at + 4 * i++, a);
    ppu::write32(context + 8, at + 4 * words);
    if (context == g_gcm.context) ppu::write32(g_gcm.control, io_offset_of_default(at + 4 * words));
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
    rsx::start({g_gcm.control, g_gcm.labels, kRsxLocal, kLocalSize});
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
            uint32_t ea = rsx::g_io_to_ea[i];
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
        run = rsx::g_io_to_ea[i] ? 0 : run + 1;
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
    uint32_t id = arg32(ctx, 0);
    log("cellGcmSetDisplayBuffer(%u): offset 0x%08x, pitch %u, %ux%u", id, arg32(ctx, 1), arg32(ctx, 2),
        arg32(ctx, 3), arg32(ctx, 4));
    if (id > 7) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    rsx::set_display_buffer(id, {arg32(ctx, 1), arg32(ctx, 2), arg32(ctx, 3), arg32(ctx, 4)});
    ctx.r[3] = CELL_OK;
}

void cellGcmGetFlipStatus(ppu::Context& ctx) { ctx.r[3] = rsx::flip_status(); }
void cellGcmResetFlipStatus(ppu::Context& ctx) { rsx::reset_flip_status(); }

// Queues the flip as a command: the RSX shows the buffer when it reaches it (paced to 60 Hz there).
void cellGcmSetFlip(ppu::Context& ctx) {  // (CellGcmContextData*, buffer id)
    uint32_t context = arg32(ctx, 0), id = arg32(ctx, 1);
    if (id > 7) { ctx.r[3] = CELL_GCM_ERROR_FAILURE; return; }
    emit(ctx, context, 0xFEAC, {id});  // GCM_FLIP_COMMAND
    ctx.r[3] = CELL_OK;
}

// The next commands wait until the last flip is done (label 1 is cleared by the flip).
void cellGcmSetWaitFlip(ppu::Context& ctx) {  // (CellGcmContextData*)
    emit(ctx, arg32(ctx, 0), 0x0064, {0x10, 0});  // NV406E_SEMAPHORE_OFFSET, NV406E_SEMAPHORE_ACQUIRE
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
    hle_register("cellGcmSetWaitFlip", cellGcmSetWaitFlip);
    // Nothing to do without an RSX: tiles, Z-cull, flip mode, user commands and handlers.
    hle_register("_cellGcmFunc15", return_ok);
    hle_register("cellGcmSetTile", return_ok);
    hle_register("cellGcmSetInvalidateTile", return_ok);
    hle_register("cellGcmSetZcull", return_ok);
    hle_register("cellGcmSetFlipMode", return_void);
    hle_register("cellGcmSetUserHandler", return_void);
    hle_register("cellGcmSetUserCommand", return_void);
}

}  // namespace rt
