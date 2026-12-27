// The iPad's Pencil as code on the main node sees it, over real stacks: where it is now, and every sample of it.
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/session.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

using dv::PencilPosition;
using dv::SendTo;
using dv::input::Input;
using dv::input::Phase;
namespace input = dv::input;

// A Pencil's 240 samples a second over the iPad's 60 steps.
constexpr int kSteps = 60;
constexpr int kSamplesAStep = 4;
// Steps in which something that shouldn't arrive would have.
constexpr int kSettle = int(30 * kSlowdown);

// The main node compares its copy with the iPad's tree every few steps, so what one side alone has would show.
Start checked_often() {
    Start start;
    start.sync.timing.summary_every = 5;
    return start;
}

// An iPad with a Pencil and ink on its board, joined to the main node.
struct Desk {
    Machine main = main_node("pencil-main", checked_often());
    dv::board::Library library{*main.world};
    dv::wires::Wires wires{*main.world, *main.network};
    Id root = library.open();
    Machine pad = joining("pencil-pad", dv::MachineKind::IPad, main);
    dv::board::Library pad_library{*pad.world};
    dv::wires::Wires pad_wires{*pad.world, *pad.network};
    Id no_root = pad_library.open();
    Forest forest{main, {&pad}};
    Id machine = join(forest, pad);
    input::LocalHolds holds{*pad.world};
    std::unique_ptr<input::Router> router;
    Id pencil;

    Desk() {
        const Id view = pw().create(machine);
        pw().set(view, dv::ViewState{});
        pencil = pw().create(machine);
        pw().add<dv::InputSource>(pencil);
        pw().set(pencil, dv::InputCategory{input::Source::Pencil});
        pw().set(pencil, dv::InputBinding{{}, dv::InputBindingTarget::UnderPointer});
        router = std::make_unique<input::Router>(pw(), pad_library.picking(), view);
        input::install(*router, holds);
        dv::ink_input::install(*router, holds);
        REQUIRE(forest.until([&] { return w().alive(pencil) && w().has<dv::InputSource>(pencil); }));
    }
    World& w() { return *main.world; }
    World& pw() { return *pad.world; }
    void feed(Phase phase, double x) {
        router->on_screen(pw().board_step(), 1);
        Input in;
        in.phase = phase;
        in.pointer = phase == Phase::Hover || phase == Phase::HoverEnd ? 1 : 2;
        in.source = pencil;
        in.at = {x, 50};
        in.screen = {float(x), 50};
        router->feed(in);
    }
    void step() {
        router->tick(0);
        forest.run(1);
    }
    // One step's samples, each one to the right of the last; returns where the newest is.
    double move(Phase phase, int& sample) {
        for (int i = 0; i < kSamplesAStep; ++i, ++sample) feed(phase == Phase::Move && !sample ? Phase::Down : phase, sample);
        step();
        return sample - 1;
    }
    double at(World& world) {
        const PencilPosition* position = world.get<PencilPosition>(pencil);
        return position ? position->at.x : -1;
    }
    // What an agent does to see the Pencil: it asks for its position, and hears of it once the iPad knows.
    void ask() {
        ask_only_for(w().type<PencilPosition>());
        REQUIRE(forest.until([&] { return pw().has<dv::LiveSync>(pencil); }));
    }
    void ask_only_for(dv::TypeId type) { dv::live_sync(w(), pencil, 60, 0, std::span<const dv::TypeId>(&type, 1)); }
    uint64_t datagrams() { return pad.stack->link_stats(pad.network->main_link())->datagrams_sent; }
};

TEST_CASE("sync: the Pencil's position stays on the iPad until code asks for it; then a system on the main node sees each step's newest, and none once the Pencil is away") {
    Desk d;
    std::vector<double> seen, newest;
    d.w().system("follow", [&](World& w) {
        w.query<const PencilPosition>().each([&](Id, const PencilPosition& p) {
            if (seen.empty() || seen.back() != p.at.x) seen.push_back(p.at.x);
        });
    });
    const uint64_t before = d.datagrams();
    int hovered = 0;
    for (int step = 0; step < kSteps; ++step) {
        const double at = d.move(Phase::Hover, hovered);
        CHECK(d.at(d.pw()) == at);
    }
    CHECK(seen.empty());
    CHECK(d.datagrams() == before);

    d.ask();
    const auto follow = [&](Phase phase, int& sample) {
        newest.push_back(d.move(phase, sample));
        REQUIRE(d.forest.until([&] { return !seen.empty() && seen.back() == newest.back(); }));
    };
    follow(Phase::Hover, hovered);
    CHECK(d.datagrams() > before);
    int drawn = 0;
    for (int step = 0; step < kSteps; ++step) follow(Phase::Move, drawn);
    CHECK(drawn == 240);
    CHECK(seen == newest);
    CHECK(d.w().get<PencilPosition>(d.pencil)->touching == 1);
    CHECK(d.pad.sync->repairs() == 0);
    CHECK(d.main.sync->repairs() == 0);

    d.feed(Phase::Up, drawn);
    d.step();
    CHECK_FALSE(d.pw().has<PencilPosition>(d.pencil));
    CHECK(d.forest.until([&] { return !d.w().has<PencilPosition>(d.pencil); }));
}

