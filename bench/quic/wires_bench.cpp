// A tap on a wired entity in an iPad's world until code on the main node hears it, over loopback; and what a step without wires pays for the two systems.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/input.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/network.hpp"
#include "davinci/net/quic/quic_stack.hpp"

namespace {

using dv::Id;
using dv::World;
using dv::input::Tap;
using Clock = std::chrono::steady_clock;

constexpr int kTaps = 300;
constexpr int kBurst = 1000;
constexpr int kSteps = 20000;
// What a Pencil raises in one step at most.
constexpr int kPoints = 8;
constexpr uint16_t kPadDevice = 900;
constexpr std::chrono::seconds kPatience{20};
constexpr const char* kSystems[] = {"dv.receive_events", "dv.send_events"};

uint64_t now_ns() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()); }

struct Identity {
    std::string certificate, key;
};

std::unique_ptr<World> new_world(uint16_t device) {
    std::unique_ptr<World> w = World::create(device);
    dv::register_framework(*w);
    return w;
}

dv::net::QuicConfig stack_config(bool main, const Identity& identity) {
    dv::net::QuicConfig c;
    c.limits = dv::net::default_limits();
    c.identity.certificate_file = identity.certificate;
    c.identity.key_file = identity.key;
    c.accept_peer = dv::net::Network::peer_hook(main);
    c.listen = {"127.0.0.1:0"};
    return c;
}

dv::net::NetworkConfig network_config(bool main, std::string main_endpoint) {
    dv::net::NetworkConfig c;
    c.main = main;
    c.kind = dv::MachineKind::IPad;
    c.main_endpoint = std::move(main_endpoint);
    return c;
}

dv::sync::SyncConfig sync_config(bool main) {
    dv::sync::SyncConfig c;
    c.main = main;
    return c;
}

// The main node, or an iPad that dials it, each set up as its program does.
struct Machine {
    Machine(const Identity& identity, const std::string& main_endpoint)
        : world(new_world(main_endpoint.empty() ? dv::kNodeDevice : kPadDevice)), stack(stack_config(main_endpoint.empty(), identity)),
          network(*world, stack, network_config(main_endpoint.empty(), main_endpoint)), tree_sync(*world, network, sync_config(main_endpoint.empty())),
          library(*world), event_wires(*world, network) {
        library.open();
    }
    std::unique_ptr<World> world;
    dv::net::QuicStack stack;
    dv::net::Network network;
    dv::sync::TreeSync tree_sync;
    dv::board::Library library;
    dv::wires::Wires event_wires;
};

