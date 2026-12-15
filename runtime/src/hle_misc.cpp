// Smaller libraries: system utilities (video mode, system settings), clock, cellSync, and the online and
// input functions that report "offline" or "nothing connected" for now.
#include <chrono>
#include <cstring>
#include <ctime>
#include <thread>

#include "hle.h"

namespace rt {

int g_language = 1;

int language_from_code(const char* code) {
    static const char* const codes[] = {"ja", "en", "fr", "es", "de", "it", "nl", "pt", "ru"};
    for (int i = 0; i < 9; ++i)
        if (std::strcmp(code, codes[i]) == 0) return i;
    return -1;
}

namespace {

// --- cellSysutil -------------------------------------------------------------------------------

void cellSysutilGetSystemParamInt(ppu::Context& ctx) {  // (id, s32* value)
    uint32_t id = arg32(ctx, 0);
    int32_t value = 0;
    switch (id) {
    case 0x0111: value = g_language; break;  // language
    case 0x0112: value = 1; break;  // enter button: cross
    case 0x0114: value = 0; break;  // date format
    case 0x0115: value = 1; break;  // time format: 24 h
    case 0x0116: value = 0; break;  // time zone
    case 0x0117: value = 0; break;  // summer time
    case 0x0121: value = 0; break;  // game parental level
    }
    ppu::write32(arg32(ctx, 1), static_cast<uint32_t>(value));
    ctx.r[3] = CELL_OK;
}

// The display is reported as 1280x720, progressive, 16:9, 59.94 Hz.
void cellVideoOutGetState(ppu::Context& ctx) {  // (videoOut, deviceIndex, CellVideoOutState*)
    uint32_t s = arg32(ctx, 2);
    ppu::write8(s, 0);      // state: enabled
    ppu::write8(s + 1, 1);  // color space: RGB
    for (int i = 2; i < 8; i++) ppu::write8(s + i, 0);
    ppu::write8(s + 8, 2);   // resolution id: 720
    ppu::write8(s + 9, 1);   // scan mode: progressive
    ppu::write8(s + 10, 0);  // conversion: none
    ppu::write8(s + 11, 2);  // aspect: 16:9
    ppu::write16(s + 12, 0);
    ppu::write16(s + 14, 1);  // refresh rate: 59.94 Hz
    ctx.r[3] = CELL_OK;
}

void cellVideoOutGetResolution(ppu::Context& ctx) {  // (resolutionId, CellVideoOutResolution* {u16 w, u16 h})
    uint16_t w = 1280, h = 720;
    switch (arg32(ctx, 0)) {
    case 1: w = 1920; h = 1080; break;
    case 2: w = 1280; h = 720; break;
    case 4: w = 720; h = 480; break;
    case 5: w = 720; h = 576; break;
    default: ctx.r[3] = CELL_EINVAL; return;
    }
    ppu::write16(arg32(ctx, 1), w);
    ppu::write16(arg32(ctx, 1) + 2, h);
    ctx.r[3] = CELL_OK;
}

void cellAudioOutGetSoundAvailability(ppu::Context& ctx) { ctx.r[3] = 2; }  // two channels of linear PCM

// --- cellRtc -----------------------------------------------------------------------------------

// CellRtcDateTime: u16 year, month, day, hour, minute, second; u32 microsecond.
void write_datetime(uint32_t addr, bool local) {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    if (local) localtime_s(&tm, &t); else gmtime_s(&tm, &t);
#else
    if (local) localtime_r(&t, &tm); else gmtime_r(&t, &tm);
#endif
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count() % 1000000;
    ppu::write16(addr, static_cast<uint16_t>(tm.tm_year + 1900));
    ppu::write16(addr + 2, static_cast<uint16_t>(tm.tm_mon + 1));
    ppu::write16(addr + 4, static_cast<uint16_t>(tm.tm_mday));
    ppu::write16(addr + 6, static_cast<uint16_t>(tm.tm_hour));
    ppu::write16(addr + 8, static_cast<uint16_t>(tm.tm_min));
    ppu::write16(addr + 10, static_cast<uint16_t>(tm.tm_sec));
    ppu::write32(addr + 12, static_cast<uint32_t>(us));
}

void cellRtcGetCurrentClockLocalTime(ppu::Context& ctx) { write_datetime(arg32(ctx, 0), true); ctx.r[3] = CELL_OK; }
void cellRtcGetCurrentClock(ppu::Context& ctx) { write_datetime(arg32(ctx, 0), false); ctx.r[3] = CELL_OK; }

void cellRtcGetTime_t(ppu::Context& ctx) {  // (const CellRtcDateTime*, s64* time)
    uint32_t a = arg32(ctx, 0);
    std::tm tm{};
    tm.tm_year = ppu::read16(a) - 1900;
    tm.tm_mon = ppu::read16(a + 2) - 1;
    tm.tm_mday = ppu::read16(a + 4);
    tm.tm_hour = ppu::read16(a + 6);
    tm.tm_min = ppu::read16(a + 8);
    tm.tm_sec = ppu::read16(a + 10);
    ppu::write64(arg32(ctx, 1), static_cast<uint64_t>(
#ifdef _WIN32
        _mkgmtime(&tm)
#else
        timegm(&tm)
#endif
        ));
    ctx.r[3] = CELL_OK;
}

// --- cellSync mutex: a ticket lock in guest memory {u16 release_count, u16 acquire_count} ------------

void cellSyncMutexInitialize(ppu::Context& ctx) {
    ppu::write32(arg32(ctx, 0), 0);
    ctx.r[3] = CELL_OK;
}

uint16_t take_ticket(uint32_t addr) {
    auto* word = reinterpret_cast<uint32_t*>(ppu::host(addr));
    uint32_t old = __atomic_load_n(word, __ATOMIC_ACQUIRE), updated;
    do {
        uint32_t v = __builtin_bswap32(old);
        updated = __builtin_bswap32((v & 0xFFFF0000u) | ((v + 1) & 0xFFFFu));
    } while (!__atomic_compare_exchange_n(word, &old, updated, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return static_cast<uint16_t>(__builtin_bswap32(old) & 0xFFFF);
}

void cellSyncMutexLock(ppu::Context& ctx) {
    uint32_t addr = arg32(ctx, 0);
    uint16_t ticket = take_ticket(addr);
    while (ppu::read16(addr) != ticket) std::this_thread::yield();
    ctx.r[3] = CELL_OK;
}

// CELL_SYNC_ERROR_BUSY: libsync's own code. The game unlocks after anything else, as if it held the mutex.
constexpr uint32_t kSyncBusy = 0x8041010A;

void cellSyncMutexTryLock(ppu::Context& ctx) {
    uint32_t addr = arg32(ctx, 0);
    auto* word = reinterpret_cast<uint32_t*>(ppu::host(addr));
    uint32_t old = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    uint32_t v = __builtin_bswap32(old);
    if ((v >> 16) != (v & 0xFFFF)) { ctx.r[3] = kSyncBusy; return; }
    uint32_t updated = __builtin_bswap32((v & 0xFFFF0000u) | ((v + 1) & 0xFFFFu));
    ctx.r[3] = __atomic_compare_exchange_n(word, &old, updated, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? CELL_OK : kSyncBusy;
}

void cellSyncMutexUnlock(ppu::Context& ctx) {
    // Atomic on the whole word: SPU programs update the same word with lock-line atomics.
    uint32_t addr = arg32(ctx, 0);
    auto* word = reinterpret_cast<uint32_t*>(ppu::host(addr));
    uint32_t old = __atomic_load_n(word, __ATOMIC_ACQUIRE), updated;
    do {
        uint32_t v = __builtin_bswap32(old);
        updated = __builtin_bswap32((v & 0xFFFFu) | ((v + 0x10000u) & 0xFFFF0000u));
    } while (!__atomic_compare_exchange_n(word, &old, updated, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    ctx.r[3] = CELL_OK;
}

// --- Online and microphone: report "offline" and "nothing connected" ---------------------------------

void sceNpManagerGetStatus(ppu::Context& ctx) {
    ppu::write32(arg32(ctx, 0), static_cast<uint32_t>(-1));  // SCE_NP_MANAGER_STATUS_OFFLINE
    ctx.r[3] = CELL_OK;
}

void cellNetCtlGetState(ppu::Context& ctx) {
    ppu::write32(arg32(ctx, 0), 0);  // CELL_NET_CTL_STATE_Disconnected
    ctx.r[3] = CELL_OK;
}

void cellMicIsAttached(ppu::Context& ctx) { ctx.r[3] = 0; }

}  // namespace

void register_misc() {
    hle_register("cellSysutilGetSystemParamInt", cellSysutilGetSystemParamInt);
    hle_register("cellVideoOutGetState", cellVideoOutGetState);
    hle_register("cellVideoOutGetResolution", cellVideoOutGetResolution);
    hle_register("cellAudioOutGetSoundAvailability", cellAudioOutGetSoundAvailability);
    hle_register("cellRtcGetCurrentClockLocalTime", cellRtcGetCurrentClockLocalTime);
    hle_register("cellRtcGetCurrentClock", cellRtcGetCurrentClock);
    hle_register("cellRtcGetTime_t", cellRtcGetTime_t);
    hle_register("cellSyncMutexInitialize", cellSyncMutexInitialize);
    hle_register("cellSyncMutexLock", cellSyncMutexLock);
    hle_register("cellSyncMutexTryLock", cellSyncMutexTryLock);
    hle_register("cellSyncMutexUnlock", cellSyncMutexUnlock);
    hle_register("sceNpManagerGetStatus", sceNpManagerGetStatus);
    hle_register("cellNetCtlGetState", cellNetCtlGetState);
    hle_register("cellMicIsAttached", cellMicIsAttached);
}

}  // namespace rt
