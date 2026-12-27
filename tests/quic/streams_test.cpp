// Streams between machines on real stacks: the wiring in two to four worlds stepped in turn, and the records that never go through a step.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/streams.hpp"
#include "forest.hpp"

namespace streams_test {
struct Mark {
    uint32_t number = 0;
};
} // namespace streams_test

DV_FIELDS(streams_test::Mark, number)

namespace quic_test {
namespace {

using dv::Id;
using dv::kMainMachine;
using dv::StreamEnd;
using dv::StreamSink;
using dv::StreamSource;
using dv::StreamState;
using dv::World;
using dv::streams::Consumer;
using dv::streams::Producer;
using dv::streams::Streams;
using streams_test::Mark;
using StreamRecord = dv::streams::Record;
using std::chrono::milliseconds;

constexpr StreamSource kOrdered{DeliveryRule::Ordered};
constexpr StreamSource kNewest{DeliveryRule::LatestOnly};
constexpr auto kPatience = milliseconds(int(5000 * kSlowdown));
// How long nothing may come before a test takes it that nothing will.
constexpr auto kQuiet = milliseconds(int(300 * kSlowdown));

// Bytes that say all through which record they are.
BufferHandle filled(uint64_t mark, size_t size) {
    auto words = std::make_shared<std::vector<uint64_t>>((size + 7) / 8, mark);
    const std::span<const std::byte> view(reinterpret_cast<const std::byte*>(words->data()), size);
    return std::make_shared<const Buffer>(std::move(words), view);
}

bool is_filled(const BufferHandle& bytes, uint64_t mark, size_t size) {
    return bytes && bytes->size() == size && std::ranges::equal(bytes->bytes(), filled(mark, size)->bytes());
}

StreamRecord record(uint64_t mark, size_t size, bool begins = true, bool needed = false) { return {filled(mark, size), mark, begins, needed}; }

// A machine with the library, its wires and its streams.
struct Party {
    explicit Party(Machine started) : machine(std::move(started)) { library.open(); }
    World& world() { return *machine.world; }

    Machine machine;
    dv::board::Library library{*machine.world};
    dv::wires::Wires wires{*machine.world, *machine.network};
    Streams streams{*machine.world, *machine.network};
};

// The queues DaVinci's own machines have, in which a record of a megabyte fits.
void shipped_limits(QuicConfig& config) { config.limits = default_limits(); }

// The main node and a few iPads, the first behind the relay when the test cuts its link or has it slow, which it then is from the start.
struct Rig {
    explicit Rig(int count, bool relayed = false, std::size_t bytes_per_second = 0) : relay(relayed ? std::make_unique<UdpRelay>(address_of(*main.machine.stack)) : nullptr) {
        if (relay) relay->limit(bytes_per_second);
        for (int i = 0; i < count; ++i) {
            pads.push_back(dialing(i));
            forest.machines.push_back(&pads.back()->machine);
            machines.push_back(join(forest, pads.back()->machine));
        }
    }

    static Party started() {
        Start start;
        start.tune = shipped_limits;
        return Party(main_node("streams-main", std::move(start)));
    }

    std::unique_ptr<Party> dialing(int pad) {
        Start start;
        start.tune = shipped_limits;
        if (relay && pad == 0) start.main_address = relay->address();
        return std::make_unique<Party>(joining("streams-pad" + std::to_string(pad), dv::MachineKind::IPad, main.machine, std::move(start)));
    }
    // The iPad's app stops and starts again, with nothing it held before.
    void restart(int pad) {
        std::unique_ptr<Party>& party = pads[size_t(pad)];
        std::erase(forest.machines, &party->machine);
        party.reset();
        party = dialing(pad);
        forest.machines.push_back(&party->machine);
        CHECK(join(forest, party->machine) == machines[size_t(pad)]);
    }

