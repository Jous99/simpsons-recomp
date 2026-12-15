// cellAudio: the game mixes into ring buffers of 256-sample blocks ("ports") and the system consumes one block of
// each port every 256 / 48000 s, advancing the port's read index and notifying the game's event queues.
//
// Output goes to the default Windows audio device through WASAPI (shared mode). The device is given what the game
// produces, 48 kHz 7.1 float, and Windows converts it to the device's own rate and speakers. On Android it goes
// to AAudio, mixed down to stereo. A timer paces the
// blocks, nudged to keep the device's queue half full, so the game never runs ahead of or behind the sound card.
// --audio-dump writes a stereo WAV of everything played.
//
// Port data: big-endian floats, channels interleaved. 8-channel ports are in the WAVE 7.1 order (front left,
// front right, centre, LFE, back left, back right, side left, side right); 2-channel ports are front left/right.
#ifdef _WIN32
#include <windows.h>
// Before the audio headers: they declare their GUIDs with DEFINE_GUID.
#include <initguid.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#else
#include <aaudio/AAudio.h>
#include <sys/resource.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "hle.h"

namespace rt {

float g_audio_volume = 1.0f;
bool g_audio_enabled = true;
std::string g_audio_dump;

namespace {

constexpr uint32_t kMaxPorts = 8;
constexpr uint32_t kBlockSamples = 256;
constexpr uint32_t kRate = 48000;
constexpr uint32_t kChannels = 8;  // what the mixer produces: 7.1
constexpr uint32_t kStatusClosed = 0x1010, kStatusReady = 1, kStatusRunning = 2;
constexpr uint32_t CELL_AUDIO_ERROR_NOT_INIT = 0x80310702;
constexpr uint32_t CELL_AUDIO_ERROR_PORT_FULL = 0x80310707;
constexpr uint32_t CELL_AUDIO_ERROR_PARAM = 0x80310704;

struct Port {
    uint32_t status = kStatusClosed;
    uint32_t channels = 0, blocks = 0;
    uint32_t address = 0;  // the ring buffer: blocks x 256 samples x channels floats
    float level = 1.0f;
    bool playing = false;  // the last block consumed held sound
    std::vector<float> last;  // that block, host floats (for filling in skipped blocks)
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

float be_float(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    v = __builtin_bswap32(v);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

bool all_zero(const uint8_t* p, uint32_t bytes) {
    for (uint32_t i = 0; i < bytes; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        if (v) return false;
    }
    return true;
}

// The game mixes each block on the SPU a few blocks ahead of the read index, at a position it takes from the read
// index when the job runs. When the SPU interpreter is late, the next job lands one position further on and the
// block in between is never written: the game skips it. Played as is, that is a 5 ms hole, about 25 a second in
// the menus, and the music crackles. Such a block (empty, between two with sound) is filled in instead: the
// previous block played backwards, cross-faded into the next block played backwards, which joins both ends
// without a jump. The real fix is a faster SPU (docs/design.md section 8).
struct Concealment {
    uint32_t blocks = 0, filled = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
} g_conceal;

// Consumes one block of every running port: mixes it into `out` (256 frames of 7.1), clears it, advances the read
// indexes and notifies the game.
void consume_block(float* out) {
    std::fill(out, out + kBlockSamples * kChannels, 0.0f);
    std::vector<uint64_t> keys;
    {
        std::lock_guard lock(g_audio.lock);
        for (uint32_t i = 0; i < kMaxPorts; i++) {
            Port& p = g_audio.ports[i];
            if (p.status != kStatusRunning) continue;
            uint32_t index_addr = g_audio.indexes + 8 * i;
            uint64_t index = ppu::read64(index_addr);
            uint8_t* block = ppu::host(p.address + static_cast<uint32_t>(index) * block_bytes(p));
            const uint32_t n = kBlockSamples * p.channels;
            if (p.last.size() != n) p.last.assign(n, 0.0f);
            g_conceal.blocks++;
            if (!all_zero(block, block_bytes(p))) {
                for (uint32_t k = 0; k < n; k++) p.last[k] = be_float(block + 4 * k);
                p.playing = true;
            } else {
                const uint8_t* next = ppu::host(p.address + static_cast<uint32_t>((index + 1) % p.blocks) * block_bytes(p));
                if (p.playing && !all_zero(next, block_bytes(p))) {
                    std::vector<float> fill(n);
                    for (uint32_t s = 0; s < kBlockSamples; s++) {
                        float w = (s + 0.5f) / kBlockSamples;
                        uint32_t m = kBlockSamples - 1 - s;
                        for (uint32_t c = 0; c < p.channels; c++)
                            fill[s * p.channels + c] = (1.0f - w) * p.last[m * p.channels + c] +
                                                       w * be_float(next + 4 * (m * p.channels + c));
                    }
                    p.last = std::move(fill);
                    g_conceal.filled++;
                } else {
                    std::fill(p.last.begin(), p.last.end(), 0.0f);
                    p.playing = false;
                }
            }
            float gain = p.level;
            for (uint32_t s = 0; s < kBlockSamples; s++)
                for (uint32_t c = 0; c < p.channels; c++) out[s * kChannels + c] += gain * p.last[s * p.channels + c];
            // The block just played is cleared, as the system does, so a stalled game falls silent.
            std::memset(block, 0, block_bytes(p));
            ppu::write64(index_addr, (index + 1) % p.blocks);
        }
        keys = g_audio.keys;
    }
    for (uint64_t key : keys) event_queue_send_by_key(key, 0, 0, 0, 0);
    auto now = std::chrono::steady_clock::now();
    if (now - g_conceal.since >= std::chrono::seconds(10)) {
        if (g_conceal.filled)
            log("audio: filled in %u of %u blocks the game skipped (its SPU mixer was late)", g_conceal.filled,
                g_conceal.blocks);
        g_conceal = Concealment{};
    }
}

// 7.1 -> stereo, for the WAV dump and for devices that refuse 7.1.
void downmix(const float* in, float* out, uint32_t frames) {
    constexpr float k = 0.7071f;
    for (uint32_t i = 0; i < frames; i++) {
        const float* f = in + i * kChannels;
        float l = f[0] + k * f[2] + k * f[4] + k * f[6];
        float r = f[1] + k * f[2] + k * f[5] + k * f[7];
        out[2 * i] = std::clamp(l, -1.0f, 1.0f);
        out[2 * i + 1] = std::clamp(r, -1.0f, 1.0f);
    }
}

// --- WAV dump (16-bit stereo) ----------------------------------------------------------------------

struct WavDump {
    std::FILE* f = nullptr;
    uint32_t bytes = 0;

    void open(const std::string& path) {
        f = std::fopen(path.c_str(), "wb");
        if (!f) { log("--audio-dump: cannot write %s", path.c_str()); return; }
        write_header();
        log("audio: writing %s", path.c_str());
    }
    void write_header() {
        auto u32 = [&](uint32_t v) { std::fwrite(&v, 4, 1, f); };
        auto u16 = [&](uint16_t v) { std::fwrite(&v, 2, 1, f); };
        std::fseek(f, 0, SEEK_SET);
        std::fwrite("RIFF", 1, 4, f); u32(36 + bytes); std::fwrite("WAVEfmt ", 1, 8, f);
        u32(16); u16(1); u16(2); u32(kRate); u32(kRate * 4); u16(4); u16(16);
        std::fwrite("data", 1, 4, f); u32(bytes);
        std::fseek(f, 0, SEEK_END);
    }
    void write(const float* block8) {
        if (!f) return;
        float stereo[kBlockSamples * 2];
        downmix(block8, stereo, kBlockSamples);
        int16_t pcm[kBlockSamples * 2];
        for (uint32_t i = 0; i < kBlockSamples * 2; i++) pcm[i] = static_cast<int16_t>(stereo[i] * 32767.0f);
        std::fwrite(pcm, sizeof(pcm), 1, f);
        bytes += sizeof(pcm);
        if ((bytes / sizeof(pcm)) % 188 == 0) {  // about once a second, so a killed process leaves a valid file
            write_header();
            std::fflush(f);
        }
    }
};

#ifdef _WIN32
// --- WASAPI ----------------------------------------------------------------------------------------

template <class T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

struct Device {
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    HANDLE event = nullptr;
    UINT32 buffer_frames = 0;
    uint32_t channels = 0;  // 8, or 2 when the device takes only stereo
    uint32_t target = 0;    // frames to keep queued in the device (half its buffer)

    bool open() {
        IMMDeviceEnumerator* devices = nullptr;
        IMMDevice* device = nullptr;
        bool ok = false;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                       reinterpret_cast<void**>(&devices))) &&
            SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
            for (uint32_t ch : {8u, 2u}) {
                if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))))
                    break;
                WAVEFORMATEXTENSIBLE wf{};
                wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
                wf.Format.nChannels = static_cast<WORD>(ch);
                wf.Format.nSamplesPerSec = kRate;
                wf.Format.wBitsPerSample = 32;
                wf.Format.nBlockAlign = static_cast<WORD>(4 * ch);
                wf.Format.nAvgBytesPerSec = kRate * 4 * ch;
                wf.Format.cbSize = sizeof(wf) - sizeof(WAVEFORMATEX);
                wf.Samples.wValidBitsPerSample = 32;
                wf.dwChannelMask = ch == 8 ? KSAUDIO_SPEAKER_7POINT1_SURROUND : KSAUDIO_SPEAKER_STEREO;
                wf.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
                DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                              AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
                if (SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400000 /* 40 ms */, 0,
                                                 &wf.Format, nullptr))) {
                    channels = ch;
                    ok = true;
                    break;
                }
                release(client);
            }
        }
        release(device);
        release(devices);
        if (!ok) return false;
        if (!event) event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (FAILED(client->SetEventHandle(event)) || FAILED(client->GetBufferSize(&buffer_frames)) ||
            FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render))) ||
            FAILED(client->Start())) {
            close();
            return false;
        }
        // Keep the device's buffer half full: room for a late block and for the device taking a period at once.
        target = buffer_frames / 2;
        log("audio: WASAPI, %u channels, buffer %u frames, keeping %u queued (%.1f ms)", channels, buffer_frames,
            target, 1000.0 * target / kRate);
        return true;
    }

    void close() {
        if (client) client->Stop();
        release(render);
        release(client);
    }

    // Frames queued in the device, or -1 if it is gone (unplugged, default device changed).
    int64_t queued() {
        UINT32 padding = 0;
        return SUCCEEDED(client->GetCurrentPadding(&padding)) ? padding : -1;
    }

    // Silence up to the target, so the paced blocks that follow have room to arrive late.
    void prefill() {
        static const float silence[kBlockSamples * kChannels] = {};
        for (int64_t q = queued(); q >= 0 && q + kBlockSamples <= target; q += kBlockSamples)
            if (!write(silence)) break;
    }

    bool write(const float* block8) {
        BYTE* data = nullptr;
        if (FAILED(render->GetBuffer(kBlockSamples, &data))) return false;
        float* out = reinterpret_cast<float*>(data);
        if (channels == kChannels) std::memcpy(out, block8, kBlockSamples * kChannels * 4);
        else downmix(block8, out, kBlockSamples);
        if (g_audio_volume != 1.0f)
            for (uint32_t i = 0; i < kBlockSamples * channels; i++) out[i] *= g_audio_volume;
        return SUCCEEDED(render->ReleaseBuffer(kBlockSamples, 0));
    }
};

