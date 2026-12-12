// CI-only estimate of process memory and sequential board-step cost for one no-op system per agent.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

#include "agent/agent_process.hpp"
#include "agent/host.hpp"
#include "agent/protocol.hpp"
#include "agent/system_turns.hpp"
#include "davinci/bytes.hpp"

namespace {

using namespace dv;
using namespace dv::agent;

constexpr uint32_t kReadMemory = 0x70000001;
constexpr int kWarmupSteps = 200;
constexpr int kMeasuredSteps = 5000;
constexpr auto kAttachPatience = std::chrono::minutes(2);

struct MemoryStats {
    bool valid = false;
    uint64_t rss = 0;
    uint64_t pss = 0;
    uint64_t private_bytes = 0;
};

uint64_t field_kib(const char* text, const char* field) {
    size_t length = std::strlen(field);
    const char* line = text;
    while (*line) {
        if (std::strncmp(line, field, length) == 0) {
            const char* value = line + length;
            while (*value == ' ' || *value == '\t') ++value;
            return std::strtoull(value, nullptr, 10);
        }
        const char* newline = std::strchr(line, '\n');
        if (!newline) break;
        line = newline + 1;
    }
    return 0;
}

MemoryStats self_memory() {
    int fd = ::open("/proc/self/smaps_rollup", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};

    std::array<char, 16384> text{};
    size_t used = 0;
    while (used + 1 < text.size()) {
        ssize_t got = ::read(fd, text.data() + used, text.size() - used - 1);
        if (got == 0) break;
        if (got < 0) {
            ::close(fd);
            return {};
        }
        used += size_t(got);
    }
    ::close(fd);
    if (used == 0 || used + 1 == text.size()) return {};
    text[used] = '\0';

    uint64_t rss = field_kib(text.data(), "Rss:");
    uint64_t pss = field_kib(text.data(), "Pss:");
    uint64_t private_clean = field_kib(text.data(), "Private_Clean:");
    uint64_t private_dirty = field_kib(text.data(), "Private_Dirty:");
    if (!rss || !pss) return {};
    return {true, rss * 1024, pss * 1024, (private_clean + private_dirty) * 1024};
}

[[noreturn]] void run_as_agent(int argc, char** argv) {
    run_agent_process(argc, argv, [](AgentRuntime& rt) {
        rt.on(kReadMemory, [](auto) {
            MemoryStats m = self_memory();
            Writer body;
            body.u8(m.valid ? 1 : 0);
            body.u64(m.rss);
            body.u64(m.pss);
            body.u64(m.private_bytes);
            return Answer{kReadMemory, std::move(body.buf())};
        });
    });
}

uint64_t now_ns() { return Turns::clock_ns(); }

std::string system_snippet(const std::string& name) {
    return std::string("#include \"davinci/framework.hpp\"\n#include \"agent/api.hpp\"\n") +
           "dv::agent::system(\"" + name + "\", [](dv::World&) {});\n";
}

std::unique_ptr<Host> attached_host(SharedWorld& shared, const std::string& engine) {
    HostSettings settings;
    settings.program = "/proc/self/exe";
    settings.engine = engine;
    auto host = std::make_unique<Host>(shared, std::move(settings));
    host->start();
    auto until = std::chrono::steady_clock::now() + kAttachPatience;
    while (!host->attached()) {
        if (std::chrono::steady_clock::now() > until) throw std::runtime_error("agent process did not attach");
        host->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return host;
}

CompileResult compile_system(Host& host, const std::string& name) {
    std::optional<CompileResult> result;
    host.on_compiled = [&](const CompileResult& compiled) { result = compiled; };
    host.compile(system_snippet(name), 0);
    auto until = std::chrono::steady_clock::now() + kAttachPatience;
    while (!result) {
        if (std::chrono::steady_clock::now() > until) throw std::runtime_error("agent snippet did not compile before the deadline");
        host.poll();
        if (!host.attached()) throw std::runtime_error("agent process ended while compiling its snippet");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    host.on_compiled = {};
    if (!result->ok) throw std::runtime_error("agent snippet failed to compile: " + result->diagnostics);
    return std::move(*result);
}

MemoryStats read_memory(Host& host) {
    std::vector<MemoryStats> samples;
    for (int i = 0; i < 3; ++i) {
        if (host.call(kReadMemory, 0) != Waited::Answered || host.answer_kind() != kReadMemory)
            throw std::runtime_error("agent process did not answer its memory query");
        Reader body(host.answer().data(), host.answer().size());
        MemoryStats sample;
        sample.valid = body.u8() != 0;
        sample.rss = body.u64();
        sample.pss = body.u64();
        sample.private_bytes = body.u64();
        if (body.failed() || !body.done() || !sample.valid) throw std::runtime_error("agent process could not read smaps_rollup");
        samples.push_back(sample);
    }
    auto median = [&](auto field) {
        std::vector<uint64_t> values;
        for (const MemoryStats& sample : samples) values.push_back(sample.*field);
        std::sort(values.begin(), values.end());
        return values[values.size() / 2];
    };
    return {true, median(&MemoryStats::rss), median(&MemoryStats::pss), median(&MemoryStats::private_bytes)};
}

double quantile(std::vector<double>& values, double p) {
    std::sort(values.begin(), values.end());
    size_t at = size_t(p * double(values.size() - 1) + 0.5);
    return values[std::min(at, values.size() - 1)];
}

uint64_t measure_group(World& world, SharedWorld& shared, const std::string& engine, size_t count, uint64_t one_process_pss) {
    std::vector<std::unique_ptr<Host>> hosts;
    std::vector<std::unique_ptr<SystemTurns>> systems;
    hosts.reserve(count);
    systems.reserve(count);
    uint64_t total_pss = 0;
    double total_rss = 0, total_private = 0;

    for (size_t i = 0; i < count; ++i) {
        std::unique_ptr<Host> host = attached_host(shared, engine);
        std::string name = "agent_tick_" + std::to_string(i);
        CompileResult compiled = compile_system(*host, name);
        if (compiled.registered.systems.size() != 1) throw std::runtime_error("the agent session did not register exactly one system");
        systems.push_back(std::make_unique<SystemTurns>(world, *host));
        systems.back()->add(compiled.registered.systems, 0);
        hosts.push_back(std::move(host));
    }

    for (const auto& host : hosts) {
        MemoryStats memory = read_memory(*host);
        total_pss += memory.pss;
        total_rss += double(memory.rss);
        total_private += double(memory.private_bytes);
    }

    for (int i = 0; i < kWarmupSteps; ++i) world.step();
    std::vector<double> step_us;
    step_us.reserve(kMeasuredSteps);
    for (int i = 0; i < kMeasuredSteps; ++i) {
        uint64_t start = now_ns();
        world.step();
        uint64_t finish = now_ns();
        step_us.push_back(double(finish - start) / 1000.0);
        for (const auto& host : hosts)
            if (!host->attached()) throw std::runtime_error("an agent process ended during the step benchmark");
    }

    double p50 = quantile(step_us, 0.50);
    double p99 = quantile(step_us, 0.99);
    double p999 = quantile(step_us, 0.999);
    double average_pss = double(total_pss) / double(count);
    double extra_pss = count == 1 ? 0.0 : (double(total_pss) - double(one_process_pss)) / double(count - 1);
    constexpr double kMiB = 1024.0 * 1024.0;
    std::printf("RESULT isolation processes=%zu session_snippets=1 steps=%d step_us_p50=%.2f step_us_p99=%.2f step_us_p999=%.2f "
                "agent_rss_avg_mib=%.2f agent_pss_avg_mib=%.2f agent_private_avg_mib=%.2f agent_pss_total_mib=%.2f "
                "extra_pss_avg_mib=%.2f\n",
                count, kMeasuredSteps, p50, p99, p999, total_rss / double(count) / kMiB, average_pss / kMiB,
                total_private / double(count) / kMiB, double(total_pss) / kMiB, extra_pss / kMiB);
    std::fflush(stdout);
    return total_pss;
}

} // namespace

int main(int argc, char** argv) {
    try {
        for (int i = 1; i < argc; ++i)
            if (std::strcmp(argv[i], "--world") == 0) run_as_agent(argc, argv);

        std::string engine;
        for (int i = 1; i + 1 < argc; ++i)
            if (std::strcmp(argv[i], "--engine") == 0) engine = argv[i + 1];
        if (engine.empty()) throw std::runtime_error("usage: bench_agent_isolation --engine PATH");

        std::string error;
        auto shared = SharedWorld::create(0, WorldPlace{}, &error);
        if (!shared) throw std::runtime_error(error);
        std::unique_ptr<World> board = shared->make_world();
        World& world = *board;

        uint64_t one_process_pss = 0;
        for (size_t count : {1u, 2u, 4u, 8u}) {
            uint64_t total_pss = measure_group(world, *shared, engine, count, one_process_pss);
            if (count == 1) one_process_pss = total_pss;
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "bench_agent_isolation: %s\n", e.what());
        return 1;
    }
}
