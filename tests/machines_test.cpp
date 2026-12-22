// Machines and connection ends as elements: the pairing system, connect, deleting an end, the ends following their peers, and the route.
#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include "davinci/lib/interact.hpp"
#include "davinci/lib/machines.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

MachineArrived arrival(uint8_t seed, MachineKind kind, const std::string& commit) {
    MachineArrived a;
    for (size_t i = 0; i < sizeof(a.key); ++i) a.key[i] = uint8_t(seed + i);
    a.kind = kind;
    std::memcpy(a.commit, commit.data(), std::min(commit.size(), sizeof(a.commit)));
    return a;
}

NetAddress address(const std::string& text) {
    const auto parsed = machines::parse(text);
    REQUIRE(parsed);
    return *parsed;
}

Addresses addresses(std::initializer_list<const char*> list) {
    Addresses a;
    for (const char* text : list) a.list[a.count++] = address(text);
    return a;
}

std::vector<std::string> endpoints_of(World& w, Id end) {
    const Connection* c = w.get<Connection>(end);
    REQUIRE(c);
    return machines::endpoints(*c);
}

// The main node's world as its network makes it: its machine element with its key and addresses, and the pairing system installed.
struct Main {
    std::unique_ptr<World> w = test_world(kNodeDevice);
    Main() {
        register_framework(*w);
        REQUIRE(w->create_with_id(kMainMachine));
        w->add<MainNode>(kMainMachine);
        MachineKey key;
        std::memset(key.sha256, 0xAA, sizeof(key.sha256));
        w->set(kMainMachine, key);
        w->set(kMainMachine, addresses({"192.0.2.1:4433"}));
        machines::install(*w);
    }
    Id join(uint8_t seed, MachineKind kind = MachineKind::Node, const std::string& commit = "c0ffee") {
        w->emit(kMainMachine, arrival(seed, kind, commit));
        w->step();
        return machines::find(*w, std::span<const uint8_t, 32>(arrival(seed, kind, commit).key, 32));
    }
};

} // namespace

TEST_CASE("machines: pairing gives a new key the next device number, its kind, key and commit, and both ends of its star connection") {
    Main m;
    World& w = *m.w;
    const Id ipad = m.join(1, MachineKind::IPad, "1234abcd");
    CHECK(ipad == Id(1, 1));
    CHECK(!w.parent(ipad));
    CHECK(w.has<IPad>(ipad));
    CHECK(!w.has<Node>(ipad));
    REQUIRE(w.get<MachineKey>(ipad));
    CHECK(std::memcmp(w.get<MachineKey>(ipad)->sha256, arrival(1, MachineKind::IPad, "").key, 32) == 0);
    REQUIRE(w.get<Version>(ipad));
    CHECK(std::string(w.get<Version>(ipad)->commit) == "1234abcd");

    const Id main_end = machines::end_to(w, kMainMachine, ipad);
    const Id ipad_end = machines::end_to(w, ipad, kMainMachine);
    REQUIRE(main_end);
    REQUIRE(ipad_end);
    CHECK(w.parent(main_end) == kMainMachine);
    CHECK(w.parent(ipad_end) == ipad);
    CHECK(machines::partner(w, main_end) == ipad_end);
    CHECK(machines::partner(w, ipad_end) == main_end);
    const Connection* to_main = w.get<Connection>(ipad_end);
    CHECK(to_main->dials == 1);
    CHECK(to_main->key[0] == 0xAA);
    CHECK(endpoints_of(w, ipad_end) == std::vector<std::string>{"192.0.2.1:4433"});
    const Connection* to_ipad = w.get<Connection>(main_end);
    CHECK(to_ipad->dials == 0);
    CHECK(std::memcmp(to_ipad->key, arrival(1, MachineKind::IPad, "").key, 32) == 0);

    const Id node = m.join(2, MachineKind::Node);
    CHECK(node == Id(2, 1));
    CHECK(w.has<Node>(node));
    CHECK(!w.has<IPad>(node));
    CHECK(!w.has<MainNode>(node));
    CHECK(w.has<MainNode>(kMainMachine));
}

