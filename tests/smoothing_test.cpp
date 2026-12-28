// What the main node moves is drawn evenly on an iPad that draws twice as often as the main node steps, on a clock each test gives.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <iterator>
#include <memory>
#include <numbers>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "davinci/lib/machines.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

namespace {

constexpr uint16_t kPad = 5;
constexpr double kStepSeconds = 1.0 / 60;
constexpr double kFrameSeconds = 1.0 / 120;
// Points a ball moves in one step, and its size.
constexpr double kSpeed = 6;
constexpr float kBall = 20;
// Steps' time drawn after the last step, for everything to come to rest.
constexpr int kSettle = 8;
// Frames of a ball's first step, which it takes over two steps' time.
constexpr size_t kFirstStep = 4;
// Movement a person can't see, in points.
constexpr double kStill = 1e-3;

using Late = std::function<double(int step)>;
using Changes = std::function<void(World&, int step)>;

// An even network: every step arrives as late as the last.
double even(int) { return 0.003; }

Placement at(double x, double y, float scale = 1) {
    Placement p;
    p.pos = {x, y, 0};
    p.scale = {scale, scale, scale};
    return p;
}

// Places an entity and keeps its order among its siblings.
void place(World& w, Id id, Placement p) {
    if (const Placement* now = w.get<Placement>(id)) std::copy(std::begin(now->order), std::end(now->order), p.order);
    w.set(id, p);
}

Changes roll(Id ball) {
    return [ball](World& w, int step) { place(w, ball, at(kSpeed * step, 0)); };
}

// An iPad's world and its scene, with the main node's changes made in it as its sync makes them.
struct Pad {
    std::unique_ptr<World> w = test_world(kPad, size_t(1) << 30);
    board::Library lib{*w};
    Id root = lib.open();
    GpuScene scene{*w, lib.order()};
    double now = 100;
    uint64_t step = 1000;
    // Off, a change comes as a live value, whose step isn't whole here yet.
    bool stepped = true;
    // Records the last frame wrote.
    size_t written = 0;
    // Whether the scene is told the time; if not, everything is drawn where it came last.
    const bool smooth;

