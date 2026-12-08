// Payload packs under a board that saves: strokes whose payloads grow in versions, as ink's do, through the real saver.
//   bench_packs [--strokes 1000000] [--per-step 10]
// Reports files and bytes in payloads/, bytes per stroke against the finished payloads, the worst steps, and the run's pace.
// A step that runs past kSlowStep prints where the step thread is, to stderr.
#include <execinfo.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "davinci/payloads.hpp"
#include "davinci/save.hpp"

namespace bench {
struct Shape {
    dv::Hash128 outline, samples;
};
} // namespace bench

DV_FIELDS(bench::Shape, outline, samples)

namespace {

using Clock = std::chrono::steady_clock;

// When the step under way began, in steady-clock nanoseconds, and its number; 0 between steps.
std::atomic<int64_t> g_step_began{0};
std::atomic<uint64_t> g_step{0};
constexpr auto kSlowStep = std::chrono::milliseconds(100);
constexpr int kMostSamples = 12, kFrames = 48;

int64_t now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }

void print_stack(int) {
    void* frames[kFrames];
    int n = backtrace(frames, kFrames);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
}

// Signals the step thread once per slow step, so it prints its own stack while still slow.
void watch(pthread_t stepper, const std::atomic<bool>& done) {
    int64_t sampled = 0;
    for (int samples = 0; !done.load() && samples < kMostSamples;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        int64_t began = g_step_began.load();
        if (!began || began == sampled || now_ns() - began < std::chrono::nanoseconds(kSlowStep).count()) continue;
        sampled = began;
        ++samples;
        std::fprintf(stderr, "-- step %llu has run %lld ms; the step thread is at:\n", (unsigned long long)g_step.load(),
                     (long long)((now_ns() - began) / 1000000));
        pthread_kill(stepper, SIGPROF);
    }
}

// Sizes from the built ink (plan Measurements): outline blocks of about 36 B, sample blocks of about 50 B.
constexpr size_t kOutlineVersions = 6, kOutlineBlock = 36, kSampleVersions = 4, kSampleBlock = 50;
constexpr size_t kGrowSteps = kOutlineVersions;
constexpr uint64_t kSweepEvery = 100, kSweepGrace = 600;

struct Growing {
    dv::Id id;
    std::vector<std::byte> outline, samples;
    size_t steps = 0;
};

void grow(std::vector<std::byte>& v, size_t n, std::mt19937& rng) {
    for (size_t i = 0; i < n; ++i) v.push_back(std::byte(rng()));
}

double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    size_t strokes = 1000000, per_step = 10;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--strokes") strokes = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--per-step") per_step = std::strtoull(argv[++i], nullptr, 10);
    }
    char tmpl[] = "/tmp/dvpacksbench-XXXXXX";
    std::string dir = mkdtemp(tmpl);
    auto w = dv::World::create(0, size_t(8) << 30);
    w->component<bench::Shape>(dv::Storage::Table);
    dv::save::Config cfg;
    cfg.snapshot_every = 5000;
    cfg.keep_snapshots = 1;
    auto saver = std::make_unique<dv::save::Saver>(*w, dir, 1, cfg);
    std::mt19937 rng(1);
    std::vector<Growing> live;
    std::vector<double> steps_ms;
    size_t started = 0;
    uint64_t finished_bytes = 0;
    std::signal(SIGPROF, print_stack);
    std::atomic<bool> watching_done{false};
    std::thread watcher(watch, pthread_self(), std::cref(watching_done));
    auto t0 = Clock::now();
    while (started < strokes || !live.empty()) {
        for (size_t k = 0; k < per_step && started < strokes; ++k, ++started) live.push_back({w->create(), {}, {}, 0});
        for (Growing& g : live) {
            if (g.steps < kOutlineVersions) grow(g.outline, kOutlineBlock, rng);
            if (g.steps < kSampleVersions) grow(g.samples, kSampleBlock, rng);
            ++g.steps;
            bench::Shape s{w->payloads().put(g.outline.data(), g.outline.size(), w->step_number()),
                           w->payloads().put(g.samples.data(), g.samples.size(), w->step_number())};
            w->set(g.id, s);
        }
        for (const Growing& g : live)
            if (g.steps == kGrowSteps) finished_bytes += g.outline.size() + g.samples.size();
        std::erase_if(live, [](const Growing& g) { return g.steps == kGrowSteps; });
        auto s0 = Clock::now();
        g_step.store(w->step_number() + 1);
        g_step_began.store(now_ns());
        w->step();
        g_step_began.store(0);
        steps_ms.push_back(ms(Clock::now() - s0));
        if (w->step_number() % kSweepEvery == 0) w->payloads().sweep(w->step_number(), kSweepGrace);
    }
    watching_done.store(true);
    watcher.join();
    auto f0 = Clock::now();
    saver->flush();
    double flush_ms = ms(Clock::now() - f0), total_s = ms(Clock::now() - t0) / 1000;
    saver.reset();
    auto packs = dv::save::Packs::open(dir);
    size_t files = packs->files();
    double bytes = double(packs->bytes());
    std::vector<double> sorted = steps_ms;
    std::sort(sorted.begin(), sorted.end());
    auto at = [&](double q) { return sorted[std::min(sorted.size() - 1, size_t(q * double(sorted.size())))]; };
    std::printf("== payload packs: %zu strokes, %zu a step, outline %zu x %zu B, samples %zu x %zu B ==\n", strokes, per_step, kOutlineVersions, kOutlineBlock,
                kSampleVersions, kSampleBlock);
    std::printf("payload files %zu, bytes %.1f MB, %.1f B/stroke against %.1f B/stroke finished\n", files, bytes / 1e6, bytes / double(strokes),
                double(finished_bytes) / double(strokes));
    std::printf("steps %zu: p50 %.3f ms, p99 %.3f ms, worst %.2f ms; final flush %.1f ms; run %.1f s\n", steps_ms.size(), at(0.5), at(0.99), sorted.back(), flush_ms,
                total_s);
    std::vector<size_t> order(steps_ms.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    constexpr size_t kShown = 5;
    std::partial_sort(order.begin(), order.begin() + long(std::min(kShown, order.size())), order.end(), [&](size_t a, size_t b) { return steps_ms[a] > steps_ms[b]; });
    std::printf("worst steps (step: ms):");
    for (size_t i = 0; i < std::min(kShown, order.size()); ++i) std::printf(" %zu: %.1f", order[i] + 1, steps_ms[order[i]]);
    std::printf("; snapshots every %llu steps\n", (unsigned long long)cfg.snapshot_every);
    std::vector<std::byte> got;
    size_t checked = 0, read = 0;
    w->query<const bench::Shape>().each([&](dv::Id, const bench::Shape& s) {
        if (checked++ % 1000) return;
        read += packs->get(s.outline, got) && packs->get(s.samples, got);
    });
    std::printf("read back %zu of %zu sampled strokes\n", read, (checked + 999) / 1000);
    packs.reset();
    std::filesystem::remove_all(dir);
    return read == (checked + 999) / 1000 ? 0 : 1;
}
