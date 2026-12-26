// What a finger holds, over real stacks: main-node code that moves an entity leaves it alone while it carries Held.
#include <cmath>
#include <memory>

#include "davinci/lib/board.hpp"
#include "davinci/lib/interact.hpp"
#include "forest.hpp"

namespace quic_test {
namespace {

using dv::Id;
using dv::Placement;
using dv::Vec2d;
using dv::World;
using dv::input::Held;
using dv::input::Phase;
namespace input = dv::input;

constexpr float kBall = 100;
constexpr double kNear = 0.01;

// What an agent's code would do: it moves every ball a little each step, except one a finger holds.
void roll(World& w) {
    w.query<Placement, const input::Draggable>().without<Held>().each([](Id, Placement& p, const input::Draggable&) { p.pos.x += 1; });
}

// A ball that rolls on the main node, in the tree of an iPad with one finger.
struct Table {
    Machine main = main_node("held-main");
    dv::board::Library library{*main.world};
    Id root = library.open();
    Machine pad = joining("held-pad", dv::MachineKind::IPad, main);
    dv::board::Library pad_library{*pad.world};
    Id no_root = pad_library.open();
    Forest forest{main, {&pad}};
    Id machine = join(forest, pad);
    input::LocalHolds holds{*pad.world};
    std::unique_ptr<input::Router> router;
    Id finger, ball;

    Table() {
        const Id view = pw().create(machine);
        pw().set(view, dv::ViewState{});
        finger = pw().create(machine);
        pw().add<dv::InputSource>(finger);
        pw().set(finger, dv::InputCategory{input::Source::Finger});
        pw().set(finger, dv::InputBinding{{}, dv::InputBindingTarget::UnderPointer});
        router = std::make_unique<input::Router>(pw(), pad_library.picking(), view);
        input::install(*router, holds);
        ball = w().create(dv::machines::board_of(w(), machine));
        w().set(ball, Placement{});
        w().set(ball, input::Draggable{});
        REQUIRE(forest.until([&] { return pw().has<input::Draggable>(ball); }));
        // Bounds never sync, so the iPad's copy is given its own.
        pw().set(ball, dv::Bounds{{0, 0, 0}, {kBall, kBall, 0}});
        w().system("roll", roll);
        REQUIRE(forest.until([&] { return at(pw()).x > 5; }));
    }
    World& w() { return *main.world; }
    World& pw() { return *pad.world; }
    Vec2d at(World& world) {
        const Placement& p = *world.get<Placement>(ball);
        return {p.pos.x, p.pos.y};
    }
    bool is_at(World& world, Vec2d where) { return std::hypot(at(world).x - where.x, at(world).y - where.y) < kNear; }
    // The finger at a point of the board, which the iPad shows one to one.
    void touch(Phase phase, Vec2d where) {
        router->on_screen(pw().board_step(), 1);
        input::Input in;
        in.phase = phase;
        in.pointer = 1;
        in.source = finger;
        in.at = where;
        in.screen = {float(where.x), float(where.y)};
        router->feed(in);
        pw().dispatch();
    }
    // The finger drags the ball a first bit, until the main node knows.
    void grab() {
        const Vec2d ball_at = at(pw());
        touch(Phase::Down, {ball_at.x + kBall / 2, ball_at.y + kBall / 2});
        touch(Phase::Move, {ball_at.x + kBall, ball_at.y + kBall / 2});
        REQUIRE(forest.until([&] { return w().has<Held>(ball); }));
    }
};

TEST_CASE("held: a ball that main-node code moves stays under the finger that drags it, on both sides, and moves on by itself once the finger lifts") {
    Table t;
    const Vec2d ball = t.at(t.pw());
    const Vec2d grip{ball.x + kBall / 2, ball.y + kBall / 2};
    t.touch(Phase::Down, grip);
    for (int i = 1; i <= 30; ++i) {
        t.touch(Phase::Move, {grip.x + i * 2, grip.y});
        t.forest.run(1);
    }
    // Once the main node has answered all of it, one more move puts the ball under the finger and it stays there.
    REQUIRE(t.forest.until([&] { return t.pad.sync->outbox() == 0; }));
    t.touch(Phase::Move, {grip.x + 100, grip.y + 40});
    const Vec2d under{ball.x + 100, ball.y + 40};
    CHECK(t.forest.until([&] { return t.is_at(t.w(), under); }));
    t.forest.run(30);
    CHECK(t.is_at(t.w(), under));
    CHECK(t.is_at(t.pw(), under));

    t.touch(Phase::Up, {grip.x + 100, grip.y + 40});
    CHECK(t.forest.until([&] { return t.at(t.w()).x > under.x + 5 && t.at(t.pw()).x > under.x + 5; }));
    CHECK(std::abs(t.at(t.w()).y - under.y) < kNear);
    CHECK_FALSE(t.w().has<Held>(t.ball));
}

TEST_CASE("held: the mark stops nobody: main-node code that moves a held ball anyway still wins") {
    Table t;
    t.grab();
    Placement pushed = *t.w().get<Placement>(t.ball);
    pushed.pos = {-300, 700, 0};
    t.w().set(t.ball, pushed);
    CHECK(t.forest.until([&] { return t.is_at(t.pw(), {-300, 700}); }));
    t.forest.run(30);
    CHECK(t.is_at(t.w(), {-300, 700}));
    CHECK(t.is_at(t.pw(), {-300, 700}));
    CHECK(t.pw().has<Held>(t.ball));
}

TEST_CASE("held: when an iPad's link goes down in the middle of a drag, the main node takes the mark off what that iPad held, and off nothing else") {
    Table t;
    const Id other = t.w().create();
    t.w().set(other, Held{other});
    t.grab();
    t.pad.stack->pause();
    CHECK(wait_until(
        [&] {
            t.w().step();
            return !t.w().has<Held>(t.ball);
        },
        kJoinMs));
    CHECK(t.w().has<Held>(other));
}

} // namespace
} // namespace quic_test
