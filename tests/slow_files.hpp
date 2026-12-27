#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "davinci/lib/loader.hpp"
#include "davinci/world.hpp"

// A machine's payload files on a disk that takes long, and who read what from them.
struct SlowFiles {
    using Reader = std::function<bool(dv::Hash128, std::vector<std::byte>&)>;

    SlowFiles(Reader from, std::chrono::milliseconds each) : files(std::move(from)), read_takes(each) {}
    Reader reader() {
        return [this](dv::Hash128 h, std::vector<std::byte>& out) {
            {
                const std::lock_guard<std::mutex> g(m);
                asked.push_back(h);
            }
            by_the_steps += std::this_thread::get_id() == steps;
            std::this_thread::sleep_for(read_takes);
            return files(h, out);
        };
    }
    std::vector<dv::Hash128> read() {
        const std::lock_guard<std::mutex> g(m);
        return asked;
    }

    Reader files;
    std::chrono::milliseconds read_takes;
    // Reads on the thread that made this, which runs the steps.
    std::atomic<int> by_the_steps{0};

private:
    const std::thread::id steps = std::this_thread::get_id();
    std::mutex m;
    std::vector<dv::Hash128> asked;
};

// How long this thread has run, without the time a busy machine gave to others.
inline double thread_ran_ms() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return double(t.tv_sec) * 1e3 + double(t.tv_nsec) / 1e6;
}

// Runs what one step does and keeps the longest, by the clock and by how long its thread ran.
struct Longest {
    double ms = 0, ran_ms = 0;
    template <class F> double of(F&& run) {
        const double ran = thread_ran_ms();
        const auto began = std::chrono::steady_clock::now();
        run();
        const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        ms = std::max(ms, took);
        ran_ms = std::max(ran_ms, thread_ran_ms() - ran);
        return took;
    }
};

inline bool nothing_loads(dv::World& w) { return !w.payloads().loader || w.payloads().loader->idle(); }

// Steps until all that was asked for has come, and what came asks for nothing more.
inline void load_all(dv::World& w) {
    for (int quiet = 0; quiet < 3; quiet = nothing_loads(w) ? quiet + 1 : 0) {
        w.step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
