// A machine whose app goes to the background and comes back: its stack pauses, and its tree and unsent changes live only in memory, as on an iPad.
#include <chrono>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

constexpr uint64_t kBoard = 0xA11CE;
const char* const kAnyPort = "127.0.0.1:0";

int64_t ms_since(std::chrono::steady_clock::time_point began) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
}

// A main node that saves its board, and how often it took and refused each element's changes, over all its starts.
struct SavedMain {
    explicit SavedMain(std::string board_folder) : folder(std::move(board_folder)) { open(kAnyPort); }
    ~SavedMain() { stop(); }

    World& world() { return *machine.world; }
    std::string address() const { return address_of(*machine.stack); }
    // The start before this one, if it still runs, ends once this one listens, so on any port the two have different ones.
    void open(const std::string& listen) {
        saver.reset();
        dv::save::Loaded loaded = dv::save::load(folder, [] { return test_world(dv::kNodeDevice); });
        REQUIRE_MESSAGE(loaded.error.empty(), loaded.error);
        Start options;
        options.listen = listen;
        options.sync.board = kBoard;
        options.world = std::move(loaded.world);
        machine = main_with_types(std::move(options));
        machine.sync->on_judged = [this](const dv::sync::Judged& j) { ++(j.why == dv::sync::Judged::Why::Taken ? took : refused)[j.id.v]; };
        saver = std::make_unique<dv::save::Saver>(world(), folder, kBoard);
    }
    void stop() {
        saver.reset();
        machine.stop();
    }

    std::string folder;
    Machine machine;
    std::unique_ptr<dv::save::Saver> saver;
    std::map<uint64_t, int> took, refused;
};

enum class Meanwhile { MainStays, MainRestarts, MainMoves };

// The machine changes its tree, pauses, changes it again and unpauses; both sides end with every change, and the main node took each of the machine's once.
void away_and_back(Meanwhile meanwhile) {
    ScratchDir dir;
    SavedMain main(dir.path + "/main");
    const std::string address = main.address();
    Machine pad = joining("n7-pad", dv::MachineKind::IPad, main.machine);
    World& p = *pad.world;
    int joins = 0;
    p.on<dv::BoardJoined>([&](World&, Id, const dv::BoardJoined&) { ++joins; });
    Forest forest{main.machine, {&pad}};
    const Id machine = join(forest, pad);
    const Id ink = make(p, machine, 1);
    const Id theirs = make(main.world(), machine, 2);
    REQUIRE(forest.until([&] { return note_of(main.world(), ink) == 1 && note_of(p, theirs) == 2 && pad.sync->outbox() == 0; }));
    main.took.clear();

    const Id before = make(p, machine, 3);
    p.step();
    const auto leaving = std::chrono::steady_clock::now();
    pad.stack->pause();
    const int64_t paused = ms_since(leaving);
    CHECK(pad.stack->local_addresses().empty());
    const auto passes = pad.stack->totals().loop_iterations;
    const Id during = make(p, machine, 4);
    p.set(ink, Note{5});
    for (int i = 0; i < 20; ++i) p.step();
    CHECK_FALSE(up(p, machine, kMainMachine));
    CHECK(pad.sync->outbox() > 0);

    if (meanwhile == Meanwhile::MainStays) {
        CHECK(wait_until(
            [&] {
                main.world().step();
                return !up(main.world(), kMainMachine, machine);
            },
            int(1000 * kSlowdown)));
    } else {
        if (meanwhile == Meanwhile::MainRestarts) main.stop();
        main.open(meanwhile == Meanwhile::MainRestarts ? address : kAnyPort);
    }
    main.world().set(theirs, Note{6});
    CHECK(pad.stack->totals().loop_iterations == passes);

    auto back = std::chrono::steady_clock::now();
    pad.stack->unpause();
    if (meanwhile == Meanwhile::MainMoves) {
        // The app opens again first, and finds the main node's new address a little later.
        forest.run(200);
        REQUIRE(main.address() != address);
        CHECK_FALSE(pad.network->set_main_endpoint(main.address()));
        CHECK_FALSE(pad.network->set_main_endpoint(main.address() + "#" + std::string(64, '0')));
        back = std::chrono::steady_clock::now();
        CHECK(pad.network->set_main_endpoint(main.address() + "#" + main.machine.stack->key()));
    }
    REQUIRE(forest.until([&] {
        return note_of(main.world(), before) == 3 && note_of(main.world(), during) == 4 && note_of(main.world(), ink) == 5 && note_of(p, theirs) == 6;
    }));
    const int64_t caught_up = ms_since(back);
    MESSAGE("pausing took " << paused << " ms; both sides had every change " << caught_up << " ms after the machine could dial again");
    CHECK(caught_up < 5000 * kSlowdown);
    forest.run(30);
    CHECK(joins == (meanwhile == Meanwhile::MainStays ? 1 : 2));
    for (Id id : {before, during, ink}) {
        CHECK(main.took[id.v] == 1);
        CHECK(main.refused[id.v] == 0);
    }
    CHECK(note_of(p, before) == 3);
    CHECK(note_of(p, during) == 4);
    CHECK(note_of(p, ink) == 5);
    CHECK(note_of(main.world(), theirs) == 6);
    CHECK(pad.sync->repairs() == 0);
    CHECK(main.machine.sync->repairs() == 0);
}

TEST_CASE("sync: a machine changes its tree, pauses, changes it again and unpauses: the main node has each change once, after no more than a short drop") {
    away_and_back(Meanwhile::MainStays);
}

TEST_CASE("sync: a machine pauses between two changes and the main node starts again from its save meanwhile: it has each change once") { away_and_back(Meanwhile::MainRestarts); }

