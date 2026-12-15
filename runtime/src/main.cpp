// simpsons: runs the recompiled game.
//
//   simpsons.exe <game folder> [--elf <EBOOT.elf>] [--data <folder>] [--dump-after <seconds>] [--dump-every <seconds>]
//                [--autopress <seconds>] [--autopress-stop <seconds>] [--headless] [--screenshots <folder>] [--screenshot-every <flips>]
//
// --headless runs without a window; --screenshots writes a PNG of every Nth flip (default every 60th).
// --resolution <W>x<H> sets the window size (default 1280x720) and --fullscreen starts in borderless full screen
// (Alt+Enter toggles it); the picture keeps its aspect ratio.
// --language <en|es|fr|it|...> sets the system language the game reads (default en); the PAL disc has
// English, Spanish, French and Italian voices and text.
// Sound goes to the default output device (not with --headless or --no-audio); --volume <0-100> sets its level and
// --audio-dump <file.wav> also writes everything played to a WAV file.
// --no-vulkan leaves the GPU out (the RSX then only clears, copies and shows the display buffer).
// --rsx-survey <folder> logs each new kind of draw and saves its programs there (see tools/rsx).
//
// <game folder> contains PS3_GAME. By default the executable is <game folder>\PS3_GAME\USRDIR\EBOOT.elf and the
// writable data (saves, caches) goes to .\data. On Android, android_main.cpp builds the command line and calls
// simpsons_main.
#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "rsx.h"
#include "runtime.h"

int simpsons_main(int argc, char** argv) {
    namespace fs = std::filesystem;
#ifdef _WIN32
    // The window size is in real pixels: without this, Windows scales the window up (and blurs it) on monitors
    // with display scaling above 100%.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif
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
    int audio = -1;  // -1: on unless --headless
    std::string screenshots;
    for (int i = 2; i < argc; i++) {
        std::string opt = argv[i];
        if (opt == "--headless") { window.headless = true; continue; }
        if (opt == "--no-vulkan") { no_vulkan = true; continue; }
        if (opt == "--fullscreen") { window.fullscreen = true; continue; }
        if (opt == "--no-audio") { audio = 0; continue; }
        if (i + 1 >= argc) break;
        i++;
        if (opt == "--elf") elf = argv[i];
        else if (opt == "--data") data = argv[i];
        else if (opt == "--dump-after") dump_after = std::atoi(argv[i]);
        else if (opt == "--dump-every") dump_every = std::atoi(argv[i]);
        else if (opt == "--autopress") rt::g_autopress_seconds = std::atoi(argv[i]);
        else if (opt == "--autopress-stop") rt::g_autopress_stop_seconds = std::atoi(argv[i]);
        else if (opt == "--peek") rt::g_peeks.push_back(argv[i]);
        else if (opt == "--watch-write") rt::g_watch_write = static_cast<uint32_t>(std::strtoul(argv[i], nullptr, 0));
        else if (opt == "--screenshots") screenshots = argv[i];
        else if (opt == "--rsx-survey") rsx::set_survey_dir(argv[i]);
        else if (opt == "--resolution") {  // WIDTHxHEIGHT: the window size
            int w = 0, h = 0;
            if (std::sscanf(argv[i], "%dx%d", &w, &h) == 2 && w >= 320 && h >= 180) { window.width = w; window.height = h; }
        }
        else if (opt == "--language") {
            int lang = rt::language_from_code(argv[i]);
            if (lang >= 0) rt::g_language = lang;
            else std::fprintf(stderr, "--language: unknown code %s (en, es, fr, it, de, nl, pt, ru, ja)\n", argv[i]);
        }
        else if (opt == "--volume") rt::g_audio_volume = std::clamp(std::atoi(argv[i]), 0, 100) / 100.0f;
        else if (opt == "--audio-dump") rt::g_audio_dump = argv[i];
        else if (opt == "--profile") rt::g_profile_seconds = std::atoi(argv[i]);
        else if (opt == "--screenshot-every") window.screenshot_every = std::atoi(argv[i]);
    }
    rt::g_audio_enabled = audio < 0 ? !window.headless : audio != 0;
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

#ifdef _WIN32
    timeBeginPeriod(1);  // 1 ms sleeps: the game times frames and audio with short waits
#endif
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
    return 0;
}

#ifndef __ANDROID__
int main(int argc, char** argv) { return simpsons_main(argc, argv); }
#endif