    World& w() { return main.world(); }
    // A stream's entity in the tree of an iPad, or in the main node's own.
    Id stream(StreamSource source, int pad = -1) {
        const Id id = w().create(pad < 0 ? main.library.root() : dv::machines::board_of(w(), machines[size_t(pad)]));
        w().set(id, source);
        return id;
    }
    // An entity on an iPad's board whose marks go to that iPad, which knows them before the first one is raised.
    Id marked(int pad) {
        const Id id = w().create(dv::machines::board_of(w(), machines[size_t(pad)]));
        w().type<Mark>();
        w().set(id, dv::SendTo<Mark>{machines[size_t(pad)]});
        World& pw = pads[size_t(pad)]->world();
        REQUIRE(forest.until([&] { return pw.has<dv::SendTo<Mark>>(id) && pw.store().find_type(dv::Reflect<Mark>::name) != dv::kNoType; }));
        return id;
    }
    // An entity on an iPad's board that shows the stream.
    Id shown(int pad, Id stream) {
        const Id id = w().create(dv::machines::board_of(w(), machines[size_t(pad)]));
        w().set(id, StreamSink{stream});
        return id;
    }
    // The child of a stream's entity for the machine its records go to.
    Id end_of(World& world, Id stream, Id machine) {
        if (!world.alive(stream)) return {};
        for (dv::Handle kid : world.kids(stream)) {
            const StreamEnd* end = world.get<StreamEnd>(kid);
            if (end && end->machine == machine) return kid.id;
        }
        return {};
    }
    // Steps until both machines have their half, and a little more so that each has set up its network.
    void wire(World& from, Id stream, World& to, Id to_machine, Id sink) {
        REQUIRE(forest.until([&] { return end_of(from, stream, to_machine) && to.has<StreamEnd>(sink); }));
        forest.run(int(10 * kSlowdown));
    }
    void wire(Id stream, int pad, Id sink) { wire(w(), stream, pads[size_t(pad)]->world(), machines[size_t(pad)], sink); }

