// An iPad that opens a full board: what it asks for, what comes first, and that its own work goes out meanwhile.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/lib/loader.hpp"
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
// Outlines in a record of 64 KB, each with its length and 40 bytes about it.
constexpr int kInRecord = 148;

std::vector<std::byte> outline_of(int shape, size_t size = 400) {
    std::vector<std::byte> out = bytes(size, 1);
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
    std::vector<Id> ids = std::vector<Id>(size_t(shapes));

    explicit FullBoard(std::optional<double> looks_at = {}, int count = kShapes, Start start = {}, size_t outline_bytes = 400) : shapes(count), tune(start.tune), main(main_with_types(std::move(start))) {
        line.limit(1000000, std::chrono::milliseconds(5));
        open();
        xe = join(forest, x);
        const LinkId link = link_to_x();
        // Steps it hasn't taken would fill their channel for the next app.
        REQUIRE(until([&] { return main.stack->link_stats(link)->held_records < 4; }));
        forest.machines.clear();
        x.stop();
        REQUIRE(forest.until([&] { return main.network->epoch(link) == 0; }));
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
            const Id shape = ids[size_t(at)] = w.create(xe, place);
            if (!outline_bytes) continue;
            const std::vector<std::byte> outline = outline_of(at, outline_bytes);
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
    // From the next app on the line is the one way between the two, after a break too: the main node names no other address, and the iPad listens nowhere, as the app does.
    void only_the_line() {
        main.world->system(World::Phase::Receive, "test.line", [at = *dv::machines::parse(line.address())](World& w) {
            const dv::Addresses* named = w.get<dv::Addresses>(dv::kMainMachine);
            if (named && std::memcmp(named->list, &at, sizeof(at)) != 0) w.set(dv::kMainMachine, dv::Addresses{{at}, 1, {}});
        });
        tune = [before = tune](QuicConfig& config) {
            if (before) before(config);
            config.listen.clear();
        };
        forest.run(1);
    }
    World& xw() { return *x.world; }
    LinkId link_to_x() { return main.network->link_of(dv::machines::end_to(*main.world, dv::kMainMachine, xe)); }
    // Counted on the iPad, as the main node also counts a dial that the iPad drops because an address named earlier answers.
    uint64_t connections() { return x.stack->link_stats(x.network->main_link())->connections; }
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
    void pass(int steps) {
        until([&] { return --steps == 0; });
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

// Keeps all threads busy that check payloads beside this world's steps, until it ends.
struct BusyBeside {
    explicit BusyBeside(World& w) {
        static uint64_t job = 0;
        for (int i = 0; i < 32; ++i)
            w.payloads().loader->check({++job, 1}, [busy = busy] {
                while (*busy) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return dv::Loader::Done{[](World&) {}, 0};
            });
    }
    ~BusyBeside() { end(); }
    void end() { *busy = false; }

private:
    std::shared_ptr<std::atomic<bool>> busy = std::make_shared<std::atomic<bool>>(true);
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
    const auto line = b.main.stack->link_stats(b.link_to_x());
    REQUIRE(line);
    // A shape is 400 bytes of outline and about 130 of its own.
    CHECK(line->bytes_sent < uint64_t(b.shapes) * 900);
}

TEST_CASE("sync: the small payloads of a full board come several to a record") {
    WholeBoard b;
    // Seven records of 64 KB hold them.
    CHECK(b.x.sync->payload_records() < 15);
}

TEST_CASE("sync: the board itself comes before most of what its entities show") {
    FullBoard b({}, 10000, WholeBoard::shipped());
    b.joined();
    // The nearest come beside it.
    CHECK(b.x.sync->payload_records() < 3);
}

TEST_CASE("sync: an app that starts again is sent nothing that waited for the one before it") {
    FullBoard b({}, 10000, WholeBoard::shipped());
    const LinkId link = b.link_to_x();
    REQUIRE(link);
    b.open();
    // It connects and asks to join in the middle of a main node's step, after that step has looked at its links.
    const auto asked = [&] {
        b.xw().step();
        return b.main.stack->link_stats(link)->inbound_bytes > 0;
    };
    const auto held = [&] { return b.main.stack->link_stats(link)->held_records; };
    uint64_t before = 0;
    b.main.world->system("test.meanwhile", [&](World&) {
        REQUIRE(wait_until(asked, kJoinMs));
        before = held();
    }, dv::once());
    b.main.world->step();
    REQUIRE(b.main.network->epoch(link) == 0);
    CHECK(held() <= before);
    REQUIRE(b.until([&] { return b.x.sync->joined(); }));
    CHECK(b.x.sync->payload_records() < 3);
}

// A line that brings small payloads faster than an iPad takes them in.
struct FastLine : FullBoard {
    explicit FastLine(int count = 10000, size_t outline_bytes = 400) : FullBoard({}, count, WholeBoard::shipped(), outline_bytes) {
        line.limit(100000000, std::chrono::milliseconds(0));
    }
    // Records of them that wait on the iPad.
    int waiting() { return int(x.sync->payload_records()) - all_here() / kInRecord; }
};

TEST_CASE("sync: small payloads come as fast as the line brings them, and an iPad takes in only so many each step") {
    FastLine b;
    b.open();
    int before = 0, most = 0, waited = 0;
    CHECK(b.until([&] {
        const int now = b.all_here();
        most = std::max(most, now - before);
        waited = std::max(waited, b.waiting());
        before = now;
        return now == b.shapes;
    }));
    CHECK(most <= kInRecord);
    CHECK(waited > 8);
    CHECK(b.x.sync->asks() < 10);
    // Nor is what waits there sent again by the hash check.
    const auto sent = b.main.stack->link_stats(b.link_to_x());
    REQUIRE(sent);
    CHECK(sent->record_stream_bytes < uint64_t(b.shapes) * 600);
}

TEST_CASE("sync: an iPad takes in 64 payloads a step, also of 20 KB, when that many wait") {
    FastLine b(300, 20000);
    b.joined();
    // What opened the board is taken in first: only the iPad steps, until its link is empty.
    REQUIRE(wait_until(
        [&] {
            b.xw().step();
            return b.main.stack->link_stats(b.link_to_x())->held_records == 0;
        },
        kJoinMs));
    for (int i = 0; i < 5; ++i) b.xw().step();
    const LinkId link = b.x.network->main_link();
    // The 32 records that can be under way hold 96 of them.
    REQUIRE(wait_until(
        [&] {
            b.main.world->step();
            return b.x.stack->link_stats(link)->inbound_bytes > 95 * 20000;
        },
        kJoinMs));
    const int before = b.all_here();
    b.xw().step();
    CHECK(b.all_here() - before >= 64);
}

// Shapes that an iPad made, whose outlines wait on the main node's link, with others joined that made nothing.
struct Drawn {
    Two t;
    std::vector<Machine> others;
    std::vector<dv::Hash128> outlines;
    explicit Drawn(int count, int with = 0, Start start = WholeBoard::shipped()) : t(std::move(start), WholeBoard::shipped()), others(size_t(with)) {
        for (int i = 0; i < with; ++i) {
            others[size_t(i)] = joining("n5-other" + std::to_string(i), dv::MachineKind::IPad, t.main, WholeBoard::shipped());
            t.forest.machines.push_back(&others[size_t(i)]);
            join(t.forest, others[size_t(i)]);
        }
        std::vector<Id> shapes;
        for (int i = 0; i < count; ++i) shapes.push_back(t.xw().create(t.xe));
        REQUIRE(t.forest.until([&] { return t.w().alive(shapes.back()); }));
        for (int i = 0; i < count; ++i) {
            const std::vector<std::byte> outline = outline_of(i);
            outlines.push_back(t.xw().payloads().put(outline.data(), outline.size(), t.xw().step_number()));
            t.xw().set(shapes[size_t(i)], Shape{outlines.back()});
        }
        const LinkId link = t.main.network->link_of(dv::machines::end_to(t.w(), dv::kMainMachine, t.xe));
        uint64_t before = 0;
        REQUIRE(wait_until(
            [&] {
                t.xw().step();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                const uint64_t now = t.main.stack->link_stats(link)->inbound_bytes;
                return std::exchange(before, now) == now && now > uint64_t(count) * 440;
            },
            kJoinMs));
    }
    int here() {
        return int(std::count_if(outlines.begin(), outlines.end(), [&](dv::Hash128 h) { return t.w().payloads().get(h) != nullptr; }));
    }
};

TEST_CASE("sync: the main node takes in hundreds of small payloads from an iPad in the step they came") {
    Drawn d(400);
    const uint64_t before = d.t.main.sync->payload_records();
    d.t.w().step();
    const int records = int(d.t.main.sync->payload_records() - before);
    REQUIRE(records > 1);
    CHECK(d.here() == std::min(records * kInRecord, 400));
}

TEST_CASE("sync: of more small payloads than that the main node takes in about 1,000 a step, and all are there after a few") {
    constexpr int kDrawn = 3000;
    Start start = WholeBoard::shipped();
    int others = 0;
    SUBCASE("from the only iPad") {}
    SUBCASE("with others that send nothing, and aren't asked for what waits") {
        others = 3;
        start.sync.timing.pull_wait = 1;
    }
    Drawn d(kDrawn, others, std::move(start));
    const uint64_t asks = d.t.main.sync->asks();
    int before = d.here(), most = 0, steps = 0;
    REQUIRE(before == 0);
    for (; before < kDrawn && steps < 10; ++steps) {
        d.t.w().step();
        const int now = d.here();
        most = std::max(most, now - before);
        before = now;
    }
    CHECK(before == kDrawn);
    CHECK(most > 900);
    CHECK(most < 1200);
    CHECK(steps < 6);
    CHECK(d.t.main.sync->asks() == asks);
}

TEST_CASE("sync: what the main node makes shows on an iPad while small payloads still wait there") {
    FastLine b;
    b.joined();
    REQUIRE(b.until([&] { return b.waiting() > 4; }));
    const Id fresh = make(*b.main.world, b.xe, 7);
    CHECK(b.until([&] { return note_of(b.xw(), fresh) == 7; }));
    CHECK(b.waiting() > 0);
}

TEST_CASE("sync: what the main node makes while a full board comes shows on an iPad ahead of the rest of the board, also as it grows") {
    FullBoard b({}, 10000, WholeBoard::shipped());
    bool on_the_ipad = false;
    SUBCASE("while the rest waits on the main node") {}
    SUBCASE("while the rest waits on the iPad") { on_the_ipad = true; }
    if (on_the_ipad) b.line.limit(100000000, std::chrono::milliseconds(0));
    b.joined();
    if (on_the_ipad) REQUIRE(b.until([&] { return int(b.x.sync->payload_records()) >= b.shapes / kInRecord; }));
    REQUIRE(b.all_here() < b.shapes / 4);
    World& w = *b.main.world;
    const Id fresh = w.create(b.xe, dv::Placement{});
    std::vector<std::byte> outline = outline_of(b.shapes);
    for (int version = 0; version < 3; ++version) {
        outline.insert(outline.end(), 20, std::byte(version));
        const dv::Hash128 h = w.payloads().put(outline.data(), outline.size(), w.step_number());
        w.set(fresh, Shape{h});
        CHECK(b.until([&] {
            const Shape* s = b.xw().alive(fresh) ? b.xw().get<Shape>(fresh) : nullptr;
            return s && s->outline == h;
        }));
    }
    CHECK(b.all_here() < b.shapes / 2);
}

TEST_CASE("sync: what code on an iPad fetches while a full board comes is asked for once, however long it takes") {
    FullBoard b({}, 5000, WholeBoard::shipped());
    World& w = *b.main.world;
    // Longer on its way than an iPad waits before it asks again, also where steps are slow.
    const std::vector<std::byte> photo = bytes(1000 * kKiB, 3);
    const dv::Hash128 h = w.payloads().put(photo.data(), photo.size(), w.step_number());
    b.joined();
    const uint64_t asks = b.x.sync->asks();
    b.x.sync->want(h);
    int steps = 0;
    CHECK(b.until([&] { return ++steps, b.xw().payloads().get(h) != nullptr; }));
    REQUIRE(steps > 60);
    REQUIRE(b.all_here() < b.shapes);
    CHECK(b.x.sync->asks() - asks == 1);
}

TEST_CASE("sync: a payload that grows goes on showing while its first version is still on its way, lost at first") {
    FullBoard b({}, 1, WholeBoard::shipped());
    b.line.limit(10000000, std::chrono::milliseconds(75));
    b.joined();
    REQUIRE(b.until([&] { return b.here(0); }));
    b.pass(60);
    World& w = *b.main.world;
    const Id shape = w.create(b.xe, dv::Placement{});
    std::vector<std::byte> outline = outline_of(1);
    const auto show = [&] { w.set(shape, Shape{w.payloads().put(outline.data(), outline.size(), w.step_number())}); };
    const auto shown = [&] {
        const Shape* s = b.xw().alive(shape) ? b.xw().get<Shape>(shape) : nullptr;
        return s ? s->outline : dv::Hash128{};
    };
    const uint64_t asks = b.x.sync->asks();
    b.line.drop_next(UdpRelay::From::Server, 400, 1000);
    show();
    int steps = 0, versions = 0;
    dv::Hash128 last;
    b.until([&] {
        if (++steps % 4 == 0) {
            outline.insert(outline.end(), 20, std::byte(steps));
            show();
        }
        versions += shown() != last;
        last = shown();
        return steps == 120;
    });
    CHECK(b.line.dropped() == 1);
    CHECK(versions > 12);
    CHECK(b.until([&] { return shown() == dv::content_hash(outline.data(), outline.size()); }));
    CHECK(b.x.sync->asks() - asks <= 1);
}

TEST_CASE("sync: a payload that grows while its first version waits on the iPad isn't asked for") {
    FastLine b;
    World& w = *b.main.world;
    dv::Placement far_end;
    far_end.pos.x = b.shapes * kApart;
    const Id shape = w.create(b.xe, far_end);
    std::vector<std::byte> outline = outline_of(b.shapes);
    const auto show = [&] {
        const dv::Hash128 h = w.payloads().put(outline.data(), outline.size(), w.step_number());
        w.set(shape, Shape{h});
        return h;
    };
    const dv::Hash128 first = show();
    b.forest.run(2);
    b.joined();
    REQUIRE(b.until([&] { return int(b.x.sync->payload_records()) > b.shapes / kInRecord; }));
    // Until the main node knows it arrived.
    b.pass(6);
    REQUIRE(!b.xw().payloads().get(first));
    const uint64_t asks = b.x.sync->asks();
    dv::Hash128 latest;
    for (int time = 0; time < 8; ++time) {
        outline.insert(outline.end(), 20, std::byte(time));
        latest = show();
        b.forest.run(1);
    }
    CHECK(b.until([&] {
        const Shape* s = b.xw().alive(shape) ? b.xw().get<Shape>(shape) : nullptr;
        return s && s->outline == latest;
    }));
    CHECK(b.x.sync->asks() - asks <= 1);
}

TEST_CASE("sync: small payloads don't wait for a big one in front of them") {
    FullBoard b({}, 1000, WholeBoard::shipped());
    World& w = *b.main.world;
    const std::vector<std::byte> big = bytes(2 * 1024 * kKiB, 3);
    const dv::Hash128 h = w.payloads().put(big.data(), big.size(), w.step_number());
    w.set(w.create(b.xe, dv::Placement{}), Shape{h});
    b.forest.run(2);
    b.joined();
    CHECK(b.until([&] { return b.all_here() == b.shapes; }));
    CHECK(!b.xw().payloads().get(h));
    CHECK(b.until([&] { return b.xw().payloads().get(h) != nullptr; }));
}

TEST_CASE("sync: a value never shows without its payload, also when a move into something that still waits comes between it and the next") {
    Two t;
    World& w = t.w();
    const std::vector<std::byte> first = bytes(400, 2), around = bytes(400, 3), newest = bytes(400, 4);
    const auto named = [](const std::vector<std::byte>& outline) { return Shape{dv::content_hash(outline.data(), outline.size())}; };
    const Id shape = w.create(t.xe);
    REQUIRE(t.forest.until([&] { return t.xw().alive(shape); }));
    // The main node has the bytes of the first and of the group only later.
    w.set(shape, named(first));
    t.forest.run(3);
    const Id group = w.create(t.xe, named(around));
    REQUIRE(w.set_parent(shape, group));
    t.forest.run(3);
    w.set(shape, Shape{w.payloads().put(newest.data(), newest.size(), w.step_number())});
    int without = 0;
    const auto shown = [&] {
        const Shape* s = t.xw().get<Shape>(shape);
        without += s && !t.xw().payloads().get(s->outline);
        return s ? s->outline : dv::Hash128{};
    };
    REQUIRE(t.forest.until([&] { return shown(), t.xw().payloads().get(named(newest).outline) != nullptr; }));
    CHECK(!shown());
    w.payloads().put(around.data(), around.size(), w.step_number());
    CHECK(t.forest.until([&] { return shown() == named(newest).outline; }));
    CHECK(without == 0);
    CHECK(t.xw().parent(shape) == group);
}

TEST_CASE("sync: a big payload that changes in every step shows all the while, and holds up no other") {
    constexpr int kSteps = 120, kOtherAt = 60;
    Two t(WholeBoard::shipped(), WholeBoard::shipped());
    World *from = &t.w(), *to = &t.xw();
    size_t size = 300 * kKiB;
    bool grows = false;
    SUBCASE("made anew on the main node") {}
    SUBCASE("made anew on the main node, small enough to be checked in the step") { size = 100 * kKiB; }
    SUBCASE("made anew on an iPad") { std::swap(from, to); }
    SUBCASE("growing on the main node") { grows = true; }
    SUBCASE("growing on an iPad") {
        std::swap(from, to);
        grows = true;
    }
    std::vector<dv::Hash128> made;
    const auto put = [&](const std::vector<std::byte>& outline) { return Shape{from->payloads().put(outline.data(), outline.size(), from->step_number())}; };
    const auto shown = [&](Id shape) {
        const Shape* s = to->alive(shape) ? to->get<Shape>(shape) : nullptr;
        return s ? s->outline : dv::Hash128{};
    };
    std::vector<std::byte> outline = bytes(size, 3);
    const Id big = from->create(t.xe);
    Id other;
    dv::Hash128 last;
    int versions = 0, other_after = 0;
    auto next = std::chrono::steady_clock::now();
    const auto step = [&] {
        t.forest.step();
        const dv::Hash128 now = shown(big);
        versions += now != std::exchange(last, now);
        if (other && !shown(other)) ++other_after;
        next = std::max(next, std::chrono::steady_clock::now()) + std::chrono::milliseconds(8);
        std::this_thread::sleep_until(next);
    };
    // Whole versions can be too much for the line of a busy machine: there one of the last four has come before the next is made.
    const auto keeps_up = [&] { return grows || made.size() < 4 || std::any_of(made.end() - 4, made.end(), [&](dv::Hash128 h) { return to->payloads().has(h); }); };
    for (int i = 0; i < kSteps; ++i) {
        for (int waits = 0; !keeps_up() && waits < 1000; ++waits) step();
        if (grows) outline.insert(outline.end(), 20, std::byte(i));
        else outline[0] = std::byte(i);
        const Shape shape = put(outline);
        made.push_back(shape.outline);
        from->set(big, shape);
        if (i == kOtherAt) {
            other = from->create(t.xe);
            from->set(other, put(outline_of(i)));
        }
        step();
    }
    CHECK(versions > kSteps / 2);
    CHECK(shown(other));
    CHECK(other_after < 10 * kSlowdown);
}

TEST_CASE("sync: a record of several payloads is taken in whole in the step it came, however big one of them is") {
    Two t(WholeBoard::shipped(), WholeBoard::shipped());
    dv::Writer record;
    std::vector<dv::Hash128> sent;
    for (const std::vector<std::byte>& payload : {bytes(300 * kKiB, 5), outline_of(1)}) {
        sent.push_back(dv::content_hash(payload.data(), payload.size()));
        record.var(5 * sizeof(uint64_t) + payload.size());
        for (uint64_t v : {sent.back().lo, sent.back().hi, uint64_t(0), uint64_t(0), uint64_t(0)}) record.u64(v);
        record.raw(payload.data(), payload.size());
    }
    const uint64_t records = t.main.sync->payload_records();
    send_raw(t.forest, t.x, dv::sync::kPayloadChannels, std::move(record.buf()));
    REQUIRE(t.forest.until([&] { return t.main.sync->payload_records() == records + 1; }));
    for (dv::Hash128 h : sent) CHECK(t.w().payloads().get(h));
}

TEST_CASE("sync: a big payload is checked beside the steps; until it is, nobody asks for it again, and of what comes meanwhile only the newest version shows after it") {
    Start start = WholeBoard::shipped();
    start.sync.timing.pull_wait = 300;
    Two t(WholeBoard::shipped(), std::move(start));
    BusyBeside others(t.xw());
    t.forest.run(2);

    const uint64_t before = t.x.sync->payload_bytes(), asks = t.x.sync->asks();
    std::vector<std::byte> photo = bytes(kMiB, 3);
    size_t sent = photo.size();
    const Id shape = make(t.w(), t.xe, 1);
    const auto show = [&] {
        const dv::Hash128 h = t.w().payloads().put(photo.data(), photo.size(), t.w().step_number());
        t.w().set(shape, Shape{h});
        return h;
    };
    // With steps a millisecond apart nothing is late while it is on its way.
    const auto comes = [&](uint64_t records) {
        return t.forest.until([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return t.x.sync->payload_records() == records;
        });
    };
    const uint64_t records = t.x.sync->payload_records();
    dv::Hash128 latest = show();
    std::vector<dv::Hash128> expected{latest}, shown;
    REQUIRE(comes(records + 1));
    CHECK(!t.xw().payloads().get(latest));
    SUBCASE("it stays as it is") {}
    SUBCASE("it grows") {
        for (uint64_t more = 1; more <= 3; ++more) {
            photo.insert(photo.end(), 20, std::byte(more));
            sent += 20;
            latest = show();
            REQUIRE(comes(records + 1 + more));
        }
        expected.push_back(latest);
    }
    t.forest.run(400);
    CHECK(t.x.sync->held() == 1);
    CHECK(t.x.sync->asks() == asks);
    others.end();
    CHECK(t.forest.until([&] {
        const Shape* s = t.xw().alive(shape) ? t.xw().get<Shape>(shape) : nullptr;
        if (s && s->outline && (shown.empty() || shown.back() != s->outline)) shown.push_back(s->outline);
        return t.x.sync->held() == 0;
    }));
    CHECK(shown == expected);
    CHECK(t.x.sync->payload_bytes() - before == sent);

    // A few bytes more are hashed with all the others, so beside the steps too.
    BusyBeside again(t.xw());
    t.forest.run(2);
    photo.insert(photo.end(), 20, std::byte(9));
    const uint64_t came = t.x.sync->payload_records();
    latest = show();
    REQUIRE(comes(came + 1));
    CHECK(!t.xw().payloads().get(latest));
    again.end();
    CHECK(t.forest.until([&] { return t.xw().payloads().get(latest) != nullptr; }));
    CHECK(t.x.sync->payload_bytes() - before == sent + 20);
}

TEST_CASE("sync: a big payload whose bytes aren't the ones its hash names is reported, and never here") {
    Two t(WholeBoard::shipped(), WholeBoard::shipped());
    std::vector<std::string> reports;
    t.w().on_error = [&](const std::string& m) { reports.push_back(m); };
    const std::vector<std::byte> claimed = bytes(kMiB, 5), sent = bytes(kMiB, 6);
    const dv::Hash128 h = dv::content_hash(claimed.data(), claimed.size());
    dv::Writer record;
    for (uint64_t v : {h.lo, h.hi, uint64_t(0), uint64_t(0), uint64_t(0)}) record.u64(v);
    record.raw(sent.data(), sent.size());
    send_raw(t.forest, t.x, dv::sync::kPayloadChannels | 7, std::move(record.buf()));
    CHECK(t.forest.until([&] { return std::any_of(reports.begin(), reports.end(), [](const std::string& m) { return m.find("arrived damaged") != std::string::npos; }); }));
    CHECK(!t.w().payloads().get(h));
}

TEST_CASE("sync: a payload that several entities name comes with the nearest of them") {
    FullBoard b((kShapes - 1) * kApart);
    World& w = *b.main.world;
    dv::Placement far_end;
    far_end.pos.x = (kShapes - 1) * kApart;
    w.set(w.create(b.xe, far_end), Shape{b.outlines[0]});
    b.forest.run(2);
    b.joined();
    CHECK(b.until([&] { return b.here(0); }));
    CHECK(b.all_here() < kShapes / 4);
}

TEST_CASE("sync: an iPad whose connection breaks while a full board comes gets the rest once it is back, and nothing twice") {
    uint64_t unbroken = 0;
    {
        WholeBoard whole;
        unbroken = whole.x.sync->payload_records();
    }
    FullBoard b({}, 1000, WholeBoard::shipped());
    b.only_the_line();
    b.joined();
    REQUIRE(b.all_here() < b.shapes / 2);
    const LinkId link = b.link_to_x();
    const uint64_t connections = b.connections();
    REQUIRE(QuicStackTesting::break_connection(*b.main.stack, link));
    CHECK(b.until([&] { return b.all_here() == b.shapes; }));
    CHECK(b.connections() == connections + 1);
    CHECK(b.x.sync->held() == 0);
    // What its own code reads may come by itself.
    CHECK(b.x.sync->payload_records() <= unbroken + b.x.sync->asks());
}

TEST_CASE("sync: a line that is silent for a while as a full board comes brings no questions, and nothing comes twice") {
    int silent_ms = 300;
    SUBCASE("for 300 ms") {}
    SUBCASE("for a second") { silent_ms = 1000; }
    const auto records = [](int silent) {
        FullBoard b({}, kShapes, WholeBoard::shipped());
        b.joined();
        REQUIRE(b.until([&] { return b.all_here() > 500; }));
        REQUIRE(b.all_here() < kShapes / 2);
        if (silent) {
            b.line.block(true);
            b.pass(silent / 8);
            b.line.block(false);
        }
        CHECK(b.until([&] { return b.all_here() == kShapes; }));
        CHECK(b.x.sync->asks() < 10);
        return b.x.sync->payload_records() - std::min(b.x.sync->payload_records(), b.x.sync->asks());
    };
    CHECK(records(silent_ms) <= records(0));
}

TEST_CASE("sync: a payload that is missing is asked for soon after a silent line is back, and not before") {
    FullBoard b({}, 1, WholeBoard::shipped());
    b.joined();
    REQUIRE(b.until([&] { return b.all_here() == 1; }));
    const std::vector<std::byte> late = outline_of(1);
    World& w = *b.main.world;
    w.set(w.create(b.xe), Shape{dv::content_hash(late.data(), late.size())});
    REQUIRE(b.until([&] { return b.x.sync->held() == 1; }));
    const uint64_t asks = b.x.sync->asks();
    b.line.block(true);
    b.pass(125);
    CHECK(b.x.sync->asks() == asks);
    b.line.block(false);
    int steps = 0;
    CHECK(b.until([&] { return ++steps, b.x.sync->asks() > asks; }));
    CHECK(steps < 60);
}

TEST_CASE("sync: long steps of an iPad are no silent line: what is missing is asked for after as many steps as ever") {
    Start x_start;
    x_start.sync.timing.pull_wait = 5;
    Two t({}, std::move(x_start));
    const std::vector<std::byte> late = outline_of(1);
    t.w().set(make(t.w(), t.xe, 1), Shape{dv::content_hash(late.data(), late.size())});
    REQUIRE(t.forest.until([&] { return t.x.sync->held() == 1; }));
    const uint64_t asks = t.x.sync->asks();
    for (int step = 0; step < 20; ++step) {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        t.forest.step();
    }
    CHECK(t.x.sync->asks() > asks + 1);
}

TEST_CASE("sync: a payload that came with others sends only its new bytes when it grows") {
    Two t;
    World& w = t.w();
    std::vector<Id> shapes;
    std::vector<std::vector<std::byte>> outlines;
    const auto show = [&](size_t i) {
        const std::vector<std::byte>& outline = outlines[i];
        w.set(shapes[i], Shape{w.payloads().put(outline.data(), outline.size(), w.step_number())});
    };
    const auto shown = [&] {
        for (size_t i = 0; i < shapes.size(); ++i) {
            const Shape* s = t.xw().alive(shapes[i]) ? t.xw().get<Shape>(shapes[i]) : nullptr;
            const dv::PayloadBytes* outline = s ? t.xw().payloads().get(s->outline) : nullptr;
            if (!outline || !(*outline == std::span<const std::byte>(outlines[i]))) return false;
        }
        return true;
    };
    for (int i = 0; i < 10; ++i) {
        shapes.push_back(w.create(t.xe));
        outlines.push_back(outline_of(i));
        show(size_t(i));
    }
    REQUIRE(t.forest.until(shown));
    // Until the main node knows they arrived.
    t.forest.run(100);
    for (int time = 0; time < 3; ++time) {
        const uint64_t before = t.x.sync->payload_bytes();
        for (size_t i = 0; i < shapes.size(); ++i) {
            outlines[i].insert(outlines[i].end(), 20, std::byte(time));
            show(i);
        }
        REQUIRE(t.forest.until(shown));
        CHECK(t.x.sync->payload_bytes() - before == 20 * shapes.size());
    }
}

TEST_CASE("sync: a payload that grows while a full board still comes isn't asked for either") {
    FullBoard b;
    World& w = *b.main.world;
    dv::Placement far_end;
    far_end.pos.x = kShapes * kApart;
    const Id shape = w.create(b.xe, far_end);
    std::vector<std::byte> outline = outline_of(kShapes);
    const auto show = [&] { w.set(shape, Shape{w.payloads().put(outline.data(), outline.size(), w.step_number())}); };
    show();
    b.forest.run(2);
    b.joined();
    for (int time = 0; time < 20; ++time) {
        outline.insert(outline.end(), 20, std::byte(time));
        show();
        b.forest.run(1);
    }
    CHECK(b.until([&] {
        const Shape* s = b.xw().alive(shape) ? b.xw().get<Shape>(shape) : nullptr;
        return s && s->outline == dv::content_hash(outline.data(), outline.size());
    }));
    CHECK(b.x.sync->asks() < 10);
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

// A board of 10,000 things that show without bytes of their own, over a line that brings a tenth of them in some 130 ms.
struct PlainBoard : FullBoard {
    static constexpr int kThings = 10000;
    explicit PlainBoard(std::optional<double> looks_at = {}, Start start = {}) : FullBoard(looks_at, kThings, std::move(start), 0) {}
    bool there(int at) { return xw().alive(ids[size_t(at)]); }
    int all_there() {
        return int(std::count_if(ids.begin(), ids.end(), [&](Id id) { return xw().alive(id); }));
    }
    bool everywhere(Id id, int32_t value) { return note_of(*main.world, id) == value && note_of(xw(), id) == value; }
    uint64_t sent() { return main.stack->link_stats(link_to_x())->bytes_sent; }
};

TEST_CASE("sync: a full board comes in pieces, the nearest first, and the iPad works from the first one on") {
    std::optional<double> looks_at;
    SUBCASE("it looked at the far end") { looks_at = (PlainBoard::kThings - 1) * kApart; }
    SUBCASE("it never looked anywhere") {}
    PlainBoard b(looks_at);
    int whole = 0, had = 0, most = 0, at_first = 0, farthest = -1;
    bool in_order = true;
    std::vector<bool> here(PlainBoard::kThings);
    b.open();
    b.xw().on<dv::BoardJoined>([&](World&, Id, const dv::BoardJoined&) { whole = b.all_there(); });
    CHECK(b.until([&] {
        int came = 0, nearest = PlainBoard::kThings, last = farthest;
        for (int i = 0; i < PlainBoard::kThings; ++i) {
            if (here[size_t(i)] || !b.there(looks_at ? PlainBoard::kThings - 1 - i : i)) continue;
            here[size_t(i)] = true;
            nearest = std::min(nearest, i);
            farthest = i;
            ++came;
        }
        in_order = in_order && nearest > last;
        most = std::max(most, came);
        had += came;
        if (!at_first && b.x.sync->joined()) at_first = had;
        return whole > 0;
    }));
    CHECK(most < 2500);
    CHECK(at_first > 0);
    CHECK(at_first < 2500);
    CHECK(in_order);
    CHECK(whole == PlainBoard::kThings);
    CHECK(had == PlainBoard::kThings);
}

TEST_CASE("sync: of a board that takes several steps to look through, the iPad itself comes at once, and then the nearest first") {
    Start start;
    start.sync.piece = 200;
    PlainBoard b({}, std::move(start));
    World& w = *b.main.world;
    const Id group = w.create(b.xe);
    for (Id id : b.ids) REQUIRE(w.set_parent(id, group));
    b.forest.run(5);
    b.joined();
    CHECK(b.xw().alive(b.xe));
    CHECK(b.xw().alive(group));
    REQUIRE(b.until([&] { return b.all_there() > 0; }));
    const int came = b.all_there();
    CHECK(came < b.shapes / 4);
    CHECK(b.there(came - 1));
    CHECK(b.until([&] { return b.all_there() == b.shapes; }));
}

TEST_CASE("sync: an iPad that opens a full board has at once what is in its view, such as its tool") {
    Start start;
    start.sync.piece = 20;
    PlainBoard b({}, std::move(start));
    World& w = *b.main.world;
    const Id group = w.create(b.xe), view = w.create(b.xe);
    w.set(view, dv::ViewState{});
    for (Id id : b.ids) REQUIRE(w.set_parent(id, group));
    const Id tool = make(w, view, 3);
    b.forest.run(5);
    b.joined();
    CHECK(note_of(b.xw(), tool) == 3);
}

TEST_CASE("sync: what is drawn, erased, moved and picked on an iPad while a full board still comes stays as it was made there") {
    PlainBoard b;
    World& w = *b.main.world;
    w.type<dv::input::Selected>();
    b.joined();
    REQUIRE(b.all_there() < b.shapes / 2);
    World& xw = b.xw();
    const Id drawn = make(xw, b.xe, 7), inside = make(xw, b.ids[0], 8);
    xw.destroy(b.ids[1]);
    dv::Placement aside;
    aside.pos.y = 5;
    xw.set(b.ids[2], aside);
    xw.set(b.ids[3], dv::input::Selected{b.xe});
    // What the main node changes meanwhile, none of it there yet.
    const auto far_off = [&](int n) { return b.ids[size_t(b.shapes - 1 - n)]; };
    w.set(far_off(0), Note{9});
    w.destroy(far_off(1));
    REQUIRE(w.set_parent(far_off(2), b.ids[4]));
    REQUIRE(w.set_parent(far_off(3), far_off(500)));
    CHECK(b.until([&] { return note_of(w, inside) == 8 && w.has<dv::input::Selected>(b.ids[3]); }));
    CHECK(b.all_there() < b.shapes - 1000);
    CHECK(b.until([&] { return b.all_there() == b.shapes - 2; }));
    b.pass(100);
    CHECK(b.everywhere(drawn, 7));
    CHECK(b.everywhere(inside, 8));
    CHECK(b.everywhere(far_off(0), 9));
    for (World* world : {&w, &xw}) {
        CHECK_FALSE(world->alive(b.ids[1]));
        CHECK_FALSE(world->alive(far_off(1)));
        CHECK(world->get<dv::Placement>(b.ids[2])->pos.y == 5);
        CHECK(world->has<dv::input::Selected>(b.ids[3]));
        CHECK(world->parent(far_off(2)) == b.ids[4]);
        CHECK(world->parent(far_off(3)) == far_off(500));
    }
    CHECK(b.x.sync->repairs() == 0);
    CHECK(b.x.sync->hidden() == 0);
}

TEST_CASE("sync: what is made on an iPad while a full board comes, and moved in the next step, stays where it was moved to") {
    PlainBoard b;
    b.joined();
    World &w = *b.main.world, &xw = b.xw();
    const Id from = make(xw, b.xe, 1), to = make(xw, b.xe, 2);
    bool whole = false;
    xw.on<dv::BoardJoined>([&](World&, Id, const dv::BoardJoined&) { whole = true; });
    std::vector<Id> made;
    REQUIRE(b.until([&] {
        if (!made.empty()) xw.set_parent(made.back(), to);
        if (!whole) made.push_back(xw.create(from));
        return whole;
    }));
    b.pass(100);
    for (World* world : {&w, &xw}) CHECK(std::ranges::all_of(made, [&](Id id) { return world->parent(id) == to; }));
    CHECK(b.x.sync->repairs() == 0);
}

TEST_CASE("sync: what is made in something far away while a full board comes shows with what it is in, ahead of the rest") {
    PlainBoard b;
    b.joined();
    const Id group = b.ids[size_t(b.shapes - 1000)];
    REQUIRE_FALSE(b.xw().alive(group));
    const Id made = make(*b.main.world, group, 5);
    CHECK(b.until([&] { return note_of(b.xw(), made) == 5; }));
    CHECK(b.xw().parent(made) == group);
    CHECK(b.all_there() < b.shapes - 3000);
}

TEST_CASE("sync: a connection that breaks while a full board comes in pieces goes on where it was") {
    uint64_t unbroken = 0;
    {
        PlainBoard whole;
        whole.only_the_line();
        whole.joined();
        REQUIRE(whole.until([&] { return whole.all_there() == whole.shapes; }));
        unbroken = whole.sent();
    }
    PlainBoard b;
    b.only_the_line();
    b.joined();
    REQUIRE(b.all_there() < b.shapes / 2);
    const LinkId link = b.link_to_x();
    const uint64_t connections = b.connections();
    REQUIRE(QuicStackTesting::break_connection(*b.main.stack, link));
    CHECK(b.until([&] { return b.all_there() == b.shapes; }));
    CHECK(b.connections() == connections + 1);
    CHECK(b.sent() < unbroken * 5 / 4);
}

TEST_CASE("sync: the hash check waits for the whole board, and then runs also while the board changes in every step") {
    PlainBoard b({}, WholeBoard::shipped());
    int32_t changes = 0;
    b.main.world->system("test.busy", [&](World& w) { w.set(b.ids[1], Note{++changes}); });
    b.joined();
    REQUIRE(b.there(0));
    write_unsent(b.xw(), {dv::kNodeDevice, dv::sync::kSyncAgent}, b.ids[0], 50);
    REQUIRE(b.until([&] {
        CHECK((b.x.sync->repairs() == 0 || b.all_there() == b.shapes));
        return b.all_there() == b.shapes;
    }));
    CHECK(b.until([&] { return note_of(b.xw(), b.ids[0]) == kNone; }));
    CHECK(b.x.sync->repairs() == 1);
    CHECK(note_of(b.xw(), b.ids[1]) > 0);
}

// Things one iPad has on its board, and opens over a slow line.
std::vector<Id> many_notes(World& w, Id under, int count) {
    std::vector<Id> out;
    for (int i = 0; i < count; ++i) out.push_back(make(w, under, i));
    return out;
}

int count_of(World& w, const std::vector<Id>& ids) {
    return int(std::count_if(ids.begin(), ids.end(), [&](Id id) { return w.alive(id); }));
}

TEST_CASE("sync: an app that saved half of a board has all of it once it opens again") {
    ScratchDir dir;
    Machine main = main_with_types();
    UdpRelay line(address_of(*main.stack));
    // The iPad was there before, and its app is installed anew.
    App before("n4-x", dir.path + "/before"), app("n4-x", dir.path + "/x");
    before.endpoint = app.endpoint = line.address() + "#" + main.stack->key();
    before.open();
    Forest forest{main, {&before.m}};
    const Id xe = join(forest, before.m);
    const auto close = [&](App& open) {
        const LinkId link = main.network->link_of(dv::machines::end_to(*main.world, dv::kMainMachine, xe));
        forest.machines.clear();
        open.close();
        REQUIRE(forest.until([&] { return main.network->epoch(link) == 0; }));
    };
    const auto open = [&] {
        app.open();
        forest.machines.push_back(&app.m);
    };
    close(before);
    const std::vector<Id> things = many_notes(*main.world, xe, 10000);
    line.limit(1000000, std::chrono::milliseconds(5));
    open();
    REQUIRE(forest.until([&] { return count_of(*app.m.world, things) > 0; }));
    forest.run(5);
    close(app);
    open();
    const int saved = count_of(*app.m.world, things);
    CHECK(saved > 0);
    CHECK(saved < 8000);
    CHECK(forest.until([&] { return count_of(*app.m.world, things) == 10000; }));
}

TEST_CASE("sync: an iPad that had half of a board when the main node went away has all of it once that is back, without what was deleted meanwhile") {
    ScratchDir dir;
    std::string address;
    std::unique_ptr<UdpRelay> line;
    Machine x;
    Id xe;
    std::vector<Id> things;
    {
        Machine main = main_with_types();
        World& w = *main.world;
        dv::save::Saver saver(w, dir.path, 9);
        address = address_of(*main.stack);
        line = std::make_unique<UdpRelay>(address);
        const auto open = [&] {
            Start start;
            start.tune = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
            start.main_address = line->address();
            x = joining("n4-x", dv::MachineKind::IPad, main, std::move(start));
        };
        open();
        Forest forest{main, {&x}};
        xe = join(forest, x);
        const LinkId link = main.network->link_of(dv::machines::end_to(w, dv::kMainMachine, xe));
        forest.machines.clear();
        x.stop();
        REQUIRE(forest.until([&] { return main.network->epoch(link) == 0; }));
        things = many_notes(w, xe, 10000);
        line->limit(1000000, std::chrono::milliseconds(5));
        open();
        forest.machines.push_back(&x);
        REQUIRE(forest.until([&] { return count_of(*x.world, things) > 0; }));
        line->block(true);
        w.destroy(things[0]);
        forest.run(10);
        saver.flush();
        CHECK(count_of(*x.world, things) < 8000);
        CHECK(x.world->alive(things[0]));
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    Machine main = main_node("n4-main", std::move(restart));
    Forest forest{main, {&x}};
    line->block(false);
    CHECK(forest.until([&] { return count_of(*x.world, things) == 9999 && !x.world->alive(things[0]); }, 4 * kJoinMs));
}

TEST_CASE("sync: no step in which an iPad gets a piece of a full board is long because a table grows") {
    constexpr size_t kThings = 110000, kPiece = 1000;
    // How long each piece took, by how much of the board was there. A busy machine delays some steps, but not one piece in every round.
    std::vector<std::vector<double>> steps(kThings / kPiece + 2);
    for (int round = 0; round < 5; ++round) {
        FastLine b(int{kThings});
        b.open();
        size_t came = 0;
        REQUIRE(wait_until(
            [&] {
                b.main.world->step();
                const auto start = std::chrono::steady_clock::now();
                b.xw().step();
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                const size_t now = b.x.sync->held() + size_t(b.all_here()), pieces = (now - came + kPiece / 2) / kPiece;
                came = now;
                if (pieces == 1) steps[now / kPiece].push_back(ms);
                return now >= kThings;
            },
            kJoinMs));
    }
    std::vector<double> took;
    for (size_t i = 5; i < steps.size(); ++i)
        if (steps[i].size() >= 3) took.push_back(*std::min_element(steps[i].begin(), steps[i].end()));
    REQUIRE(took.size() > 30);
    std::sort(took.begin(), took.end());
    MESSAGE("a piece of the board costs the iPad " << took[took.size() / 2] << " ms, and at most " << took.back());
    CHECK(took.back() < 3 * took[took.size() / 2]);
}

TEST_CASE("sync: a step of an iPad costs the same however many things wait for their payloads") {
    FastLine small(4000), large(40000);
    small.open();
    large.open();
    REQUIRE(small.until([&] { return small.x.sync->held() + size_t(small.all_here()) >= 4000; }));
    REQUIRE(large.until([&] { return large.x.sync->held() + size_t(large.all_here()) >= 40000; }));
    std::vector<double> small_steps, large_steps;
    const auto step = [](FastLine& b, std::vector<double>& took) {
        b.main.world->step();
        const auto start = std::chrono::steady_clock::now();
        b.xw().step();
        took.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    };
    for (int i = 0; i < 21; ++i) {
        step(small, small_steps);
        step(large, large_steps);
    }
    CHECK(small.x.sync->held() > 100);
    CHECK(large.x.sync->held() > 10000);
    const auto median = [](std::vector<double>& took) {
        std::nth_element(took.begin(), took.begin() + 10, took.end());
        return took[10];
    };
    const double few = median(small_steps), many = median(large_steps);
    MESSAGE("a step of the iPad: " << few << " ms with 4,000 things on their way, " << many << " ms with 40,000");
    CHECK(many < 3 * few);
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
