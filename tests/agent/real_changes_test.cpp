// In agents' code a value counts as changed only when it is really different: every way to write one, and a drag beside an agent's loop.
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "agent/board_process_controller.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/net/limits.hpp"
#include "quic/forest.hpp"
#include "test_support.hpp"

namespace real_changes {
struct Spot {
    double x, y;
    int64_t n;
};
struct Rate {
    float hz;
};
// Seven bytes after `kind` belong to no field.
struct Gapped {
    uint8_t kind;
    double at;
};
struct Extra {};
} // namespace real_changes
DV_FIELDS(real_changes::Spot, x, y, n)
DV_FIELDS(real_changes::Rate, hz)
DV_SPARSE(real_changes::Rate)
DV_FIELDS(real_changes::Gapped, kind, at)
DV_TAG(real_changes::Extra)

namespace {

using namespace dv;
using real_changes::Extra;
using real_changes::Gapped;
using real_changes::Rate;
using real_changes::Spot;
using Ids = std::set<uint64_t>;

// The main process's world and agent code's over the same store, as in shared memory.
struct Turns {
    std::unique_ptr<World> home = test_world(kNodeDevice);
    World agent{&home->store()};
    std::vector<Id> ids;

    explicit Turns(uint32_t n) {
        register_framework(*home);
        for (uint32_t i = 0; i < n; ++i) make();
        home->type<Extra>();
        home->step();
        agent.set_deferred(true);
    }
    Id make() {
        const Id e = home->create();
        ids.push_back(e);
        home->set(e, Spot{double(ids.size()), 0, 0});
        home->set(e, Rate{float(ids.size())});
        home->set(e, Gapped{1, double(ids.size())});
        return e;
    }
    // Which entities' T the main process takes as changed by one turn of agent code.
    template <class T> Ids turn(const std::function<void(World&)>& code) {
        try {
            code(agent);
        } catch (const std::runtime_error&) {
        }
        agent.take_structure();
        Ids out;
        for (const Change& c : home->step_changes())
            if (c.type == home->type<T>()) out.insert(c.id.v);
        home->step();
        return out;
    }
    Ids all() const {
        Ids out;
        for (Id e : ids) out.insert(e.v);
        return out;
    }
};

constexpr uint32_t kMany = 3000;

} // namespace

TEST_CASE("real changes: a loop over a table changes the rows it left different, whatever it visited") {
    Turns t(kMany);
    CHECK(t.turn<Spot>([](World& w) { w.query<Spot>().each([](Id, Spot& s) { s.x = double(s.x); }); }).empty());
    const Id one = t.ids[1500];
    CHECK(t.turn<Spot>([&](World& w) { w.query<Spot>().each([&](Id e, Spot& s) { s.n += e == one; }); }) == Ids{one.v});
    CHECK(t.home->get<Spot>(one)->n == 1);
    CHECK(t.turn<Spot>([](World& w) { w.query<Spot>().each([](Id, Spot& s) { s.y += 1; }); }) == t.all());
    // Changed and changed back within one loop.
    CHECK(t.turn<Spot>([](World& w) { w.query<Spot>().each([](Id, Spot& s) { s.y += 1, s.y -= 1; }); }).empty());
}

TEST_CASE("real changes: a loop over whole columns, one over a sparse component, and one that marks what it writes through") {
    Turns t(kMany);
    const Id one = t.ids[2047], two = t.ids[2048];
    CHECK(t.turn<Spot>([](World& w) { w.query<Spot>().each_chunk([](size_t, const Id*, Spot*) {}); }).empty());
    CHECK(t.turn<Spot>([](World& w) { w.query<Spot>().each_chunk([](size_t, const Id*, Spot* s) { s[2047].n = 9, s[2048].n = 9; }); }) == Ids{one.v, two.v});
    CHECK(t.turn<Rate>([](World& w) { w.query<Rate>().each([](Id, Rate&) {}); }).empty());
    CHECK(t.turn<Rate>([&](World& w) { w.query<Rate>().each([&](Id e, Rate& r) { r.hz += e == one ? 1.f : 0.f; }); }) == Ids{one.v});
    CHECK(t.turn<Spot>([&](World& w) { w.query<Spot, const Rate>().each([&](Id e, Spot& s, const Rate&) { s.n += e == two; }); }) == Ids{two.v});
    CHECK(t.turn<Spot>([](World& w) { w.query<Spot>().each_tracked([](Id, Mut<Spot> s) { s->x = s.get().x; }); }).empty());
    CHECK(t.turn<Spot>([&](World& w) {
        w.query<Spot>().each_tracked([&](Id e, Mut<Spot> s) {
            if (e == one) s->n = 100;
        });
    }) == Ids{one.v});
    CHECK(t.turn<Rate>([&](World& w) { w.query<const Spot, Rate>().each_tracked([&](Id e, const Spot&, Mut<Rate> r) { r->hz += e == two ? 1.f : 0.f; }); }) == Ids{two.v});
}