    explicit Pad(bool smoothed = true) : smooth(smoothed) {
        scene.add_maker(Reflect<Bounds>::name, [](World&, Id, ItemBuilder& out) { out.image({0, 0, kBall, kBall}, {1, 1, 1, 1}); });
        w->step();
        w->follow_registry(true);
        w->set_board_step(step);
        frame();
    }
    void from_main(const std::function<void(World&)>& change) {
        const Author own = w->author(), theirs{kNodeDevice, sync::kSyncAgent};
        w->collect(own);
        w->set_author(theirs);
        change(*w);
        w->collect(theirs);
        w->set_author(own);
    }
    void arrive(const std::function<void(World&)>& change) {
        from_main(change);
        ++step;
        if (stepped) w->set_board_step(step);
        else w->raise_live_step(step);
    }
    void frame() {
        now += kFrameSeconds;
        w->step();
        if (smooth) scene.show_at(now);
        scene.update(~0u);
        written = 0;
        for (const auto& [first, end] : scene.take_elements_written()) written += end - first;
    }
    Id make(World& world, Id parent, const Placement& p) {
        const Id id = world.create(parent);
        world.set(id, p);
        world.set(id, Bounds{{0, 0, 0}, {kBall, kBall, 0}});
        return id;
    }
    Id ball(Id parent, const Placement& p = {}) {
        Id id;
        from_main([&](World& world) {
            id = make(world, parent, p);
            if (!stepped) world.set(id, LiveSync{});
        });
        frame();
        return id;
    }
    // The record the scene's shaders draw an entity from.
    const ElementData& record(Id id) const {
        const std::vector<ElementData>& all = scene.elements();
        const auto found = std::find_if(all.begin(), all.end(), [&](const ElementData& e) { return e.id[0] == uint32_t(id.v) && e.id[1] == uint32_t(id.v >> 32); });
        REQUIRE(found != all.end());
        return *found;
    }
    Vec3d drawn(Id id) const {
        const ElementData& e = record(id);
        return {double(e.pos_hi.x) + double(e.pos_lo.x), double(e.pos_hi.y) + double(e.pos_lo.y), 0};
    }
    double turned(Id id) const {
        const ElementData& e = record(id);
        return 2 * std::atan2(double(e.rot.z), double(e.rot.w));
    }
    bool hits(Id id, Vec2d point, uint64_t at_step) {
        const std::vector<input::Hit>& found = lib.picking().at(point, at_step, input::Source::Finger, 0);
        return !found.empty() && found.front().element.id == id;
    }
};

// Draws frames while the main node makes its steps, each arriving that much late, in seconds, and until everything rests.
void play(Pad& pad, int steps, const Late& late, const Changes& change, const std::function<void()>& drawn) {
    const double began = pad.now;
    int made = 0;
    for (int resting = 0; resting < 2 * kSettle; resting += made == steps) {
        while (made < steps && began + (made + 1) * kStepSeconds + late(made + 1) <= pad.now + kFrameSeconds) {
            ++made;
            pad.arrive([&](World& w) { change(w, made); });
        }
        pad.frame();
        drawn();
    }
}

// Where a ball is drawn from left to right, frame by frame, the frame before its first step first.
std::vector<double> rolled(Pad& pad, Id ball, int steps, const Late& late, const Changes& change) {
    std::vector<double> xs{pad.drawn(ball).x};
    play(pad, steps, late, change, [&] { xs.push_back(pad.drawn(ball).x); });
    return xs;
}

// How far it moved in each frame, from the first in which it moved to the last but one, as it may arrive between two frames.
std::vector<double> moves(const std::vector<double>& at) {
    std::vector<double> by;
    for (size_t i = 1; i < at.size(); ++i) by.push_back(at[i] - at[i - 1]);
    const auto moved = [](double d) { return std::abs(d) > kStill; };
    while (!by.empty() && !moved(by.back())) by.pop_back();
    if (!by.empty()) by.pop_back();
    return {std::find_if(by.begin(), by.end(), moved), by.end()};
}

// Every frame moves it, none back; once under way each by three points, or that share less or more.
void check_even(const std::vector<double>& by, double share) {
    REQUIRE(by.size() > 2 * kFirstStep);
    CHECK(*std::min_element(by.begin(), by.end()) > 1);
    const auto [least, most] = std::minmax_element(by.begin() + kFirstStep, by.end());
    CHECK(*least >= kSpeed / 2 * (1 - share));
    CHECK(*most <= kSpeed / 2 * (1 + share));
}

std::string listed(const std::vector<double>& by, size_t count) {
    std::ostringstream out;
    for (size_t i = 0; i < std::min(by.size(), count); ++i) out << std::round(by[i] * 100) / 100 << ' ';
    return out.str();
}

} // namespace

TEST_CASE("smoothing: a ball the main node moves 6 points a step, 60 steps a second, moves 3 points in every frame at 120") {
    constexpr int kSteps = 60;
    Pad as_it_came(false), evenly;
    const Id plain = as_it_came.ball(as_it_came.root), ball = evenly.ball(evenly.root);
    const std::vector<double> before = moves(rolled(as_it_came, plain, kSteps, even, roll(plain)));
    const std::vector<double> xs = rolled(evenly, ball, kSteps, even, roll(ball));
    MESSAGE("points moved in each frame, as it came: " << listed(before, 16));
    MESSAGE("points moved in each frame, smoothed:   " << listed(moves(xs), 16));
    check_even(moves(xs), 1e-4);
    CHECK(xs.back() == kSpeed * kSteps);
}

TEST_CASE("smoothing: a ball the main node moves in every second step only moves evenly too") {
    Pad pad;
    const Id ball = pad.ball(pad.root);
    const std::vector<double> xs = rolled(pad, ball, 60, even, [&](World& w, int step) {
        if (step % 2 == 0) place(w, ball, at(kSpeed * step, 0));
    });
    check_even(moves(xs), 1e-4);
    CHECK(xs.back() == kSpeed * 60);
}

TEST_CASE("smoothing: a ball with a description of its own is drawn as evenly as one of the scene's") {
    Pad pad;
    const Id ball = pad.ball(pad.root);
    pad.from_main([&](World& w) { w.set(ball, RenderDescription{Hash128{5, 6}}); });
    std::vector<double> xs{0};
    play(pad, 30, even, roll(ball), [&] { xs.push_back(pad.scene.drawn_at(ball)->pos.x); });
    check_even(moves(xs), 1e-4);
}