    Party main = started();
    std::unique_ptr<UdpRelay> relay;
    std::vector<std::unique_ptr<Party>> pads;
    Forest forest{main.machine, {}};
    std::vector<Id> machines;
};

// Puts it as soon as there's room.
bool put(Producer& producer, const StreamRecord& one) {
    return wait_until([&] { return producer.put(one); }, int(kPatience.count()));
}

// That many records, and any that comes after them within a while.
std::vector<StreamRecord> take(Consumer& consumer, size_t count) {
    std::vector<StreamRecord> records;
    while (std::optional<StreamRecord> one = consumer.next(records.size() < count ? kPatience : kQuiet)) records.push_back(std::move(*one));
    return records;
}

std::vector<uint64_t> times_of(const std::vector<StreamRecord>& records) {
    std::vector<uint64_t> times;
    for (const StreamRecord& r : records) times.push_back(r.time);
    return times;
}

std::vector<uint64_t> counting(uint64_t first, uint64_t last) {
    std::vector<uint64_t> values;
    for (uint64_t i = first; i <= last; ++i) values.push_back(i);
    return values;
}

double median(std::vector<double> values) {
    if (values.empty()) return 1e9;
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

double ms_since(std::uint64_t began_ns) { return double(now_ns() - began_ns) / 1e6; }

// How a link is doing, for a test that fails.
std::string health(const Party& party, LinkId link) {
    const auto s = party.machine.stack->link_stats(link);
    if (!s) return "no link";
    return s->state + "; connections " + std::to_string(s->connections) + ", held " + std::to_string(s->held_records) + ", round trip " + std::to_string(s->rtt_us) + " us, window " +
           std::to_string(s->cwin_bytes) + ", in flight " + std::to_string(s->in_flight_bytes) + ", packets " + std::to_string(s->packets_sent) + " of which lost " +
           std::to_string(s->lost_packets) + "; " + s->last_failure + "; " + s->last_close;
}

TEST_CASE("stream: one source feeds two iPads, each machine has its half in its own tree, and every record arrives there once and in order") {
    Rig r(2);
    const Id stream = r.stream(kOrdered);
    const Id sinks[] = {r.shown(0, stream), r.shown(1, stream)};
    Consumer consumers[] = {r.pads[0]->streams.consumer(sinks[0]), r.pads[1]->streams.consumer(sinks[1])};
    Producer producer = r.main.streams.producer(stream);
    for (int pad : {0, 1}) {
        r.wire(stream, pad, sinks[pad]);
        CHECK(r.pads[size_t(pad)]->world().get<StreamEnd>(sinks[pad])->machine == kMainMachine);
        CHECK(!r.pads[size_t(pad)]->world().alive(stream));
        CHECK(r.w().kids(stream).size() == 2);
    }
    std::vector<StreamRecord> got[2];
    for (uint64_t i = 1; i <= 300; ++i) {
        REQUIRE(put(producer, record(i, 100 * i)));
        for (int pad : {0, 1})
            while (std::optional<StreamRecord> one = consumers[pad].next()) got[pad].push_back(std::move(*one));
    }
    for (int pad : {0, 1}) {
        for (StreamRecord& one : take(consumers[pad], 300 - got[pad].size())) got[pad].push_back(std::move(one));
        CHECK(times_of(got[pad]) == counting(1, 300));
        for (const StreamRecord& one : got[pad]) {
            CHECK(one.number == one.time);
            CHECK(is_filled(one.bytes, one.time, 100 * one.time));
        }
    }
}

TEST_CASE("stream: records go from thread to thread while no machine steps") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    const uint64_t steps[] = {r.w().step_number(), r.pads[0]->world().step_number()};
    std::vector<double> took;
    for (uint64_t i = 1; i <= 200; ++i) {
        const std::uint64_t began = now_ns();
        REQUIRE(producer.put(record(i, 50000)));
        const std::optional<StreamRecord> got = consumer.next(kPatience);
        REQUIRE(got);
        took.push_back(ms_since(began));
        CHECK(got->time == i);
    }
    CHECK(r.w().step_number() == steps[0]);
    CHECK(r.pads[0]->world().step_number() == steps[1]);
    const double copied = double(r.main.streams.copied_bytes() + r.pads[0]->streams.copied_bytes()) / 200;
    std::printf("stream: a record of 50,000 bytes takes %.3f ms from put to take (median of 200), and %.0f of its bytes are copied besides the packets' own\n", median(took), copied);
    CHECK(copied < 52000);
}

TEST_CASE("stream: behind a slow link older records are dropped, those on their way arrive, and events and state don't wait for them") {
    // Each record takes 200 ms on this link, and a new one comes every 10 ms.
    constexpr size_t kBytes = 400000, kBytesPerSecond = 2000000;
    constexpr double kRecordMs = 200;
    // The main node steps 60 times a second, as it does in use; the iPad looks every millisecond.
    constexpr std::uint64_t kStepNs = 16666667;
    Rig r(1, true, kBytesPerSecond);
    const Id stream = r.stream(kNewest);
    const Id sink = r.shown(0, stream);
    const Id entity = r.marked(0);
    World& pw = r.pads[0]->world();
    // What the link itself takes there and back, and what events and state wait beyond that.
    std::vector<double> events_ms, state_ms, link_ms, events_wait_ms, state_wait_ms;
    std::uint64_t raised_ns = 0;
    uint32_t raised = 0;
    pw.on<Mark>([&](World&, Id, const Mark& mark) {
        if (mark.number == raised) events_ms.push_back(ms_since(raised_ns));
    });
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);

