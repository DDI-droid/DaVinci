// A finger on a window in trackpad mode, over real stacks: the cursor that only its iPad has, and what the main node gets of it.
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/lib/trackpad.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/save.hpp"
#include "davinci/session.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

using dv::Hash128;
using dv::SendTo;
using dv::Vec2;
using dv::Vec2d;
using dv::WorldPlacement;
using dv::image::Image;
using dv::input::CursorPlace;
using dv::input::Input;
using dv::input::Phase;
using dv::process::Control;
using dv::process::ControlledBy;
using dv::process::TouchAs;
using dv::process::TouchMode;
using dv::process::WindowCursor;
namespace input = dv::input;

constexpr Vec2 kWindow{200, 100}, kMiddle{100, 50};
// The main node compares its copy with the iPad's tree this often, so what one side alone has would show.
constexpr uint32_t kCompared = 5;
// Steps in which something that shouldn't happen would have.
constexpr int kSettle = int(30 * kSlowdown);

Vec2d on_board(const WorldPlacement& placed, Vec2 p) {
    const dv::Vec3 from = dv::rotate(placed.rot, {p.x * placed.scale.x, p.y * placed.scale.y, 0});
    return {placed.pos.x + from.x, placed.pos.y + from.y};
}

void check_near(Vec2d a, Vec2d b) {
    CHECK(a.x == doctest::Approx(b.x).epsilon(1e-4));
    CHECK(a.y == doctest::Approx(b.y).epsilon(1e-4));
}

Hash128 picture(World& w, char what) { return w.payloads().put(&what, 1, w.step_number()); }

// An iPad on whose board the main node has put a window in trackpad mode, as agents' code does, and said what its program's cursor looks like.
struct Desk {
    Machine main;
    dv::board::Library library{*main.world};
    dv::wires::Wires wires{*main.world, *main.network};
    Id root = library.open();
    Machine pad = joining("trackpad-pad", dv::MachineKind::IPad, main);
    dv::board::Library pad_library{*pad.world};
    std::unique_ptr<dv::wires::Wires> pad_wires = std::make_unique<dv::wires::Wires>(*pad.world, *pad.network);
    Id no_root = pad_library.open();
    Forest forest{main, {&pad}};
    Id machine = join(forest, pad);
    input::LocalHolds holds{*pad.world};
    std::unique_ptr<input::Router> router;
    Id finger, window;

