// cellAudio: the game mixes into ring buffers of 256-sample blocks ("ports") and the system consumes one block of
// each port every 256 / 48000 s, advancing the port's read index and notifying the game's event queues.
//
// There is no sound output yet: the blocks are consumed (and cleared) at the right pace but not played.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include "hle.h"

namespace rt {

namespace {

constexpr uint32_t kMaxPorts = 8;
constexpr uint32_t kBlockSamples = 256;
constexpr uint32_t kStatusClosed = 0x1010, kStatusReady = 1, kStatusRunning = 2;
constexpr uint32_t CELL_AUDIO_ERROR_NOT_INIT = 0x80310702;
constexpr uint32_t CELL_AUDIO_ERROR_PORT_FULL = 0x80310707;
constexpr uint32_t CELL_AUDIO_ERROR_PARAM = 0x80310704;

struct Port {
    uint32_t status = kStatusClosed;
    uint32_t channels = 0, blocks = 0;
    uint32_t address = 0;  // the ring buffer: blocks x 256 samples x channels floats
    float level = 1.0f;
};

struct Audio {
    std::mutex lock;
    bool initialised = false;
    uint32_t indexes = 0;  // u64 read index of each port
    Port ports[kMaxPorts];
    std::vector<uint64_t> keys;  // event queues to notify
    std::atomic<bool> running{false};
};

Audio g_audio;

uint32_t block_bytes(const Port& p) { return kBlockSamples * p.channels * 4; }

void audio_thread() {
    set_host_thread_name("audio");
    using clock = std::chrono::steady_clock;
    const auto period = std::chrono::nanoseconds(1'000'000'000LL * kBlockSamples / 48000);
    auto next = clock::now() + period;
    while (g_audio.running) {
        std::this_thread::sleep_until(next);
        next += period;
        std::vector<uint64_t> keys;
        {
            std::lock_guard lock(g_audio.lock);
            for (uint32_t i = 0; i < kMaxPorts; i++) {
                Port& p = g_audio.ports[i];
                if (p.status != kStatusRunning) continue;
                uint32_t index_addr = g_audio.indexes + 8 * i;
                uint64_t index = ppu::read64(index_addr);
                // The block just played is cleared, as the system does, so a stalled game falls silent.
                std::memset(ppu::host(p.address + static_cast<uint32_t>(index) * block_bytes(p)), 0, block_bytes(p));
                ppu::write64(index_addr, (index + 1) % p.blocks);
            }
            keys = g_audio.keys;
        }
        for (uint64_t key : keys) event_queue_send_by_key(key, 0, 0, 0, 0);
    }
}

void cellAudioInit(ppu::Context& ctx) {
    std::lock_guard lock(g_audio.lock);
    if (g_audio.initialised) { ctx.r[3] = 0x80310701; return; }  // CELL_AUDIO_ERROR_ALREADY_INIT
    g_audio.indexes = alloc_system(8 * kMaxPorts, 0x80);
    std::memset(ppu::host(g_audio.indexes), 0, 8 * kMaxPorts);
    g_audio.initialised = true;
    g_audio.running = true;
    std::thread(audio_thread).detach();
    ctx.r[3] = CELL_OK;
}

void cellAudioQuit(ppu::Context& ctx) {
    g_audio.running = false;
    ctx.r[3] = CELL_OK;
}

void cellAudioPortOpen(ppu::Context& ctx) {  // (CellAudioPortParam* {u64 nChannel, u64 nBlock, u64 attr, f32 level}, u32* port)
    uint32_t param = arg32(ctx, 0);
    uint32_t channels = static_cast<uint32_t>(ppu::read64(param)), blocks = static_cast<uint32_t>(ppu::read64(param + 8));
    uint64_t attr = ppu::read64(param + 16);
    std::lock_guard lock(g_audio.lock);
    if (!g_audio.initialised) { ctx.r[3] = CELL_AUDIO_ERROR_NOT_INIT; return; }
    if ((channels != 2 && channels != 8) || (blocks != 8 && blocks != 16 && blocks != 32)) {
        ctx.r[3] = CELL_AUDIO_ERROR_PARAM;
        return;
    }
    for (uint32_t i = 0; i < kMaxPorts; i++) {
        Port& p = g_audio.ports[i];
        if (p.status != kStatusClosed) continue;
        p.channels = channels;
        p.blocks = blocks;
        p.level = (attr & 0x1000) ? ppu::read_f32(param + 24) : 1.0f;  // CELL_AUDIO_PORTATTR_INITLEVEL
        p.address = alloc_system(blocks * block_bytes(p), 0x10000);
        std::memset(ppu::host(p.address), 0, blocks * block_bytes(p));
        ppu::write64(g_audio.indexes + 8 * i, 0);
        p.status = kStatusReady;
        ppu::write32(arg32(ctx, 1), i);
        log("cellAudioPortOpen: port %u, %u channels, %u blocks, attr 0x%llx", i, channels, blocks,
            static_cast<unsigned long long>(attr));
        ctx.r[3] = CELL_OK;
        return;
    }
    ctx.r[3] = CELL_AUDIO_ERROR_PORT_FULL;
}

Port* port(ppu::Context& ctx) {
    uint32_t i = arg32(ctx, 0);
    return i < kMaxPorts && g_audio.ports[i].status != kStatusClosed ? &g_audio.ports[i] : nullptr;
}

void cellAudioGetPortConfig(ppu::Context& ctx) {  // (port, CellAudioPortConfig*)
    std::lock_guard lock(g_audio.lock);
    Port* p = port(ctx);
    if (!p) { ctx.r[3] = CELL_AUDIO_ERROR_PARAM; return; }
    uint32_t out = arg32(ctx, 1);
    ppu::write32(out, g_audio.indexes + 8 * arg32(ctx, 0));  // readIndexAddr
    ppu::write32(out + 4, p->status);
    ppu::write64(out + 8, p->channels);
    ppu::write64(out + 16, p->blocks);
    ppu::write32(out + 24, p->blocks * block_bytes(*p));  // portSize
    ppu::write32(out + 28, p->address);                    // portAddr
    ctx.r[3] = CELL_OK;
}

void set_status(ppu::Context& ctx, uint32_t status) {
    std::lock_guard lock(g_audio.lock);
    Port* p = port(ctx);
    if (!p) { ctx.r[3] = CELL_AUDIO_ERROR_PARAM; return; }
    p->status = status;
    ctx.r[3] = CELL_OK;
}

void cellAudioPortStart(ppu::Context& ctx) { set_status(ctx, kStatusRunning); }
void cellAudioPortStop(ppu::Context& ctx) { set_status(ctx, kStatusReady); }
void cellAudioPortClose(ppu::Context& ctx) { set_status(ctx, kStatusClosed); }

void cellAudioSetNotifyEventQueue(ppu::Context& ctx) {  // (u64 key)
    std::lock_guard lock(g_audio.lock);
    g_audio.keys.push_back(ctx.r[3]);
    ctx.r[3] = CELL_OK;
}

void cellAudioRemoveNotifyEventQueue(ppu::Context& ctx) {
    std::lock_guard lock(g_audio.lock);
    std::erase(g_audio.keys, ctx.r[3]);
    ctx.r[3] = CELL_OK;
}

}  // namespace

void register_cell_audio() {
    hle_register("cellAudioInit", cellAudioInit);
    hle_register("cellAudioQuit", cellAudioQuit);
    hle_register("cellAudioPortOpen", cellAudioPortOpen);
    hle_register("cellAudioPortClose", cellAudioPortClose);
    hle_register("cellAudioPortStart", cellAudioPortStart);
    hle_register("cellAudioPortStop", cellAudioPortStop);
    hle_register("cellAudioGetPortConfig", cellAudioGetPortConfig);
    hle_register("cellAudioSetNotifyEventQueue", cellAudioSetNotifyEventQueue);
    hle_register("cellAudioRemoveNotifyEventQueue", cellAudioRemoveNotifyEventQueue);
}

}  // namespace rt