TEST_CASE("sync: a late value of the Pencil's position does not bring it back on the main node once the Pencil is away") {
    Desk d;
    d.ask();
    d.feed(Phase::Hover, 10);
    d.step();
    // As the network sends a value again that it had lost.
    const dv::sync::LiveHeader late{d.pw().step_number(), 0, d.pencil, 0};
    REQUIRE(d.forest.until([&] { return d.at(d.w()) == 10; }));
    const dv::TypeId position = d.pw().type<PencilPosition>();
    dv::sync::FrameWriter f;
    dv::sync::write_live(f, late, d.pw(), std::span<const dv::TypeId>(&position, 1), nullptr, 0, dv::sync::Timing{}.zero_run);
    d.feed(Phase::HoverEnd, 10);
    d.step();
    REQUIRE(d.forest.until([&] { return !d.w().has<PencilPosition>(d.pencil); }));

    send_raw(d.forest, d.pad, dv::sync::kLiveChannel, std::move(f.w.buf()));
    d.forest.run(kSettle);
    CHECK_FALSE(d.w().has<PencilPosition>(d.pencil));

    d.feed(Phase::Hover, 20);
    d.step();
    CHECK(d.forest.until([&] { return d.at(d.w()) == 20; }));
}

TEST_CASE("sync: once code no longer asks for the Pencil's position it goes from the main node and stays on the iPad") {
    Desk d;
    d.ask();
    int hovered = 0;
    d.move(Phase::Hover, hovered);
    REQUIRE(d.forest.until([&] { return d.w().has<PencilPosition>(d.pencil); }));
    d.w().remove<dv::LiveSync>(d.pencil);
    double newest = 0;
    for (int step = 0; step < kSettle; ++step) newest = d.move(Phase::Hover, hovered);
    CHECK_FALSE(d.w().has<PencilPosition>(d.pencil));
    CHECK(d.at(d.pw()) == newest);
}

TEST_CASE("sync: once code asks for something else than the Pencil's position it goes from the main node and stays on the iPad") {
    Desk d;
    d.ask();
    int hovered = 0;
    d.move(Phase::Hover, hovered);
    REQUIRE(d.forest.until([&] { return d.w().has<PencilPosition>(d.pencil); }));
    d.ask_only_for(d.w().type<dv::Placement>());
    double newest = 0;
    for (int step = 0; step < kSettle; ++step) newest = d.move(Phase::Hover, hovered);
    CHECK_FALSE(d.w().has<PencilPosition>(d.pencil));
    CHECK(d.at(d.pw()) == newest);
}

TEST_CASE("sync: when an iPad's link goes down its Pencil's position goes from the main node, and is there again once it is back") {
    Desk d;
    d.ask();
    d.feed(Phase::Hover, 10);
    d.step();
    REQUIRE(d.forest.until([&] { return d.at(d.w()) == 10; }));
    d.pad.stack->pause();
    CHECK(wait_until(
        [&] {
            d.w().step();
            return !d.w().has<PencilPosition>(d.pencil);
        },
        kJoinMs));
    d.pad.stack->unpause();
    REQUIRE(d.forest.until([&] { return up(d.pw(), d.machine, kMainMachine) && up(d.w(), kMainMachine, d.machine); }));
    // The iPad's own stands: what the main node did to its copy is nothing the iPad hears of.
    d.forest.run(kSettle);
    CHECK(d.at(d.pw()) == 10);
    d.feed(Phase::Hover, 20);
    d.step();
    CHECK(d.forest.until([&] { return d.at(d.w()) == 20; }));
    d.forest.run(kSettle);
    CHECK(d.at(d.w()) == 20);
    CHECK(d.at(d.pw()) == 20);
}

TEST_CASE("wire: an observer on the main node hears all of the Pencil's 240 samples of a second in order, while ink is drawn") {
    Desk d;
    std::vector<double> heard;
    d.w().on<Input>([&](World&, Id id, const Input& in) {
        if (id == d.pencil && in.phase != Phase::Up) heard.push_back(in.at.x);
    });
    d.w().set(d.pencil, SendTo<Input>{kMainMachine});
    d.w().set(d.pencil, input::HandlesGestures{input::HandlesGestures::All});
    REQUIRE(d.forest.until([&] { return d.pw().has<SendTo<Input>>(d.pencil) && d.pw().has<input::HandlesGestures>(d.pencil); }));
    int sample = 0;
    std::vector<double> drawn;
    for (int step = 0; step < kSteps; ++step) d.move(Phase::Move, sample);
    for (int i = 0; i < sample; ++i) drawn.push_back(i);
    d.feed(Phase::Up, sample);
    d.step();
    REQUIRE(sample == 240);
    CHECK(d.forest.until([&] { return heard.size() >= drawn.size(); }));
    d.forest.run(kSettle);
    CHECK(heard == drawn);
    CHECK(d.pw().query<const dv::ink::Stroke>().count() == 1);
}

} // namespace
} // namespace quic_test
