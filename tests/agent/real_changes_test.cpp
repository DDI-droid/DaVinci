// In agents' code a value counts as changed only when it is really different: in every kind of turn, beside a drag, and when the code process dies.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "agent_board.hpp"
#include "davinci/bytes.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/save.hpp"
#include "quic/forest.hpp"
#include "test_code_process.hpp"

namespace real_changes_test {
struct Knock {
    int32_t n = 0;
};
} // namespace real_changes_test
DV_FIELDS(real_changes_test::Knock, n)

namespace {

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;
using Ids = std::set<Id>;

// A loop of agents' code over every T, called v, of an entity e.
std::string each(const std::string& type, const std::string& body) {
    return "    w.query<" + type + ">().each([](dv::Id e, " + type + "& v) { " + body + " });\n";
}
std::string if_is(Id e) { return "if (e == " + id_of(e) + ") "; }

std::string system_of(const std::string& name, const std::string& body) {
    return std::string(kHeaders) + "#include <cstdlib>\ndv::code_process::system(\"" + name + "\", [](dv::World& w) {\n" + body + "});\n";
}

// Adds to `out` the entities whose T each step changed.
template <class T> void record_changes(World& w, Ids& out) {
    w.system(World::Phase::Publish, "test.changed." + std::to_string(w.type<T>()), [&out](World& wd) {
        for (const Change& c : wd.step_changes())
            if (c.type == wd.type<T>()) out.insert(c.id);
    });
}

constexpr float kBox = 100;
constexpr double kNear = 0.01;

// The main node with agents' code in its own process and a saver, and an iPad joined over QUIC with boxes on its board.
struct Boxes {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared = SharedWorld::create(kNodeDevice, test_place(), nullptr);
    quic_test::Machine main = quic_test::main_node("boxes-main", with_core_limits(board_world(*shared)));
    board::Library library{*main.world};
    Id root = library.open();
    std::unique_ptr<save::Saver> saver = std::make_unique<save::Saver>(*main.world, saves(), 1);
    quic_test::Machine pad = quic_test::joining("boxes-pad", MachineKind::IPad, main, with_core_limits());
    board::Library pad_library{*pad.world};
    Id no_root = pad_library.open();
    quic_test::Forest forest{main, {&pad}};
    Id machine = quic_test::join(forest, pad);
    std::vector<Id> ids;
    std::unique_ptr<CodeProcessController> code;

    explicit Boxes(int n) {
        std::string error;
        code = CodeProcessController::open(*shared, w(), root, dir.path, test_settings(), &error);
        REQUIRE_MESSAGE(code, error);
        const Id board = machines::board_of(w(), machine);
        REQUIRE(board);
        for (int i = 0; i < n; ++i) {
            ids.push_back(w().create(board));
            Placement at;
            at.pos = {i * 2.0 * kBox, 0, 0};
            w().set(ids.back(), at);
            w().set(ids.back(), input::Draggable{});
        }
        REQUIRE(until([&] { return std::all_of(ids.begin(), ids.end(), [&](Id e) { return pw().has<input::Draggable>(e); }); }));
    }
    static quic_test::Start with_core_limits(std::unique_ptr<World> world = {}) {
        quic_test::Start start;
        start.tune = [](net::QuicConfig& config) { config.limits = net::default_limits(); };
        start.world = std::move(world);
        return start;
    }
    std::string saves() const { return dir.path + "/board"; }
    World& w() { return *main.world; }
    World& pw() { return *pad.world; }
    static Vec3d at(World& world, Id e) { return world.get<Placement>(e)->pos; }
    template <class Done> bool until(Done&& done) {
        return forest.until(std::forward<Done>(done), int(std::chrono::milliseconds(kPatience).count()));
    }
    // Compiles a snippet with one system, which runs in the step its answer comes in.
    void add_system(const std::string& name, const std::string& body) {
        code->host().compile(system_of(name, body), 0);
        REQUIRE(until([&] { return w().has_system(name); }));
    }
};

// One finger on the iPad's screen, which shows the board one to one.
struct Finger {
    World& w;
    Id view, source;
    input::LocalHolds holds{w};
    input::Router router;
    uint64_t now_ns = 0;

