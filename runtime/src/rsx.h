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

// Prints how often each method was written (part of the thread dump).
void dump_stats();

// --- Window (window.cpp) ---

// Options: no window (unattended runs), and a folder that receives a PNG of every `screenshot_every`-th flip.
struct WindowOptions {
    bool headless = false;
    const char* screenshot_dir = nullptr;
    int screenshot_every = 0;
};
void window_init(const WindowOptions& options);
// Shows a 32-bit picture whose pixels are big-endian A8R8G8B8 (or X8R8G8B8) words, `pitch` bytes per row.
void present(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t pitch, uint64_t flip);

// Writes a 32-bit RGBA picture as an uncompressed PNG; false if the file cannot be written (window.cpp).
bool write_png(const char* path, const uint8_t* rgba, uint32_t width, uint32_t height);

}  // namespace rsx
