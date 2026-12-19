// Machines joining the main node and connecting directly, on real stacks: over loopback, and through two NATs between network namespaces.
#include <array>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
#endif

#include "davinci/lib/machines.hpp"
#include "davinci/net/network.hpp"
#include "forest.hpp"
#include "support.hpp"
#include "test_world.hpp"

namespace quic_test {
namespace {

using dv::Id;
using dv::kMainMachine;
using dv::World;
namespace machines = dv::machines;

constexpr int kJoinMs = int(10000 * kSlowdown);

// One machine: its world, its stack and its network system, each kept where the next can find it, and stopped in the reverse order.
struct Machine {
    std::unique_ptr<World> world;
    std::unique_ptr<QuicStack> stack;
    std::unique_ptr<Network> network;

    Machine() = default;
    Machine(Machine&&) = default;
    Machine& operator=(Machine&& other) {
        stop();
        world = std::move(other.world);
        stack = std::move(other.stack);
        network = std::move(other.network);
        return *this;
    }
    ~Machine() { stop(); }
    void stop() {
        network.reset();
        stack.reset();
        world.reset();
    }
};

std::array<uint8_t, 32> key_of(const QuicStack& stack) {
    std::array<uint8_t, 32> key{};
    const std::string& hex = stack.key();
    REQUIRE(hex.size() == 64);
    for (size_t i = 0; i < key.size(); ++i) key[i] = uint8_t(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return key;
}

using Tune = std::function<void(QuicConfig&)>;

Machine start(const std::string& name, const std::string& listen, NetworkConfig network, std::uint32_t version = kNetworkVersion, const Tune& tune = {}) {
    Machine m;
    m.world = test_world(network.main ? dv::kNodeDevice : uint16_t(900));
    dv::register_framework(*m.world);
    QuicConfig config = make_config(make_identity(name), {listen});
    config.accept_peer = Network::peer_hook(network.main);
    config.network_version = version;
    config.commit = network.commit;
    if (tune) tune(config);
    m.stack = std::make_unique<QuicStack>(std::move(config));
    REQUIRE(m.stack->error().empty());
    m.network = std::make_unique<Network>(*m.world, *m.stack, std::move(network));
    REQUIRE(m.network->error().empty());
    return m;
}

Machine main_node(const std::string& name, const std::string& listen = "127.0.0.1:0") {
    NetworkConfig config;
    config.main = true;
    config.commit = "main-commit";
    return start(name, listen, config);
}

Machine joining(const std::string& name, dv::MachineKind kind, const Machine& main, const std::string& listen = "127.0.0.1:0", std::uint32_t version = kNetworkVersion,
                const Tune& tune = {}) {
    NetworkConfig config;
    config.kind = kind;
    config.commit = name + "-commit";
    config.main_endpoint = address_of(*main.stack) + "#" + main.stack->key();
    return start(name, listen, config, version, tune);
}

// The main node's world and each machine's, stepped in turn, with N4's work done by the stand-in in between.
struct Forest {
    Machine& main;
    std::vector<Machine*> machines;

    Id element(const Machine& m) const {
        const std::array<uint8_t, 32> key = key_of(*m.stack);
        return machines::find(*main.world, std::span<const uint8_t, 32>(key));
    }
    void step() {
        main.world->step();
        for (Machine* m : machines) {
            const Id e = element(*m);
            if (e) carry_down(*main.world, *m->world, e);
            m->world->step();
            if (e) carry_up(*main.world, *m->world, e);
        }
    }
};

const dv::ConnectionState* state_of(World& w, Id machine, Id peer) {
    const Id end = machines::end_to(w, machine, peer);
    return end ? w.get<dv::ConnectionState>(end) : nullptr;
}

bool up(World& w, Id machine, Id peer) {
    const dv::ConnectionState* state = state_of(w, machine, peer);
    return state && state->status == dv::ConnectionStatus::Up;
}

bool lists(const dv::Addresses* addresses, const std::string& text) {
    if (!addresses) return false;
    for (uint8_t i = 0; i < addresses->count; ++i)
        if (machines::format(addresses->list[i]) == text) return true;
    return false;
}

// Joins the machine and waits for both ends of its star connection to be up, each in its own machine's world.
Id join(Forest& forest, Machine& m) {
    Id element;
    const bool joined = wait_until(
        [&] {
            forest.step();
            element = forest.element(m);
            return element && up(*m.world, element, kMainMachine) && up(*forest.main.world, kMainMachine, element);
        },
        kJoinMs);
    REQUIRE(joined);
    return element;
}

#if defined(__linux__)
// Moves the calling thread into a named network namespace while it lives, so a stack made meanwhile has its sockets and its thread there.
class InNamespace {
public:
    explicit InNamespace(const std::string& name) {
        home_ = ::open("/proc/thread-self/ns/net", O_RDONLY | O_CLOEXEC);
        const int target = ::open(("/run/netns/" + name).c_str(), O_RDONLY | O_CLOEXEC);
        REQUIRE(home_ >= 0);
        REQUIRE(target >= 0);
        REQUIRE(::setns(target, CLONE_NEWNET) == 0);
        ::close(target);
    }
    ~InNamespace() {
        ::setns(home_, CLONE_NEWNET);
        ::close(home_);
    }
    InNamespace(const InNamespace&) = delete;
    InNamespace& operator=(const InNamespace&) = delete;

private:
    int home_ = -1;
};
#endif

} // namespace

TEST_CASE("network: a machine that dials the main node is paired, both ends of its star connection come up, and it finds its element and number") {
    Machine main = main_node("n3-main");
    Machine x = joining("n3-x", dv::MachineKind::IPad, main);
    Forest forest{main, {&x}};
    const Id element = join(forest, x);

    World& w = *main.world;
    CHECK(element == Id(1, 1));
    CHECK(w.has<dv::IPad>(element));
    REQUIRE(w.get<dv::Version>(element));
    CHECK(std::string(w.get<dv::Version>(element)->commit) == "n3-x-commit");
    CHECK(std::string(w.get<dv::Version>(kMainMachine)->commit) == "main-commit");
    CHECK(w.has<dv::MainNode>(kMainMachine));
    CHECK(x.network->machine() == element);
    CHECK(x.world->device() == 1);
    CHECK(lists(w.get<dv::Addresses>(kMainMachine), address_of(*main.stack)));

    const dv::Connection* star = x.world->get<dv::Connection>(machines::end_to(*x.world, element, kMainMachine));
    REQUIRE(star);
    CHECK(star->dials == 1);
    CHECK(wait_until(
        [&] {
            forest.step();
            return machines::format(state_of(w, kMainMachine, element)->peer) == address_of(*x.stack) &&
                   machines::format(state_of(*x.world, element, kMainMachine)->peer) == address_of(*main.stack) &&
                   lists(w.get<dv::Addresses>(element), address_of(*x.stack));
        },
        kJoinMs));
    CHECK(machines::format(state_of(w, kMainMachine, element)->peer) == address_of(*x.stack));
    CHECK(machines::format(state_of(*x.world, element, kMainMachine)->peer) == address_of(*main.stack));

    // The same key, on a machine that starts again without its tree, gets the same element.
    forest.machines.clear();
    x.stop();
    Machine again = joining("n3-x", dv::MachineKind::IPad, main);
    forest.machines.push_back(&again);
    CHECK(join(forest, again) == element);
    size_t paired = 0;
    w.query<const dv::MachineKey>().each([&](Id, const dv::MachineKey&) { ++paired; });
    CHECK(paired == 2);
}

TEST_CASE("network: connect gives two machines a direct connection that traffic routes over, and deleting one end closes it on both sides") {
    Machine main = main_node("n3-main");
    Machine x = joining("n3-x", dv::MachineKind::Node, main);
    Machine y = joining("n3-y", dv::MachineKind::Node, main);
    Forest forest{main, {&x, &y}};
    const Id xe = join(forest, x);
    const Id ye = join(forest, y);

    const Id direct = machines::connect(*main.world, xe, ye);
    REQUIRE(direct);
    REQUIRE(wait_until(
        [&] {
            forest.step();
            return up(*x.world, xe, ye) && up(*y.world, ye, xe);
        },
        kJoinMs));
    const Id x_end = machines::end_to(*x.world, xe, ye);
    const Id y_end = machines::end_to(*y.world, ye, xe);
    CHECK(machines::route(*x.world, xe, ye) == x_end);
    CHECK(machines::route(*y.world, ye, xe) == y_end);
    const LinkId x_link = x.network->link_of(x_end);
    const LinkId y_link = y.network->link_of(y_end);
    REQUIRE(x.stack->link_stats(x_link));
    CHECK(x.stack->link_stats(x_link)->peer_path == address_of(*y.stack));
    CHECK(wait_until(
        [&] {
            forest.step();
            const dv::ConnectionState* state = state_of(*x.world, xe, ye);
            return machines::format(state->peer) == address_of(*y.stack) && state->rtt_us > 0;
        },
        kJoinMs));
    CHECK(machines::format(state_of(*x.world, xe, ye)->peer) == address_of(*y.stack));

    REQUIRE(main.world->destroy(direct));
    CHECK(wait_until(
        [&] {
            forest.step();
            return !machines::end_to(*main.world, ye, xe) && !x.stack->link_stats(x_link) && !y.stack->link_stats(y_link);
        },
        kJoinMs));
    CHECK(!machines::end_to(*x.world, xe, ye));
    CHECK(!machines::end_to(*y.world, ye, xe));
    CHECK(machines::route(*x.world, xe, ye) == machines::end_to(*x.world, xe, kMainMachine));
    CHECK(up(*x.world, xe, kMainMachine));
    CHECK(up(*y.world, ye, kMainMachine));
}

TEST_CASE("network: an end says why it is not up: one whose peer went away is down, then failed with the stack's reason, and one that waits for its peer says so") {
    Machine main = main_node("n3-main");
    Machine x = joining("n3-x", dv::MachineKind::Node, main, "127.0.0.1:0", kNetworkVersion, [](QuicConfig& config) {
        config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown);
        config.reconnect_min_ms = 500;
    });
    Machine y = joining("n3-y", dv::MachineKind::Node, main);
    Machine z = joining("n3-z", dv::MachineKind::Node, main);
    Forest forest{main, {&x, &y, &z}};
    const Id xe = join(forest, x);
    const Id ye = join(forest, y);
    const Id ze = join(forest, z);
    REQUIRE(machines::connect(*main.world, xe, ye));
    REQUIRE(wait_until(
        [&] {
            forest.step();
            return up(*x.world, xe, ye) && up(*y.world, ye, xe);
        },
        kJoinMs));

