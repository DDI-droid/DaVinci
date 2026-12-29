// An iPad that opens a full board: what it asks for, what comes first, and that its own work goes out meanwhile.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/net/limits.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace synctest {
// A picture whose bytes come only once something draws it.
struct Picture {
    dv::Hash128 encoded;
};
} // namespace synctest

DV_FIELDS(synctest::Picture, encoded)

namespace quic_test {
namespace {

using synctest::Picture;

constexpr int kShapes = 3000;
constexpr double kApart = 100;

std::vector<std::byte> outline_of(int shape) {
    std::vector<std::byte> out = bytes(400, 1);
    std::memcpy(out.data(), &shape, sizeof(shape));
    return out;
}

// A board full of shapes in a row, made in no order, and an iPad that opens it over a slow line with nothing of its own, as each time its app starts.
struct FullBoard {
    int shapes;
    Tune tune;
    Machine main;
    dv::board::Library library{*main.world};
    Id root = library.open();
    UdpRelay line{address_of(*main.stack)};
    Machine x;
    Forest forest{main, {}};
    Id xe;
    // By their places along the row.
    std::vector<dv::Hash128> outlines = std::vector<dv::Hash128>(size_t(shapes));

    explicit FullBoard(std::optional<double> looks_at = {}, int count = kShapes, Start start = {}) : shapes(count), tune(start.tune), main(main_with_types(std::move(start))) {
        line.limit(1000000, std::chrono::milliseconds(5));
        open();
        xe = join(forest, x);
        forest.machines.clear();
        x.stop();
        World& w = *main.world;
        if (looks_at) {
            dv::ViewState view;
            view.camera.x = *looks_at;
            w.set(w.create(xe), view);
        }
        for (int i = 0; i < shapes; ++i) {
            const int at = int(int64_t(i) * 7919 % shapes);
            dv::Placement place;
            place.pos.x = at * kApart;
            const Id shape = w.create(xe, place);
            const std::vector<std::byte> outline = outline_of(at);
            outlines[size_t(at)] = w.payloads().put(outline.data(), outline.size(), w.step_number());
            w.set(shape, Shape{outlines[size_t(at)]});
        }
        forest.run(5);
    }
    void open() {
        Start start;
        start.main_address = line.address();
        start.tune = tune;
        x = joining("n4-x", dv::MachineKind::IPad, main, std::move(start));
        forest.machines.push_back(&x);
    }
    World& xw() { return *x.world; }
    // Steps as often as an iPad does, until it holds.
    template <class Predicate> bool until(Predicate&& done) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kJoinMs);
        for (auto next = std::chrono::steady_clock::now(); next < end; std::this_thread::sleep_until(next)) {
            next = std::max(next, std::chrono::steady_clock::now()) + std::chrono::milliseconds(8);
            forest.step();
            if (done()) return true;
        }
        return false;
    }
    void joined() {
        open();
        REQUIRE(until([&] { return x.sync->joined(); }));
    }
    bool here(int at) { return xw().payloads().get(outlines[size_t(at)]) != nullptr; }
    int here(int from, int to) {
        int n = 0;
        for (int at = from; at < to; ++at) n += here(at);
        return n;
    }
    int all_here() { return here(0, shapes); }
};

// A board that comes whole within the test, through the queues every machine ships with; its copy is checked while it comes, however long a step takes.
struct WholeBoard : FullBoard {
    WholeBoard() : FullBoard({}, 1000, shipped()) {
        joined();
        CHECK(until([&] { return all_here() == shapes; }));
    }
    static Start shipped() {
        Start start;
        start.tune = [](QuicConfig& config) { config.limits = dv::net::default_limits(); };
        start.sync.timing.summary_every = 5;
        return start;
    }
};

// An iPad that frees bytes nothing names after ten steps, and shows a shape.
struct FreesSoon {
    Two two;
    World& w = two.w();
    World& xw = two.xw();
    Id shape = w.create(two.xe);

