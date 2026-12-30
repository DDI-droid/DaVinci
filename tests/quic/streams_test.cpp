// Streams between machines on real stacks: the wiring in two to four worlds stepped in turn, and the records that never go through a step.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/lib/surface_stream.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/net/sources.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/net/wire.hpp"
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
using dv::PictureState;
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

// The devices a main node lets in.
class Listed final : public PairedDevices {
public:
    bool has(const std::string& key) const override {
        const std::lock_guard<std::mutex> guard(lock_);
        return keys_.count(key) != 0;
    }
    bool read_now() override { return true; }
    void refresh() override {}
    void put(const std::string& key) {
        const std::lock_guard<std::mutex> guard(lock_);
        keys_.insert(key);
    }

private:
    mutable std::mutex lock_;
    std::set<std::string> keys_;
};

// The main node and a few iPads, the first behind the relay when the test cuts its link or has it slow, which it then is from the start, with a round trip of 10 ms.
struct Rig {
    explicit Rig(int count, bool relayed = false, std::size_t bytes_per_second = 0, Listed* paired = nullptr)
        : list(paired), main(started(paired)), relay(relayed ? std::make_unique<UdpRelay>(address_of(*main.machine.stack)) : nullptr) {
        if (relay) relay->limit(bytes_per_second, milliseconds(5));
        for (int i = 0; i < count; ++i) {
            pads.push_back(dialing(i));
            forest.machines.push_back(&pads.back()->machine);
            machines.push_back(join(forest, pads.back()->machine));
        }
    }

    // With a list the main node lets in only the devices on it, as the node does.
    static Party started(Listed* list) {
        NetworkConfig network;
        network.main = true;
        network.commit = "main-commit";
        network.paired = list;
        Start options;
        options.tune = [list](QuicConfig& config) {
            shipped_limits(config);
            if (list) config.accept_peer = Network::peer_hook(*list);
        };
        return Party(start("streams-main", network, std::move(options)));
    }

