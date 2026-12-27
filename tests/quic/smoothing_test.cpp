// What the main node moves, over real stacks and the real sync, as an iPad draws it: twice as often as the main node steps.
#include <algorithm>
#include <memory>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

using dv::Placement;

constexpr int kSteps = 60;
// Points a step, and what each frame shows of it.
constexpr double kSpeed = 6;
constexpr double kEach = kSpeed / 2;
constexpr double kFrameSeconds = 1.0 / 120;
// Frames of the first step, which a ball takes over two steps' time.
constexpr size_t kFirstStep = 4;

double x_of(World& w, Id id) {
    const Placement* p = w.alive(id) ? w.get<Placement>(id) : nullptr;
    return p ? p->pos.x : -1;
}

void move(World& w, Id id, double by) {
    Placement p = *w.get<Placement>(id);
    p.pos.x += by;
    w.set(id, p);
}

TEST_CASE("sync: a ball that a system on the main node moves is drawn evenly on the iPad, and what the iPad drags meanwhile at once") {
    Machine main = main_node("smoothing-main");
    dv::board::Library library{*main.world};
    library.open();
    Machine pad = joining("smoothing-pad", dv::MachineKind::IPad, main);
    dv::board::Library pad_library{*pad.world};
    pad_library.open();
    dv::render::GpuScene scene{*pad.world, pad_library.order()};
    Forest forest{main, {&pad}};
    const Id machine = join(forest, pad);
    World& w = *main.world;
    World& pw = *pad.world;
    double now = 100;
    const auto frame = [&] {
        now += kFrameSeconds;
        pw.step();
        scene.show_at(now);
    };
    const Id ball = w.create(machine), dragged = w.create(machine);
    w.set(ball, Placement{});
    w.set(dragged, Placement{});
    REQUIRE(forest.until([&] { return x_of(pw, ball) == 0 && x_of(pw, dragged) == 0; }));
    frame();

    w.system("roll", [&](World& world) { move(world, ball, kSpeed); });
    std::vector<double> xs{0};
    for (int step = 1; step <= kSteps; ++step) {
        w.step();
        // The step's record has arrived once the iPad's sync has it; the frame that follows is the first to draw it.
        REQUIRE(wait_until([&] {
            pw.step();
            return x_of(pw, ball) == kSpeed * step;
        }, kJoinMs));
        for (int i = 0; i < 2; ++i) {
            move(pw, dragged, 1);
            frame();
            xs.push_back(scene.drawn_at(ball)->pos.x);
            CHECK(scene.drawn_at(dragged)->pos.x == x_of(pw, dragged));
        }
    }
    CHECK(x_of(pw, dragged) == 2 * kSteps);
    std::vector<double> by;
    for (size_t i = 1; i < xs.size(); ++i) by.push_back(xs[i] - xs[i - 1]);
    CHECK(*std::min_element(by.begin(), by.end()) > 1);
    const auto [least, most] = std::minmax_element(by.begin() + kFirstStep, by.end());
    MESSAGE("points moved in each frame once under way: " << *least << " to " << *most);
    CHECK(*least == doctest::Approx(kEach).epsilon(1e-3));
    CHECK(*most == doctest::Approx(kEach).epsilon(1e-3));
    CHECK(scene.shown_step() < pw.board_step());
    CHECK(pw.board_step() - scene.shown_step() <= 2);
}

} // namespace
} // namespace quic_test
