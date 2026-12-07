// simpsons: runs the recompiled game.
//
//   simpsons.exe <game folder> [--elf <EBOOT.elf>] [--data <folder>] [--dump-after <seconds>] [--dump-every <seconds>]
//                [--autopress <seconds>] [--headless] [--screenshots <folder>] [--screenshot-every <flips>]
//
// --headless runs without a window; --screenshots writes a PNG of every Nth flip (default every 60th).
// --resolution <W>x<H> sets the window size (default 1280x720) and --fullscreen starts in borderless full screen
// (Alt+Enter toggles it); the picture keeps its aspect ratio.
// --no-vulkan leaves the GPU out (the RSX then only clears, copies and shows the display buffer).
// --rsx-survey <folder> logs each new kind of draw and saves its programs there (see tools/rsx).
//
// <game folder> contains PS3_GAME. By default the executable is <game folder>\PS3_GAME\USRDIR\EBOOT.elf and the
// writable data (saves, caches) goes to .\data.
#include <windows.h>
#include <timeapi.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "rsx.h"
#include "runtime.h"

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    // The window size is in real pixels: without this, Windows scales the window up (and blurs it) on monitors
    // with display scaling above 100%.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (argc < 2) {
        std::fprintf(stderr, "usage: simpsons <game folder> [--elf <EBOOT.elf>] [--data <folder>]\n");
        return 2;
    }
    fs::path game = argv[1];
    fs::path elf = game / "PS3_GAME" / "USRDIR" / "EBOOT.elf";
    fs::path data = fs::current_path() / "data";
    int dump_after = 0, dump_every = 0;
    rsx::WindowOptions window;
    bool no_vulkan = false;
    std::string screenshots;
    for (int i = 2; i < argc; i++) {
        std::string opt = argv[i];
        if (opt == "--headless") { window.headless = true; continue; }
        if (opt == "--no-vulkan") { no_vulkan = true; continue; }
        if (opt == "--fullscreen") { window.fullscreen = true; continue; }
        if (i + 1 >= argc) break;
        i++;
        if (opt == "--elf") elf = argv[i];
        else if (opt == "--data") data = argv[i];
        else if (opt == "--dump-after") dump_after = std::atoi(argv[i]);
        else if (opt == "--dump-every") dump_every = std::atoi(argv[i]);
        else if (opt == "--autopress") rt::g_autopress_seconds = std::atoi(argv[i]);
        else if (opt == "--peek") rt::g_peeks.push_back(argv[i]);
        else if (opt == "--watch-write") rt::g_watch_write = static_cast<uint32_t>(std::strtoul(argv[i], nullptr, 0));
        else if (opt == "--screenshots") screenshots = argv[i];
        else if (opt == "--rsx-survey") rsx::set_survey_dir(argv[i]);
        else if (opt == "--resolution") {  // WIDTHxHEIGHT: the window size
            int w = 0, h = 0;
            if (std::sscanf(argv[i], "%dx%d", &w, &h) == 2 && w >= 320 && h >= 180) { window.width = w; window.height = h; }
        }
        else if (opt == "--profile") rt::g_profile_seconds = std::atoi(argv[i]);
        else if (opt == "--screenshot-every") window.screenshot_every = std::atoi(argv[i]);
    }
    if (!fs::exists(game / "PS3_GAME")) {
        std::fprintf(stderr, "%s does not contain PS3_GAME\n", game.string().c_str());
        return 2;
    }

    rt::g_game_dir = fs::absolute(game);
    rt::g_data_dir = fs::absolute(data);
    fs::create_directories(rt::g_data_dir);

    if (!screenshots.empty()) {
        window.screenshot_dir = screenshots.c_str();
        if (window.screenshot_every <= 0) window.screenshot_every = 60;
    }
    rsx::window_init(window);
    if (!no_vulkan && !rsx::renderer_init(window)) rt::log("no Vulkan: the display buffer is shown without the GPU");

    timeBeginPeriod(1);  // 1 ms sleeps: the game times frames and audio with short waits
    rt::profile_start();
    rt::memory_init();
    rt::g_program = rt::load_program(elf);
    rt::hle_init();
    rt::log("%u recompiled functions", ppu::g_function_count);
    // Diagnostics: where every thread is after a while (to find what the game waits for), and then every so often.
    if (dump_after > 0) {
        std::thread([dump_after, dump_every] {
            std::this_thread::sleep_for(std::chrono::seconds(dump_after));
            for (;;) {
                rt::dump_threads();
                if (dump_every <= 0) break;
                std::this_thread::sleep_for(std::chrono::seconds(dump_every));
            }
        }).detach();
    }
    rt::run_main_thread();
}