TEST_CASE("real changes: one value set or written by id") {
    Turns t(10);
    const Id e = t.ids[4];
    CHECK(t.turn<Spot>([&](World& w) { w.set(e, *w.get<Spot>(e)); }).empty());
    CHECK(t.turn<Spot>([&](World& w) { w.add<Spot>(e); }).empty());
    CHECK(t.turn<Spot>([&](World& w) { w.set(e, Spot{1, 2, 3}); }) == Ids{e.v});
    CHECK(t.home->get<Spot>(e)->n == 3);
    CHECK(t.turn<Rate>([&](World& w) { w.set(e, Rate{70}); }) == Ids{e.v});
    CHECK(t.turn<Spot>([&](World& w) { w.write<Spot>(e)->n = 3; }).empty());
    CHECK(t.turn<Spot>([&](World& w) { w.write<Spot>(e)->n = 4; }) == Ids{e.v});
    CHECK(t.turn<Rate>([&](World& w) { w.write<Rate>(e)->hz = 71; }) == Ids{e.v});
    CHECK(t.turn<Spot>([&](World& w) {
        Spot& kept = *w.write<Spot>(e);
        w.set(t.ids[5], Spot{});
        kept.n = 5;
    }) == Ids{e.v, t.ids[5].v});
}

TEST_CASE("real changes: a loop inside a loop, a loop that throws, and a value written before a loop meets it") {
    Turns t(kMany);
    const Id one = t.ids[7], two = t.ids[1030];
    CHECK(t.turn<Spot>([&](World& w) {
        w.query<Spot>().each([&](Id e, Spot& s) {
            if (e == one) w.query<Spot>().each([&](Id inner, Spot& other) { other.n += inner == two; });
            s.n += e == t.ids[2999];
        });
    }) == Ids{two.v, t.ids[2999].v});
    CHECK(t.turn<Spot>([&](World& w) {
        w.query<Spot>().each([&](Id e, Spot& s) {
            s.n += e == one || e == two;
            if (e == two) throw std::runtime_error("stopped");
        });
    }) == Ids{one.v, two.v});
    CHECK(t.turn<Spot>([&](World& w) {
        w.write<Spot>(one)->n += 1;
        w.query<Spot>().each([](Id, Spot&) {});
    }) == Ids{one.v});
}

TEST_CASE("real changes: bytes of no field never count, and stay as they were") {
    Turns t(100);
    const Id one = t.ids[60];
    std::vector<std::byte> before(sizeof(Gapped)), after(sizeof(Gapped));
    std::memcpy(before.data(), t.home->get<Gapped>(one), sizeof(Gapped));
    // The same value with other bytes where no field is.
    const auto put = [](Gapped& to) {
        const uint8_t kind = to.kind;
        const double at = to.at;
        std::memset(static_cast<void*>(&to), 0xAB, sizeof(to));
        to.kind = kind;
        to.at = at;
    };
    CHECK(t.turn<Gapped>([&](World& w) { w.query<Gapped>().each([&](Id, Gapped& g) { put(g); }); }).empty());
    CHECK(t.turn<Gapped>([&](World& w) {
        Gapped same = *w.get<Gapped>(one);
        put(same);
        w.set(one, same);
    }).empty());
    std::memcpy(after.data(), t.home->get<Gapped>(one), sizeof(Gapped));
    CHECK(before == after);
    CHECK(t.turn<Gapped>([&](World& w) {
        w.query<Gapped>().each([&](Id e, Gapped& g) {
            put(g);
            if (e == one) g.at = 0.5;
        });
    }) == Ids{one.v});
}