bool step_until(World& a, World& b, const std::function<bool()>& done) {
    const auto end = Clock::now() + kPatience;
    while (Clock::now() < end) {
        a.step();
        b.step();
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return false;
}

// Steps a world on a thread of its own, at a rate or as fast as it can at 0, until it goes.
class Stepping {
public:
    Stepping(World& w, double hz) : thread_([this, &w, hz] {
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(hz > 0 ? 1 / hz : 0));
        for (auto next = Clock::now(); !stop_; next += period) {
            std::this_thread::sleep_until(next);
            w.step();
        }
    }) {}
    ~Stepping() {
        stop_ = true;
        thread_.join();
    }

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

struct Spread {
    double p50 = -1, p99 = -1, max = -1;
};

Spread spread_of(std::vector<double> values) {
    if (values.empty()) return {};
    std::sort(values.begin(), values.end());
    const auto at = [&](double q) { return values[std::min(values.size() - 1, size_t(q * double(values.size())))]; };
    return {at(0.5), at(0.99), values.back()};
}

// Raises taps on the iPad, `at_once` to a step, each batch at a random moment of its step; returns how long each took to be heard on the main node, in ms.
std::vector<double> taps_ms(World& main, World& pad, Id button, double hz, int batches, int at_once) {
    std::vector<double> ms;
    std::atomic<int> heard{0};
    main.on<Tap>("bench", [&](World&, Id, const Tap& tap) {
        ms.push_back(double(now_ns() - tap.step) / 1e6);
        ++heard;
    });
    {
        // A slightly other rate, so the two worlds' steps meet at every phase.
        const Stepping node(main, hz * 1.013);
        const auto period = std::chrono::duration<double>(hz > 0 ? 1 / hz : 0);
        std::mt19937 random(1);
        std::uniform_real_distribution<double> moment(0, 1);
        const auto end = Clock::now() + kPatience;
        auto next = Clock::now();
        for (int batch = 1; batch <= batches && Clock::now() < end; ++batch) {
            std::this_thread::sleep_until(next + std::chrono::duration_cast<Clock::duration>(period * moment(random)));
            for (int i = 0; i < at_once; ++i) pad.emit(button, Tap{now_ns(), {}, {}});
            pad.dispatch();
            do {
                next += std::chrono::duration_cast<Clock::duration>(period);
                std::this_thread::sleep_until(next);
                pad.step();
            } while (heard < batch * at_once && Clock::now() < end);
        }
    }
    main.remove_observer("bench");
    return ms;
}

// The median time of a step in which a Pencil draws and nothing is wired, with the two systems off and on, taken in turn, in ns.
std::array<double, 2> steps_ns(World& w, Id entity) {
    std::array<std::vector<double>, 2> took;
    for (int i = 0; i < kSteps; ++i) {
        const bool on = i % 2 != 0;
        for (const char* name : kSystems) w.enable_system(name, on);
        for (int p = 0; p < kPoints; ++p) w.emit(entity, dv::input::Input{});
        const uint64_t began = now_ns();
        w.step();
        took[on].push_back(double(now_ns() - began));
    }
    return {spread_of(std::move(took[0])).p50, spread_of(std::move(took[1])).p50};
}

void print(const char* name, const std::vector<double>& ms) {
    const Spread s = spread_of(ms);
    std::printf("\"%s\":{\"heard\":%zu,\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"max_ms\":%.3f},", name, ms.size(), s.p50, s.p99, s.max);
}

int run(const std::string& main_certificate, const std::string& main_key, const std::string& pad_certificate, const std::string& pad_key) {
    Machine main({main_certificate, main_key}, "");
    Machine pad({pad_certificate, pad_key}, main.stack.local_addresses().front() + "#" + main.stack.key());
    World& w = *main.world;
    World& pw = *pad.world;
    if (!step_until(w, pw, [&] { return pad.tree_sync.joined() && dv::machines::own_board(pw); })) {
        std::printf("{\"role\":\"wires\",\"failed\":\"the iPad did not join\"}\n");
        return 1;
    }
    const Id board = dv::machines::own_board(pw);
    const Id button = w.create(board), plain = w.create(board);
    w.set(button, dv::SendTo<Tap>{dv::kMainMachine});
    if (!step_until(w, pw, [&] { return pw.has<dv::SendTo<Tap>>(button); })) {
        std::printf("{\"role\":\"wires\",\"failed\":\"the wire did not reach the iPad\"}\n");
        return 1;
    }
    const std::vector<double> paced_120 = taps_ms(w, pw, button, 120, kTaps, 1), paced_60 = taps_ms(w, pw, button, 60, kTaps, 1);
    const std::vector<double> unpaced = taps_ms(w, pw, button, 0, kTaps, 1), burst = taps_ms(w, pw, button, 0, 10, kBurst);
    const std::array<double, 2> step = steps_ns(w, plain);
    std::printf("{\"role\":\"wires\",");
    print("tap_120hz", paced_120);
    print("tap_60hz", paced_60);
    print("tap_unpaced", unpaced);
    print("burst_1000", burst);
    std::printf("\"step_without_wires\":{\"systems_off_ns\":%.0f,\"systems_on_ns\":%.0f}}\n", step[0], step[1]);
    return paced_120.size() == kTaps && paced_60.size() == kTaps && unpaced.size() == kTaps ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "bench_wires: a certificate and a key file for the main node and for the iPad\n");
        return 2;
    }
    return run(argv[1], argv[2], argv[3], argv[4]);
}
