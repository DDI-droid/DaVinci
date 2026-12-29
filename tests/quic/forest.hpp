#pragma once

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/lib/loader.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/payloads.hpp"
#include "davinci/net/network.hpp"
#include "support.hpp"
#include "test_world.hpp"

// The forest on real stacks: the main node's world and each machine's, each with its network and its sync, stepped in turn.
namespace quic_test {

constexpr int kJoinMs = int(10000 * kSlowdown);

// One machine: its world, its stack, its network and its sync, stopped in the reverse order.
struct Machine {
    std::unique_ptr<dv::World> world;
    std::unique_ptr<QuicStack> stack;
    std::unique_ptr<Network> network;
    std::unique_ptr<dv::sync::TreeSync> sync;

    Machine() = default;
    Machine(Machine&&) = default;
    Machine& operator=(Machine&& other) {
        stop();
        world = std::move(other.world);
        stack = std::move(other.stack);
        network = std::move(other.network);
        sync = std::move(other.sync);
        return *this;
    }
    ~Machine() { stop(); }
    // Stops sync and the network and keeps the world, as an app the system stopped keeps its saved world.
    std::unique_ptr<dv::World> leave() {
        sync.reset();
        network.reset();
        stack.reset();
        return std::move(world);
    }
    void stop() {
        sync.reset();
        network.reset();
        stack.reset();
        world.reset();
    }
};

using Tune = std::function<void(QuicConfig&)>;

// How a machine starts: where it listens, its network version, its stack's tuning, its sync's settings, and a world kept from before.
struct Start {
    std::string listen = "127.0.0.1:0";
    std::uint32_t version = kNetworkVersion;
    Tune tune;
    dv::sync::SyncConfig sync;
    std::unique_ptr<dv::World> world;
    // Where a machine dials the main node; empty is the main node's own address.
    std::string main_address;
    // Its key and certificate; empty is the one this process made for its name.
    Identity identity;
};

inline std::array<uint8_t, 32> key_of(const QuicStack& stack) {
    std::array<uint8_t, 32> key{};
    const std::string& hex = stack.key();
    REQUIRE(hex.size() == 64);
    for (size_t i = 0; i < key.size(); ++i) key[i] = uint8_t(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return key;
}

inline Machine start(const std::string& name, NetworkConfig network, Start options) {
    Machine m;
    m.world = options.world ? std::move(options.world) : test_world(network.main ? dv::kNodeDevice : uint16_t(900));
    dv::register_framework(*m.world);
    dv::Loader::install(*m.world);
    QuicConfig config = make_config(options.identity.key.empty() ? make_identity(name) : options.identity, {options.listen});
    config.accept_peer = Network::peer_hook(network.main);
    config.network_version = options.version;
    config.commit = network.commit;
    if (options.tune) options.tune(config);
    m.stack = std::make_unique<QuicStack>(std::move(config));
    REQUIRE(m.stack->error().empty());
    options.sync.main = network.main;
    m.network = std::make_unique<Network>(*m.world, *m.stack, std::move(network));
    REQUIRE(m.network->error().empty());
    m.sync = std::make_unique<dv::sync::TreeSync>(*m.world, *m.network, std::move(options.sync));
    return m;
}

inline Machine main_node(const std::string& name, Start options = {}) {
    NetworkConfig config;
    config.main = true;
    config.commit = "main-commit";
    return start(name, config, std::move(options));
}

// A machine that knows the main node by its endpoint, whether or not it runs.
inline Machine joining(const std::string& name, dv::MachineKind kind, const std::string& endpoint, Start options = {}) {
    NetworkConfig config;
    config.kind = kind;
    config.commit = name + "-commit";
    config.main_endpoint = endpoint;
    return start(name, config, std::move(options));
}

inline Machine joining(const std::string& name, dv::MachineKind kind, const Machine& main, Start options = {}) {
    const std::string endpoint = (options.main_address.empty() ? address_of(*main.stack) : options.main_address) + "#" + main.stack->key();
    return joining(name, kind, endpoint, std::move(options));
}

// The main node's world and each machine's, stepped in turn.
struct Forest {
    Machine& main;
    std::vector<Machine*> machines;

    dv::Id element(const Machine& m) const {
        const std::array<uint8_t, 32> key = key_of(*m.stack);
        return dv::machines::find(*main.world, std::span<const uint8_t, 32>(key));
    }
    void step() {
        main.world->step();
        for (Machine* m : machines) m->world->step();
    }
    // Steps until the condition holds, or the time runs out.
    template <class Predicate> bool until(Predicate&& done, int timeout_ms = kJoinMs) {
        return wait_until(
            [&] {
                step();
                return done();
            },
            timeout_ms);
    }
    // Steps a millisecond apart, so what each step sent can arrive before the next.
    void run(int steps) {
        for (int i = 0; i < steps; ++i) {
            step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

inline const dv::ConnectionState* state_of(dv::World& w, dv::Id machine, dv::Id peer) {
    const dv::Id end = dv::machines::end_to(w, machine, peer);
    return end ? w.get<dv::ConnectionState>(end) : nullptr;
}

inline bool up(dv::World& w, dv::Id machine, dv::Id peer) {
    const dv::ConnectionState* state = state_of(w, machine, peer);
    return state && state->status == dv::ConnectionStatus::Up;
}

// Whether the list of the systems in the machine's tree is there, so that they run.
inline bool has_systems(const Machine& m) {
    dv::World& w = *m.world;
    const dv::Id machine = m.network->machine();
    const dv::TreeSystems* systems = w.alive(machine) ? w.get<dv::TreeSystems>(machine) : nullptr;
    return systems && (!systems->list || w.payloads().has(systems->list));
}

// Joins the machine: both ends of its star connection up, each in its own machine's world, and its sync holding its tree with its systems.
inline dv::Id join(Forest& forest, Machine& m) {
    dv::Id element;
    const bool joined = forest.until([&] {
        element = forest.element(m);
        return element && m.sync->joined() && forest.main.sync->joined(element) && up(*m.world, element, dv::kMainMachine) &&
               has_systems(m) &&
               up(*forest.main.world, dv::kMainMachine, element);
    });
    REQUIRE(joined);
    return element;
}

} // namespace quic_test