    std::unique_ptr<Party> dialing(int pad) {
        Start start;
        start.tune = shipped_limits;
        if (relay && pad == 0) start.main_address = relay->address();
        auto party = std::make_unique<Party>(joining("streams-pad" + std::to_string(pad), dv::MachineKind::IPad, main.machine, std::move(start)));
        if (list) list->put(party->machine.stack->key());
        return party;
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
    // An entity on an iPad's board, and on no other's, that shows the stream.
    Id shown(int pad, Id stream) {
        const Id id = shown_to_all(pad, stream);
        dv::share::keep_own(w(), id);
        return id;
    }
    // The same on the board that all iPads share.
    Id shown_to_all(int pad, Id stream) {
        const Id id = w().create(dv::machines::board_of(w(), machines[size_t(pad)]));
        w().set(id, StreamSink{stream});
        return id;
    }
    // From here on the iPad is in the background, and the main node knows.
    void pause(int pad) {
        pads[size_t(pad)]->machine.stack->pause();
        REQUIRE(forest.until([&] { return !up(w(), kMainMachine, machines[size_t(pad)]); }));
    }
    // Two iPads' own connection.
    void connect_pads() {
        World& first = pads[0]->world();
        World& second = pads[1]->world();
        REQUIRE(dv::machines::connect(w(), machines[0], machines[1]));
        REQUIRE(forest.until([&] { return up(first, machines[0], machines[1]) && up(second, machines[1], machines[0]); }));
        forest.run(int(10 * kSlowdown));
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

    Listed* list;
    Party main;
    std::unique_ptr<UdpRelay> relay;
    std::vector<std::unique_ptr<Party>> pads;
    Forest forest{main.machine, {}};
    std::vector<Id> machines;
};

// A record as a stream's producer sends it, one to begin with, which a test sends past the producer.
Record forged(Id stream, DeliveryRule rule) {
    dv::Writer out;
    out.u8(1);
    out.u32(1);
    out.u64(1000);
    out.u64(666);
    auto bytes = std::make_shared<std::vector<std::byte>>(std::move(out.buf()));
    const std::span<const std::byte> view(bytes->data(), bytes->size());
    Record record = data_record(stream.v, 1, 0);
    record.delivery = rule;
    record.source = std::make_shared<ResidentSource>(std::make_shared<const Buffer>(std::move(bytes), view));
    return record;
}

// A device that is only a stack, so it sends just what a test makes it send.
struct Stranger {
    explicit Stranger(const Party& main) : stack(config()), side(stack, kLink) {
        const std::vector<std::byte> endpoint = bytes_of(address_of(*main.machine.stack) + "#" + main.machine.stack->key());
        REQUIRE(stack.apply(LinkIntent{LinkIntentKind::Open, kLink, std::span<const std::byte>(endpoint)}) == IntentResult::Accepted);
    }
    static QuicConfig config() {
        QuicConfig config = make_config(make_identity("streams-stranger"));
        shipped_limits(config);
        return config;
    }

    static constexpr LinkId kLink = 1;
    QuicStack stack;
    Side side;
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

// The same as text, which a failed check prints.
std::string times_taken(Consumer& consumer, size_t count) {
    std::string times;
    for (const uint64_t time : times_of(take(consumer, count))) times += std::to_string(time) + " ";
    return times;
}

std::vector<uint64_t> counting(uint64_t first, uint64_t last) {
    std::vector<uint64_t> values;
    for (uint64_t i = first; i <= last; ++i) values.push_back(i);
    return values;
}

// The times of what a consumer takes until the last one has come, when each takes it a while to use.
std::vector<uint64_t> take_through(Consumer& consumer, uint64_t last, std::chrono::microseconds use) {
    std::vector<uint64_t> times;
    while (times.empty() || times.back() != last) {
        const std::optional<StreamRecord> one = consumer.next(kPatience);
        if (!one) break;
        times.push_back(one->time);
        std::this_thread::sleep_for(use);
    }
    return times;
}

// Puts that many records, which stand alone or each need the one before, each again until it is taken; how often one was refused.
uint64_t put_all(Producer& producer, uint64_t count, size_t size, bool alone = true) {
    uint64_t refused = 0;
    for (uint64_t i = 1; i <= count; ++i) {
        const StreamRecord one = record(i, size, alone || i == 1, !alone);
        REQUIRE(wait_until(
            [&] {
                const bool taken = producer.put(one);
                refused += !taken;
                return taken;
            },
            int(kPatience.count())));
    }
    return refused;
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
    // Both take each record before the next one is made, since one that falls behind would lose some.
    for (uint64_t i = 1; i <= 300; ++i) {
        REQUIRE(put(producer, record(i, 100 * i)));
        for (int pad : {0, 1})
            if (std::optional<StreamRecord> one = consumers[pad].next(kPatience)) got[pad].push_back(std::move(*one));
    }
    for (int pad : {0, 1}) {
        CHECK(!consumers[pad].next(kQuiet));
        CHECK(times_of(got[pad]) == counting(1, 300));
        for (const StreamRecord& one : got[pad]) {
            CHECK(one.number == one.time);
            CHECK(is_filled(one.bytes, one.time, 100 * one.time));
        }
    }
}

TEST_CASE("stream: code on the main node switches an iPad's systems for streams off, and what it wires meanwhile is shown once they run again") {
    Rig rig(1);
    World& pw = rig.pads[0]->world();
    const dv::Machine ipad{rig.machines[0]};
    const Id stream = rig.stream(kOrdered);
    Producer producer = rig.main.streams.producer(stream);
    for (const char* name : {"dv.streams", "dv.streams.changed"}) {
        INFO(name);
        rig.w().enable_system(ipad, name, false);
        REQUIRE(rig.forest.until([&] { return !pw.has_system(name); }));
        const Id sink = rig.shown(0, stream);
        Consumer consumer = rig.pads[0]->streams.consumer(sink);
        REQUIRE(rig.forest.until([&] { return pw.has<StreamEnd>(sink); }));
        rig.forest.run(int(10 * kSlowdown));
        producer.put(record(1, 100));
        CHECK_FALSE(consumer.next(kQuiet));

        rig.w().enable_system(ipad, name, true);
        CHECK(rig.forest.until([&] {
            producer.put(record(2, 100));
            return consumer.next().has_value();
        }));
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

// What an event and a change of the main node's take to reach the first iPad, both made as a step begins.
class Latency {
public:
    struct Medians {
        double event = 0, state = 0;
    };

    explicit Latency(Rig& rig) : r_(rig), entity_(rig.marked(0)) {
        r_.pads[0]->world().on<Mark>([this](World&, Id, const Mark& mark) { heard_ = mark.number; });
    }
    // The main node steps 60 times a second, as it does in use; the iPad looks every millisecond, and the rest goes on in between.
    template <class F> Medians over(int turns, F&& meanwhile) {
        World& w = r_.w();
        World& pw = r_.pads[0]->world();
        const LinkId link = r_.main.machine.network->link_of(dv::machines::end_to(w, kMainMachine, r_.machines[0]));
        std::vector<double> events, states;
        for (size_t turn = 1; turn <= size_t(turns); ++turn) {
            ++raised_;
            const std::uint64_t began = now_ns();
            w.emit(entity_, Mark{raised_});
            w.set(entity_, dv::Placement{{double(raised_), 0, 0}});
            std::uint64_t next_step = began;
            while (ms_since(began) < 50 || events.size() < turn || states.size() < turn) {
                INFO("turn " << turn << ", events " << events.size() << ", states " << states.size() << "; main: " << health(r_.main, link)
                             << "; iPad: " << health(*r_.pads[0], r_.pads[0]->machine.network->main_link()));
                REQUIRE(ms_since(began) < double(kPatience.count()));
                if (now_ns() >= next_step) {
                    w.step();
                    next_step += 16666667;
                }
                pw.step();
                if (events.size() < turn && heard_ == raised_) events.push_back(ms_since(began));
                const dv::Placement* at = pw.get<dv::Placement>(entity_);
                if (states.size() < turn && at && at->pos.x == double(raised_)) states.push_back(ms_since(began));
                meanwhile();
                std::this_thread::sleep_for(milliseconds(1));
            }
        }
        return {median(events), median(states)};
    }

private:
    Rig& r_;
    Id entity_;
    uint32_t raised_ = 0, heard_ = 0;
};

constexpr size_t kSlowBytesPerSecond = 2000000;
// The most that streams may add on that link to what an event or a change takes without them: an eighth of a picture of 400 kB.
constexpr double kMostAddedMs = 25 * kSlowdown;

TEST_CASE("stream: behind a slow link older records are dropped, those on their way arrive, and events and state don't wait for them") {
    // Each record takes 200 ms on this link, and a new one comes every 10 ms.
    constexpr size_t kBytes = 400000;
    Rig r(1, true, kSlowBytesPerSecond);
    const Id stream = r.stream(kNewest);
    const Id sink = r.shown(0, stream);
    Latency latency(r);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    const Latency::Medians without = latency.over(20, [] {});
    std::vector<StreamRecord> got;
    uint64_t made = 0;
    std::uint64_t next_put = now_ns();
    const Latency::Medians with = latency.over(40, [&] {
        if (now_ns() >= next_put) {
            CHECK(producer.put(record(++made, kBytes)));
            next_put += 10000000;
        }
        while (std::optional<StreamRecord> one = consumer.next()) got.push_back(std::move(*one));
    });
    const auto stats = r.main.machine.stack->link_stats(r.main.machine.network->link_of(dv::machines::end_to(r.w(), kMainMachine, r.machines[0])));
    REQUIRE(stats);
    INFO("the main node sends at " << stats->pacing_rate << " bytes a second, and the slow link's thread came " << r.relay->latest().count() << " us late at most");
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
    std::printf("stream: of %llu records of 400 kB on a link of 2 MB/s %zu arrived; events took %.1f ms and state %.1f ms (%.1f and %.1f ms without them)\n", (unsigned long long)made,
                got.size(), with.event, with.state, without.event, without.state);
    CHECK(with.event < without.event + kMostAddedMs);
    CHECK(with.state < without.state + kMostAddedMs);
    REQUIRE(r.forest.until([&] {
        const StreamState* state = r.w().get<StreamState>(r.end_of(r.w(), stream, r.machines[0]));
        return state && state->newest == made && state->dropped + got.size() == made;
    }));
}

TEST_CASE("stream: two busy Ordered streams don't hold up state on a slow link, whether their consumers take or not") {
    constexpr size_t kBytes = 20000;
    Rig r(1, true, kSlowBytesPerSecond);
    const Id streams[] = {r.stream(kOrdered), r.stream(kOrdered)};
    const Id sinks[] = {r.shown(0, streams[0]), r.shown(0, streams[1])};
    Latency latency(r);
    Consumer consumers[] = {r.pads[0]->streams.consumer(sinks[0]), r.pads[0]->streams.consumer(sinks[1])};
    Producer producers[] = {r.main.streams.producer(streams[0]), r.main.streams.producer(streams[1])};
    for (int i : {0, 1}) r.wire(streams[i], 0, sinks[i]);
    bool taken = true;
    SUBCASE("they take") {}
    SUBCASE("they don't") { taken = false; }
    const Latency::Medians without = latency.over(20, [] {});
    uint64_t made[2] = {}, got[2] = {};
    const Latency::Medians with = latency.over(40, [&] {
        for (int i : {0, 1}) {
            while (producers[i].put(record(made[i] + 1, kBytes))) ++made[i];
            while (taken && consumers[i].next()) ++got[i];
        }
    });
    std::printf("stream: beside two Ordered streams on a link of 2 MB/s, %s, events took %.1f ms and state %.1f ms (%.1f and %.1f ms without them); %llu and %llu records arrived\n",
                taken ? "taken" : "not taken", with.event, with.state, without.event, without.state, (unsigned long long)got[0], (unsigned long long)got[1]);
    CHECK(with.event < without.event + kMostAddedMs);
    CHECK(with.state < without.state + kMostAddedMs);
}

TEST_CASE("stream: a consumer that falls behind loses what waits for it and goes on at a beginning, and one beside it gets every record") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sinks[] = {r.shown(0, stream), r.shown(0, stream)};
    Consumer kept_up = r.pads[0]->streams.consumer(sinks[0]);
    Consumer behind = r.pads[0]->streams.consumer(sinks[1]);
    Producer producer = r.main.streams.producer(stream);
    for (Id sink : sinks) r.wire(stream, 0, sink);
    std::vector<uint64_t> got;
    uint64_t made = 0;
    int asked = 0;
    // Each record needs the one before it, unless a consumer needs one to begin with.
    const auto make = [&] {
        const bool begins = producer.beginning_wanted();
        asked += begins;
        ++made;
        REQUIRE(put(producer, record(made, 5000, begins, true)));
        const std::optional<StreamRecord> one = kept_up.next(kPatience);
        REQUIRE(one);
        got.push_back(one->time);
    };
    while (made < 100) make();
    CHECK(asked == 1);
    std::vector<StreamRecord> late;
    const std::uint64_t back = now_ns();
    while (late.size() < 10) {
        REQUIRE(ms_since(back) < double(kPatience.count()));
        while (std::optional<StreamRecord> one = behind.next()) late.push_back(std::move(*one));
        make();
    }
    while (std::optional<StreamRecord> one = behind.next(kQuiet)) late.push_back(std::move(*one));
    CHECK(late.front().begins);
    CHECK(late.front().number > 100);
    CHECK(times_of(late) == counting(late.front().time, made));
    CHECK(got == counting(1, made));
    CHECK(asked == 2);
    REQUIRE(r.forest.until([&] {
        const StreamState* states[] = {r.pads[0]->world().get<StreamState>(sinks[0]), r.pads[0]->world().get<StreamState>(sinks[1])};
        return states[0] && states[1] && states[0]->newest == made && states[0]->dropped == 0 && states[1]->dropped + late.size() == made;
    }));
}

TEST_CASE("stream: a relay whose iPad is slow loses records, and a consumer beside it on the main node gets every one") {
    Rig r(2, true, kSlowBytesPerSecond);
    const Id far = r.stream(kOrdered, 1);
    StreamSource source = kOrdered;
    source.passes_on = 1;
    const Id relay = r.stream(source);
    r.w().set(relay, StreamSink{far});
    const Id sink = r.shown(0, relay);
    Consumer kept_up = r.main.streams.consumer(relay);
    Consumer slow = r.pads[0]->streams.consumer(sink);
    Producer producer = r.pads[1]->streams.producer(far);
    r.wire(r.pads[1]->world(), far, r.w(), kMainMachine, relay);
    r.wire(relay, 0, sink);
    REQUIRE(wait_until([&] { return producer.beginning_wanted(); }, int(kPatience.count())));
    std::vector<uint64_t> got;
    std::vector<StreamRecord> late;
    uint64_t made = 0;
    const std::uint64_t began = now_ns();
    // Far more than the slow link carries meanwhile, and then on until its iPad has begun again.
    while (made < 300 || late.empty() || late.back().number <= 300) {
        REQUIRE(ms_since(began) < 4 * double(kPatience.count()));
        const bool begins = producer.beginning_wanted();
        ++made;
        REQUIRE(put(producer, record(made, 50000, begins, true)));
        const std::optional<StreamRecord> one = kept_up.next(kPatience);
        REQUIRE(one);
        got.push_back(one->time);
        while (std::optional<StreamRecord> came = slow.next()) late.push_back(std::move(*came));
        if (made > 300) std::this_thread::sleep_for(milliseconds(30));
    }
    while (std::optional<StreamRecord> came = slow.next(kQuiet)) late.push_back(std::move(*came));
    CHECK(got == counting(1, made));
    for (size_t i = 1; i < late.size(); ++i) CHECK((late[i].number == late[i - 1].number + 1 || late[i].begins));
    CHECK(late.size() < made);
    REQUIRE(r.forest.until([&] {
        const StreamState* state = r.w().get<StreamState>(r.end_of(r.w(), relay, r.machines[0]));
        return state && state->newest == late.back().number && state->dropped + late.size() == made;
    }));
}

TEST_CASE("stream: beside an iPad on a slow link one that keeps up gets every record of a producer that puts as many as are taken") {
    Rig r(2, true, kSlowBytesPerSecond);
    const Id stream = r.stream(kOrdered);
    const Id sinks[] = {r.shown(0, stream), r.shown(1, stream)};
    Consumer consumers[] = {r.pads[0]->streams.consumer(sinks[0]), r.pads[1]->streams.consumer(sinks[1])};
    Producer producer = r.main.streams.producer(stream);
    for (int pad : {0, 1}) r.wire(stream, pad, sinks[pad]);
    constexpr uint64_t kRecords = 2000;
    std::future<std::vector<uint64_t>> taken[2];
    for (int pad : {0, 1}) taken[pad] = std::async(std::launch::async, [&, pad] { return take_through(consumers[pad], kRecords, {}); });
    CHECK(put_all(producer, kRecords, 20000) > 0);
    CHECK(taken[1].get() == counting(1, kRecords));
    CHECK(taken[0].get().size() < kRecords);
}

TEST_CASE("stream: beside a consumer that never takes, on the same iPad, one that keeps up gets every record") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sinks[] = {r.shown(0, stream), r.shown(0, stream)};
    Consumer stopped = r.pads[0]->streams.consumer(sinks[0]);
    Consumer keeps_up = r.pads[0]->streams.consumer(sinks[1]);
    Producer producer = r.main.streams.producer(stream);
    for (Id sink : sinks) r.wire(stream, 0, sink);
    constexpr uint64_t kRecords = 2000;
    std::future<std::vector<uint64_t>> taken = std::async(std::launch::async, [&] { return take_through(keeps_up, kRecords, std::chrono::microseconds(100)); });
    CHECK(put_all(producer, kRecords, 20000) > 0);
    CHECK(taken.get() == counting(1, kRecords));
}

TEST_CASE("stream: an iPad in the background whose queue is full doesn't keep one that comes later from beginning") {
    Rig r(2);
    const Id stream = r.stream(kOrdered);
    const Id away = r.shown(0, stream);
    Consumer first = r.pads[0]->streams.consumer(away);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, away);
    uint64_t made = 1;
    REQUIRE(put(producer, record(made, 1000)));
    REQUIRE(first.next(kPatience));
    r.pause(0);
    while (producer.put(record(++made, 1000))) REQUIRE(made < 1000);

    const Id sink = r.shown(1, stream);
    Consumer later = r.pads[1]->streams.consumer(sink);
    r.wire(stream, 1, sink);
    REQUIRE(wait_until([&] { return producer.beginning_wanted(); }, int(kPatience.count())));
    REQUIRE(put(producer, record(made, 1000)));
    CHECK(times_of(take(later, 1)) == counting(made, made));
}

TEST_CASE("stream: an iPad in the background doesn't make one lose records that takes none for a while") {
    Rig r(2);
    const Id stream = r.stream(kOrdered);
    const Id sinks[] = {r.shown(0, stream), r.shown(1, stream)};
    Consumer consumers[] = {r.pads[0]->streams.consumer(sinks[0]), r.pads[1]->streams.consumer(sinks[1])};
    Producer producer = r.main.streams.producer(stream);
    for (int pad : {0, 1}) r.wire(stream, pad, sinks[pad]);
    r.pause(0);
    constexpr uint64_t kRecords = 300;
    std::future<std::vector<uint64_t>> taken = std::async(std::launch::async, [&] {
        std::this_thread::sleep_for(milliseconds(2500));
        return take_through(consumers[1], kRecords, {});
    });
    CHECK(put_all(producer, kRecords, 200000, false) > 0);
    CHECK(taken.get() == counting(1, kRecords));
}

TEST_CASE("stream: a consumer that has stopped keeps none that comes later, on another iPad or on its own, from beginning") {
    for (const bool one_away : {false, true}) {
        CAPTURE(one_away);
        Rig r(3);
        const Id stream = r.stream(kOrdered);
        const Id full = r.shown(0, stream);
        Consumer stopped = r.pads[0]->streams.consumer(full);
        Producer producer = r.main.streams.producer(stream);
        r.wire(stream, 0, full);
        if (one_away) {
            r.wire(stream, 2, r.shown(2, stream));
            r.pause(2);
        }
        uint64_t made = 0;
        while (made < 2000 && wait_until([&] { return producer.put(record(made + 1, 100000)); }, int(kQuiet.count()))) ++made;
        CHECK(made < 2000);
        for (int pad : {1, 0}) {
            CAPTURE(pad);
            const Id sink = r.shown(pad, stream);
            Consumer later = r.pads[size_t(pad)]->streams.consumer(sink);
            r.wire(stream, pad, sink);
            CHECK(wait_until(
                [&] {
                    made += producer.put(record(made + 1, 100000));
                    return later.next().has_value();
                },
                int(kPatience.count())));
        }
    }
}

TEST_CASE("stream: on a board that two iPads share, what shows a stream shows it on both, and how it is doing is each one's own") {
    Rig r(2);
    const Id stream = r.stream(kOrdered);
    const Id sink = r.shown_to_all(0, stream);
    r.wire(stream, 0, sink);
    const Id copy = dv::share::in_tree(r.w(), sink, r.machines[1]);
    REQUIRE(copy);
    r.wire(stream, 1, copy);
    const Id ends[] = {r.end_of(r.w(), stream, r.machines[0]), r.end_of(r.w(), stream, r.machines[1])};
    Consumer takes = r.pads[0]->streams.consumer(sink), waits = r.pads[1]->streams.consumer(copy);
    Producer producer = r.main.streams.producer(stream);
    std::vector<uint64_t> got;
    for (uint64_t i = 1; i <= 200; ++i) {
        REQUIRE(put(producer, record(i, 1000)));
        const std::optional<StreamRecord> one = takes.next(kPatience);
        REQUIRE(one);
        got.push_back(one->time);
    }
    CHECK(got == counting(1, 200));
    const auto newest = [&](Id id) {
        const StreamState* state = r.w().get<StreamState>(id);
        return state ? state->newest : 0;
    };
    CHECK(r.forest.until([&] { return newest(sink) == 200 && newest(copy) != 0; }));
    r.forest.run(int(1000 * kSlowdown));
    CHECK(newest(sink) == 200);
    CHECK(newest(copy) < 200);
    for (int pad : {0, 1}) CHECK(r.end_of(r.w(), stream, r.machines[size_t(pad)]) == ends[pad]);
    const std::optional<StreamRecord> one = waits.next(kPatience);
    REQUIRE(one);
    CHECK(one->time == 1);
}

TEST_CASE("stream: on a board that two iPads share, how each of them decodes what shows a stream is its own") {
    Rig r(2);
    const Id sink = r.shown_to_all(0, r.stream(kOrdered));
    Id shows[] = {sink, {}};
    REQUIRE(r.forest.until([&] {
        shows[1] = dv::share::in_tree(r.w(), sink, r.machines[1]);
        return shows[1] && r.pads[0]->world().alive(shows[0]) && r.pads[1]->world().alive(shows[1]);
    }));
    const auto says = [&](size_t pad, float video_ms) { r.pads[pad]->world().set(shows[pad], PictureState{video_ms}); };
    const auto heard = [&](World& w, size_t pad) {
        const PictureState* state = w.get<PictureState>(shows[pad]);
        return state ? state->video_ms : 0;
    };
    says(0, 5);
    says(1, 9);
    CHECK(r.forest.until([&] { return heard(r.w(), 0) != 0 && heard(r.w(), 1) != 0; }));
    says(0, 6);
    CHECK(r.forest.until([&] { return heard(r.w(), 0) == 6; }));
    r.forest.run(int(50 * kSlowdown));
    CHECK(heard(r.w(), 0) == 6);
    CHECK(heard(r.w(), 1) == 9);
    for (size_t pad : {0, 1}) CHECK(heard(r.pads[pad]->world(), pad) == heard(r.w(), pad));
}

TEST_CASE("stream: on a board that two iPads share, a stream that one of them makes is made there only, and what shows it shows it on the other too") {
    Rig r(2);
    const Id stream = r.stream(kOrdered, 0);
    const Id sink = r.shown_to_all(0, stream);
    r.connect_pads();
    const Id copy = dv::share::in_tree(r.w(), sink, r.machines[1]);
    const Id stream_copy = dv::share::in_tree(r.w(), stream, r.machines[1]);
    REQUIRE(copy);
    REQUIRE(stream_copy);
    CHECK(!r.w().has<StreamSource>(stream_copy));
    CHECK(r.w().get<StreamSink>(copy)->stream == stream);
    r.wire(r.pads[0]->world(), stream, r.pads[1]->world(), r.machines[1], copy);
    const Id end = r.end_of(r.w(), stream, r.machines[1]);
    Consumer consumers[] = {r.pads[0]->streams.consumer(sink), r.pads[1]->streams.consumer(copy)};
    Producer producer = r.pads[0]->streams.producer(stream);
    for (uint64_t i = 1; i <= 50; ++i) {
        REQUIRE(put(producer, record(i, 20000)));
        for (Consumer& consumer : consumers) {
            const std::optional<StreamRecord> one = consumer.next(kPatience);
            REQUIRE(one);
            CHECK(one->time == i);
        }
    }
    r.forest.run(int(50 * kSlowdown));
    CHECK(r.end_of(r.w(), stream, r.machines[1]) == end);
    CHECK(r.w().kids(stream_copy).size() == 0);
}

TEST_CASE("stream: an iPad that vanishes without a word doesn't hold up another, and goes on at a beginning when it's back") {
    Rig r(2, true);
    const Id stream = r.stream(kOrdered);
    const Id sinks[] = {r.shown(0, stream), r.shown(1, stream)};
    Consumer consumers[] = {r.pads[0]->streams.consumer(sinks[0]), r.pads[1]->streams.consumer(sinks[1])};
    Producer producer = r.main.streams.producer(stream);
    for (int pad : {0, 1}) r.wire(stream, pad, sinks[pad]);
    uint64_t made = 0;
    double longest = 0;
    const auto make = [&] {
        const std::uint64_t began = now_ns();
        const bool begins = producer.beginning_wanted();
        ++made;
        REQUIRE(put(producer, record(made, 20000, begins, true)));
        const std::optional<StreamRecord> one = consumers[1].next(kPatience);
        REQUIRE(one);
        CHECK(one->time == made);
        longest = std::max(longest, ms_since(began));
    };
    while (made < 10) make();
    CHECK(times_of(take(consumers[0], 10)) == counting(1, 10));
    r.relay->block(true);
    while (made < 300) make();
    CHECK(longest < 1000 * kSlowdown);
    r.relay->block(false);
    std::vector<StreamRecord> late;
    const bool back = wait_until(
        [&] {
            make();
            while (std::optional<StreamRecord> one = consumers[0].next()) late.push_back(std::move(*one));
            return !late.empty() && late.back().number > 300;
        },
        kJoinMs);
    REQUIRE(back);
    for (size_t i = 1; i < late.size(); ++i) CHECK((late[i].number == late[i - 1].number + 1 || late[i].begins));
}

TEST_CASE("stream: ready() waits until the record before has begun to go out to some consumer, and then there is room") {
    Rig r(2, true, kSlowBytesPerSecond);
    const Id stream = r.stream(kOrdered);
    const Id slow = r.shown(0, stream);
    Consumer slow_consumer = r.pads[0]->streams.consumer(slow);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, slow);
    REQUIRE(wait_until([&] { return producer.ready(); }, int(kPatience.count())));
    // The first two take most of a second on this link, so the second one can't have begun yet.
    for (uint64_t i : {1, 2}) CHECK(producer.put(record(i, 1000000)));
    std::this_thread::sleep_for(milliseconds(50));
    CHECK(!producer.ready());
    CHECK(times_of(take(slow_consumer, 2)) == counting(1, 2));
    CHECK(producer.ready());

    const Id fast = r.shown(1, stream);
    Consumer fast_consumer = r.pads[1]->streams.consumer(fast);
    r.wire(stream, 1, fast);
    std::vector<uint64_t> got;
    for (uint64_t i = 3; i <= 202; ++i) {
        REQUIRE(wait_until([&] { return producer.ready(); }, int(kPatience.count())));
        REQUIRE(producer.put(record(i, 50000)));
        const std::optional<StreamRecord> one = fast_consumer.next(kPatience);
        REQUIRE(one);
        got.push_back(one->time);
    }
    CHECK(got == counting(3, 202));
}

TEST_CASE("stream: an entity that moves to another iPad's board shows its stream there, and a stream that moves is made there") {
    Rig r(2);
    World& pad0 = r.pads[0]->world();
    World& pad1 = r.pads[1]->world();
    const auto goes_on = [&](Producer& producer, Consumer& consumer, uint64_t mark) {
        REQUIRE(wait_until([&] { return producer.beginning_wanted(); }, int(kPatience.count())));
        REQUIRE(producer.put(record(mark, 1000, true, true)));
        REQUIRE(producer.put(record(mark + 1, 1000, false, true)));
        CHECK(times_of(take(consumer, 2)) == counting(mark, mark + 1));
    };
    SUBCASE("the one that shows it") {
        const Id stream = r.stream(kOrdered);
        const Id sink = r.shown(0, stream);
        Consumer consumers[] = {r.pads[0]->streams.consumer(sink), r.pads[1]->streams.consumer(sink)};
        Producer producer = r.main.streams.producer(stream);
        r.wire(stream, 0, sink);
        goes_on(producer, consumers[0], 1);
        REQUIRE(r.w().set_parent(sink, dv::machines::board_of(r.w(), r.machines[1])));
        r.wire(stream, 1, sink);
        CHECK(!r.end_of(r.w(), stream, r.machines[0]));
        goes_on(producer, consumers[1], 3);
        CHECK(!consumers[0].next());
    }
    SUBCASE("the stream") {
        const Id stream = r.stream(kOrdered, 0);
        const Id sink = r.w().create(r.main.library.root());
        r.w().set(sink, StreamSink{stream});
        Consumer consumer = r.main.streams.consumer(sink);
        Producer producers[] = {r.pads[0]->streams.producer(stream), r.pads[1]->streams.producer(stream)};
        r.wire(pad0, stream, r.w(), kMainMachine, sink);
        goes_on(producers[0], consumer, 1);
        REQUIRE(r.w().set_parent(stream, dv::machines::board_of(r.w(), r.machines[1])));
        r.wire(pad1, stream, r.w(), kMainMachine, sink);
        CHECK(r.w().get<StreamEnd>(sink)->machine == r.machines[1]);
        goes_on(producers[1], consumer, 3);
    }
}

TEST_CASE("stream: a record that a newer one overtook on the way counts as dropped") {
    Rig r(1, true, kSlowBytesPerSecond);
    const Id stream = r.stream(kNewest);
    const Id sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    // The first one's packets are lost until the second, a datagram, has arrived.
    r.relay->pass_up_to(UdpRelay::From::Server, 1000);
    CHECK(producer.put(record(1, 3000)));
    REQUIRE(wait_until([&] { return producer.ready(); }, int(kPatience.count())));
    CHECK(producer.put(record(2, 100)));
    const std::optional<StreamRecord> first = consumer.next(kPatience);
    REQUIRE(first);
    CHECK(first->time == 2);
    r.relay->pass_up_to(UdpRelay::From::Server, SIZE_MAX);
    REQUIRE(r.forest.until([&] {
        const StreamState* state = r.pads[0]->world().get<StreamState>(sink);
        return state && state->newest == 2 && state->dropped == 1;
    }));
    CHECK(!consumer.next());
}

TEST_CASE("stream: a consumer whose machine's streams are gone waits as long as it's told") {
    Rig r(1);
    const Id stream = r.stream(kOrdered);
    const Id sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    r.wire(stream, 0, sink);
    r.forest.machines.clear();
    r.pads.clear();
    const std::uint64_t began = now_ns();
    CHECK(!consumer.next(milliseconds(50)));
    CHECK(ms_since(began) >= 49);
}

TEST_CASE("stream: a record that later ones need is not dropped, one that nothing needs is, and one that begins replaces all before it") {
    // One that begins also replaces what has arrived and isn't taken yet; on this link a large one takes 300 ms.
    Rig r(1, true, kSlowBytesPerSecond);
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
    CHECK(times_taken(consumer, 4) == "1 2 4 6 ");

    r.relay->block(true);
    CHECK(producer.put(record(7, kBytes, false, true)));
    REQUIRE(wait_until([&] { return producer.ready(); }, int(kPatience.count())));
    for (const StreamRecord& one : {record(8, kBytes, false, true), record(9, kBytes, false, true), record(10, kBytes, true, true), record(11, 100, false)})
        CHECK(producer.put(one));
    CHECK(!producer.ready());
    r.relay->block(false);
    CHECK(times_taken(consumer, 3) == "7 10 11 ");

    // A small one that needs the large one before it stays behind it, and goes with it.
    r.relay->block(true);
    for (const StreamRecord& one : {record(12, kBytes, true, true), record(13, kBytes, false, true), record(14, 100, false, true)}) CHECK(producer.put(one));
    std::this_thread::sleep_for(milliseconds(50));
    CHECK(producer.put(record(15, kBytes, true, true)));
    r.relay->block(false);
    CHECK(times_taken(consumer, 2) == "12 15 ");
}

TEST_CASE("stream: a record that begins also replaces those that have arrived and that nobody has taken yet") {
    Rig r(1);
    const Id stream = r.stream(kNewest);
    const Id sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    const auto arrived = [&](uint64_t newest, uint64_t dropped) {
        return r.forest.until([&] {
            const StreamState* state = r.pads[0]->world().get<StreamState>(sink);
            return state && state->newest == newest && state->dropped == dropped;
        });
    };
    CHECK(producer.put(record(1, 1000, true, true)));
    REQUIRE(arrived(1, 0));
    CHECK(producer.put(record(2, 1000, false, true)));
    REQUIRE(arrived(2, 0));
    CHECK(producer.put(record(3, 1000, true, true)));
    REQUIRE(arrived(3, 2));
    CHECK(producer.put(record(4, 1000, false)));
    CHECK(times_taken(consumer, 2) == "3 4 ");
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

TEST_CASE("stream: on a main node with a list of its devices, an iPad that was away while the wiring changed goes on where it was, and gets the beginning it asks for as it comes back") {
    Listed list;
    Rig r(1, false, 0, &list);
    const Id stream = r.stream(kOrdered), sink = r.shown(0, stream);
    Consumer consumer = r.pads[0]->streams.consumer(sink);
    Producer producer = r.main.streams.producer(stream);
    r.wire(stream, 0, sink);
    REQUIRE(put(producer, record(1, 1000)));
    CHECK(times_of(take(consumer, 1)) == counting(1, 1));
    const auto connected = [&] { return up(r.w(), kMainMachine, r.machines[0]); };
    const auto leave = [&] {
        r.pads[0]->machine.stack->pause();
        REQUIRE(r.forest.until([&] { return !connected(); }));
    };
    leave();
    r.stream(kOrdered);
    r.forest.run(int(5 * kSlowdown));
    for (uint64_t i : {2, 3}) REQUIRE(put(producer, record(i, 1000, false)));
    r.pads[0]->machine.stack->unpause();
    REQUIRE(r.forest.until(connected));
    CHECK(times_of(take(consumer, 2)) == counting(2, 3));

    // It asks before the main node's next step has seen it.
    leave();
    consumer.begin_again();
    r.pads[0]->machine.stack->unpause();
    std::this_thread::sleep_for(kQuiet);
    REQUIRE(r.forest.until(connected));
    REQUIRE(wait_until([&] { return producer.beginning_wanted(); }, int(kPatience.count())));
    REQUIRE(put(producer, record(4, 1000)));
    CHECK(times_of(take(consumer, 1)) == counting(4, 4));
}

TEST_CASE("stream: the main node takes no record from a device it hasn't let in") {
    Listed list;
    Rig r(1, false, 0, &list);
    const Id stream = r.stream(kOrdered, 0), sink = r.w().create(r.main.library.root());
    r.w().set(sink, StreamSink{stream});
    Consumer consumer = r.main.streams.consumer(sink);
    Producer producer = r.pads[0]->streams.producer(stream);
    r.wire(r.pads[0]->world(), stream, r.w(), kMainMachine, sink);
    Stranger stranger(r.main);
    REQUIRE(r.forest.until([&] {
        stranger.side.pump();
        return stranger.side.last_error == LinkError::KeyProofFailed;
    }));
    for (DeliveryRule rule : {DeliveryRule::Ordered, DeliveryRule::LatestOnly}) {
        CAPTURE(int(rule));
        const Record sent = forged(stream, rule);
        stranger.stack.send(Stranger::kLink, std::span<const Record>(&sent, 1));
        CHECK(!consumer.next(kQuiet));
    }
    REQUIRE(put(producer, record(1, 1000)));
    CHECK(times_of(take(consumer, 1)) == counting(1, 1));
}

TEST_CASE("stream: the main node takes no record of one iPad's stream from another") {
    Rig r(2);
    const Id stream = r.stream(kOrdered, 0), sink = r.w().create(r.main.library.root());
    r.w().set(sink, StreamSink{stream});
    Consumer consumer = r.main.streams.consumer(sink);
    Producer producer = r.pads[0]->streams.producer(stream);
    r.wire(r.pads[0]->world(), stream, r.w(), kMainMachine, sink);
    const Machine& other = r.pads[1]->machine;
    for (DeliveryRule rule : {DeliveryRule::Ordered, DeliveryRule::LatestOnly}) {
        CAPTURE(int(rule));
        const Record sent = forged(stream, rule);
        REQUIRE(other.stack->send(other.network->main_link(), std::span<const Record>(&sent, 1)).accepted_records == 1);
        CHECK(!consumer.next(kQuiet));
    }
    REQUIRE(put(producer, record(1, 1000)));
    CHECK(times_of(take(consumer, 1)) == counting(1, 1));
}

TEST_CASE("stream: a record whose header claims more than any memory costs the main node nothing") {
    Rig r(1);
    const Id stream = r.stream(kOrdered, 0), sink = r.w().create(r.main.library.root());
    r.w().set(sink, StreamSink{stream});
    Consumer consumer = r.main.streams.consumer(sink);
    Producer producer = r.pads[0]->streams.producer(stream);
    r.wire(r.pads[0]->world(), stream, r.w(), kMainMachine, sink);
    // It ends early, as its source fails.
    const Record claims = data_record(1, 1, wire::kMaxVarint, 100000);
    const Machine& pad = r.pads[0]->machine;
    REQUIRE(pad.stack->send(pad.network->main_link(), std::span<const Record>(&claims, 1)).accepted_records == 1);
    REQUIRE(put(producer, record(1, 1000)));
    CHECK(times_of(take(consumer, 1)) == counting(1, 1));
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

    r.connect_pads();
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
    uint32_t heard = 0, raised = 0;
    pw.on<Mark>([&](World&, Id, const Mark& mark) { heard = mark.number; });
    struct Took {
        std::vector<double> tap, step;
    };
    // A tap at a time, each raised just after what goes before it.
    const auto measure = [&](auto&& before) {
        Took took;
        for (int i = 0; i < 60; ++i) {
            std::this_thread::sleep_for(std::chrono::microseconds(int(16667 * kSlowdown)));
            before();
            const std::uint64_t began = now_ns();
            r.w().emit(entity, Mark{++raised});
            r.w().step();
            took.step.push_back(ms_since(began));
            while (heard != raised) {
                REQUIRE(ms_since(began) < double(kPatience.count()));
                pw.step();
            }
            took.tap.push_back(ms_since(began));
        }
        return took;
    };
    const Took without = measure([] {});

    constexpr size_t kFrame = 1000000;
    uint64_t made = 0;
    std::vector<double> frames_ms;
    std::thread decoder([&] {
        while (std::optional<StreamRecord> frame = consumer.next(kPatience)) {
            if (frame->bytes->size() != kFrame) break;
            frames_ms.push_back(ms_since(frame->time));
        }
    });
    // The whole frame is still to come when the tap is raised.
    const Took with = measure([&] {
        const StreamRecord frame{filled(++made, kFrame), now_ns()};
        producer.put(frame);
        while (!producer.ready() && ms_since(frame.time) < double(kPatience.count())) std::this_thread::yield();
    });
    std::this_thread::sleep_for(milliseconds(int(500 * kSlowdown)));
    producer.put({filled(0, 1), now_ns()});
    decoder.join();
    const StreamState* sent = nullptr;
    const StreamState* came = nullptr;
    REQUIRE(r.forest.until([&] {
        sent = r.w().get<StreamState>(r.end_of(r.w(), stream, r.machines[0]));
        came = pw.get<StreamState>(sink);
        return sent && came && sent->newest == made + 1 && came->newest == made + 1;
    }));
    std::printf("stream: beside %llu frames of 1 MB, of which %zu arrived in %.2f ms (median; %llu dropped before they went, %llu on the way or untaken), taps took %.2f ms (%.2f ms without), "
                "steps %.3f ms (%.3f ms without)\n",
                (unsigned long long)made, frames_ms.size(), median(frames_ms), (unsigned long long)sent->dropped, (unsigned long long)came->dropped, median(with.tap),
                median(without.tap), median(with.step), median(without.step));
    CHECK(frames_ms.size() + sent->dropped + came->dropped == made);
    CHECK(frames_ms.size() >= made / 2);
    CHECK(median(with.tap) < median(without.tap) + median(frames_ms) / 3);
    CHECK(median(with.step) < median(without.step) + 1 * kSlowdown);
}

} // namespace
} // namespace quic_test
