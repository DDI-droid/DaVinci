#include "measure.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <ctime>

#ifdef __APPLE__
#include <mach/mach.h>
#else
#include <fstream>
#endif

namespace big {

namespace {

constexpr std::chrono::milliseconds kMemoryEvery{20};
constexpr double kMB = 1e6;

} // namespace

std::string Series::json() const {
    std::vector<double> sorted = ms_;
    std::sort(sorted.begin(), sorted.end());
    const auto at = [&](double q) { return sorted.empty() ? 0 : sorted[std::min(sorted.size() - 1, size_t(q * double(sorted.size())))]; };
    char out[128];
    std::snprintf(out, sizeof(out), "{\"n\":%zu,\"p50\":%.3f,\"p99\":%.3f,\"max\":%.3f}", sorted.size(), at(0.5), at(0.99), sorted.empty() ? 0 : sorted.back());
    return out;
}

#ifdef __APPLE__
double memory_mb() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count);
    return double(info.phys_footprint) / kMB;
}
#else
double memory_mb() {
    std::ifstream status("/proc/self/status");
    double kb = 0;
    for (std::string line; std::getline(status, line);)
        if (line.starts_with("RssAnon:") || line.starts_with("RssShmem:")) kb += std::stod(line.substr(line.find(':') + 1));
    return kb * 1024 / kMB;
}
#endif

double cpu_seconds() {
    timespec t{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return double(t.tv_sec) + double(t.tv_nsec) * 1e-9;
}

MemoryPeak::MemoryPeak() : thread_([this] {
    for (; !stop_; std::this_thread::sleep_for(kMemoryEvery)) {
        const double now = memory_mb();
        for (double had = peak_; now > had && !peak_.compare_exchange_weak(had, now);) {}
    }
}) {}

MemoryPeak::~MemoryPeak() {
    stop_ = true;
    thread_.join();
}

double MemoryPeak::take() { return std::max(peak_.exchange(0), memory_mb()); }

void print(const char* format, ...) {
    std::va_list args;
    va_start(args, format);
    std::vprintf(format, args);
    va_end(args);
    std::putchar('\n');
    std::fflush(stdout);
}

} // namespace big