TEST_CASE("smoothing: a ball is drawn one to two steps behind the main node, as the steps arrive") {
    Pad pad;
    const Id ball = pad.ball(pad.root);
    std::vector<double> behind;
    play(pad, 60, even, roll(ball), [&] { behind.push_back((pad.w->get<Placement>(ball)->pos.x - pad.drawn(ball).x) / kSpeed); });
    const double most = *std::max_element(behind.begin(), behind.end());
    MESSAGE("steps behind at most: " << most);
    CHECK(most <= 1.5 + kStill);
    CHECK(most >= 1);
}

TEST_CASE("smoothing: steps that arrive up to 10 ms late leave no frame standing still, and none goes back") {
    constexpr int kSteps = 240;
    Late late;
    SUBCASE("the first in time, all others late") {
        late = [](int step) { return step == 1 ? 0.008 : 0.018; };
    }
    SUBCASE("in time and late in turn") {
        late = [](int step) { return step % 2 ? 0.008 : 0.018; };
    }
    SUBCASE("late by chance") {
        std::mt19937 chance(7);
        std::vector<double> each;
        for (int step = 0; step <= kSteps; ++step) each.push_back(0.008 + double(chance() % 1001) * 1e-5);
        late = [each](int step) { return each[size_t(step)]; };
    }
    Pad as_it_came(false), evenly;
    const Id plain = as_it_came.ball(as_it_came.root), ball = evenly.ball(evenly.root);
    const std::vector<double> before = moves(rolled(as_it_came, plain, kSteps, late, roll(plain)));
    const std::vector<double> xs = rolled(evenly, ball, kSteps, late, roll(ball));
    MESSAGE("points moved in each frame, as it came: " << listed(before, 24));
    MESSAGE("points moved in each frame, smoothed:   " << listed(moves(xs), 24));
    check_even(moves(xs), 0.1);
    CHECK(xs.back() == kSpeed * kSteps);
}

TEST_CASE("smoothing: a live value, which comes before its step is whole, is drawn evenly too") {
    Pad pad;
    pad.stepped = false;
    const Id ball = pad.ball(pad.root);
    const std::vector<double> xs = rolled(pad, ball, 60, even, roll(ball));
    check_even(moves(xs), 0.1);
    CHECK(xs.back() == kSpeed * 60);
}

TEST_CASE("smoothing: live places that come unevenly, none in one step and two in another, are drawn as evenly as those of whole steps") {
    constexpr int kSteps = 60;
    // Of every four steps the second and the third come a step late, so one step brings none, the next one and the next two.
    const Late late = [](int step) { return even(step) + (step % 4 == 2 || step % 4 == 3 ? kStepSeconds : 0); };
    Pad whole, live;
    live.stepped = false;
    const Id plain = whole.ball(whole.root), ball = live.ball(live.root);
    const std::vector<double> expected = rolled(whole, plain, kSteps, late, roll(plain)), xs = rolled(live, ball, kSteps, late, roll(ball));
    MESSAGE("points moved in each frame, whole steps: " << listed(moves(expected), 24));
    MESSAGE("points moved in each frame, live places: " << listed(moves(xs), 24));
    check_even(moves(expected), 0.1);
    check_even(moves(xs), 0.1);
    CHECK(xs == expected);
    CHECK(live.w->board_step() == 1000);
}

