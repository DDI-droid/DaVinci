// Stepping until a condition holds, for what waits on another thread, such as a first pairing's fsync.
#pragma once
#include <chrono>
#include <thread>

constexpr int kWaitRounds = 2000;
constexpr auto kWaitPause = std::chrono::milliseconds(1);

// Up to bound rounds of step, pausing between them so a writer thread can finish; whether done holds.
template <class Step, class Done> bool step_until(Step&& step, Done&& done, int bound = kWaitRounds) {
    for (int i = 0; i < bound && !done(); ++i) {
        step();
        if (!done()) std::this_thread::sleep_for(kWaitPause);
    }
    return done();
}