#else
// --- AAudio ----------------------------------------------------------------------------------------

struct Device {
    AAudioStream* stream = nullptr;
    uint32_t buffer_frames = 0;
    uint32_t channels = 2;
    uint32_t target = 0;  // frames to keep queued in the device (half its buffer)

    bool open() {
        AAudioStreamBuilder* b = nullptr;
        if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
        AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setSampleRate(b, kRate);
        AAudioStreamBuilder_setChannelCount(b, 2);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
        AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
        // The Thor's mixer takes 20 ms at a time when it has no fast path: room for 80 ms.
        AAudioStreamBuilder_setBufferCapacityInFrames(b, 3840);
        aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream);
        AAudioStreamBuilder_delete(b);
        if (r != AAUDIO_OK) { stream = nullptr; return false; }
        AAudioStream_setBufferSizeInFrames(stream, std::min<int32_t>(AAudioStream_getBufferCapacityInFrames(stream), 3840));
        buffer_frames = static_cast<uint32_t>(AAudioStream_getBufferSizeInFrames(stream));
        target = buffer_frames / 2;
        // Fill the whole buffer before starting: the system mixer does not start a track that is less than full
        // and disables it (the Thor played nothing). The queue then drains to the target and stays there.
        static const float silence[kBlockSamples * 2] = {};
        for (uint32_t n = 0; n < buffer_frames; n += kBlockSamples)
            if (AAudioStream_write(stream, silence, std::min<int32_t>(kBlockSamples, buffer_frames - n), 0) <= 0) break;
        if (AAudioStream_requestStart(stream) != AAUDIO_OK) { close(); return false; }
        log("audio: AAudio, stereo, buffer %u frames, keeping %u queued (%.1f ms)", buffer_frames, target,
            1000.0 * target / kRate);
        return true;
    }

    void close() {
        if (stream) {
            AAudioStream_requestStop(stream);
            AAudioStream_close(stream);
        }
        stream = nullptr;
    }

    // Frames queued in the device, or -1 if it is gone (headphones unplugged and the like).
    int64_t queued() {
        if (AAudioStream_getState(stream) == AAUDIO_STREAM_STATE_DISCONNECTED) return -1;
        return std::max<int64_t>(0, AAudioStream_getFramesWritten(stream) - AAudioStream_getFramesRead(stream));
    }

    // Silence up to the target, so the paced blocks that follow have room to arrive late.
    void prefill() {
        static const float silence[kBlockSamples * kChannels] = {};
        for (int64_t q = queued(); q >= 0 && q + kBlockSamples <= target; q += kBlockSamples)
            if (!write(silence)) break;
    }

    bool write(const float* block8) {
        float out[kBlockSamples * 2];
        downmix(block8, out, kBlockSamples);
        if (g_audio_volume != 1.0f)
            for (float& v : out) v *= g_audio_volume;
        return AAudioStream_write(stream, out, kBlockSamples, 0) == static_cast<int32_t>(kBlockSamples);
    }
};
#endif

