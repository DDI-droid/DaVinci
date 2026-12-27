// Where the Pencil is now, on its own entity: each step's newest sample, for any system, also while ink is drawn.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

#include "davinci/lib/ink_interact.hpp"
#include "davinci/save.hpp"
#include "input_rig.hpp"
#include "scratch_dir.hpp"

namespace {

using namespace input_rig;

// A Pencil's 240 samples a second over the board's 60 steps.
constexpr int kSamplesAStep = 4;
// Where a stroke starts, clear of the screen edge a finger swipes in from.
constexpr double kLeft = 100;

Input pen(PointerId id, Phase phase, double x, double y, float pressure = -1, float altitude = 0, float azimuth = 0) {
    Input in = pointer(id, phase, x, y, Source::Pencil);
    in.pressure = pressure;
    in.altitude = altitude;
    in.azimuth = azimuth;
    return in;
}

// An iPad's world with ink on its board, whose samples come between two steps as the app feeds them.
struct Desk : Rig {
    LocalHolds holds{*w};
    const Id pencil = source_id(Source::Pencil);
    std::vector<PencilPosition> written;

    Desk() {
        install(*router, holds);
        ink_input::install(*router, holds);
        w->on_set<PencilPosition>([this](World&, Id, const PencilPosition& p) { written.push_back(p); });
    }
    void step(std::initializer_list<Input> samples = {}) {
        for (const Input& in : samples) router->feed(in);
        router->tick(0);
        settle();
    }
    // A step's samples of one contact, moving to the right by one each; the first of all goes down.
    void sample(PointerId id, int& number, Source source = Source::Pencil) {
        for (int i = 0; i < kSamplesAStep; ++i, ++number) router->feed(pointer(id, number ? Phase::Move : Phase::Down, kLeft + number, 50, source));
    }
    void draw(PointerId id, int& number, Source source = Source::Pencil) {
        sample(id, number, source);
        step();
    }
    const PencilPosition* position() { return w->get<PencilPosition>(pencil); }
    double at() { return position() ? position()->at.x : -1; }
    size_t strokes() { return w->query<const ink::Stroke>().count(); }
};

TEST_CASE("pencil: its entity says where it is on the board, how it is held, whether it touches and what is under it, and nothing once it is away") {
    Desk d;
    const Id box = d.box(100, 100, 50, 50);
    d.step();
    CHECK(d.position() == nullptr);

    d.step({pen(1, Phase::Hover, 10, 20, -1, 0.75f, 0.25f)});
    REQUIRE(d.position());
    CHECK(d.position()->at.x == 10);
    CHECK(d.position()->at.y == 20);
    CHECK(d.position()->altitude == 0.75f);
    CHECK(d.position()->azimuth == 0.25f);
    CHECK(d.position()->touching == 0);
    CHECK(d.position()->under == d.root);

    d.step({pen(1, Phase::Hover, 120, 120)});
    REQUIRE(d.position());
    CHECK(d.position()->under == box);

    // The end of the hover can come after the touch that followed it.
    d.step({pen(2, Phase::Down, 125, 120, 0.5f), pen(1, Phase::HoverEnd, 120, 120)});
    REQUIRE(d.position());
    CHECK(d.position()->at.x == 125);
    CHECK(d.position()->pressure == 0.5f);
    CHECK(d.position()->touching == 1);
    CHECK(d.position()->under == box);

    d.step({pen(2, Phase::Move, 10, 20, 0.75f)});
    REQUIRE(d.position());
    CHECK(d.position()->at.x == 10);
    CHECK(d.position()->pressure == 0.75f);
    CHECK(d.position()->under == box);

    d.step({pen(2, Phase::Up, 10, 20)});
    CHECK(d.position() == nullptr);

    d.step({pen(3, Phase::Hover, 400, 400)});
    REQUIRE(d.position());
    CHECK(d.position()->touching == 0);
    CHECK(d.position()->under == d.root);
    d.step({pen(3, Phase::HoverEnd, 400, 400)});
    CHECK(d.position() == nullptr);
}

TEST_CASE("pencil: at 240 samples a second a system sees the newest position in each of 60 steps while ink is drawn; it is written once a step, and not at all while the Pencil is away") {
    Desk d;
    std::vector<double> seen, newest;
    d.w->system("follow", [&](World& w) {
        w.query<const PencilPosition>().each([&](Id, const PencilPosition& p) { seen.push_back(p.at.x); });
    });
    int sample = 0;
    for (int step = 0; step < 60; ++step) {
        const double before = d.at();
        d.sample(1, sample);
        CHECK(d.at() == before);
        d.step();
        newest.push_back(kLeft + sample - 1);
        CHECK(d.at() == newest.back());
    }
    CHECK(sample == 240);
    CHECK(seen == newest);
    CHECK(d.written.size() == 60);
    CHECK(d.strokes() == 1);

    d.step({pen(1, Phase::Up, kLeft + sample, 50)});
    for (int i = 0; i < 30; ++i) d.step();
    CHECK(seen == newest);
    CHECK(d.written.size() == 60);
}

TEST_CASE("pencil: a predicted sample never moves it, and a finger has no position") {
    Desk d;
    Input ahead = pen(1, Phase::Move, 90, 20);
    ahead.flags = kPredicted;
    d.step({pen(1, Phase::Down, 10, 20), ahead, pointer(2, Phase::Down, 300, 300)});
    REQUIRE(d.position());
    CHECK(d.position()->at.x == 10);
    CHECK(d.w->query<const PencilPosition>().count() == 1);
}

TEST_CASE("pencil: its entity hears every sample in order while ink is drawn once it asks for all raw input, and none before") {
    Desk d;
    const auto heard = [&] {
        std::vector<double> xs;
        for (const auto& [id, in] : d.raw)
            if (id == d.pencil) xs.push_back(in.at.x);
        return xs;
    };
    int first = 0;
    for (int step = 0; step < 20; ++step) d.draw(1, first);
    d.step({pen(1, Phase::Up, kLeft + first, 50)});
    CHECK(heard().empty());

    d.raw_input(d.pencil);
    int second = 0;
    for (int step = 0; step < 20; ++step) d.draw(2, second);
    std::vector<double> drawn(static_cast<size_t>(second));
    std::iota(drawn.begin(), drawn.end(), kLeft);
    CHECK(heard() == drawn);
    CHECK(d.strokes() == 2);
}

TEST_CASE("pencil: its position is never saved and makes no history") {
    ScratchDir dir;
    const std::string folder = dir.path + "/board";
    Id pencil;
    TypeId position = kNoType, placement = kNoType;
    uint64_t last = 0;
    {
        std::unique_ptr<World> w = test_world(kNodeDevice);
        board::Library library(*w);
        const Id root = library.open();
        position = w->type<PencilPosition>();
        placement = w->type<Placement>();
        save::Saver saver(*w, folder, 0x9E4C11);
        pencil = w->create(root);
        for (int i = 1; i <= 60; ++i) {
            w->set(pencil, PencilPosition{{double(i), 0}});
            w->set(pencil, Placement{{double(i), 0, 0}});
            w->step();
        }
        w->remove<PencilPosition>(pencil);
        w->step();
        last = w->step_number();
    }
    size_t positions = 0, placements = 0;
    save::history(folder, 0, last, [&](const save::Record& r) {
        for (const save::Record::SetEntry& s : r.sets) {
            positions += s.type == position;
            placements += s.type == placement;
        }
        for (const save::Record::OpEntry& o : r.ops) positions += o.type == position && (o.op == Op::Add || o.op == Op::Remove);
    });
    CHECK(placements > 50);
    CHECK(positions == 0);
    const save::Loaded loaded = save::load(folder, [] { return test_world(kNodeDevice); });
    REQUIRE_MESSAGE(loaded.error.empty(), loaded.error);
    CHECK(loaded.world->alive(pencil));
    CHECK_FALSE(loaded.world->has<PencilPosition>(pencil));
}

// The same ink drawn by a finger, which has no position to write, in turn with the Pencil's so that both meet the same machine.
TEST_CASE("pencil: the time of a step that draws four samples of ink, with a position to write and without") {
    using Clock = std::chrono::steady_clock;
    Desk with, without;
    RouterSettings fingers_draw = without.router->settings();
    fingers_draw.pencil_only_draws = false;
    without.router->set_settings(fingers_draw);
    const auto median_us = [](std::vector<double>& times) {
        std::nth_element(times.begin(), times.begin() + std::ptrdiff_t(times.size() / 2), times.end());
        return times[times.size() / 2];
    };
    std::vector<double> with_us, without_us;
    int pencil_sample = 0, finger_sample = 0;
    constexpr int kSteps = 600;
    for (int step = 0; step < kSteps; ++step) {
        const Clock::time_point start = Clock::now();
        with.draw(1, pencil_sample);
        const Clock::time_point between = Clock::now();
        without.draw(1, finger_sample, Source::Finger);
        const Clock::time_point end = Clock::now();
        with_us.push_back(std::chrono::duration<double, std::micro>(between - start).count());
        without_us.push_back(std::chrono::duration<double, std::micro>(end - between).count());
    }
    MESSAGE("a step that draws, median: " << median_us(with_us) << " us with the Pencil's position, " << median_us(without_us) << " us without");
    CHECK(with.strokes() == 1);
    CHECK(without.strokes() == 1);
    CHECK(with.written.size() == kSteps);
    CHECK(without.written.empty());
}

} // namespace