    explicit Desk(const dv::Placement& placed = {}, float speed = 1) : main(main_node("trackpad-main", compared())) {
        const Id view = pw().create(machine);
        pw().set(view, dv::ViewState{});
        finger = pw().create(machine);
        pw().add<dv::InputSource>(finger);
        pw().set(finger, dv::InputCategory{input::Source::Finger});
        pw().set(finger, dv::InputBinding{{}, dv::InputBindingTarget::UnderPointer});
        router = std::make_unique<input::Router>(pw(), pad_library.picking(), view);
        input::install(*router, holds);

        window = put_window(placed, speed);
        REQUIRE(forest.until([&] { return w().alive(finger); }));
    }
    Id put_window(const dv::Placement& placed, float speed) {
        const Id on = w().create(machines::board_of(w(), machine));
        w().set(on, placed);
        w().set(on, dv::RenderDescription{{}, kWindow});
        w().set(on, input::HandlesGestures{input::HandlesGestures::All});
        w().set(on, SendTo<Input>{kMainMachine});
        w().set(on, TouchMode{.as = TouchAs::Trackpad, .speed = speed});
        WindowCursor arrow;
        arrow.picture = picture(w(), 'a');
        arrow.width = arrow.height = 16;
        arrow.pixel = {0.5f, 0.25f};
        arrow.hot_spot = {2, 1};
        w().set(on, arrow);
        REQUIRE(forest.until([&] { return pw().has<WindowCursor>(on) && pw().has<dv::Bounds>(on); }));
        return on;
    }
    static Start compared() {
        Start start;
        start.sync.timing.summary_every = kCompared;
        start.sync.timing.catch_up_steps = 10;
        return start;
    }
    World& w() { return *main.world; }
    World& pw() { return *pad.world; }
    void touch(uint64_t number, Phase phase, Vec2d at) {
        router->on_screen(pw().board_step(), 1);
        Input in;
        in.source = finger;
        in.pointer = number;
        in.phase = phase;
        in.at = at;
        in.screen = {float(at.x) + 1000, float(at.y) + 1000};
        router->feed(in);
    }
    Vec2d at(Vec2 in_window) { return on_board(*pw().get<WorldPlacement>(window), in_window); }
    std::vector<Id> cursors() {
        std::vector<Id> all;
        pw().query<const CursorPlace>().each([&](Id id, const CursorPlace&) { all.push_back(id); });
        return all;
    }
    // The iPad's one cursor.
    Id cursor() {
        const std::vector<Id> all = cursors();
        REQUIRE(all.size() == 1);
        return all.front();
    }
    bool drawn() { return pw().has<Image>(cursor()); }
    // Where on the board the drawn cursor points.
    Vec2d points_at() {
        const WindowCursor& app = *pw().get<WindowCursor>(window);
        REQUIRE(drawn());
        return on_board(*pw().get<WorldPlacement>(cursor()), {app.hot_spot.x / app.pixel.x, app.hot_spot.y / app.pixel.y});
    }
    // What the node writes once the program does something with its pointer; until the iPad has it.
    void program(const std::function<void(WindowCursor&)>& does) {
        WindowCursor now = *w().get<WindowCursor>(window);
        does(now);
        w().set(window, now);
        REQUIRE(forest.until([&] {
            const WindowCursor* here = pw().get<WindowCursor>(window);
            return here && here->moves == now.moves && here->locked == now.locked && here->picture == now.picture;
        }));
    }
    // The iPad's app starts again on the world it kept, after the main node has gone on for longer than it remembers.
    void reconnect() {
        pad_wires.reset();
        std::unique_ptr<World> kept = pad.leave();
        forest.machines.clear();
        forest.run(100);
        Start again;
        again.world = std::move(kept);
        pad = joining("trackpad-pad", dv::MachineKind::IPad, main, std::move(again));
        pad_wires = std::make_unique<dv::wires::Wires>(pw(), *pad.network);
        forest.machines.push_back(&pad);
        REQUIRE(join(forest, pad) == machine);
    }
};

dv::Placement moved_scaled_and_turned() {
    dv::Placement placed;
    placed.pos = {700, -300, 0};
    placed.scale = {1.5f, 0.5f, 1};
    placed.rot = {0, 0, std::sin(0.4f), std::cos(0.4f)};
    return placed;
}

TEST_CASE("sync: a finger on a trackpad window moves its cursor in the same step, as far as itself times the speed, and every sample tells the main node where that is") {
    constexpr int kSteps = 30, kSamplesAStep = 4;
    float speed = 1;
    dv::Placement placed;
    SUBCASE("a window as it is") {}
    SUBCASE("one that is moved, scaled and turned, with another speed") {
        placed = moved_scaled_and_turned();
        speed = 0.5f;
    }
    Desk d(placed, speed);
    std::vector<Input> got;
    d.w().on<Input>("test.got", [&](World&, Id on, const Input& in) {
        if (on == d.window) got.push_back(in);
    });
    const Vec2d from = d.at({20, 10}), middle = d.at(kMiddle);
    d.touch(1, Phase::Down, from);
    d.pw().step();
    check_near(d.points_at(), middle);
    CHECK(d.pw().get<Image>(d.cursor())->encoded == d.w().get<WindowCursor>(d.window)->picture);

    std::vector<Vec2d> places{middle}, ways{{0, 0}};
    for (int i = 1; i <= kSteps * kSamplesAStep; ++i) {
        const Vec2d way{i * 0.25, i * 0.125};
        d.touch(1, i < kSteps * kSamplesAStep ? Phase::Move : Phase::Up, {from.x + way.x, from.y + way.y});
        places.push_back({middle.x + way.x * speed, middle.y + way.y * speed});
        ways.push_back({0.25 * speed, 0.125 * speed});
        if (i % kSamplesAStep) continue;
        d.pw().step();
        check_near(d.points_at(), places.back());
    }
    REQUIRE(d.forest.until([&] { return got.size() == places.size(); }));
    for (size_t i = 0; i < got.size(); ++i) {
        check_near(got[i].at, places[i]);
        check_near({got[i].delta.x, got[i].delta.y}, ways[i]);
    }
    // It stays where the finger left it, and the next touch goes on from there.
    d.forest.run(kSettle);
    d.touch(2, Phase::Down, from);
    d.pw().step();
    check_near(d.points_at(), places.back());
}