TEST_CASE("sync: a machine pauses between two changes and the main node is back at another address, which the machine takes for the same key only: it has each change once") {
    away_and_back(Meanwhile::MainMoves);
}

TEST_CASE("sync: a machine that only dials, as the app does, goes away twice in a row, each time between two changes: the main node has each change once") {
    ScratchDir dir;
    SavedMain main(dir.path + "/main");
    Start options;
    options.tune = [](QuicConfig& config) { config.listen.clear(); };
    Machine pad = joining("n7-pad", dv::MachineKind::IPad, main.machine, std::move(options));
    World& p = *pad.world;
    Forest forest{main.machine, {&pad}};
    const Id machine = join(forest, pad);
    std::vector<Id> made;
    const auto change = [&] { made.push_back(make(p, machine, int32_t(made.size()))); };
    for (int round = 0; round < 2; ++round) {
        CAPTURE(round);
        change();
        p.step();
        pad.stack->pause();
        change();
        for (int i = 0; i < 20; ++i) p.step();
        CHECK_FALSE(up(p, machine, kMainMachine));
        pad.stack->unpause();
        REQUIRE(forest.until([&] { return note_of(main.world(), made.back()) == int32_t(made.size()) - 1; }));
    }
    forest.run(30);
    for (size_t i = 0; i < made.size(); ++i) {
        CAPTURE(i);
        CHECK(note_of(main.world(), made[i]) == int32_t(i));
        CHECK(main.took[made[i].v] == 1);
        CHECK(main.refused[made[i].v] == 0);
    }
}

TEST_CASE("sync: a machine that changes something in every step hears when the main node has saved what it had changed by then") {
    Two t;
    World& xw = t.xw();
    const Id counted = make(xw, t.xe, 0);
    REQUIRE(t.forest.until([&] { return note_of(t.w(), counted) == 0 && t.x.sync->outbox() == 0; }));
    xw.system("count", [counted](World& w) { w.set(counted, Note{note_of(w, counted) + 1}); });
    const Id last = make(xw, t.xe, 7);
    const uint64_t left = xw.step_number();
    CHECK_FALSE(t.x.sync->saved_through(left));
    // The main node takes all of it, but has saved none.
    t.w().set_durable_step(0);
    REQUIRE(t.forest.until([&] { return note_of(t.w(), last) == 7; }));
    t.forest.run(30);
    CHECK_FALSE(t.x.sync->saved_through(left));
    t.w().set_durable_step(t.w().step_number());
    CHECK(t.forest.until([&] { return t.x.sync->saved_through(left); }));
    CHECK(t.x.sync->outbox() > 0);
}

TEST_CASE("network: a machine paused before it ever reached its main node joins once it is back and the main node can be reached") {
    Machine main = main_with_types();
    UdpRelay relay(address_of(*main.stack));
    relay.block(true);
    Start options;
    options.main_address = relay.address();
    Machine pad = joining("n7-pad", dv::MachineKind::IPad, main, std::move(options));
    Forest forest{main, {&pad}};
    forest.run(50);
    pad.stack->pause();
    pad.stack->pause();
    CHECK(pad.stack->local_addresses().empty());
    LinkStatus status;
    CHECK(pad.stack->poll_status(std::span<LinkStatus>(&status, 1)) == 0);
    relay.block(false);
    pad.stack->unpause();
    pad.stack->unpause();
    const auto back = std::chrono::steady_clock::now();
    join(forest, pad);
    const int64_t joined = ms_since(back);
    MESSAGE("it joined " << joined << " ms after it was back");
    CHECK(joined < 2000 * kSlowdown);
}

TEST_CASE("quic: a stack that stops or pauses before its last record has gone out still tells its peer at once") {
    for (const bool pauses : {true, false}) {
        CAPTURE(pauses);
        // The test runs the client's loop itself, so the record is still waiting when it stops.
        Pair pair({}, [](QuicConfig& config) { config.own_thread = false; });
        const std::vector<std::byte> endpoint = bytes_of(address_of(*pair.server));
        REQUIRE(pair.client->apply(LinkIntent{LinkIntentKind::Open, Pair::kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
        REQUIRE(pair.wait(
            [&] {
                pair.client->step(std::chrono::microseconds(1000));
                return pair.client_side->ups == 1 && pair.server_side->ups == 1;
            },
            15000));
        const Record record = data_record(1, 1, 1000);
        REQUIRE(pair.client->send(Pair::kLink, std::span<const Record>(&record, 1)).code == SendCode::Accepted);
        if (pauses) pair.client->pause();
        else pair.client.reset();
        CHECK(wait_until(
            [&] {
                pair.server_side->pump();
                return pair.server_side->downs == 1;
            },
            int(1000 * kSlowdown)));
    }
}

TEST_CASE("quic: a stack that cannot unpause because another program has one of its ports says so, and comes back with the next unpause") {
    const std::vector<std::string> ports = QuicStack(make_config(make_identity("other"), {kAnyPort, kAnyPort})).local_addresses();
    Pair pair({}, [&](QuicConfig& config) { config.listen = ports; });
    pair.connect();
    pair.client->pause();
    {
        const QuicStack other(make_config(make_identity("other"), {ports.back()}));
        REQUIRE(other.error().empty());
        pair.client->unpause();
        CHECK(pair.client->error().find("cannot listen on " + ports.back()) == 0);
    }
    pair.client->unpause();
    CHECK(pair.client->error().empty());
    CHECK(pair.wait([&] { return pair.client_side->ups == 2 && pair.server_side->ups == 2; }, 15000));
}

} // namespace
} // namespace quic_test
