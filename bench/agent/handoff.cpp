// The step handoff (doc, Q13) through the built agent process, against the same system in the main process. CI only.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "agent/agent_process.hpp"
#include "agent/host.hpp"
#include "davinci/bytes.hpp"

namespace bench {
struct Body {
    dv::Vec3 pos, vel;
};
} // namespace bench
DV_FIELDS(bench::Body, pos, vel)

namespace {

using namespace dv;
using namespace dv::agent;

enum : uint32_t { kEmpty = 1, kMove = 2 };
constexpr uint32_t kMaxRows = 100000;
constexpr int kWarmup = 200;
constexpr float kDt = 1.0f / 120;
constexpr auto kAttachPatience = std::chrono::seconds(120);

// The system both sides run: every body moves by its velocity, up to `rows` of them.
void move(World& w, uint32_t rows) {
    w.query<bench::Body>().each_chunk([&](size_t n, const Id*, bench::Body* b) {
        size_t k = std::min<size_t>(n, rows);
        for (size_t i = 0; i < k; ++i) {
            b[i].pos.x += b[i].vel.x * kDt;
            b[i].pos.y += b[i].vel.y * kDt;
            b[i].pos.z += b[i].vel.z * kDt;
        }
        rows -= uint32_t(k);
    });
}

// What the main process does after the step: reads what moved, as publishing does.
float read_back(World& w, uint32_t rows) {
    float s = 0;
    w.query<const bench::Body>().each_chunk([&](size_t n, const Id*, const bench::Body* b) {
        size_t k = std::min<size_t>(n, rows);
        for (size_t i = 0; i < k; ++i) s += b[i].pos.x + b[i].pos.y;
        rows -= uint32_t(k);
    });
    return s;
}

[[noreturn]] void run_as_agent(int argc, char** argv) {
    run_agent_process(argc, argv, [](AgentRuntime& rt) {
        rt.on(kEmpty, [](auto, auto) { return std::pair<uint32_t, size_t>{kEmpty, 0}; });
        rt.on(kMove, [&rt](std::span<const std::byte> call, auto) {
            Reader r(call.data(), call.size());
            move(rt.world(), r.u32());
            return std::pair<uint32_t, size_t>{kMove, 0};
        });
    });
}

uint64_t now_ns() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

struct Quantiles {
    double p50, p99, p999;
};

Quantiles quantiles(std::vector<double>& v) {
    std::sort(v.begin(), v.end());
    auto q = [&](double p) { return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))]; };
    return {q(0.5), q(0.99), q(0.999)};
}

volatile float g_sink;

void measure_turns(Host& host, World& w, const char* wait, int iters) {
    for (uint32_t rows : {0u, 10000u, kMaxRows}) {
        std::vector<double> turn, after;
        for (int i = 0; i < iters + kWarmup; ++i) {
            Writer b;
            b.u32(rows);
            std::memcpy(host.message().data(), b.buf().data(), b.size());
            uint64_t t0 = now_ns();
            if (host.call(rows ? kMove : kEmpty, b.size()) != Waited::Answered) {
                std::fprintf(stderr, "the agent process died during a turn\n");
                std::exit(1);
            }
            uint64_t t1 = now_ns();
            g_sink = read_back(w, rows);
            uint64_t t2 = now_ns();
            if (i < kWarmup) continue;
            turn.push_back(double(t1 - t0) / 1000.0);
            after.push_back(double(t2 - t1) / 1000.0);
        }
        Quantiles t = quantiles(turn), a = quantiles(after);
        std::printf("RESULT handoff rows=%u wait=%s turn_us p50=%.2f p99=%.2f p999=%.2f | main_reads_after_us p50=%.2f p99=%.2f\n", rows, wait, t.p50,
                    t.p99, t.p999, a.p50, a.p99);
        std::fflush(stdout);
    }
}

void measure_in_process(World& w, int iters) {
    for (uint32_t rows : {0u, 10000u, kMaxRows}) {
        std::vector<double> sys, after;
        for (int i = 0; i < iters + kWarmup; ++i) {
            uint64_t t0 = now_ns();
            move(w, rows);
            uint64_t t1 = now_ns();
            g_sink = read_back(w, rows);
            uint64_t t2 = now_ns();
            if (i < kWarmup) continue;
            sys.push_back(double(t1 - t0) / 1000.0);
            after.push_back(double(t2 - t1) / 1000.0);
        }
        Quantiles s = quantiles(sys), a = quantiles(after);
        std::printf("RESULT in_process rows=%u system_us p50=%.2f p99=%.2f | reads_after_us p50=%.2f p99=%.2f\n", rows, s.p50, s.p99, a.p50, a.p99);
        std::fflush(stdout);
    }
}

std::unique_ptr<Host> attached_host(SharedWorld& shared, const std::string& engine, WaitSettings wait) {
    HostSettings s;
    s.program = "/proc/self/exe";
    s.engine = engine;
    s.wait = wait;
    auto host = std::make_unique<Host>(shared, s);
    host->start();
    auto until = std::chrono::steady_clock::now() + kAttachPatience;
    while (!host->attached()) {
        if (std::chrono::steady_clock::now() > until) {
            std::fprintf(stderr, "the agent process did not attach\n");
            std::exit(1);
        }
        host->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return host;
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--world") == 0) run_as_agent(argc, argv);
    std::string engine;
    int iters = 20000;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--engine") == 0) engine = argv[i + 1];
        if (std::strcmp(argv[i], "--steps") == 0) iters = std::atoi(argv[i + 1]);
    }
    std::string error;
    auto shared = SharedWorld::create(0, WorldPlace{}, &error);
    if (!shared) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    World& w = shared->world();
    for (uint32_t i = 0; i < kMaxRows; ++i) w.set(w.create(), bench::Body{{float(i), 0, 0}, {1, 2, 3}});
    w.step();

    WaitSettings spin;
    measure_turns(*attached_host(*shared, engine, spin), w, "spin_then_sleep", iters);
    WaitSettings sleep_at_once{0, spin.check_ns};
    measure_turns(*attached_host(*shared, engine, sleep_at_once), w, "sleep_at_once", iters);
    measure_in_process(w, iters);
    return 0;
}