TEST_CASE("sync: a trackpad window's cursor stops at the window's edge, and two fingers leave it where it is until both have lifted") {
    Desk d;
    d.touch(1, Phase::Down, d.at({20, 10}));
    d.touch(1, Phase::Move, d.at({1020, 610}));
    d.pw().step();
    check_near(d.points_at(), d.at(kWindow));
    d.touch(1, Phase::Move, d.at({990, 600}));
    d.pw().step();
    const Vec2d stays = d.at({170, 90});
    check_near(d.points_at(), stays);

    std::vector<Vec2> ways;
    d.w().on<Input>("test.ways", [&](World&, Id, const Input& in) {
        if (in.phase == Phase::Move) ways.push_back(in.delta);
    });
    d.forest.run(kSettle);
    ways.clear();
    d.touch(2, Phase::Down, d.at({50, 10}));
    d.touch(1, Phase::Move, d.at({990, 580}));
    d.touch(2, Phase::Move, d.at({50, -10}));
    d.touch(2, Phase::Up, d.at({50, -10}));
    d.touch(1, Phase::Move, d.at({960, 580}));
    d.pw().step();
    check_near(d.points_at(), stays);
    REQUIRE(d.forest.until([&] { return ways.size() == 3; }));
    check_near({ways[0].x, ways[0].y}, {0, -20});
    check_near({ways[1].x, ways[1].y}, {0, -20});
    d.touch(1, Phase::Up, d.at({960, 580}));
    d.touch(3, Phase::Down, d.at({20, 10}));
    d.touch(3, Phase::Move, d.at({10, 10}));
    d.pw().step();
    check_near(d.points_at(), d.at({160, 90}));
}

TEST_CASE("sync: a trackpad window's cursor goes where the program puts it, isn't drawn while that has it locked or shows none, and has the picture it sets") {
    Desk d;
    d.touch(1, Phase::Down, d.at({20, 10}));
    d.pw().step();
    REQUIRE(d.drawn());
    d.program([](WindowCursor& c) {
        c.moved_to = {30, 20};
        ++c.moves;
    });
    check_near(d.points_at(), d.at({30, 20}));

    d.program([](WindowCursor& c) { c.locked = 1; });
    CHECK_FALSE(d.drawn());
    d.touch(1, Phase::Move, d.at({60, 40}));
    d.pw().step();
    CHECK_FALSE(d.drawn());
    d.program([](WindowCursor& c) {
        c.locked = 0;
        ++c.moves;
    });
    check_near(d.points_at(), d.at({30, 20}));

    d.program([](WindowCursor& c) { c.picture = {}; });
    CHECK_FALSE(d.drawn());
    const Hash128 text = picture(d.w(), 't');
    d.program([&](WindowCursor& c) {
        c.picture = text;
        c.width = 9;
        c.hot_spot = {4, 2};
    });
    check_near(d.points_at(), d.at({30, 20}));
    CHECK(d.pw().get<Image>(d.cursor())->encoded == text);
    CHECK(d.pw().get<Image>(d.cursor())->width == 9);
}