    FreesSoon() : two(settings(1000000, 600), settings(5, 10)) {}
    static Start settings(uint32_t summary_every, uint64_t payload_grace) {
        Start start;
        start.sync.timing.summary_every = summary_every;
        start.sync.timing.payload_grace = payload_grace;
        return start;
    }
    dv::Hash128 put(const std::vector<std::byte>& bytes) { return w.payloads().put(bytes.data(), bytes.size(), w.step_number()); }
    bool shows(dv::Hash128 h) {
        const Shape* s = xw.alive(shape) ? xw.get<Shape>(shape) : nullptr;
        return s && s->outline == h;
    }
    // The shape has one outline, then another, until the iPad has freed the first.
    dv::Hash128 freed() {
        const dv::Hash128 first = put(outline_of(1)), second = put(outline_of(2));
        w.set(shape, Shape{first});
        REQUIRE(two.forest.until([&] { return shows(first); }));
        w.set(shape, Shape{second});
        REQUIRE(two.forest.until([&] { return shows(second) && !xw.payloads().get(first); }));
        return first;
    }
};

} // namespace

TEST_CASE("sync: an iPad that opens a full board asks for none of the payloads that come with it") {
    WholeBoard b;
    // What its own code reads, such as the list of its systems, is all it asks for.
    CHECK(b.x.sync->asks() < 10);
    CHECK(b.x.sync->held() == 0);
}

TEST_CASE("sync: an iPad that opens a full board over a slow line is sent hardly more than the board") {
    WholeBoard b;
    const auto line = b.main.stack->link_stats(b.main.network->link_of(dv::machines::end_to(*b.main.world, dv::kMainMachine, b.xe)));
    REQUIRE(line);
    // A shape is 400 bytes of outline and about 130 of its own.
    CHECK(line->bytes_sent < uint64_t(b.shapes) * 900);
}

TEST_CASE("sync: a payload that doesn't come is asked for again, each time after twice as long, and goes in once the other side has it") {
    Start main_start, x_start;
    main_start.sync.timing.summary_every = 1000000;
    x_start.sync.timing.pull_wait = 10;
    Two t(std::move(main_start), std::move(x_start));
    const std::vector<std::byte> late = outline_of(1);
    const dv::Hash128 h = dv::content_hash(late.data(), late.size());
    const Id shape = make(t.w(), t.xe, 1);
    t.w().set(shape, Shape{h});
    REQUIRE(t.forest.until([&] { return t.x.sync->held() == 1; }));

    std::vector<uint64_t> asked;
    for (uint64_t before = t.x.sync->asks(); asked.size() < 6 && t.forest.until([&] { return t.x.sync->asks() > before; }); before = t.x.sync->asks())
        asked.push_back(t.xw().step_number());
    REQUIRE(asked.size() == 6);
    for (size_t i = 2; i < asked.size(); ++i) {
        CAPTURE(i);
        CHECK(asked[i] - asked[i - 1] == 2 * (asked[i - 1] - asked[i - 2]));
    }

    CHECK(!t.xw().alive(shape));
    t.w().payloads().put(late.data(), late.size(), t.w().step_number());
    REQUIRE(t.forest.until([&] { return t.x.sync->held() == 0; }));
    REQUIRE(t.xw().get<Shape>(shape));
    CHECK(t.xw().get<Shape>(shape)->outline == h);
}

TEST_CASE("sync: a payload that won't come unasked is asked for, however much else the iPad's code goes on fetching") {
    FreesSoon b;
    const std::vector<std::byte> outline = outline_of(1);
    const dv::Hash128 h = dv::content_hash(outline.data(), outline.size());
    int bytes_at = 0;
    SUBCASE("the iPad had it before and has freed it") { REQUIRE(b.freed() == h); }
    SUBCASE("the main node gets its bytes only after it named them") { bytes_at = 10; }
    b.w.set(b.shape, Shape{h});
    for (int step = 0; step < 100 && !b.shows(h); ++step) {
        if (step == bytes_at) b.put(outline);
        if (step % 5 == 0) b.xw.payloads().fetch(b.put(bytes(2000, uint8_t(step))), b.xw.step_number());
        b.two.forest.run(1);
    }
    CHECK(b.shows(h));
}

TEST_CASE("sync: a payload the iPad had before and has freed is asked for in the step that names it again") {
    FreesSoon b;
    const dv::Hash128 h = b.freed();
    const uint64_t asks = b.two.x.sync->asks();
    b.put(outline_of(1));
    b.w.set(b.shape, Shape{h});
    REQUIRE(b.two.forest.until([&] { return b.two.x.sync->held() == 1; }));
    CHECK(b.two.x.sync->asks() == asks + 1);
    CHECK(b.two.forest.until([&] { return b.shows(h); }));
}