    const LinkId link = r.main.machine.network->link_of(dv::machines::end_to(r.w(), kMainMachine, r.machines[0]));
    std::vector<StreamRecord> got;
    uint64_t made = 0;
    for (int turn = 0; turn < 40; ++turn) {
        ++raised;
        raised_ns = now_ns();
        r.w().emit(entity, Mark{raised});
        r.w().set(entity, dv::Placement{{double(raised), 0, 0}});
        bool state_there = false;
        const std::uint64_t until = raised_ns + std::uint64_t(50e6 * kSlowdown);
        std::uint64_t next_put = raised_ns, next_step = raised_ns;
        while (now_ns() < until || events_ms.size() < size_t(raised) || !state_there) {
            INFO("turn " << turn << ", events " << events_ms.size() << ", state " << state_there << ", records " << got.size() << "; main: " << health(r.main, link)
                         << "; iPad: " << health(*r.pads[0], r.pads[0]->machine.network->main_link()));
            REQUIRE(ms_since(raised_ns) < double(kPatience.count()));
            if (now_ns() >= next_put) {
                ++made;
                CHECK(producer.put(record(made, kBytes)));
                next_put += 10000000;
            }
            if (now_ns() >= next_step) {
                r.w().step();
                next_step += kStepNs;
            }
            pw.step();
            const dv::Placement* at = pw.get<dv::Placement>(entity);
            if (!state_there && at && at->pos.x == double(raised)) {
                state_there = true;
                state_ms.push_back(ms_since(raised_ns));
            }
            while (std::optional<StreamRecord> one = consumer.next()) got.push_back(std::move(*one));
            std::this_thread::sleep_for(milliseconds(1));
        }
        link_ms.push_back(double(r.main.machine.stack->link_stats(link)->rtt_us) / 1000);
        events_wait_ms.push_back(events_ms.back() - link_ms.back());
        state_wait_ms.push_back(state_ms.back() - link_ms.back());
    }
    const size_t got_meanwhile = got.size();
    while (got.empty() || got.back().number < made) {
        std::optional<StreamRecord> one = consumer.next(kPatience);
        REQUIRE(one);
        got.push_back(std::move(*one));
    }
    CHECK(got_meanwhile >= 3);
    CHECK(got.size() < made / 2);
    for (size_t i = 0; i < got.size(); ++i) {
        CHECK(is_filled(got[i].bytes, got[i].number, kBytes));
        if (i) CHECK(got[i].number > got[i - 1].number);
    }
    std::printf("stream: of %llu records of 400 kB on a link of 2 MB/s %zu arrived; events took %.1f ms and state %.1f ms, where the link takes %.1f ms there and back (medians)\n",
                (unsigned long long)made, got.size(), median(events_ms), median(state_ms), median(link_ms));
    CHECK(median(events_wait_ms) < kRecordMs / 8 * kSlowdown);
    CHECK(median(state_wait_ms) < kRecordMs / 8 * kSlowdown);
    REQUIRE(r.forest.until([&] {
        const StreamState* state = r.w().get<StreamState>(r.end_of(r.w(), stream, r.machines[0]));
        return state && state->newest == made && state->dropped + got.size() == made;
    }));
}

TEST_CASE("stream: a record that later ones need is not dropped, one that nothing needs is, and one that begins replaces all before it") {
    Rig r(1, true);
    const Id stream = r.stream(kNewest);
    const Id sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    constexpr size_t kBytes = 600000;
    r.relay->block(true);
    for (const StreamRecord& one : {record(1, kBytes, true, true), record(2, kBytes, false, true), record(3, kBytes, false), record(4, 100, false, true),
                                    record(5, kBytes, false), record(6, kBytes, false)})
        CHECK(producer.put(one));
    r.relay->block(false);
    CHECK(times_of(take(consumer, 4)) == std::vector<uint64_t>{1, 2, 4, 6});

    r.relay->block(true);
    CHECK(producer.put(record(7, kBytes, false, true)));
    REQUIRE(wait_until([&] { return producer.ready(); }, int(kPatience.count())));
    for (const StreamRecord& one : {record(8, kBytes, false, true), record(9, kBytes, false, true), record(10, kBytes, true, true), record(11, 100, false)})
        CHECK(producer.put(one));
    CHECK(!producer.ready());
    r.relay->block(false);
    CHECK(times_of(take(consumer, 3)) == std::vector<uint64_t>{7, 10, 11});
}

TEST_CASE("stream: a consumer that comes later, or lost its way, is given nothing until a record that begins") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sink = r.shown(0, stream);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    CHECK(producer.beginning_wanted());
    REQUIRE(producer.put(record(1, 1000, true, true)));
    CHECK(!producer.beginning_wanted());
    REQUIRE(producer.put(record(2, 1000, false, true)));
    REQUIRE(r.forest.until([&] {
        const StreamState* state = r.pads[0]->world().get<StreamState>(sink);
        return state && state->newest == 2;
    }));
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    const auto begins_at = [&](uint64_t mark) {
        REQUIRE(wait_until([&] { return producer.beginning_wanted(); }, int(kPatience.count())));
        REQUIRE(producer.put(record(mark, 1000, false, true)));
        CHECK(producer.beginning_wanted());
        REQUIRE(producer.put(record(mark + 1, 1000, true, true)));
        CHECK(!producer.beginning_wanted());
        REQUIRE(producer.put(record(mark + 2, 1000, false, true)));
        CHECK(times_of(take(consumer, 2)) == counting(mark + 1, mark + 2));
    };
    begins_at(3);
    consumer.begin_again();
    begins_at(6);
}

