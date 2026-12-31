#pragma once
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

// What the benches of big boards measure with: times, their spread, and this process's memory.
namespace big {

using Clock = std::chrono::steady_clock;

inline double ms_since(Clock::time_point began) { return std::chrono::duration<double, std::milli>(Clock::now() - began).count(); }

// Times of one kind of work, printed as how many, the median, 99% and the longest.
class Series {
public:
    void add(double ms) { ms_.push_back(ms); }
    void clear() { ms_.clear(); }
    std::string json() const;

private:
    std::vector<double> ms_;
};

// The memory only this process has, in MB: anonymous and shared memory on Linux, the footprint iPadOS counts on Apple.
double memory_mb();
// CPU time of all of this process's threads.
double cpu_seconds();

// Follows memory_mb on a thread of its own, for its peak.
class MemoryPeak {
public:
    MemoryPeak();
    ~MemoryPeak();
    MemoryPeak(const MemoryPeak&) = delete;
    MemoryPeak& operator=(const MemoryPeak&) = delete;
    // The peak since the last call.
    double take();

private:
    std::atomic<double> peak_{0};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// A line of JSON to standard output, seen at once by whoever drives the bench.
void print(const char* format, ...) __attribute__((format(printf, 1, 2)));

} // namespace big
