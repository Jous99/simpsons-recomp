// The RSX: a host thread that reads the game's command buffer (FIFO) like the RSX front end, keeps the register
// state the methods write, and carries out what is implemented so far: references, semaphores, surface clears
// and flips. Every flip shows the display buffer in the window (window.cpp).
#pragma once

#include <cstdint>

namespace rsx {

// Locations given by cellGcmSys at start-up.
struct Setup {
    uint32_t control;  // CellGcmControl {put, get, ref}
    uint32_t labels;   // 256 labels of 16 bytes
    uint32_t local;    // guest address of RSX local memory
    uint32_t local_size;
};

void start(const Setup& setup);

// I/O offset -> main memory address, in 1 MB pages; filled by cellGcmSys (cellGcmMapMainMemory and init).
extern uint32_t g_io_to_ea[4096];
// Main memory address of an I/O offset (0 if it is not mapped).
uint32_t io_address(uint32_t offset);

struct DisplayBuffer {
    uint32_t offset = 0, pitch = 0, width = 0, height = 0;
};
void set_display_buffer(uint32_t id, const DisplayBuffer& buffer);

// CELL_GCM_DISPLAY_FLIP_STATUS: 0 done, 1 waiting. The RSX sets it to 0 when it reaches a flip command.
uint32_t flip_status();
void reset_flip_status();
uint64_t flips();

// Logs each new kind of draw and saves its vertex and fragment programs (vp_<hash>.bin, fp_<hash>.bin) in `dir`.
void set_survey_dir(const char* dir);

// Prints how often each method was written (part of the thread dump).
void dump_stats();

// --- Renderer (vk_renderer.cpp) ---

// The RSX state the renderer reads: the register file (by method / 4), the transform program memory and the
// transform constants (468 x 4 float bits); `constants_version` changes whenever a constant is written.
struct GpuState {
    const uint32_t* regs;
    const uint32_t* vp;
    const uint32_t* constants;
    uint64_t constants_version;
};
struct DrawRange {
    uint32_t first, count;  // vertices (DRAW_ARRAYS) or indices (DRAW_INDEX_ARRAY)
};
struct DrawCall {
    uint32_t primitive;  // SET_BEGIN_END argument
    bool indexed;
    const DrawRange* ranges;
    size_t range_count;
};

struct WindowOptions;
// Starts Vulkan on the window (or offscreen when headless); false if it cannot, and then the RSX keeps its CPU
// path (clears in memory, display buffer shown with GDI).
bool renderer_init(const WindowOptions& options);
bool renderer_active();
void renderer_draw(const GpuState& state, const DrawCall& draw);
void renderer_clear(const GpuState& state, uint32_t mask);
// Copies `width` x `height` 32-bit pixels from a render target to `dst` (made a render target too); false if the
// source is not a render target.
bool renderer_copy(uint32_t src, uint32_t src_pitch, uint32_t dst, uint32_t dst_pitch, uint32_t width, uint32_t height);
// Shows the display buffer at `address` (and saves a screenshot when one is due).
void renderer_flip(uint32_t address, uint32_t width, uint32_t height, uint32_t pitch, uint64_t flip);
// Prints the renderer's counters (part of the thread dump).
void renderer_stats();

// Guest address of a surface given its context DMA object and offset (rsx.cpp).
uint32_t surface_address(uint32_t dma, uint32_t offset);
// Guest address of an offset in local (location 0) or main (location 1) memory.
uint32_t location_address(uint32_t location, uint32_t offset);

// --- Window (window.cpp) ---

// Options: no window (unattended runs), and a folder that receives a PNG of every `screenshot_every`-th flip.
struct WindowOptions {
    bool headless = false;
    int width = 1280, height = 720;  // window client size; the picture is scaled to fit, keeping its aspect ratio
    bool fullscreen = false;         // borderless, over the whole monitor (Alt+Enter toggles)
    const char* screenshot_dir = nullptr;
    int screenshot_every = 0;
};
void window_init(const WindowOptions& options);
// The window's HWND, or ANativeWindow on Android (nullptr when headless).
void* window_handle();
#ifndef _WIN32
extern void* g_native_window;  // the activity's ANativeWindow, set by android_main.cpp before the game starts
#endif
// True while the game window has the keyboard focus.
bool window_has_focus();
// The window stops painting the GDI picture: Vulkan presents to it.
void window_use_vulkan();
// Saves a screenshot when `flip` is one of the flips the options ask for; `rgba` is 32-bit RGBA rows.
bool screenshot_due(uint64_t flip);
void save_rgba_screenshot(const uint8_t* rgba, uint32_t width, uint32_t height, uint64_t flip);
// Shows a 32-bit picture whose pixels are big-endian A8R8G8B8 (or X8R8G8B8) words, `pitch` bytes per row.
void present(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t pitch, uint64_t flip);

// Writes a 32-bit RGBA picture as an uncompressed PNG; false if the file cannot be written (window.cpp).
bool write_png(const char* path, const uint8_t* rgba, uint32_t width, uint32_t height);

}  // namespace rsx