TEST_CASE("sync: what is made on an iPad as its code asks for thousands of payloads at once is on the main node before a tenth of them have come") {
    Two t;
    std::vector<dv::Hash128> pictures;
    for (int i = 0; i < kShapes; ++i) {
        const std::vector<std::byte> picture = outline_of(i);
        pictures.push_back(t.w().payloads().put(picture.data(), picture.size(), t.w().step_number()));
    }
    for (dv::Hash128 h : pictures) t.xw().payloads().fetch(h, t.xw().step_number());
    const Id drawn = make(t.xw(), t.xe, 7);
    CHECK(t.forest.until([&] { return note_of(t.w(), drawn) == 7; }));
    CHECK(std::count_if(pictures.begin(), pictures.end(), [&](dv::Hash128 h) { return t.xw().payloads().get(h) != nullptr; }) < kShapes / 10);
}

TEST_CASE("sync: what an iPad's code asks for on a full board comes before most of what the board sends by itself") {
    FullBoard b;
    World& w = *b.main.world;
    const std::vector<std::byte> picture = bytes(2000, 7);
    const dv::Hash128 h = w.payloads().put(picture.data(), picture.size(), w.step_number());
    w.set(w.create(b.xe), Picture{h});
    b.joined();
    CHECK(b.until([&] { return b.xw().payloads().fetch(h, b.xw().step_number()) != nullptr; }));
    CHECK(b.all_here() < kShapes / 2);
}

TEST_CASE("sync: what is made on an iPad right after it opened a full board is on the main node while most of the board is still on its way") {
    FullBoard b;
    b.joined();
    const Id drawn = make(b.xw(), b.xe, 7);
    CHECK(b.until([&] { return note_of(*b.main.world, drawn) == 7; }));
    CHECK(b.all_here() < kShapes / 2);
}

TEST_CASE("sync: an iPad that opens a full board gets first what is nearest to where it looked last, or to the middle of the board the first time") {
    std::optional<double> looks_at;
    SUBCASE("it looked at the far end") { looks_at = (kShapes - 1) * kApart; }
    SUBCASE("it never looked anywhere") {}
    FullBoard b(looks_at);
    b.joined();
    const int from = looks_at ? kShapes - 100 : 0;
    CHECK(b.until([&] { return b.here(from, from + 100) == 100; }));
    CHECK(b.all_here() < kShapes / 4);
}

TEST_CASE("sync: a payload asked for as the main node went away is asked for again once it is back") {
    ScratchDir dir;
    const std::vector<std::byte> picture = bytes(2000, 7);
    dv::Hash128 h;
    std::string address;
    Machine x;
    Id xe;
    std::unique_ptr<UdpRelay> relay;
    {
        Machine main = main_with_types();
        World& w = *main.world;
        dv::save::Saver saver(w, dir.path, 9);
        address = address_of(*main.stack);
        relay = std::make_unique<UdpRelay>(address);
        Start x_start;
        x_start.tune = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
        x_start.main_address = relay->address();
        // Asking again because it is late takes longer than this test.
        x_start.sync.timing.pull_wait = 1000000;
        x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
        Forest forest{main, {&x}};
        xe = join(forest, x);
        h = w.payloads().put(picture.data(), picture.size(), w.step_number());
        w.set(w.create(xe), Picture{h});
        forest.run(10);
        saver.flush();
        relay->block(true);
        CHECK(!x.world->payloads().fetch(h, x.world->step_number()));
        forest.run(20);
        CHECK(x.sync->wanted() == 1);
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    loaded.world->payloads().backing = dv::save::payload_reader(dir.path);
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    Machine main = main_node("n4-main", std::move(restart));
    Forest forest{main, {&x}};
    relay->block(false);
    REQUIRE(forest.until([&] { return main.sync->joined(xe) && x.sync->joined() && x.sync->run() == main.sync->run(); }, 4 * kJoinMs));
    CHECK(forest.until([&] { return x.world->payloads().get(h) != nullptr; }));
}

} // namespace quic_test
