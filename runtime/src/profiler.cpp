// --profile <seconds>: a sampling profiler for finding where the frame time goes.
//
// A sampler thread stops every registered host thread about once a millisecond, notes the instruction it is at
// and lets it go. Every <seconds> it prints, for each thread, how much CPU it used and the functions it was
// found in most (recompiled guest functions show as sub_XXXXXXXX, with the guest instruction). Nothing is
// symbolised while a thread is stopped: the sampler only copies the instruction pointer, so it cannot deadlock
// on a lock the stopped thread holds. Windows only: elsewhere --profile says so and does nothing.
#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "runtime.h"

#ifndef _WIN32
#include <pthread.h>
#endif

namespace rt {

int g_profile_seconds = 0;

#ifndef _WIN32
// Names the thread for top -H and simpleperf (the kernel keeps 15 characters, so keep the end: SPU_KERNEL_0).
void profile_register_current_thread(const std::string& name) {
    pthread_setname_np(pthread_self(), name.substr(name.size() > 15 ? name.size() - 15 : 0).c_str());
}
void profile_set_guest_pc(const uint32_t*) {}
void profile_start() {
    if (g_profile_seconds > 0) log("--profile is only done on Windows");
}
#else

namespace {

struct Profiled {
    std::string name;
    HANDLE handle = nullptr;
    std::unordered_map<uint64_t, uint32_t> hits;  // instruction pointer -> samples
    uint32_t samples = 0;
    uint64_t cpu_start = 0;  // 100 ns units, at the start of the period
    bool gone = false;
    const volatile uint32_t* guest_pc = nullptr;  // SPU threads: the interpreter's program counter
    std::unordered_map<uint32_t, uint32_t> guest_hits;
};

thread_local Profiled* t_profiled = nullptr;
std::mutex g_lock;
std::vector<Profiled*> g_threads;

uint64_t cpu_time(HANDLE h) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
    auto v = [](FILETIME f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return v(k) + v(u);
}

void report(double seconds) {
    std::vector<Profiled*> threads;
    {
        std::lock_guard lock(g_lock);
        threads = g_threads;
    }
    struct Row {
        Profiled* p;
        double cpu;
    };
    std::vector<Row> rows;
    for (Profiled* p : threads) {
        uint64_t now = cpu_time(p->handle);
        rows.push_back({p, (now - p->cpu_start) / 1e7 / seconds});
        p->cpu_start = now;
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.cpu > b.cpu; });
    std::fprintf(stderr, "=== profile of the last %.0f s (CPU %% of one core; top functions by samples) ===\n", seconds);
    for (const Row& r : rows) {
        Profiled* p = r.p;
        std::vector<std::pair<uint64_t, uint32_t>> hits;
        std::vector<std::pair<uint32_t, uint32_t>> guest_hits;
        uint32_t samples;
        {
            std::lock_guard lock(g_lock);
            hits.assign(p->hits.begin(), p->hits.end());
            guest_hits.assign(p->guest_hits.begin(), p->guest_hits.end());
            p->guest_hits.clear();
            samples = p->samples;
            p->hits.clear();
            p->samples = 0;
        }
        if (r.cpu < 0.02 || !samples) continue;
        // Group by function; the guest instruction is looked up only for the hottest address of the top ones.
        std::unordered_map<std::string, uint32_t> by_function;
        std::unordered_map<std::string, std::pair<uint64_t, uint32_t>> hottest;  // function -> (address, samples)
        for (auto& [pc, n] : hits) {
            std::string name = describe_code_address(pc, nullptr);
            by_function[name] += n;
            auto& h = hottest[name];
            if (n > h.second) h = {pc, n};
        }
        std::vector<std::pair<std::string, uint32_t>> sorted(by_function.begin(), by_function.end());
        std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second > b.second; });
        std::fprintf(stderr, "%-28s %5.1f%% CPU, %u samples\n", p->name.c_str(), r.cpu * 100, samples);
        for (size_t i = 0; i < sorted.size() && i < 12; i++) {
            const auto& [name, n] = sorted[i];
            uint32_t guest = 0;
            if (name.rfind("sub_", 0) == 0) describe_code_address(hottest[name].first, &guest);
            if (guest)
                std::fprintf(stderr, "    %5.1f%%  %s  (hottest at guest 0x%08x)\n", 100.0 * n / samples, name.c_str(), guest);
            else
                std::fprintf(stderr, "    %5.1f%%  %s\n", 100.0 * n / samples, name.c_str());
        }
        if (!guest_hits.empty()) {
            std::sort(guest_hits.begin(), guest_hits.end(), [](auto& a, auto& b) { return a.second > b.second; });
            std::fprintf(stderr, "    SPU program counter:");
            for (size_t i = 0; i < guest_hits.size() && i < 16; i++)
                std::fprintf(stderr, " %05x:%.1f%%", guest_hits[i].first, 100.0 * guest_hits[i].second / samples);
            std::fprintf(stderr, "\n");
        }
    }
    std::fflush(stderr);
}

void sampler() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    auto last_report = GetTickCount64();
    for (;;) {
        Sleep(1);
        {
            std::lock_guard lock(g_lock);
            for (Profiled* p : g_threads) {
                if (p->gone) continue;
                if (WaitForSingleObject(p->handle, 0) == WAIT_OBJECT_0) { p->gone = true; continue; }
                if (SuspendThread(p->handle) == static_cast<DWORD>(-1)) continue;
                CONTEXT c{};
                c.ContextFlags = CONTEXT_CONTROL;
                bool ok = GetThreadContext(p->handle, &c);
                ResumeThread(p->handle);
                if (!ok) continue;
                p->hits[c.Rip]++;
                p->samples++;
                if (p->guest_pc) p->guest_hits[static_cast<uint32_t>(*p->guest_pc)]++;
            }
        }
        auto now = GetTickCount64();
        if (now - last_report >= 1000ull * g_profile_seconds) {
            report((now - last_report) / 1000.0);
            last_report = now;
        }
    }
}

}  // namespace

void profile_register_current_thread(const std::string& name) {
    if (g_profile_seconds <= 0) return;
    auto* p = new Profiled;
    p->name = name;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &p->handle,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION | SYNCHRONIZE, FALSE, 0);
    p->cpu_start = cpu_time(p->handle);
    t_profiled = p;
    std::lock_guard lock(g_lock);
    g_threads.push_back(p);
}

void profile_set_guest_pc(const uint32_t* pc) {
    if (!t_profiled) return;
    std::lock_guard lock(g_lock);
    t_profiled->guest_pc = pc;
}

void profile_start() {
    if (g_profile_seconds <= 0) return;
    std::thread(sampler).detach();
}

#endif

}  // namespace rt