TEST_CASE("stream: newest() skips to the last record that begins") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    REQUIRE(producer.put(record(1, 1000)));
    REQUIRE(consumer.next(kPatience));
    for (uint64_t i = 2; i <= 9; ++i) REQUIRE(producer.put(record(i, 1000, i % 3 == 0)));
    REQUIRE(producer.put(record(10, 1000, false)));
    std::this_thread::sleep_for(kQuiet);
    const std::optional<StreamRecord> newest = consumer.newest();
    REQUIRE(newest);
    CHECK(newest->time == 9);
    CHECK(times_of(take(consumer, 1)) == std::vector<uint64_t>{10});
}

TEST_CASE("stream: an Ordered stream's producer waits for a consumer that is slow, and nothing is lost") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    uint64_t made = 0;
    while (made < 2000 && wait_until([&] { return producer.put(record(made + 1, 100000)); }, int(kQuiet.count()))) ++made;
    CHECK(made >= 32);
    CHECK(made < 2000);
    CHECK(!producer.ready());
    std::thread more([&] {
        for (uint64_t i = made + 1; i <= made + 100; ++i) put(producer, record(i, 100000));
    });
    const std::vector<StreamRecord> got = take(consumer, made + 100);
    more.join();
    CHECK(times_of(got) == counting(1, made + 100));
}

TEST_CASE("stream: a sink that goes stops its records and leaves the other's alone, and one that comes back begins with a record it can") {
    Rig r(2);
    const Id stream = r.stream(kOrdered);
    const Id sinks[] = {r.shown(0, stream), r.shown(1, stream)};
    Consumer consumers[] = {r.pads[0]->streams.consumer(sinks[0]), r.pads[1]->streams.consumer(sinks[1])};
    Producer producer = r.main.streams.producer(stream);
    for (int pad : {0, 1}) r.wire(stream, pad, sinks[pad]);

    std::vector<StreamRecord> got[2];
    uint64_t made = 0;
    // One record a step, each needing the one before it unless a consumer needs one to begin with.
    const auto step = [&] {
        const bool begins = producer.beginning_wanted();
        ++made;
        REQUIRE(put(producer, record(made, 5000, begins, true)));
        r.forest.step();
        for (int pad : {0, 1})
            while (std::optional<StreamRecord> one = consumers[pad].next()) got[pad].push_back(std::move(*one));
        std::this_thread::sleep_for(milliseconds(1));
    };
    const auto step_until = [&](auto&& done) {
        const bool reached = wait_until(
            [&] {
                step();
                return done();
            },
            kJoinMs);
        REQUIRE(reached);
    };
    step_until([&] { return got[0].size() >= 50 && got[1].size() >= 50; });
    r.w().remove<StreamSink>(sinks[0]);
    step_until([&] { return !r.end_of(r.w(), stream, r.machines[0]) && !r.pads[0]->world().has<StreamEnd>(sinks[0]); });
    for (int i = 0; i < 20; ++i) step();
    const size_t before = got[0].size();
    for (int i = 0; i < 50; ++i) step();
    CHECK(got[0].size() == before);
    r.w().set(sinks[0], StreamSink{stream});
    step_until([&] { return got[0].size() >= before + 50; });
    CHECK(got[0][before].begins);
    CHECK(got[0][before].number > got[0][before - 1].number + 50);
    for (StreamRecord& one : take(consumers[1], made - got[1].size())) got[1].push_back(std::move(one));
    CHECK(times_of(got[1]) == counting(1, made));
}