TEST_CASE("smoothing: whole steps and live places of the same steps, in either order and in different frames, are drawn evenly and side by side, at most a step and a half late") {
    constexpr int kSteps = 60;
    // How many frames after the first of a step its whole and its live place come, for every four steps in turn.
    constexpr int kWhole[] = {0, 1, 2, 0}, kLive[] = {1, 0, 0, 1};
    Pad pad;
    const uint64_t began = pad.step;
    const Id plain = pad.ball(pad.root), live = pad.ball(pad.root, at(0, 100));
    pad.from_main([&](World& w) { w.set(live, LiveSync{}); });
    std::vector<double> plain_xs{0}, live_xs{0};
    int whole_steps = 0, live_steps = 0;
    const auto comes = [](int frame, int step, const int (&later)[4]) { return step <= kSteps && 2 * step + later[step % 4] <= frame; };
    for (int frame = 1; frame <= 2 * (kSteps + kSettle); ++frame) {
        while (comes(frame, live_steps + 1, kLive)) {
            pad.from_main([&](World& w) { place(w, live, at(kSpeed * ++live_steps, 100)); });
            pad.w->raise_live_step(began + uint64_t(live_steps));
        }
        while (comes(frame, whole_steps + 1, kWhole)) {
            pad.from_main([&](World& w) { place(w, plain, at(kSpeed * ++whole_steps, 0)); });
            pad.w->set_board_step(began + uint64_t(whole_steps));
        }
        pad.frame();
        plain_xs.push_back(pad.drawn(plain).x);
        live_xs.push_back(pad.drawn(live).x);
        CHECK(kSpeed * whole_steps - plain_xs.back() <= 1.5 * kSpeed + kStill);
        CHECK(kSpeed * live_steps - live_xs.back() <= 1.5 * kSpeed + kStill);
        if (frame > 2 + int(kFirstStep)) CHECK(std::abs(plain_xs.back() - live_xs.back()) < kStill);
        CHECK(pad.scene.shown_step() <= pad.w->board_step());
    }
    check_even(moves(plain_xs), 1e-4);
    check_even(moves(live_xs), 1e-4);
    CHECK(plain_xs.back() == kSpeed * kSteps);
    CHECK(live_xs.back() == kSpeed * kSteps);
}

TEST_CASE("smoothing: a live ball the main node moves in every second step only moves evenly too, though its place comes once more with the step between") {
    Pad pad;
    const uint64_t began = pad.step;
    const Id ball = pad.ball(pad.root);
    pad.from_main([&](World& w) { w.set(ball, LiveSync{}); });
    const std::vector<double> xs = rolled(pad, ball, 60, even, [&](World& w, int step) {
        place(w, ball, at(kSpeed * (step - step % 2), 0));
        if (step % 2 == 0) w.raise_live_step(began + uint64_t(step));
    });
    check_even(moves(xs), 1e-4);
    CHECK(xs.back() == kSpeed * 60);
}

TEST_CASE("smoothing: a live ball rolls on evenly after the main node started again from an earlier step") {
    Pad pad;
    pad.stepped = false;
    const Id ball = pad.ball(pad.root);
    double x = 0;
    const Changes on = [&](World& w, int) { place(w, ball, at(x += kSpeed, 0)); };
    rolled(pad, ball, 20, even, on);
    pad.w->set_board_step(pad.step -= 500);
    check_even(moves(rolled(pad, ball, 40, even, on)), 0.1);
    CHECK(pad.drawn(ball).x == x);
}

TEST_CASE("smoothing: a ball that bounces is drawn all the way down, through every place it got") {
    constexpr double kHeight = 60;
    Pad pad;
    const Id ball = pad.ball(pad.root, at(0, kHeight));
    std::vector<double> ys{kHeight};
    play(pad, 20, even, [&](World& w, int step) { place(w, ball, at(0, std::abs(kHeight - kSpeed * step))); }, [&] { ys.push_back(pad.drawn(ball).y); });
    CHECK(std::abs(*std::min_element(ys.begin(), ys.end())) < kStill);
    for (size_t i = 1; i < ys.size(); ++i) CHECK(std::abs(ys[i] - ys[i - 1]) <= kSpeed / 2 + kStill);
    CHECK(ys.back() == kHeight);
}

TEST_CASE("smoothing: a ball whose steps stop coming stands still at its last place, isn't guessed onwards, and then goes on without going back") {
    constexpr int kStop = 20, kSteps = 60;
    Pad pad;
    const Id ball = pad.ball(pad.root);
    std::vector<double> xs{0};
    size_t stood = 0;
    play(pad, kSteps, [](int step) { return even(step) + (step > kStop ? 0.2 : 0); }, roll(ball), [&] {
        const double x = pad.drawn(ball).x;
        CHECK(x >= xs.back());
        CHECK(x <= pad.w->get<Placement>(ball)->pos.x);
        stood += x == kSpeed * kStop;
        xs.push_back(x);
    });
    CHECK(stood >= 15);
    std::vector<double> after(std::find_if(xs.begin(), xs.end(), [](double x) { return x > kSpeed * kStop; }) - 1, xs.end());
    check_even(moves(after), 1e-4);
    CHECK(xs.back() == kSpeed * kSteps);
}