    Finger(World& world, board::Library& library, Id machine)
        : w(world), view(w.create(machine)), source(w.create(machine)), router(w, library.picking(), view) {
        w.set(view, ViewState{});
        w.add<InputSource>(source);
        w.set(source, InputCategory{input::Source::Finger});
        w.set(source, InputBinding{{}, InputBindingTarget::UnderPointer});
        input::install(router, holds);
    }
    void touch(input::Phase phase, Vec2d where) {
        router.on_screen(w.board_step(), 1);
        input::Input in;
        in.phase = phase;
        in.pointer = 1;
        in.source = source;
        in.at = where;
        in.screen = {float(where.x), float(where.y)};
        in.time_ns = now_ns += 4'000'000;
        router.feed(in);
        w.dispatch();
    }
};

} // namespace

TEST_CASE("agent writes: in a once-action, a system, an observer and any other turn, a value counts as changed only when it is different") {
    AgentBoard b;
    World& w = *b.world;
    for (int i = 0; i < 1000; ++i) w.set(w.create(b.root), StepRate{0});
    const Id counter = w.create(b.root);
    w.set(counter, agent_test::Counter{5});
    Ids changed;
    record_changes<StepRate>(w, changed);
    REQUIRE(b.attach());

    changed.clear();
    CompileResult once = b.compile(std::string(kHeaders) + "dv::code_process::once([](dv::World& w) {\n" + each("dv::StepRate", if_is(b.counted) + "v.hz += 1;") + "});\n");
    REQUIRE_MESSAGE(once.ok, once.diagnostics);
    CHECK(b.count() == 1);
    CHECK(changed == Ids{b.counted});

    changed.clear();
    CompileResult system = b.compile(system_of("moves other", each("dv::StepRate", if_is(b.other) + "v.hz += 1;")));
    REQUIRE_MESSAGE(system.ok, system.diagnostics);
    for (int i = 0; i < 3; ++i) b.step();
    CHECK(b.count(b.other) >= 3);
    CHECK(changed == Ids{b.other});

    CompileResult observer = b.compile(std::string(kHeaders) + "namespace real_changes_test { struct Knock { int n; }; }\n" +
                                       "dv::code_process::on<real_changes_test::Knock>(\"hears\", [](dv::World& w, dv::Id, const real_changes_test::Knock&) {\n" +
                                       each("dv::StepRate", if_is(b.counted) + "v.hz += 1;") + "});\n");
    REQUIRE_MESSAGE(observer.ok, observer.diagnostics);
    changed.clear();
    w.emit(b.counted, real_changes_test::Knock{1});
    b.step();
    CHECK(b.count() == 2);
    CHECK(changed == Ids{b.counted, b.other});

    // A turn that takes no commands: one value written in place.
    const auto write = [&](uint64_t value) {
        Host& host = b.code_process_controller->host();
        Writer call;
        call.id(counter);
        call.u64(value);
        std::memcpy(host.message().data(), call.buf().data(), call.size());
        REQUIRE(host.call(agent_test::kWrite, call.size()) == Waited::Answered);
        const std::span<const Change> changes = w.step_changes();
        return std::count_if(changes.begin(), changes.end(), [&](const Change& c) { return c.id == counter; });
    };
    CHECK(write(5) == 0);
    CHECK(write(6) == 1);
    CHECK(w.get<agent_test::Counter>(counter)->value == 6);
}