TEST_CASE("stream: after the link dropped and came back an Ordered stream goes on where it was and a LatestOnly one with the newest") {
    Rig r(1);
    const LinkId link = r.main.machine.network->link_of(dv::machines::end_to(r.w(), kMainMachine, r.machines[0]));
    for (const StreamSource& source : {kOrdered, kNewest}) {
        CAPTURE(int(source.delivery));
        const Id stream = r.stream(source);
        const Id sink = r.shown(0, stream);
        Consumer consumer = r.pads[0]->streams.consumer(sink);
        Producer producer = r.main.streams.producer(stream);
        r.wire(stream, 0, sink);
        const std::uint64_t connections = r.main.machine.stack->link_stats(link)->connections;
        for (uint64_t i = 1; i <= 40; ++i) {
            if (i == 10) REQUIRE(QuicStackTesting::break_connection(*r.main.machine.stack, link));
            REQUIRE(put(producer, record(i, 30000)));
            std::this_thread::sleep_for(milliseconds(1));
        }
        std::vector<uint64_t> got;
        while (got.empty() || got.back() < 40) {
            const std::optional<StreamRecord> one = consumer.next(kPatience);
            REQUIRE(one);
            got.push_back(one->time);
        }
        CHECK(std::is_sorted(got.begin(), got.end()));
        if (source.delivery == DeliveryRule::Ordered) CHECK(got == counting(1, 40));
        CHECK(r.main.machine.stack->link_stats(link)->connections > connections);
        r.w().destroy(stream);
        r.w().destroy(sink);
    }
}

TEST_CASE("stream: an iPad that starts again is given a record to begin with, though the stream is still") {
    Rig r(1);
    const Id stream = r.stream(kNewest);
    const Id sink = r.shown(0, stream);
    Producer producer = r.main.streams.producer(stream);
    uint64_t made = 0;
    // The producer makes a record only when a consumer needs one to begin with.
    const auto is_shown = [&] {
        Consumer consumer = r.pads[0]->streams.consumer(sink);
        std::optional<StreamRecord> got;
        const bool came = r.forest.until([&] {
            if (producer.beginning_wanted()) CHECK(producer.put(record(++made, 1000, true, true)));
            got = consumer.next();
            return got.has_value();
        });
        REQUIRE(came);
        CHECK(got->time == made);
    };
    is_shown();
    r.restart(0);
    is_shown();
}

