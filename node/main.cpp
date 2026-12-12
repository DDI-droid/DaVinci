// davinci-node: hosts a board, saves it continuously, serves iPads over the development TCP link and runs its agent code.
#include <csignal>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <string_view>
#include <thread>

#include "davinci/lib/board.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_server.hpp"
#include "davinci/tcp.hpp"

#if DV_BOARD_PROCESS
#include "agent/board_process_controller.hpp"
#endif

namespace {

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

struct Args {
    std::string board = "board";
    uint16_t port = 7700;
    float rate = 60;
    bool all_interfaces = false;
#if DV_BOARD_PROCESS
    dv::board_process::HostSettings board_process;
    // Where the board's world is mapped, the same in the board process.
    uintptr_t world_address = dv::board_process::WorldPlace::kDefaultAddress;
#endif
};

constexpr const char* kUsage =
    "usage: davinci-node [--board DIR] [--port N] [--rate STEPS_PER_SECOND] [--all-interfaces]\n"
    "                    [--board-process PROGRAM] [--board-process-turn-ms N] [--board-process-compile-ms N]\n"
    "                    [--board-process-memory-mb N] [--board-process-core-dumps] [--board-process-world-address HEX]\n";
#if DV_BOARD_PROCESS
constexpr uint64_t kNsPerMs = 1000000, kBytesPerMb = uint64_t(1) << 20;
#endif

[[noreturn]] void usage() {
    std::fputs(kUsage, stderr);
    std::exit(2);
}

[[maybe_unused]] uint64_t number(const std::string& v, int base = 10) {
    std::string_view digits = v;
    if (base == 16 && digits.starts_with("0x")) digits.remove_prefix(2);
    uint64_t n = 0;
    auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n, base);
    if (digits.empty() || ec != std::errc() || end != digits.data() + digits.size()) usage();
    return n;
}

Args parse(int argc, char** argv) {
    Args a;
#if DV_BOARD_PROCESS
    a.board_process.program = DV_BOARD_PROCESS_PROGRAM;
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
#if DV_BOARD_PROCESS
        else if (k == "--board-process") a.board_process.program = next();
        else if (k == "--board-process-turn-ms") a.board_process.wait.deadline_ns = number(next()) * kNsPerMs;
        else if (k == "--board-process-compile-ms") a.board_process.compile_deadline = std::chrono::milliseconds(number(next()));
        else if (k == "--board-process-memory-mb") a.board_process.memory_limit = number(next()) * kBytesPerMb;
        else if (k == "--board-process-core-dumps") a.board_process.core_dumps = true;
        else if (k == "--board-process-world-address") a.world_address = uintptr_t(number(next(), 16));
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

#if DV_BOARD_PROCESS
    // The board's world sits in memory the board process maps too; where it cannot, the board runs without agent code.
    std::string why;
    board_process::WorldPlace place;
    place.address = args.world_address;
    auto shared = board_process::SharedWorld::create(0, place, &why);
    // Said loudly: in the log now, and to every Clang CLI client while the board runs.
    std::string agent_off;
    if (!shared) {
        agent_off = "agent code is off on this board: its world cannot be placed for the board process: " + why +
                    "; start davinci-node with --board-process-world-address HEX for a free, 2 MB aligned address in range";
        std::fprintf(stderr, "%s\n", agent_off.c_str());
    }
    auto make_world = [&] { return shared ? shared->make_world() : World::create(0); };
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
#if DV_BOARD_PROCESS
    std::unique_ptr<board_process::BoardProcessController> board_process_controller;
    std::unique_ptr<board_process::CliRefusal> refusal;
    if (shared) board_process_controller = board_process::BoardProcessController::open(*shared, *world, root, args.board, args.board_process, &why);
    else refusal = board_process::CliRefusal::listen(args.board, agent_off, &why);
    if (!board_process_controller && !refusal) {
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
#if DV_BOARD_PROCESS
        if (board_process_controller) board_process_controller->poll();
        if (refusal) refusal->poll();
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