TEST_CASE("real changes: turn after turn while the main process makes, deletes and rearranges entities") {
    Turns t(2500);
    World& home = *t.home;
    std::mt19937 random(1);
    const auto pick = [&] { return t.ids[random() % t.ids.size()]; };
    for (int round = 0; round < 400; ++round) {
        for (int i = 0; i < 5; ++i) {
            const Id e = pick();
            switch (random() % 6) {
            case 0: t.make(); break;
            case 1:
                home.destroy(e);
                std::erase(t.ids, e);
                break;
            case 2: home.add<Extra>(e); break;
            case 3: home.remove<Extra>(e); break;
            case 4: home.set(e, Spot{double(random() % 9), 0, 0}); break;
            case 5: home.write<Rate>(e)->hz = float(random() % 9); break;
            }
        }
        home.step();
        const Ids changed{pick().v, pick().v, pick().v};
        const uint32_t how = random() % 5;
        const Ids found = t.turn<Spot>([&](World& w) {
            const auto alter = [&](Id e, Spot& s) { s.n += changed.count(e.v) != 0; };
            if (how == 0) w.query<Spot>().each(alter);
            if (how == 1) w.query<Spot, const Rate>().each([&](Id e, Spot& s, const Rate&) { alter(e, s); });
            if (how == 2) w.query<Spot>().each_tracked([&](Id e, Mut<Spot> s) { alter(e, *s); });
            if (how == 3) w.query<Spot>().each_chunk([&](size_t n, const Id* ids, Spot* s) {
                for (size_t i = 0; i < n; ++i) alter(ids[i], s[i]);
            });
            if (how == 4)
                for (Id e : t.ids) alter(e, *w.write<Spot>(e));
        });
        REQUIRE(found == changed);
        const Ids rates{pick().v};
        REQUIRE(t.turn<Rate>([&](World& w) { w.query<Rate>().each([&](Id e, Rate& r) { r.hz += rates.count(e.v) ? 1.f : 0.f; }); }) == rates);
    }
}

// Reported, not asserted: which ways still see a write through a pointer that outlived its loop.
TEST_CASE("kept pointer: a value written through a pointer kept from a loop that has ended") {
    Turns t(kMany);
    const Ids found = t.turn<Spot>([](World& w) {
        Spot* last = nullptr;
        w.query<Spot>().each([&](Id, Spot& s) { last = &s; });
        last->n = 77;
    });
    std::printf("KEPT POINTER: %s\n", found == Ids{t.ids.back().v} ? "found" : found.empty() ? "LOST" : "every row counted");
}

namespace {

using board_process::BoardProcessController;
using board_process::CompileResult;
using board_process::SharedWorld;
using quic_test::Forest;
using quic_test::Machine;

constexpr uint32_t kBoxes = 1000;
constexpr Vec2 kScreen{800, 600};

quic_test::Start with_core_limits(std::unique_ptr<World> world = {}) {
    quic_test::Start options;
    options.tune = [](net::QuicConfig& config) { config.limits = net::default_limits(); };
    options.world = std::move(world);
    return options;
}

// The main node with agents' code in its own process, and an iPad joined over QUIC with its library open.
struct Board {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared = SharedWorld::create(0, test_place(), nullptr);
    Machine main = quic_test::main_node("rc-main", with_core_limits(board_world(*shared)));
    board::Library library{*main.world};
    Id root = library.open();
    Machine pad = quic_test::joining("rc-pad", MachineKind::IPad, main, with_core_limits());
    board::Library pad_library{*pad.world};
    Id no_root = pad_library.open();
    Forest forest{main, {&pad}};
    Id machine = quic_test::join(forest, pad);
    std::unique_ptr<BoardProcessController> code;
    std::vector<CompileResult> compiled;

    Board() {
        std::string error;
        code = BoardProcessController::open(*shared, w(), root, dir.path, test_settings(), &error);
        REQUIRE_MESSAGE(code, error);
        code->host().on_compiled = [this, before = code->host().on_compiled](const CompileResult& r) {
            if (before) before(r);
            compiled.push_back(r);
        };
    }
    World& w() { return *main.world; }
    World& pw() { return *pad.world; }
    void step() {
        code->poll();
        forest.step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    template <class Done> bool until(Done&& done, std::chrono::seconds patience = kPatience) {
        const auto end = std::chrono::steady_clock::now() + patience;
        while (!done()) {
            if (std::chrono::steady_clock::now() > end) return false;
            step();
        }
        return true;
    }
    void compile(const std::string& source) {
        const uint64_t id = code->host().compile(source, 0);
        const auto answer = [&] { return std::find_if(compiled.begin(), compiled.end(), [&](const CompileResult& r) { return r.id == id; }); };
        REQUIRE(until([&] { return answer() != compiled.end(); }));
        REQUIRE_MESSAGE(answer()->ok, answer()->diagnostics);
    }
};

// The iPad's screen, view and finger, and its router with the built-in recognizers, as the app makes them.
struct Finger {
    World& w;
    Id screen, view, finger;
    input::LocalHolds holds{w};
    std::unique_ptr<input::Router> router;
    uint64_t now_ns = 0;

