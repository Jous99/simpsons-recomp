// The window that shows the RSX display buffer, and PNG screenshots of it.
//
// With the Vulkan renderer (vk_renderer.cpp) the window only hosts the swapchain. Without it, the display buffer
// in guest memory is copied by the CPU and drawn with GDI (StretchDIBits). On Android the window is the
// activity's (android_main.cpp), and only Vulkan draws to it.
#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rsx.h"
#include "runtime.h"

namespace rsx {

namespace {

WindowOptions g_options;

#ifdef _WIN32
struct Window {
    WindowOptions options;
    HWND hwnd = nullptr;
    std::mutex lock;  // the picture below
    std::vector<uint32_t> pixels;  // B8G8R8A8 rows, as GDI wants them
    uint32_t width = 0, height = 0;
    bool vulkan = false;
    bool fullscreen = false;
    RECT windowed{};  // window rectangle to go back to when leaving full screen
};

Window g_window;

constexpr DWORD kWindowedStyle = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
constexpr DWORD kFullscreenStyle = WS_POPUP | WS_VISIBLE;

// Borderless full screen over the monitor the window is on.
void set_fullscreen(HWND hwnd, bool on) {
    if (on == g_window.fullscreen) return;
    g_window.fullscreen = on;
    if (on) {
        GetWindowRect(hwnd, &g_window.windowed);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
        SetWindowLongPtrW(hwnd, GWL_STYLE, kFullscreenStyle);
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        const RECT& r = g_window.windowed;
        SetWindowLongPtrW(hwnd, GWL_STYLE, kWindowedStyle);
        SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOZORDER);
    }
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        if (g_window.vulkan) {
            ValidateRect(hwnd, nullptr);
            return 0;
        }
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client;
        GetClientRect(hwnd, &client);
        std::lock_guard lock(g_window.lock);
        if (g_window.width) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
            bi.bmiHeader.biWidth = static_cast<LONG>(g_window.width);
            bi.bmiHeader.biHeight = -static_cast<LONG>(g_window.height);  // top-down rows
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(dc, HALFTONE);
            StretchDIBits(dc, 0, 0, client.right, client.bottom, 0, 0, static_cast<int>(g_window.width),
                          static_cast<int>(g_window.height), g_window.pixels.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        } else {
            FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29))) {  // Alt+Enter
            set_fullscreen(hwnd, !g_window.fullscreen);
            return 0;
        }
        break;
    case WM_SYSCHAR:
        if (wp == VK_RETURN) return 0;  // no beep after Alt+Enter
        break;
    case WM_SETCURSOR:
        if (g_window.fullscreen && LOWORD(lp) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_CLOSE:
        rt::log("window closed: exiting");
        ExitProcess(0);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void window_thread(std::condition_variable* ready, std::mutex* ready_lock) {
    rt::set_host_thread_name("window");
    WNDCLASSW wc{};
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    wc.lpszClassName = L"simpsons-recomp";
    RegisterClassW(&wc);
    RECT r{0, 0, g_window.options.width, g_window.options.height};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    int w = r.right - r.left, h = r.bottom - r.top;
    // Centred on the primary monitor's work area.
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int x = work.left + std::max(0, static_cast<int>(work.right - work.left - w) / 2);
    int y = work.top + std::max(0, static_cast<int>(work.bottom - work.top - h) / 2);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"The Simpsons Game (simpsons-recomp)", WS_OVERLAPPEDWINDOW, x, y,
                              w, h, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    if (g_window.options.fullscreen) set_fullscreen(hwnd, true);
    {
        std::lock_guard lock(*ready_lock);
        g_window.hwnd = hwnd;
    }
    ready->notify_all();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

#endif

void save_screenshot(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t pitch, uint64_t flip);

}  // namespace

bool screenshot_due(uint64_t flip) {
    return g_options.screenshot_dir && g_options.screenshot_every > 0 &&
           flip % static_cast<uint64_t>(g_options.screenshot_every) == 0;
}

void save_rgba_screenshot(const uint8_t* rgba, uint32_t width, uint32_t height, uint64_t flip) {
    char path[1024];
    std::snprintf(path, sizeof(path), "%s/flip_%06llu.png", g_options.screenshot_dir,
                  static_cast<unsigned long long>(flip));
    if (!write_png(path, rgba, width, height)) rt::log("cannot write %s", path);
}

#ifdef _WIN32
void* window_handle() { return g_window.hwnd; }
bool window_has_focus() { return g_window.hwnd && GetForegroundWindow() == g_window.hwnd; }
void window_use_vulkan() { g_window.vulkan = true; }
#else
void* g_native_window = nullptr;
void* window_handle() { return g_options.headless ? nullptr : g_native_window; }
bool window_has_focus() { return true; }
void window_use_vulkan() {}
#endif

namespace {

void save_screenshot(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t pitch, uint64_t flip) {
    std::vector<uint8_t> rgba(size_t{width} * height * 4);
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* src = pixels + size_t{y} * pitch;
        uint8_t* dst = &rgba[size_t{y} * width * 4];
        for (uint32_t x = 0; x < width; x++) {  // A R G B -> R G B A (alpha forced opaque: X8R8G8B8 is common)
            dst[4 * x + 0] = src[4 * x + 1];
            dst[4 * x + 1] = src[4 * x + 2];
            dst[4 * x + 2] = src[4 * x + 3];
            dst[4 * x + 3] = 0xFF;
        }
    }
    save_rgba_screenshot(rgba.data(), width, height, flip);
}

// --- PNG (stored deflate blocks, no compression) ---

uint32_t crc32(const uint8_t* data, size_t n, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

void put32be(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 3; i >= 0; i--) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

void chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    put32be(out, static_cast<uint32_t>(data.size()));
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put32be(out, crc32(&out[start], out.size() - start));
}

}  // namespace

