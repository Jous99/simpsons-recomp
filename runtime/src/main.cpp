// simpsons: runs the recompiled game.
//
//   simpsons.exe <game folder> [--elf <EBOOT.elf>] [--data <folder>] [--dump-after <seconds>] [--dump-every <seconds>]
//                [--autopress <seconds>]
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

#include "runtime.h"

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    if (argc < 2) {
        std::fprintf(stderr, "usage: simpsons <game folder> [--elf <EBOOT.elf>] [--data <folder>]\n");
        return 2;
    }
    fs::path game = argv[1];
    fs::path elf = game / "PS3_GAME" / "USRDIR" / "EBOOT.elf";
    fs::path data = fs::current_path() / "data";
    int dump_after = 0, dump_every = 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        std::string opt = argv[i];
        if (opt == "--elf") elf = argv[i + 1];
        else if (opt == "--data") data = argv[i + 1];
        else if (opt == "--dump-after") dump_after = std::atoi(argv[i + 1]);
        else if (opt == "--dump-every") dump_every = std::atoi(argv[i + 1]);
        else if (opt == "--autopress") rt::g_autopress_seconds = std::atoi(argv[i + 1]);
    }
    if (!fs::exists(game / "PS3_GAME")) {
        std::fprintf(stderr, "%s does not contain PS3_GAME\n", game.string().c_str());
        return 2;
    }

    rt::g_game_dir = fs::absolute(game);
    rt::g_data_dir = fs::absolute(data);
    fs::create_directories(rt::g_data_dir);

    timeBeginPeriod(1);  // 1 ms sleeps: the game times frames and audio with short waits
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