TEST_CASE("smoothing: a ball goes on evenly when the board steps half as often, and as often again as before") {
    Pad pad;
    pad.w->follow_registry(false);
    const Id board = pad.w->create(Id(kPad, 1), machines::Board{});
    pad.w->follow_registry(true);
    REQUIRE(machines::own_board(*pad.w) == board);
    const Id ball = pad.ball(pad.root);
    double x = 0;
    for (const int frames : {2, 4, 1, 2}) {
        CAPTURE(frames);
        const float hz = float(120 / frames);
        std::vector<double> behind;
        for (int step = 0; step < 40; ++step) {
            pad.arrive([&](World& w) {
                w.set(board, StepRate{hz});
                place(w, ball, at(x += kSpeed, 0));
            });
            for (int i = 0; i < frames; ++i) pad.frame();
            behind.push_back((x - pad.drawn(ball).x) / kSpeed);
        }
        CHECK(*std::max_element(behind.begin(), behind.end()) <= 3);
        CHECK(*std::max_element(behind.end() - 10, behind.end()) <= 1.5 + kStill);
    }
}

TEST_CASE("smoothing: what this iPad moves itself is drawn at once, also what the main node moved until then") {
    Pad pad;
    const Id ball = pad.ball(pad.root), dragged = pad.ball(pad.root, at(0, 100)), taken = pad.ball(pad.root, at(0, 200));
    constexpr int kTaken = 20;
    double finger = 0;
    bool holds = false;
    const Changes both = [&](World& w, int step) {
        place(w, ball, at(kSpeed * step, 0));
        if (step <= kTaken) place(w, taken, at(kSpeed * step, 200));
    };
    std::vector<double> xs{0};
    play(pad, 60, even, both, [&] {
        xs.push_back(pad.drawn(ball).x);
        CHECK(pad.drawn(dragged).x == finger);
        if (holds) CHECK(pad.drawn(taken).x == 500 + finger);
        finger += 5;
        holds = pad.step >= 1000 + uint64_t(kTaken);
        place(*pad.w, dragged, at(finger, 100));
        if (holds) place(*pad.w, taken, at(500 + finger, 200));
    });
    check_even(moves(xs), 1e-4);
}

TEST_CASE("smoothing: a tap on a ball the main node moves hits it where it was drawn, and at the newest step would miss") {
    constexpr double kFast = 12;
    constexpr int kSteps = 60;
    Pad pad;
    const Id ball = pad.ball(pad.root);
    int frames = 0, hit = 0, newest = 0;
    play(pad, kSteps, even, [&](World& w, int step) { place(w, ball, at(kFast * step, 0)); }, [&] {
        const Vec2d middle{pad.drawn(ball).x + double(kBall) / 2, double(kBall) / 2};
        ++frames;
        hit += pad.hits(ball, middle, pad.scene.shown_step());
        newest += pad.hits(ball, middle, pad.w->board_step());
    });
    CHECK(hit == frames);
    CHECK(newest < frames / 3);
    CHECK(pad.scene.shown_step() == pad.w->board_step());
}