bool write_png(const char* path, const uint8_t* rgba, uint32_t width, uint32_t height) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t{width} * 4 + 1) * height);
    for (uint32_t y = 0; y < height; y++) {
        raw.push_back(0);  // filter: none
        raw.insert(raw.end(), rgba + size_t{y} * width * 4, rgba + size_t{y + 1} * width * 4);
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    for (size_t at = 0; at < raw.size() || at == 0;) {
        size_t n = std::min<size_t>(65535, raw.size() - at);
        bool last = at + n == raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back(static_cast<uint8_t>(n));
        z.push_back(static_cast<uint8_t>(n >> 8));
        z.push_back(static_cast<uint8_t>(~n));
        z.push_back(static_cast<uint8_t>(~n >> 8));
        z.insert(z.end(), raw.begin() + static_cast<ptrdiff_t>(at), raw.begin() + static_cast<ptrdiff_t>(at + n));
        at += n;
        if (last) break;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    put32be(z, (b << 16) | a);

    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<uint8_t> ihdr;
    put32be(ihdr, width);
    put32be(ihdr, height);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});  // 8-bit RGBA
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
    return std::fclose(f) == 0 && ok;
}

void window_init(const WindowOptions& options) {
    g_options = options;
    std::error_code ec;
    if (options.screenshot_dir) std::filesystem::create_directories(options.screenshot_dir, ec);
#ifdef _WIN32
    g_window.options = options;
    if (options.headless) return;
    std::condition_variable ready;
    std::mutex ready_lock;
    std::thread(window_thread, &ready, &ready_lock).detach();
    std::unique_lock lock(ready_lock);
    ready.wait(lock, [] { return g_window.hwnd != nullptr; });
#endif
}

void present(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t pitch, uint64_t flip) {
    if (screenshot_due(flip)) save_screenshot(pixels, width, height, pitch, flip);
#ifdef _WIN32
    if (!g_window.hwnd) return;
    {
        std::lock_guard lock(g_window.lock);
        g_window.width = width;
        g_window.height = height;
        g_window.pixels.resize(size_t{width} * height);
        for (uint32_t y = 0; y < height; y++) {
            const uint32_t* src = reinterpret_cast<const uint32_t*>(pixels + size_t{y} * pitch);
            uint32_t* dst = &g_window.pixels[size_t{y} * width];
            for (uint32_t x = 0; x < width; x++) dst[x] = __builtin_bswap32(src[x]);  // A R G B -> B G R A
        }
    }
    InvalidateRect(g_window.hwnd, nullptr, FALSE);
#endif
}

}  // namespace rsx
