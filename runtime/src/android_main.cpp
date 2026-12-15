// Android entry point: a NativeActivity (android_native_app_glue) that runs the game in its window.
//
// The game folder (the one holding PS3_GAME, with PS3_GAME/USRDIR/EBOOT.elf decrypted) goes in the app's own
// folder on the shared storage, Android/data/<package>/files/game, which needs no storage permission and can be
// filled over USB. Saves, caches and log.txt go to files/data and files/log.txt next to it.
#include <android/log.h>
#include <android_native_app_glue.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "rsx.h"
#include "runtime.h"

int simpsons_main(int argc, char** argv);

namespace rt {
bool android_pad_event(const AInputEvent* event);
}

namespace {

int32_t on_input(android_app*, AInputEvent* event) { return rt::android_pad_event(event) ? 1 : 0; }

void on_command(android_app*, int32_t cmd) {
    // shortcut: losing the window (home button, screen off) ends the game; the swapchain is not rebuilt for a new
    // window yet. Saves are written as the game makes them, so nothing is lost beyond the last checkpoint.
    if (cmd == APP_CMD_TERM_WINDOW || cmd == APP_CMD_DESTROY) {
        rt::log("Android: the window is gone; exiting");
        rt::exit_process(0);
    }
}

void run_game(std::string files) {
    namespace fs = std::filesystem;
    std::string game = files + "/game", data = files + "/data";
    if (!fs::exists(game + "/PS3_GAME")) {
        rt::log("Android: put the game folder (the one holding PS3_GAME) in %s", game.c_str());
        __android_log_print(ANDROID_LOG_ERROR, "simpsons", "no game in %s", game.c_str());
    }
    std::vector<std::string> args = {"simpsons", game, "--data", data};
    // Extra options in files/options.txt, separated by spaces or lines (for example --language es). A NAME=value
    // word sets an environment variable instead (for example SIMPSONS_AUTOPLAY=1).
    if (std::FILE* f = std::fopen((files + "/options.txt").c_str(), "r")) {
        char word[512];
        while (std::fscanf(f, "%511s", word) == 1) {
            if (char* eq = word[0] != '-' ? std::strchr(word, '=') : nullptr) { *eq = 0; setenv(word, eq + 1, 1); }
            else args.push_back(word);
        }
        std::fclose(f);
    }
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    rt::exit_process(simpsons_main(static_cast<int>(args.size()), argv.data()));
}

}  // namespace

void android_main(android_app* app) {
    app->onInputEvent = on_input;
    app->onAppCmd = on_command;
    std::string files = app->activity->externalDataPath ? app->activity->externalDataPath : app->activity->internalDataPath;
    std::filesystem::create_directories(files);
    // The log goes to files/log.txt (stderr is nowhere on Android).
    if (std::freopen((files + "/log.txt").c_str(), "w", stderr)) std::setvbuf(stderr, nullptr, _IOLBF, 1 << 16);
    __android_log_print(ANDROID_LOG_INFO, "simpsons", "files in %s", files.c_str());

    bool started = false;
    for (;;) {
        int events = 0;
        android_poll_source* source = nullptr;
        if (ALooper_pollOnce(started ? -1 : 100, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0 && source)
            source->process(app, source);
        if (app->destroyRequested) rt::exit_process(0);
        if (!started && app->window) {
            ANativeWindow_acquire(app->window);
            rsx::g_native_window = app->window;
            std::thread(run_game, files).detach();
            started = true;
        }
    }
}