    // Y and Z stop without a word; X notices Y is gone when its idle time runs out.
    forest.machines = {&x};
    y.stop();
    z.stop();
    REQUIRE(machines::connect(*main.world, ze, xe));
    REQUIRE(wait_until(
        [&] {
            forest.step();
            return state_of(*x.world, xe, ze) != nullptr;
        },
        kJoinMs));
    CHECK(state_of(*x.world, xe, ze)->status == dv::ConnectionStatus::Connecting);

    // Linux hears the refusal; macOS reports no answer within the handshake time.
    std::string down;
    std::string reason;
    CHECK(wait_until(
        [&] {
            forest.step();
            const dv::ConnectionState* state = state_of(*x.world, xe, ye);
            if (state->status == dv::ConnectionStatus::Down) down = state->reason;
            reason = state->reason;
            return state->status == dv::ConnectionStatus::Failed;
        },
        kJoinMs));
    INFO(reason);
    CHECK(down == "the connection closed; reconnecting");
    CHECK(!reason.empty());
    CHECK(state_of(*main.world, xe, ye)->status == dv::ConnectionStatus::Failed);
    CHECK(machines::route(*x.world, xe, ye) == machines::end_to(*x.world, xe, kMainMachine));

    CHECK(wait_until(
        [&] {
            forest.step();
            return state_of(*x.world, xe, ze)->status == dv::ConnectionStatus::Failed;
        },
        kJoinMs));
    CHECK(std::string(state_of(*x.world, xe, ze)->reason) == "the peer has not connected; waiting for it");
    CHECK(up(*x.world, xe, kMainMachine));
}

TEST_CASE("network: a machine on another network version is turned away, and its link says why with both versions") {
    Machine main = main_node("n3-main");
    Machine x = joining("n3-x", dv::MachineKind::Node, main, "127.0.0.1:0", kNetworkVersion + 1);
    Forest forest{main, {&x}};
    const LinkId link = QuicStack::reach_link(main.stack->key(), true);
    std::string failure;
    CHECK(wait_until(
        [&] {
            forest.step();
            const auto stats = x.stack->link_stats(link);
            failure = stats ? stats->last_failure : std::string();
            return failure.find("version") != std::string::npos;
        },
        kJoinMs));
    INFO(failure);
    CHECK(failure.find("DaVinci network version " + std::to_string(kNetworkVersion) + ", commit main-commit") != std::string::npos);
    CHECK(failure.find("DaVinci network version " + std::to_string(kNetworkVersion + 1) + ", commit n3-x-commit") != std::string::npos);
    CHECK(!forest.element(x));
}

#if defined(__linux__)
// Run by tests/quic/nat.sh, as root, after it builds the namespaces: the main node on a public address, and two machines each behind a NAT that drops what it was not asked for.
TEST_CASE("network: two machines behind two NATs connect directly through holes they punch, with the addresses the main node sees them from" *
          doctest::skip(std::getenv("DV_N3_NAT") == nullptr)) {
    Machine main;
    Machine x;
    Machine y;
    {
        InNamespace there("n3-main");
        main = main_node("n3-main", "203.0.113.2:0");
    }
    {
        InNamespace there("n3-x");
        x = joining("n3-x", dv::MachineKind::Node, main, "0.0.0.0:0");
    }
    {
        InNamespace there("n3-y");
        y = joining("n3-y", dv::MachineKind::Node, main, "0.0.0.0:0");
    }
    Forest forest{main, {&x, &y}};
    const Id xe = join(forest, x);
    const Id ye = join(forest, y);
    const std::string x_port = address_of(*x.stack).substr(address_of(*x.stack).rfind(':') + 1);
    std::string x_outside;
    std::string y_outside;
    CHECK(wait_until(
        [&] {
            forest.step();
            x_outside = machines::format(state_of(*main.world, kMainMachine, xe)->peer);
            y_outside = machines::format(state_of(*main.world, kMainMachine, ye)->peer);
            return !x_outside.empty() && !y_outside.empty() && lists(main.world->get<dv::Addresses>(xe), "10.0.1.2:" + x_port);
        },
        kJoinMs));
    INFO("x is seen from " << x_outside << ", y from " << y_outside);
    CHECK(x_outside.rfind("198.51.100.2:", 0) == 0);
    CHECK(y_outside.rfind("192.0.2.2:", 0) == 0);

    REQUIRE(machines::connect(*main.world, xe, ye));
    const bool direct = wait_until(
        [&] {
            forest.step();
            return up(*x.world, xe, ye) && up(*y.world, ye, xe);
        },
        kJoinMs);
    const Id x_end = machines::end_to(*x.world, xe, ye);
    const auto stats = x_end ? x.stack->link_stats(x.network->link_of(x_end)) : std::nullopt;
    INFO("x's direct link: " << (stats ? stats->last_failure + " / " + stats->path_history : std::string("none")));
    REQUIRE(direct);
    CHECK(wait_until(
        [&] {
            forest.step();
            return machines::format(state_of(*x.world, xe, ye)->peer) == y_outside && machines::format(state_of(*y.world, ye, xe)->peer) == x_outside;
        },
        kJoinMs));
    CHECK(machines::format(state_of(*x.world, xe, ye)->peer) == y_outside);
    CHECK(machines::format(state_of(*y.world, ye, xe)->peer) == x_outside);
    CHECK(machines::route(*x.world, xe, ye) == x_end);
}
#endif

} // namespace quic_test
