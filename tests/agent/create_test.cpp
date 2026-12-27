// Agents' code makes an entity with its values in one call: one command in its turn, and on the board what a create and a set for each make.
#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include "agent/commands.hpp"
#include "agent/turn_commands.hpp"
#include "agent_board.hpp"
#include "davinci/bytes.hpp"

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;

namespace create_test {
struct Spin {
    float rate;
    int32_t turns;
};
struct Weight {
    int32_t n;
};
struct Marked {};
} // namespace create_test
DV_FIELDS(create_test::Spin, rate, turns)
DV_FIELDS(create_test::Weight, n)
DV_TAG(create_test::Marked)

namespace {

using create_test::Weight;
using create_test::Marked;
using create_test::Spin;

// The board's world and agents' code's over the same store, as the two processes hold them.
struct Turn {
    std::unique_ptr<World> board = World::create(kNodeDevice, kTestReserve);
    World code{&board->store()};
    TurnCommands commands{code};
    Id root = board->create();

    Turn() {
        register_framework(*board);
        board->type<Weight>();
        board->step();
    }
    CommandsApplied apply() { return apply_commands(*board, commands.take()); }
};

template <class T> std::vector<std::byte> bytes_of(const T& v) {
    const auto* p = reinterpret_cast<const std::byte*>(&v);
    return {p, p + sizeof(T)};
}

using Values = std::vector<std::pair<TypeId, std::vector<std::byte>>>;

void put_create(CommandBuffer& cb, Id id, Id parent, const Values& values) {
    cb.add(uint16_t(Command::Create), [&](Writer& w) {
        w.id(id);
        w.id(parent);
        for (const auto& [type, value] : values) {
            w.u32(type);
            w.bytes(value.data(), value.size());
        }
    });
}

} // namespace

TEST_CASE("turn commands: an entity made with its values is one command, and on the board all that a create and a set for each make") {
    using Entry = std::tuple<Op, TypeId, Id>;
    struct Made {
        CommandsApplied applied;
        std::vector<Entry> ops;
        std::vector<std::pair<TypeId, Id>> changes;
    };
    auto made = [](bool one_call) {
        Turn t;
        World& code = t.code;
        Id e;
        if (one_call) {
            e = code.create(t.root, StepRate{5}, Spin{1.5f, 2}, Marked{}, Weight{3});
        } else {
            e = code.create(t.root);
            code.set(e, StepRate{5});
            code.set(e, Spin{1.5f, 2});
            code.set(e, Marked{});
            code.set(e, Weight{3});
        }
        CHECK_FALSE(t.board->alive(e));
        Made m;
        m.applied = t.apply();
        World& board = *t.board;
        REQUIRE(board.alive(e));
        CHECK(board.parent(e) == t.root);
        REQUIRE(board.has<StepRate>(e));
        CHECK(board.get<StepRate>(e)->hz == 5);
        REQUIRE(board.has<Spin>(e));
        CHECK(board.get<Spin>(e)->turns == 2);
        CHECK(board.has<Marked>(e));
        REQUIRE(board.has<Weight>(e));
        CHECK(board.get<Weight>(e)->n == 3);
        for (const LoggedOp& l : board.step_ops()) m.ops.push_back({l.op.op, l.op.type, l.op.id});
        for (const Change& c : board.step_changes()) m.changes.push_back({c.type, c.id});
        return m;
    };
    const Made one = made(true), each = made(false);
    for (const Made* m : {&one, &each}) {
        CHECK(m->applied.error.empty());
        CHECK(m->applied.refused == 0);
    }
    // The two types new to the board come before.
    CHECK(one.applied.applied == 3);
    CHECK(each.applied.applied == 7);
    CHECK(one.ops == each.ops);
    CHECK(one.changes == each.changes);
}

TEST_CASE("turn commands: of an entity's values only those that fit their type are taken, and none under an id the code process never reserved") {
    Turn t;
    World& board = *t.board;
    const TypeId kept = board.type<Weight>(), rate = board.type<StepRate>();
    const Id e = board.store().new_id(), unreserved(kNodeDevice, board.store().next_counter(kNodeDevice) + 100);
    CommandBuffer cb;
    put_create(cb, e, t.root, {{kept, {std::byte(1)}}, {0x7FFFFFFF, bytes_of(Weight{1})}, {rate, bytes_of(StepRate{4})}});
    put_create(cb, unreserved, t.root, {{kept, bytes_of(Weight{1})}});
    CommandsApplied r = apply_commands(board, cb.take());
    CHECK(r.error.empty());
    CHECK(r.applied == 2);
    CHECK(r.refused == 3);
    REQUIRE(board.has<StepRate>(e));
    CHECK(board.get<StepRate>(e)->hz == 4);
    CHECK_FALSE(board.has<Weight>(e));
    CHECK_FALSE(board.alive(unreserved));

    const Id cut = board.store().new_id();
    cb.add(uint16_t(Command::Create), [&](Writer& w) {
        w.id(cut);
        w.id(t.root);
        w.u32(kept);
        w.var(sizeof(Weight));
        w.u8(1);
    });
    CHECK(apply_commands(board, cb.take()).error.find("malformed") != std::string::npos);
    CHECK_FALSE(board.alive(cut));
}