TEST_CASE("machines: pairing an iPad makes its board element once, a child of its machine element with Inkable and Placement; a node gets none") {
    Main m;
    World& w = *m.w;
    const auto boards = [&](Id machine) {
        std::vector<Id> out;
        for (Handle kid : w.kids(machine))
            if (w.has<input::Inkable>(kid.id) && w.has<Placement>(kid.id)) out.push_back(kid.id);
        return out;
    };
    const Id ipad = m.join(1, MachineKind::IPad);
    REQUIRE(boards(ipad).size() == 1);
    const Id board = boards(ipad).front();
    CHECK(!w.has<Root>(board));
    CHECK(m.join(1, MachineKind::IPad) == ipad);
    CHECK(boards(ipad) == std::vector<Id>{board});
    // Code may stop drawing on the board; the element stays the iPad's board.
    w.remove<input::Inkable>(board);
    CHECK(m.join(1, MachineKind::IPad) == ipad);
    CHECK(boards(ipad).empty());
    CHECK(boards(m.join(2, MachineKind::Node)).empty());
}

TEST_CASE("machines: a key seen before gets its old element back, with its commit and kind brought up to date and no second star connection") {
    Main m;
    World& w = *m.w;
    const Id first = m.join(7, MachineKind::Node, "aaaa");
    const Id again = m.join(7, MachineKind::IPad, "bbbb");
    CHECK(again == first);
    CHECK(std::string(w.get<Version>(first)->commit) == "bbbb");
    CHECK(w.has<IPad>(first));
    CHECK(!w.has<Node>(first));
    size_t ends = 0;
    w.query<const Connection>().each([&](Id, const Connection&) { ++ends; });
    CHECK(ends == 2);
    CHECK(m.join(8) == Id(2, 1));
}

TEST_CASE("machines: the next device number skips one already in use and follows the store's count") {
    Main m;
    World& w = *m.w;
    w.store().next_device = 5;
    REQUIRE(w.create_with_id(Id(5, 1)));
    CHECK(m.join(1) == Id(6, 1));
    CHECK(w.store().next_device == 7);
    CHECK(m.join(2) == Id(7, 1));
}

TEST_CASE("machines: the pairing system is the main node's to replace") {
    Main m;
    World& w = *m.w;
    w.remove_observer("dv.pairing");
    CHECK(!m.join(1));
    w.on<MachineArrived>("dv.pairing", [](World& world, Id, const MachineArrived& a) {
        if (a.kind == MachineKind::Node) machines::pair(world, a);
    });
    CHECK(!m.join(2, MachineKind::IPad));
    CHECK(m.join(3, MachineKind::Node));
}

TEST_CASE("machines: connect fills each end from its peer's addresses and the address the main node sees the peer from, the first machine dialing") {
    Main m;
    World& w = *m.w;
    const Id x = m.join(1);
    const Id y = m.join(2);
    w.set(x, addresses({"10.0.1.2:5000", "[2001:db8::2]:5000"}));
    w.set(y, addresses({"10.0.2.2:6000"}));
    ConnectionState seen;
    seen.status = ConnectionStatus::Up;
    seen.peer = address("198.51.100.2:41000");
    w.set(machines::end_to(w, kMainMachine, x), seen);
    seen.peer = address("192.0.2.2:42000");
    w.set(machines::end_to(w, kMainMachine, y), seen);

    const Id x_end = machines::connect(w, x, y);
    REQUIRE(x_end);
    const Id y_end = machines::end_to(w, y, x);
    REQUIRE(y_end);
    CHECK(w.parent(x_end) == x);
    CHECK(w.get<Connection>(x_end)->peer == y);
    CHECK(w.get<Connection>(x_end)->dials == 1);
    CHECK(w.get<Connection>(y_end)->dials == 0);
    CHECK(std::memcmp(w.get<Connection>(x_end)->key, w.get<MachineKey>(y)->sha256, 32) == 0);
    CHECK(endpoints_of(w, x_end) == std::vector<std::string>{"192.0.2.2:42000", "10.0.2.2:6000"});
    CHECK(endpoints_of(w, y_end) == std::vector<std::string>{"198.51.100.2:41000", "10.0.1.2:5000", "[2001:db8::2]:5000"});

    CHECK(machines::connect(w, x, y) == x_end);
    CHECK(machines::connect(w, y, x) == y_end);
    CHECK(!machines::connect(w, x, x));
    CHECK(!machines::connect(w, x, kMainMachine));

    w.set(y, addresses({"10.0.2.9:6001"}));
    w.step();
    CHECK(endpoints_of(w, x_end) == std::vector<std::string>{"192.0.2.2:42000", "10.0.2.9:6001"});
}