TEST_CASE("sync: a trackpad window's cursor stays where the finger left it when its main node has nothing to say of its program for a moment") {
    Desk d;
    d.program([](WindowCursor& c) {
        c.moved_to = {30, 20};
        ++c.moves;
    });
    d.touch(1, Phase::Down, d.at({20, 10}));
    d.touch(1, Phase::Move, d.at({25, 15}));
    d.pw().step();
    const Vec2d stays = d.points_at();
    const WindowCursor said = *d.w().get<WindowCursor>(d.window);
    d.w().remove<WindowCursor>(d.window);
    REQUIRE(d.forest.until([&] { return !d.pw().has<WindowCursor>(d.window); }));
    CHECK_FALSE(d.drawn());
    d.w().set(d.window, said);
    REQUIRE(d.forest.until([&] { return d.pw().has<WindowCursor>(d.window); }));
    check_near(d.points_at(), stays);
}

TEST_CASE("sync: an iPad shows only the cursor of the trackpad window it touched last, and the others stay where they are") {
    Desk d;
    dv::Placement beside;
    beside.pos = {500, 0, 0};
    const Id second = d.put_window(beside, 1);
    // The windows whose cursors are drawn, and where in them those are.
    const auto shown = [&] {
        std::vector<std::pair<Id, Vec2>> all;
        d.pw().query<const CursorPlace, const Image>().each([&](Id, const CursorPlace& c, const Image&) { all.push_back({c.window, c.at}); });
        return all;
    };
    const auto shows_only = [&](Id window, Vec2 at) {
        d.pw().step();
        REQUIRE(shown().size() == 1);
        CHECK(shown().front().first == window);
        check_near({shown().front().second.x, shown().front().second.y}, {at.x, at.y});
    };
    d.touch(1, Phase::Down, d.at({20, 10}));
    d.touch(1, Phase::Move, d.at({60, 30}));
    d.touch(1, Phase::Up, d.at({60, 30}));
    shows_only(d.window, {140, 70});
    d.touch(2, Phase::Down, {520, 10});
    shows_only(second, kMiddle);
    d.touch(2, Phase::Up, {520, 10});
    d.forest.run(kSettle);
    d.touch(3, Phase::Down, d.at({20, 10}));
    shows_only(d.window, {140, 70});
}

TEST_CASE("sync: a trackpad window's cursor is drawn unless its program hears only another iPad, which needn't be in this one's tree") {
    Desk d;
    d.touch(1, Phase::Down, d.at({20, 10}));
    d.pw().step();
    REQUIRE(d.drawn());
    const auto says = [&](const ControlledBy& by) {
        d.w().set(d.window, by);
        REQUIRE(d.forest.until([&] {
            const ControlledBy* here = d.pw().get<ControlledBy>(d.window);
            return here && *here == by;
        }));
    };
    const Id another(7, 1);
    REQUIRE_FALSE(d.pw().alive(another));
    says({another});
    CHECK_FALSE(d.drawn());
    says({another, Control::Merge});
    CHECK(d.drawn());
    says({another, Control::Exclusive});
    CHECK_FALSE(d.drawn());
    says({d.machine, Control::Exclusive});
    CHECK(d.drawn());
    says({another});
    d.w().remove<ControlledBy>(d.window);
    REQUIRE(d.forest.until([&] { return !d.pw().has<ControlledBy>(d.window); }));
    CHECK(d.drawn());
}