TEST_CASE("smoothing: in a group that turns, a child that moves and one that doesn't are in their places in every frame") {
    constexpr double kTurn = 3 * std::numbers::pi / 180;
    Pad pad;
    const Id group = pad.ball(pad.root, at(100, 100)), child = pad.ball(group, at(50, 0)), still = pad.ball(group, at(0, 30));
    const Changes turn = [&](World& w, int step) {
        Placement p = at(100, 100);
        p.rot = {0, 0, float(std::sin(kTurn * step / 2)), float(std::cos(kTurn * step / 2))};
        place(w, group, p);
        place(w, child, at(50 + 2 * step, 0));
    };
    const auto off = [](double angle) { return std::abs(std::remainder(angle, 2 * std::numbers::pi)); };
    std::vector<double> turned{0}, out{50};
    play(pad, 40, even, turn, [&] {
        const Vec3d centre = pad.drawn(group), c = pad.drawn(child), s = pad.drawn(still);
        const double angle = pad.turned(group);
        CHECK(off(std::atan2(c.y - centre.y, c.x - centre.x) - angle) < 1e-4);
        CHECK(off(pad.turned(child) - angle) < 1e-4);
        CHECK(off(std::atan2(s.y - centre.y, s.x - centre.x) - angle - std::numbers::pi / 2) < 1e-4);
        CHECK(std::hypot(s.x - centre.x, s.y - centre.y) == doctest::Approx(30).epsilon(1e-5));
        turned.push_back(angle);
        out.push_back(std::hypot(c.x - centre.x, c.y - centre.y));
    });
    const std::vector<double> turns = moves(turned), outwards = moves(out);
    REQUIRE(turns.size() > 2 * kFirstStep);
    for (size_t i = kFirstStep; i < turns.size(); ++i) CHECK(turns[i] == doctest::Approx(kTurn / 2).epsilon(0.01));
    for (size_t i = kFirstStep; i < outwards.size(); ++i) CHECK(outwards[i] == doctest::Approx(1).epsilon(0.01));
}

TEST_CASE("smoothing: a ball that grows with every step grows evenly") {
    Pad pad;
    const Id ball = pad.ball(pad.root);
    std::vector<double> sizes{1};
    play(pad, 60, even, [&](World& w, int step) { place(w, ball, at(0, 0, 1 + 0.1f * float(step))); }, [&] { sizes.push_back(double(pad.record(ball).scale.x)); });
    const std::vector<double> by = moves(sizes);
    REQUIRE(by.size() > 2 * kFirstStep);
    for (size_t i = kFirstStep; i < by.size(); ++i) CHECK(by[i] == doctest::Approx(0.05).epsilon(0.001));
}

TEST_CASE("smoothing: a ball keeps its way while the main node puts it into another group") {
    constexpr int kSteps = 60, kMoved = 20;
    constexpr float kScale = 2;
    Pad pad;
    const Id group = pad.ball(pad.root, at(200, 50, kScale)), ball = pad.ball(pad.root);
    const Changes roll_over = [&](World& w, int step) {
        const double x = kSpeed * step;
        if (step == kMoved) w.set_parent(ball, group);
        place(w, ball, step < kMoved ? at(x, 0) : at((x - 200) / double(kScale), -50 / double(kScale), 1 / kScale));
    };
    std::vector<double> xs{0};
    play(pad, kSteps, even, roll_over, [&] {
        xs.push_back(pad.drawn(ball).x);
        CHECK(std::abs(pad.drawn(ball).y) < kStill);
        CHECK(pad.record(ball).scale.x == doctest::Approx(1).epsilon(1e-5));
    });
    CHECK(pad.w->parent(ball) == group);
    check_even(moves(xs), 1e-3);
    CHECK(xs.back() == kSpeed * kSteps);
}

TEST_CASE("smoothing: a ball the main node puts into a group it makes in the same step is drawn on without a jump") {
    constexpr int kSteps = 60, kGrouped = 20;
    constexpr double kFromX = 300, kY = 200;
    double speed = 0;
    int groups = 1;
    SUBCASE("at rest") {}
    SUBCASE("at rest, into a new group in a new group") { groups = 2; }
    SUBCASE("rolling") { speed = kSpeed; }
    SUBCASE("rolling, into a new group in a new group") {
        speed = kSpeed;
        groups = 2;
    }
    Pad pad;
    const Id ball = pad.ball(pad.root, at(kFromX, kY));
    // The group's own place on the board and its scale, and before there is one the board's.
    double x = 0, y = 0;
    float scale = 1;
    const Changes group = [&](World& w, int step) {
        if (step == kGrouped) {
            Id inner = pad.root;
            for (int i = 0; i < groups; ++i) {
                inner = pad.make(w, inner, at(200, 150, 2));
                x += 200 * double(scale);
                y += 150 * double(scale);
                scale *= 2;
            }
            w.set_parent(ball, inner);
        }
        if (speed || step == kGrouped) place(w, ball, at((kFromX + speed * step - x) / double(scale), (kY - y) / double(scale), 1 / scale));
    };
    std::vector<double> xs{kFromX};
    play(pad, kSteps, even, group, [&] {
        xs.push_back(pad.drawn(ball).x);
        CHECK(std::abs(pad.drawn(ball).y - kY) < kStill);
        CHECK(pad.record(ball).scale.x == doctest::Approx(1).epsilon(1e-5));
        if (!speed) CHECK(std::abs(xs.back() - kFromX) < kStill);
    });
    CHECK(pad.w->parent(ball) != pad.root);
    if (speed) check_even(moves(xs), 1e-3);
    CHECK(xs.back() == kFromX + speed * kSteps);
}