void audio_thread() {
    set_host_thread_name("audio");
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#else
    setpriority(PRIO_PROCESS, 0, -16);  // the audio priority Android gives its own mixers; ignored if refused
#endif
    using clock = std::chrono::steady_clock;
    const auto period = std::chrono::nanoseconds(1'000'000'000LL * kBlockSamples / kRate);

    WavDump dump;
    if (!g_audio_dump.empty()) dump.open(g_audio_dump);
    Device dev;
    bool have_device = g_audio_enabled && dev.open();
    if (g_audio_enabled && !have_device) log("audio: no output device; the game's audio runs silently");
    auto next = clock::now() + period;
    auto retry = clock::now() + std::chrono::seconds(2);
    float block[kBlockSamples * kChannels];

    while (g_audio.running) {
        if (have_device) {
            // A timer paces the blocks, one every 5.3 ms, as the hardware does. Taking them as the device asks
            // (two or more at once every 10 ms) made the game's SPU mixer skip about half of them.
            sleep_until(next);
            int64_t q = dev.queued();
            if (q < 0) {
                log("audio: the output device went away; reopening");
                dev.close();
                have_device = false;
                next = clock::now();
                retry = clock::now() + std::chrono::seconds(1);
                continue;
            }
            if (q < kBlockSamples) dev.prefill(), q = dev.queued();  // start, or the device ran dry
            consume_block(block);
            dump.write(block);
            if (q + kBlockSamples <= dev.buffer_frames) dev.write(block);
            // The device's clock and ours drift apart: run 1% fast or slow to keep its queue near the target.
            int64_t t = dev.target;
            next += q < t - kBlockSamples ? period * 99 / 100 : q > t + kBlockSamples ? period * 101 / 100 : period;
        } else {
            // No device: a timer paces the blocks; try to get a device back now and then.
            sleep_until(next);
            next += period;
            consume_block(block);
            dump.write(block);
            if (g_audio_enabled && clock::now() >= retry) {
                have_device = dev.open();
                retry = clock::now() + std::chrono::seconds(2);
            }
        }
    }
    dev.close();
    if (dump.f) {
        dump.write_header();
        std::fclose(dump.f);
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