TEST_CASE("agent writes: a member that keeps its data in a base class holds what agents' code writes to it, and counts as changed") {
    struct Timer {
        float left;
    };
    struct Cooldown : Timer {};
    struct Gun {
        int32_t ammo;
        Cooldown cooldown;
        std::optional<Id> target;
    };
    AgentBoard b;
    const Store& s = b.world->store();
    int changes = 0;
    b.world->system(World::Phase::Publish, "test.changed", [&](World& w) {
        for (const Change& c : w.step_changes()) changes += c.type == s.find_type("Gun");
    });
    REQUIRE(b.attach());
    const auto once = [&](const std::string& before, const std::string& body) {
        const CompileResult r = b.compile(std::string(kHeaders) + before + "dv::code_process::once([](dv::World& w) {\n" + body + "});\n");
        REQUIRE_MESSAGE(r.ok, r.diagnostics);
    };
    const auto gun = [&] { return *static_cast<const Gun*>(s.get(b.counted, s.find_type("Gun"))); };
    once("#include <optional>\nstruct Timer { float left; };\nstruct Cooldown : Timer {};\n"
         "struct Gun { int ammo; Cooldown cooldown; std::optional<dv::Id> target; };\n",
         "    w.set(" + id_of(b.counted) + ", Gun{6, {}, {}});\n");
    REQUIRE(s.find_type("Gun") != kNoType);

    changes = 0;
    once("", each("Gun", "v.cooldown.left = 2; v.target = " + id_of(b.other) + ";"));
    CHECK(changes == 1);
    CHECK(gun().cooldown.left == 2);
    CHECK(gun().target.value_or(Id{}) == b.other);

    changes = 0;
    once("", "    Gun g = *w.get<Gun>(" + id_of(b.counted) + ");\n    g.cooldown.left = 3;\n    g.target = " + id_of(b.counted) + ";\n" +
                 "    w.set(" + id_of(b.counted) + ", g);\n");
    CHECK(changes == 1);
    CHECK(gun().cooldown.left == 3);
    CHECK(gun().target.value_or(Id{}) == b.counted);
    CHECK(gun().ammo == 6);
}

TEST_CASE("real changes: a box follows the finger while an agent's loop over 1,000 boxes moves another, and only those two are sent and saved") {
    Boxes b(1000);
    const Id dragged = b.ids[0], moved = b.ids[500];
    // Bounds never sync, so the iPad's copy is given its own.
    b.pw().set(dragged, Bounds{{0, 0, 0}, {kBox, kBox, 0}});
    b.add_system("move one box", each("dv::Placement", if_is(moved) + "v.pos.y += 1;"));
    REQUIRE(b.until([&] { return b.at(b.pw(), moved).y > 5; }));

    uint32_t refused = 0;
    b.main.sync->on_judged = [&](const sync::Judged& j) { refused += j.why != sync::Judged::Why::Taken; };
    Ids arrived;
    record_changes<Placement>(b.pw(), arrived);
    const uint64_t from = b.w().step_number();
    const double was = b.at(b.pw(), moved).y;

    Finger finger(b.pw(), b.pad_library, b.machine);
    const double start = b.at(b.pw(), dragged).x;
    finger.touch(input::Phase::Down, {start + kBox / 2, kBox / 2});
    for (int i = 1; i <= 60; ++i) {
        finger.touch(input::Phase::Move, {start + kBox / 2 + i * 3, kBox / 2});
        b.forest.run(1);
    }
    finger.touch(input::Phase::Up, {start + kBox / 2 + 180, kBox / 2});
    b.forest.until([&] { return b.pad.sync->outbox() == 0; });
    b.forest.run(20);
    MESSAGE("dragged by 180: ", b.at(b.w(), dragged).x - start, " on the main node, ", b.at(b.pw(), dragged).x - start, " on the iPad; ", refused,
            " of its changes refused; ", arrived.size(), " boxes changed on the iPad");
    CHECK(refused == 0);
    CHECK(std::abs(b.at(b.w(), dragged).x - start - 180) < kNear);
    CHECK(std::abs(b.at(b.pw(), dragged).x - start - 180) < kNear);
    CHECK(b.at(b.pw(), moved).y > was + 10);
    CHECK(arrived == Ids{dragged, moved});

    b.saver->flush();
    Ids saved;
    save::history(b.saves(), from, UINT64_MAX, [&](const save::Record& r) {
        for (const save::Record::SetEntry& s : r.sets)
            if (s.type == b.w().type<Placement>()) saved.insert(s.id);
    });
    CHECK(saved == Ids{dragged, moved});
}