TEST_CASE("sync: nothing of a trackpad window's cursor reaches the main node, whose comparison of the trees doesn't see it and whose full state leaves it") {
    Desk d;
    const auto only_here = [&](Id cursor) {
        CHECK_FALSE(d.w().alive(cursor));
        size_t there = 0;
        d.w().query<const Image>().each([&](Id, const Image&) { ++there; });
        CHECK(there == 0);
        CHECK(d.main.sync->repairs() == 0);
        CHECK(d.pad.sync->repairs() == 0);
        CHECK(d.pad.sync->outbox() == 0);
    };
    d.touch(1, Phase::Down, d.at({20, 10}));
    d.pw().step();
    const Id cursor = d.cursor();
    CHECK_FALSE(d.pw().parent(cursor));
    for (int i = 0; i < int(4 * kCompared); ++i) {
        d.touch(1, Phase::Move, d.at({20 + float(i), 10}));
        d.forest.run(1);
    }
    REQUIRE(d.forest.until([&] { return d.pad.sync->outbox() == 0; }));
    d.forest.run(4 * kCompared);
    only_here(cursor);
    d.touch(1, Phase::Up, d.at({39, 10}));
    d.pw().step();
    const Vec2d stays = d.points_at();

    d.reconnect();
    CHECK_FALSE(d.pad.sync->caught_up());
    d.forest.run(kSettle);
    REQUIRE(d.cursor() == cursor);
    check_near(d.points_at(), stays);
    only_here(cursor);
    // The iPad goes on numbering its entities past it.
    const Id next = d.pw().create(d.machine);
    CHECK(next.counter() > cursor.counter());
    CHECK(d.forest.until([&] { return d.w().alive(next); }));
}

TEST_CASE("sync: a trackpad window's cursor is no part of what is saved, copied or hit") {
    Desk d;
    d.touch(1, Phase::Down, d.at({20, 10}));
    d.pw().step();
    const Id cursor = d.cursor();
    SUBCASE("saved") {
        ScratchDir dir;
        auto saver = std::make_unique<dv::save::Saver>(d.pw(), dir.path, 1);
        d.forest.run(kSettle);
        saver->flush();
        saver.reset();
        const std::unique_ptr<World> again = dv::save::load(dir.path, [] { return test_world(900); }).world;
        REQUIRE(again);
        CHECK(again->alive(d.window));
        CHECK_FALSE(again->alive(cursor));
        CHECK_FALSE(again->has<WindowCursor>(d.window));
    }
    SUBCASE("copied") {
        const Id copy = d.w().copy(d.window);
        CHECK_FALSE(d.w().has<WindowCursor>(copy));
        REQUIRE(d.forest.until([&] { return d.pw().alive(copy); }));
        d.forest.run(kSettle);
        CHECK(d.cursor() == cursor);
    }
    SUBCASE("hit") {
        const std::vector<input::Hit>& hits = d.pad_library.picking().at(d.points_at(), d.pw().board_step(), input::Source::Finger, 4);
        REQUIRE_FALSE(hits.empty());
        CHECK(hits.front().element.id == d.window);
    }
}

TEST_CASE("sync: a trackpad window's cursor goes with the window, with the wire for its input and with the mode, and without them none comes") {
    Desk d;
    d.touch(1, Phase::Down, d.at({20, 10}));
    d.pw().step();
    REQUIRE(d.drawn());
    std::function<void()> back;
    SUBCASE("the window") { d.w().destroy(d.window); }
    SUBCASE("the wire") {
        d.w().remove<SendTo<Input>>(d.window);
        back = [&] { d.w().set(d.window, SendTo<Input>{kMainMachine}); };
    }
    SUBCASE("another mode") {
        d.w().set(d.window, TouchMode{TouchAs::Mouse});
        back = [&] { d.w().set(d.window, TouchMode{TouchAs::Trackpad}); };
    }
    SUBCASE("no mode") {
        d.w().remove<TouchMode>(d.window);
        back = [&] { d.w().set(d.window, TouchMode{TouchAs::Trackpad}); };
    }
    REQUIRE(d.forest.until([&] { return d.cursors().empty(); }));
    size_t drawn = 0;
    d.pw().query<const Image>().each([&](Id, const Image&) { ++drawn; });
    CHECK(drawn == 0);
    d.touch(1, Phase::Up, {20, 10});
    if (!back) return;
    d.touch(2, Phase::Down, {20, 10});
    d.touch(2, Phase::Up, {20, 10});
    d.forest.run(kSettle);
    CHECK(d.cursors().empty());

    back();
    d.forest.run(kSettle);
    CHECK(d.cursors().empty());
    d.touch(3, Phase::Down, {20, 10});
    d.pw().step();
    check_near(d.points_at(), d.at(kMiddle));
}

} // namespace
} // namespace quic_test