TEST_CASE("stream: between two iPads records go straight over their own connection, and without one nothing goes") {
    Rig r(2);
    const Id stream = r.stream(kOrdered, 0);
    const Id sink = r.shown(1, stream);
    World& from = r.pads[0]->world();
    World& to = r.pads[1]->world();
    Consumer consumer = r.pads[1]->streams.consumer(sink);
    Producer producer = r.pads[0]->streams.producer(stream);
    r.wire(from, stream, to, r.machines[1], sink);
    REQUIRE(producer.put(record(1, 20000)));
    CHECK(!consumer.next(kQuiet));

    REQUIRE(dv::machines::connect(r.w(), r.machines[0], r.machines[1]));
    REQUIRE(r.forest.until([&] { return up(from, r.machines[0], r.machines[1]) && up(to, r.machines[1], r.machines[0]); }));
    r.forest.run(int(10 * kSlowdown));
    const LinkId to_second = r.main.machine.network->link_of(dv::machines::end_to(r.w(), kMainMachine, r.machines[1]));
    const std::uint64_t through_main = r.main.machine.stack->link_stats(to_second)->record_stream_bytes;
    for (uint64_t i = 2; i <= 50; ++i) REQUIRE(put(producer, record(i, 20000)));
    CHECK(times_of(take(consumer, 50)) == counting(1, 50));
    CHECK(r.main.machine.stack->link_stats(to_second)->record_stream_bytes - through_main < 100000);
}

TEST_CASE("stream: a relay on the main node passes records straight on uncopied, or code there takes them and puts its own") {
    Rig r(2);
    const Id far = r.stream(kOrdered, 0);
    StreamSource source = kOrdered;
    bool passes_on = false;
    SUBCASE("straight on") { passes_on = true; }
    SUBCASE("through code") {}
    source.passes_on = passes_on;
    const Id relay = r.stream(source);
    r.w().set(relay, StreamSink{far});
    const Id sink = r.shown(1, relay);
    Consumer consumer = r.pads[1]->streams.consumer(sink);
    Producer producer = r.pads[0]->streams.producer(far);
    r.wire(r.pads[0]->world(), far, r.w(), kMainMachine, relay);
    r.wire(relay, 1, sink);
    constexpr uint64_t kRecords = 50;
    constexpr size_t kBytes = 200000;
    if (passes_on) {
        for (uint64_t i = 1; i <= kRecords; ++i) REQUIRE(put(producer, record(i, kBytes, i == 1)));
        const std::vector<StreamRecord> got = take(consumer, kRecords);
        CHECK(times_of(got) == counting(1, kRecords));
        for (const StreamRecord& one : got) {
            CHECK(is_filled(one.bytes, one.time, kBytes));
            CHECK(one.begins == (one.time == 1));
        }
        // Putting an arrived record together is the one copy; sending it on adds at most a packet's worth.
        CHECK(r.main.streams.copied_bytes() < kRecords * (kBytes + 1500));
        return;
    }
    Consumer taken = r.main.streams.consumer(relay);
    Producer changed = r.main.streams.producer(relay);
    REQUIRE(wait_until([&] { return producer.beginning_wanted(); }, int(kPatience.count())));
    for (uint64_t i = 1; i <= kRecords; ++i) REQUIRE(put(producer, record(i, 1000)));
    CHECK(!consumer.next(kQuiet));
    for (uint64_t i = 1; i <= kRecords; ++i) {
        const std::optional<StreamRecord> one = taken.next(kPatience);
        REQUIRE(one);
        REQUIRE(put(changed, record(one->time + 1000, 500)));
    }
    CHECK(times_of(take(consumer, kRecords)) == counting(1001, 1000 + kRecords));
}

TEST_CASE("stream: a sink on the machine that makes the records gets the very buffer that was put") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sink = r.w().create(r.main.library.root());
    r.w().set(sink, StreamSink{stream});
    Consumer consumer = r.main.streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.forest.run(3);
    const StreamRecord made = record(1, 1000000);
    REQUIRE(producer.put(made));
    const std::optional<StreamRecord> got = consumer.next();
    REQUIRE(got);
    CHECK(got->bytes == made.bytes);
    CHECK(r.main.streams.copied_bytes() == 0);
}