TEST_CASE("real changes: what agents' code wrote before the code process crashed stays, and the main node, the iPad and the saved board agree on it") {
    Boxes b(3 * int(kBlockRows));
    const Id written = b.ids[0], untouched = b.ids[1];
    for (Id e : {written, untouched}) b.w().set(e, StepRate{1});
    Store& s = b.w().store();
    const Table& table = s.tables[s.loc(b.ids.back())->table];
    REQUIRE(table.rows > 2 * kBlockRows);
    const Id boom = table.ids[kBlockRows + 500], last = table.ids[table.rows - 1];
    b.forest.run(2);
    Ids placed, rated;
    record_changes<Placement>(b.w(), placed);
    record_changes<StepRate>(b.w(), rated);

    const size_t starts = b.code->host().starts();
    b.add_system("crashes", "    w.write<dv::StepRate>(" + id_of(written) + ")->hz = 7;\n" + each("dv::Placement", "v.pos.y = 7; " + if_is(boom) + "std::abort();"));
    REQUIRE(b.until([&] { return b.code->host().starts() > starts && b.code->host().attached(); }));
    CHECK(b.at(b.w(), boom).y == 7);
    CHECK(b.at(b.w(), last).y == 0);
    // The loop had been handed every box, the write by id one value.
    CHECK(std::all_of(b.ids.begin(), b.ids.end(), [&](Id e) { return placed.count(e); }));
    CHECK(rated == Ids{written});

    const auto same = [&](World& other) {
        const StepRate* rate = other.get<StepRate>(written);
        return rate && rate->hz == 7 && std::all_of(b.ids.begin(), b.ids.end(), [&](Id e) {
            const Placement* there = other.get<Placement>(e);
            const Vec3d here = b.at(b.w(), e);
            return there && there->pos.x == here.x && there->pos.y == here.y && there->pos.z == here.z;
        });
    };
    CHECK(same(b.w()));
    CHECK(b.forest.until([&] { return same(b.pw()); }));
    b.saver.reset();
    const save::Loaded loaded = save::load(b.saves());
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    CHECK(same(*loaded.world));
}

namespace {

// Speed's numbers on this machine, as many as it has there; none where the entity has no Speed.
std::vector<float> speed_of(World& w, Id e) {
    const TypeId t = w.store().find_type("Speed");
    if (t == kNoType || !w.alive(e) || !w.store().has(e, t)) return {};
    std::vector<float> all(w.store().type(t).size / sizeof(float));
    std::memcpy(all.data(), w.store().get(e, t), all.size() * sizeof(float));
    return all;
}

} // namespace

TEST_CASE("new fields: an iPad's entity gets a component's new field with the main node's value, and has all of them too when it was away in between") {
    Boxes b(1);
    const Id mine = b.pw().create(machines::board_of(b.pw(), b.machine));
    REQUIRE(b.until([&] { return b.w().alive(mine); }));
    const auto comes = [&](const std::string& source, const std::vector<float>& values, bool on_ipad) {
        b.code->host().compile(source, 0);
        return b.until([&] { return speed_of(b.w(), mine) == values && (!on_ipad || speed_of(b.pw(), mine) == values); });
    };
    CHECK(comes(std::string(kHeaders) + "struct Speed { float x = 1; };\ndv::code_process::once([](dv::World& w) { w.set(" + id_of(mine) + ", Speed{3}); });\n", {3}, true));
    CHECK(comes("struct Speed { float x = 1; float y = 5; };\n", {3, 5}, true));

    b.forest.machines.clear();
    quic_test::Start again = Boxes::with_core_limits(b.pad.leave());
    CHECK(comes("struct Speed { float x = 1; float y = 5; float z = 7; };\n", {3, 5, 7}, false));
    b.pad = quic_test::joining("boxes-pad", MachineKind::IPad, b.main, std::move(again));
    b.forest.machines.push_back(&b.pad);
    CHECK(b.until([&] { return speed_of(b.pw(), mine) == std::vector<float>{3, 5, 7}; }));
}