    Finger(World& world, board::Library& library, Id machine) : w(world) {
        view = w.create(machine);
        w.set(view, ViewState{});
        screen = w.create(machine);
        w.add<OutputPort>(screen);
        Screen shown;
        shown.size = kScreen;
        w.set(screen, shown);
        w.set(screen, ScreenView{view});
        finger = w.create(machine);
        w.add<InputSource>(finger);
        w.set(finger, InputCategory{input::Source::Finger});
        w.set(finger, InputBinding{{}, InputBindingTarget::UnderPointer});
        router = std::make_unique<input::Router>(w, library.picking(), view);
        input::install(*router, holds);
    }
    void feed(input::Phase phase, Vec2 at) {
        const ViewState& shown = *w.get<ViewState>(view);
        router->on_screen(w.board_step(), shown.zoom);
        input::Input in;
        in.phase = phase;
        in.pointer = 1;
        in.source = finger;
        in.screen = at;
        in.at = input::board_point(shown, *w.get<Screen>(screen), at);
        in.time_ns = now_ns += 4'000'000;
        router->feed(in);
        w.dispatch();
    }
};

} // namespace

TEST_CASE("a drag beside a loop: an iPad drags one box while an agent's loop over 1,000 boxes moves another, over the real network") {
    Board b;
    const Id board = machines::board_of(b.w(), b.machine);
    REQUIRE(board);
    std::vector<Id> boxes;
    for (uint32_t i = 0; i < kBoxes; ++i) {
        const Id box = b.w().create(board);
        Placement at;
        at.pos = {-250 + double(i) * 200, -50, 0};
        b.w().set(box, at);
        b.w().set(box, input::Draggable{});
        boxes.push_back(box);
    }
    const Id dragged = boxes[0], moved = boxes[500];
    REQUIRE(b.until([&] { return std::all_of(boxes.begin(), boxes.end(), [&](Id e) { return b.pw().get<Placement>(e) != nullptr; }); }));
    b.pw().set(dragged, Bounds{{0, 0, 0}, {100, 100, 0}});

    b.compile("#include \"davinci/framework.hpp\"\n#include \"agent/api.hpp\"\n"
              "dv::board_process::system(\"move one box\", [](dv::World& w) {\n"
              "    w.query<dv::Placement>().each([](dv::Id e, dv::Placement& p) { if (e.v == " + std::to_string(moved.v) + "ull) p.pos.y += 1; });\n"
              "});\n");
    const double from = b.w().get<Placement>(moved)->pos.y;
    REQUIRE(b.until([&] { return b.pw().get<Placement>(moved)->pos.y > from + 5; }));

    uint32_t refused = 0;
    b.main.sync->on_judged = [&](const sync::Judged& j) { refused += j.why != sync::Judged::Why::Taken; };
    Finger hand(b.pw(), b.pad_library, b.machine);
    b.step();
    const double start = b.pw().get<Placement>(dragged)->pos.x;
    hand.feed(input::Phase::Down, {200, 300});
    for (int i = 1; i <= 60; ++i) {
        hand.feed(input::Phase::Move, {200 + float(i) * 3, 300});
        b.step();
    }
    hand.feed(input::Phase::Up, {380, 300});
    const auto x = [&](World& w) { return w.get<Placement>(dragged)->pos.x; };
    b.until([&] { return x(b.w()) == start + 180 && x(b.pw()) == start + 180; }, std::chrono::seconds(5));
    std::printf("A DRAG BESIDE A LOOP: from %g to %g on the main node and %g on the iPad, wanted %g; %u of the iPad's changes refused\n", start, x(b.w()),
                x(b.pw()), start + 180, refused);
    CHECK(refused == 0);
    CHECK(x(b.w()) == start + 180);
    CHECK(x(b.pw()) == start + 180);
    CHECK(b.pw().get<Placement>(moved)->pos.y > from + 40);
}
