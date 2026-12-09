// davinci-node: hosts a board, saves it continuously, serves iPads over the development TCP link and runs its agent code.
#include <csignal>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>

#include "davinci/lib/board.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_server.hpp"
#include "davinci/tcp.hpp"

#if DV_AGENT
#include "agent/board_agent.hpp"
#endif

namespace {

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

struct Args {
    std::string board = "board";
    uint16_t port = 7700;
    float rate = 60;
    bool all_interfaces = false;
#if DV_AGENT
    dv::agent::HostSettings agent;
#endif
};

constexpr const char* kUsage =
    "usage: davinci-node [--board DIR] [--port N] [--rate STEPS_PER_SECOND] [--all-interfaces]\n"
    "                    [--agent PROGRAM] [--agent-turn-ms N] [--agent-compile-ms N] [--agent-memory-mb N] [--agent-core-dumps]\n";
#if DV_AGENT
constexpr uint64_t kNsPerMs = 1000000, kBytesPerMb = uint64_t(1) << 20;
#endif

[[noreturn]] void usage() {
    std::fputs(kUsage, stderr);
    std::exit(2);
}

[[maybe_unused]] uint64_t number(const std::string& v) {
    uint64_t n = 0;
    auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
    if (ec != std::errc() || end != v.data() + v.size()) usage();
    return n;
}

Args parse(int argc, char** argv) {
    Args a;
#if DV_AGENT
    a.agent.program = DV_AGENT_PROGRAM;
#endif
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", k.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (k == "--board") a.board = next();
        else if (k == "--port") a.port = uint16_t(std::stoi(next()));
        else if (k == "--rate") a.rate = std::stof(next());
        else if (k == "--all-interfaces") a.all_interfaces = true;
#if DV_AGENT
        else if (k == "--agent") a.agent.program = next();
        else if (k == "--agent-turn-ms") a.agent.wait.deadline_ns = number(next()) * kNsPerMs;
        else if (k == "--agent-compile-ms") a.agent.compile_deadline = std::chrono::milliseconds(number(next()));
        else if (k == "--agent-memory-mb") a.agent.memory_limit = number(next()) * kBytesPerMb;
        else if (k == "--agent-core-dumps") a.agent.core_dumps = true;
#endif
        else usage();
    }
    return a;
}

} // namespace

int main(int argc, char** argv) {
    using namespace dv;
    Args args = parse(argc, argv);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

#if DV_AGENT
    // The board's world sits in memory its agent process maps too.
    std::string why;
    auto shared = agent::SharedWorld::create(0, agent::WorldPlace{}, &why);
    if (!shared) {
        std::fprintf(stderr, "cannot place the board's world: %s\n", why.c_str());
        return 1;
    }
    auto make_world = [&] { return shared->make_world(); };
#else
    auto make_world = [] { return World::create(0); };
#endif
    save::Loaded loaded = save::load(args.board, make_world);
    if (!loaded.error.empty()) {
        std::fprintf(stderr, "cannot load the board in %s: %s\n", args.board.c_str(), loaded.error.c_str());
        return 1;
    }
    if (!loaded.warning.empty()) std::fprintf(stderr, "board in %s: %s\n", args.board.c_str(), loaded.warning.c_str());
    std::unique_ptr<World> world = std::move(loaded.world);
    uint64_t board_id = loaded.board_id;
    bool fresh = !world;
    if (!world) {
        world = make_world();
        std::random_device rd;
        board_id = (uint64_t(rd()) << 32) ^ rd();
        std::printf("new board %016llx in %s\n", (unsigned long long)board_id, args.board.c_str());
    } else {
        std::printf("loaded board %016llx at step %llu from %s\n", (unsigned long long)board_id, (unsigned long long)loaded.step,
                    args.board.c_str());
    }

    std::string dir = args.board;
    world->payloads().backing = save::payload_reader(dir);
    world->payloads().local = world->payloads().backing;
    board::Library library(*world);
    Id root = library.open();
    if (fresh || !world->has<StepRate>(root)) world->set(root, StepRate{args.rate});
    auto rate = [&] {
        const StepRate* r = world->get<StepRate>(root);
        return r && r->hz > 0 ? r->hz : args.rate;
    };
    sync::Timing timing;
    timing.steps_per_second = rate();
    sync::Server server(*world, board_id, timing);
    save::Saver saver(*world, args.board, board_id);

    auto listener = sync::TcpListener::listen(args.port, !args.all_interfaces);
    if (!listener) {
        std::fprintf(stderr, "cannot listen on port %u\n", args.port);
        return 1;
    }
#if DV_AGENT
    auto board_agent = agent::BoardAgent::open(*shared, *world, root, args.board, args.agent, &why);
    if (!board_agent) {
        std::fprintf(stderr, "%s\n", why.c_str());
        return 1;
    }
#endif
    std::printf("listening on %s:%u, %.0f steps a second, run %016llx\n", args.all_interfaces ? "0.0.0.0" : "127.0.0.1", listener->port(), double(rate()),
                (unsigned long long)server.run_id());
    std::fflush(stdout);

    auto next = std::chrono::steady_clock::now();
    while (!g_stop) {
        while (auto link = listener->accept()) server.attach(std::move(link));
#if DV_AGENT
        board_agent->poll();
#endif
        world->step();
        float hz = std::max(1.0f, rate());
        next += std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / hz));
        auto now = std::chrono::steady_clock::now();
        if (next < now) next = now;
        std::this_thread::sleep_until(next);
    }
    saver.flush();
    std::printf("stopped at step %llu\n", (unsigned long long)world->step_number());
    return 0;
}