TEST_CASE("smoothing: a ball made while it moves is drawn at its place at once, and one deleted while it moves is gone at once, with what is under it") {
    constexpr int kMade = 10, kDeleted = 30;
    Pad pad;
    const Id group = pad.ball(pad.root), inside = pad.ball(group);
    Id late;
    std::vector<double> xs;
    const size_t at_first = pad.scene.size();
    play(pad, 60, even, [&](World& w, int step) {
        if (step == kMade) late = pad.make(w, pad.root, at(kSpeed * step, 100));
        else if (step > kMade) place(w, late, at(kSpeed * step, 100));
        if (step < kDeleted) {
            place(w, group, at(kSpeed * step, 0));
            place(w, inside, at(0, step));
        }
        if (step == kDeleted) w.destroy(group);
    }, [&] {
        const int step = int(pad.step - 1000);
        CHECK(pad.scene.size() == at_first + (step >= kMade) - (step >= kDeleted ? 2 : 0));
        if (step >= kMade) xs.push_back(pad.drawn(late).x);
    });
    CHECK(xs.front() == kSpeed * kMade);
    check_even(moves(xs), 0.1);
}

TEST_CASE("smoothing: only drawing knows of it, and once nothing moves a frame costs nothing") {
    constexpr int kSteps = 10;
    Pad pad;
    const Id ball = pad.ball(pad.root), still = pad.ball(pad.root, at(0, 100));
    size_t heard = 0, published = 0;
    pad.w->on_set<Placement>([&](World&, Id, const Placement&) { ++heard; });
    const TypeId placement = pad.w->type<Placement>();
    pad.w->system(World::Phase::Publish, "test.published", [&](World& w) {
        for (const Change& c : w.step_changes()) published += c.type == placement;
    });
    play(pad, kSteps, even, roll(ball), [&] {
        const double newest = kSpeed * double(pad.step - 1000);
        CHECK(pad.w->get<Placement>(ball)->pos.x == newest);
        CHECK(pad.w->get<WorldPlacement>(ball)->pos.x == newest);
        CHECK(pad.drawn(still).x == 0);
    });
    CHECK(heard == kSteps);
    CHECK(published == kSteps);
    CHECK(pad.scene.drawn_at(ball)->pos.x == kSpeed * kSteps);
    pad.frame();
    CHECK(pad.written == 0);
}

TEST_CASE("smoothing: the time of a frame at 120 a second while many entities move, drawn as they come and evenly") {
    using Clock = std::chrono::steady_clock;
    constexpr int kSteps = 60;
    for (const int count : {1000, 10000}) {
        double ms[2] = {};
        for (const bool smooth : {false, true}) {
            Pad pad(smooth);
            std::vector<Id> balls;
            pad.from_main([&](World& w) {
                for (int i = 0; i < count; ++i) balls.push_back(pad.make(w, pad.root, at(0, i)));
            });
            pad.frame();
            for (int step = 1; step <= kSteps; ++step) {
                pad.arrive([&](World& w) {
                    for (int i = 0; i < count; ++i) place(w, balls[size_t(i)], at(kSpeed * step, i));
                });
                const Clock::time_point start = Clock::now();
                pad.frame();
                pad.frame();
                ms[smooth] += std::chrono::duration<double, std::milli>(Clock::now() - start).count() / 2 / kSteps;
            }
            CHECK(pad.written == size_t(count));
        }
        MESSAGE(count << " moving entities, a frame's step and scene on average: " << ms[0] << " ms as they come, " << ms[1] << " ms evenly");
    }
}