TEST_CASE("stream: how a stream is doing is on both machines' halves, written at most a few times a second, and not at all once it is still") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    const Id end = r.end_of(r.w(), stream, r.machines[0]);
    int written = 0;
    r.w().on_set<StreamState>([&](World&, Id id, const StreamState&) { written += id == end; });
    const std::uint64_t began = now_ns();
    uint64_t made = 0;
    float most = 0;
    while (ms_since(began) < 2000) {
        REQUIRE(put(producer, record(++made, 10000)));
        r.forest.step();
        while (consumer.next()) {}
        if (const StreamState* state = r.w().get<StreamState>(end)) most = std::max(most, state->records_per_second);
        std::this_thread::sleep_for(milliseconds(5));
    }
    CHECK(written >= 2);
    CHECK(written <= 6);
    CHECK(most > 0.5f * float(made) / 2);
    CHECK(most < 2.0f * float(made) / 2);
    const auto still = [&](const StreamState* state) { return state && state->newest == made && state->records_per_second == 0 && state->dropped == 0; };
    REQUIRE(r.forest.until([&] { return still(r.w().get<StreamState>(end)) && still(r.w().get<StreamState>(sink)) && still(r.pads[0]->world().get<StreamState>(sink)); }));
    written = 0;
    const std::uint64_t quiet = now_ns();
    while (ms_since(quiet) < 1200) r.forest.run(1);
    CHECK(written == 0);
}

TEST_CASE("stream: beside a megabyte a frame at 60 a second taps take what they take without it, and so do steps") {
    Rig r(1);
    const Id stream = r.stream(kNewest);
    const Id sink = r.shown(0, stream);
    const Id entity = r.marked(0);
    World& pw = r.pads[0]->world();
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    uint32_t heard = 0;
    pw.on<Mark>([&](World&, Id, const Mark& mark) { heard = mark.number; });
    uint32_t raised = 0;
    struct Took {
        std::vector<double> tap, step;
    };
    const auto measure = [&] {
        Took took;
        for (int i = 0; i < 100; ++i) {
            const std::uint64_t began = now_ns();
            r.w().emit(entity, Mark{++raised});
            r.w().step();
            took.step.push_back(ms_since(began));
            const bool arrived = wait_until(
                [&] {
                    pw.step();
                    return heard == raised;
                },
                int(kPatience.count()));
            REQUIRE(arrived);
            took.tap.push_back(ms_since(began));
        }
        return took;
    };
    const Took without = measure();

    constexpr size_t kFrame = 1000000;
    std::atomic<bool> stop{false};
    uint64_t made = 0;
    std::vector<double> frames_ms;
    // One that wakes late has made fewer frames, never several at once.
    std::thread encoder([&] {
        while (!stop) {
            producer.put({filled(++made, kFrame), now_ns()});
            std::this_thread::sleep_for(std::chrono::microseconds(int(16667 * kSlowdown)));
        }
    });
    std::thread decoder([&] {
        while (std::optional<StreamRecord> frame = consumer.next(kPatience)) {
            if (frame->bytes->size() != kFrame) break;
            frames_ms.push_back(ms_since(frame->time));
        }
    });
    REQUIRE(wait_until([&] { return !producer.beginning_wanted(); }, int(kPatience.count())));
    const Took with = measure();
    std::this_thread::sleep_for(milliseconds(int(500 * kSlowdown)));
    stop = true;
    encoder.join();
    producer.put({filled(0, 1), now_ns()});
    decoder.join();
    std::printf("stream: beside %llu frames of 1 MB, of which %zu arrived in %.2f ms (median), taps took %.2f ms (%.2f ms without), steps %.3f ms (%.3f ms without)\n",
                (unsigned long long)made, frames_ms.size(), median(frames_ms), median(with.tap), median(without.tap), median(with.step), median(without.step));
    CHECK(frames_ms.size() >= made / 2);
    CHECK(median(with.tap) < median(without.tap) + 5 * kSlowdown);
    CHECK(median(with.step) < median(without.step) + 1 * kSlowdown);
}

} // namespace
} // namespace quic_test