TEST_CASE("turn commands: a component sent twice for one entity is added once and has its last value") {
    Turn t;
    World& board = *t.board;
    int added = 0;
    board.on_add<Weight>([&](World&, Id) { ++added; });
    const TypeId kept = board.type<Weight>();
    const Id e = board.store().new_id();
    CommandBuffer cb;
    put_create(cb, e, t.root, {{kept, bytes_of(Weight{1})}, {kept, bytes_of(Weight{2})}});
    const CommandsApplied r = apply_commands(board, cb.take());
    CHECK(r.error.empty());
    CHECK(r.refused == 0);
    const std::span<const LoggedOp> ops = board.step_ops();
    CHECK(std::count_if(ops.begin(), ops.end(), [&](const LoggedOp& l) { return l.op.op == Op::Add && l.op.id == e; }) == 1);
    REQUIRE(board.has<Weight>(e));
    CHECK(board.get<Weight>(e)->n == 2);
    board.step();
    CHECK(added == 1);
}

TEST_CASE("turn commands: a component that agents' code gives without a value is zero on the board, also in the row a deleted entity left") {
    Turn t;
    World& board = *t.board;
    board.create({}, Weight{1}, StepRate{1});
    board.destroy(board.create({}, Weight{2}, StepRate{2}));
    const StepRate rate{5};
    const ComponentValue values[] = {{t.code.type<Weight>(), nullptr}, {t.code.type<StepRate>(), &rate}};
    const Id e = t.code.create_raw(t.root, values);
    const CommandsApplied r = t.apply();
    CHECK(r.error.empty());
    CHECK(r.refused == 0);
    REQUIRE(board.has<Weight>(e));
    CHECK(board.get<Weight>(e)->n == 0);
    REQUIRE(board.has<StepRate>(e));
    CHECK(board.get<StepRate>(e)->hz == 5);
}

TEST_CASE("agent code: a compiled snippet makes entities with their values in one call, also inside a loop and with a struct of its own") {
    AgentBoard b;
    World& w = *b.world;
    std::map<Id, int> added, changed;
    w.on_add<StepRate>([&](World&, Id e) { ++added[e]; });
    w.on_set<StepRate>([&](World&, Id e, const StepRate&) { ++changed[e]; });
    REQUIRE(b.attach());
    const size_t rated = w.query<const StepRate>().count();
    REQUIRE(rated >= 2);
    const CompileResult r = b.compile(std::string(kHeaders) + "struct Turning { float rate; int turns; };\n"
                                      "dv::code_process::once([](dv::World& w) {\n"
                                      "    dv::Placement at;\n"
                                      "    at.pos = {7, 8, 9};\n"
                                      "    const dv::Id box = w.create(" + id_of(b.root) + ", at, dv::StepRate{51}, Turning{1.5f, 1});\n"
                                      "    w.create(box, Turning{2.5f, 2}, dv::StepRate{61});\n"
                                      "    w.query<const dv::StepRate>().each([&](dv::Id, const dv::StepRate&) { w.create(box, dv::StepRate{71}); });\n"
                                      "});\n");
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    std::map<float, std::vector<Id>> made;
    REQUIRE(b.step_until([&] {
        made.clear();
        w.query<const StepRate>().each([&](Id e, const StepRate& rate) { made[rate.hz].push_back(e); });
        return made.count(51) && made.count(61) && made.count(71);
    }));
    b.step();
    REQUIRE(made[51].size() == 1);
    REQUIRE(made[61].size() == 1);
    REQUIRE(made[71].size() == rated);
    const Id box = made[51][0], under = made[61][0];
    CHECK(w.parent(box) == b.root);
    REQUIRE(w.has<Placement>(box));
    CHECK(w.get<Placement>(box)->pos.y == 8);
    CHECK(w.parent(under) == box);
    const Store& s = w.store();
    const TypeId turning = s.find_type("Turning");
    REQUIRE(turning != kNoType);
    for (const auto& [e, turns] : {std::pair(box, 1), std::pair(under, 2)}) {
        const void* v = s.get(e, turning);
        REQUIRE(v);
        int32_t got = 0;
        std::memcpy(&got, static_cast<const std::byte*>(v) + sizeof(float), sizeof(got));
        CHECK(got == turns);
    }
    for (Id e : {box, under, made[71][0], made[71][1]}) {
        CHECK(w.parent(e) == (e == box ? b.root : box));
        CHECK(added[e] == 1);
        CHECK(changed[e] == 1);
    }
}