TEST_CASE("machines: deleting either end of a connection deletes the other, and deleting a machine deletes the ends that lead to it") {
    Main m;
    World& w = *m.w;
    const Id x = m.join(1);
    const Id y = m.join(2);
    Id x_end = machines::connect(w, x, y);
    REQUIRE(x_end);
    REQUIRE(w.destroy(x_end));
    w.step();
    CHECK(!machines::end_to(w, y, x));

    x_end = machines::connect(w, x, y);
    REQUIRE(x_end);
    REQUIRE(w.destroy(machines::end_to(w, y, x)));
    w.step();
    CHECK(!w.alive(x_end));

    x_end = machines::connect(w, x, y);
    machines::disconnect(w, x, y);
    w.step();
    CHECK(!machines::end_to(w, x, y));
    CHECK(!machines::end_to(w, y, x));

    x_end = machines::connect(w, x, y);
    REQUIRE(w.destroy(y));
    w.step();
    CHECK(!w.alive(x_end));
    CHECK(!machines::end_to(w, kMainMachine, y));
    CHECK(machines::end_to(w, kMainMachine, x));
    size_t ends = 0;
    w.query<const Connection>().each([&](Id, const Connection&) { ++ends; });
    CHECK(ends == 2);
}

TEST_CASE("machines: traffic takes the direct end while it is up, and the end to the main node otherwise") {
    Main m;
    World& w = *m.w;
    const Id x = m.join(1);
    const Id y = m.join(2);
    const Id star = machines::end_to(w, x, kMainMachine);
    CHECK(machines::route(w, x, y) == star);
    const Id direct = machines::connect(w, x, y);
    CHECK(machines::route(w, x, y) == star);
    ConnectionState state;
    state.status = ConnectionStatus::Up;
    w.set(direct, state);
    CHECK(machines::route(w, x, y) == direct);
    state.status = ConnectionStatus::Failed;
    w.set(direct, state);
    CHECK(machines::route(w, x, y) == star);
    CHECK(machines::route(w, kMainMachine, y) == machines::end_to(w, kMainMachine, y));
    CHECK(machines::route(w, x, kMainMachine) == star);
    CHECK(machines::machine_of(w, direct) == x);
}

TEST_CASE("machines: addresses read and write as text") {
    CHECK(machines::format(address("1.2.3.4:5")) == "1.2.3.4:5");
    CHECK(machines::format(address("[2001:db8::1]:443")) == "[2001:db8::1]:443");
    CHECK(machines::format(address("[::ffff:10.0.0.1]:9")) == "10.0.0.1:9");
    CHECK(machines::format(NetAddress{}).empty());
    CHECK(!machines::parse("1.2.3.4"));
    CHECK(!machines::parse("1.2.3.4:0"));
    CHECK(!machines::parse("1.2.3.4:70000"));
    CHECK(!machines::parse("host.example:80"));
    CHECK(!machines::parse("[::1]"));
}
