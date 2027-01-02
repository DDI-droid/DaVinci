// Agents' C++ that tries something in a private copy of the ECS, in a real agent process.
#include <doctest/doctest.h>

#include <string>

#include "agent_code.hpp"

using namespace agent_board;

namespace {

constexpr uint16_t kAgent = 4;

// Two children of one entity, whose StepRate the trial adds up in a new entity under it.
struct Counts {
    Id above, a, b;
    explicit Counts(AgentBoard& board) {
        above = board.world->create(board.root, StepRate{1});
        a = board.world->create(above, StepRate{20});
        b = board.world->create(above, StepRate{22});
        board.step();
    }
};

const std::string kCode = std::string("#include \"davinci/lib/trial.hpp\"\n") + kHeaders;

// Steps a trial, looks at what came of it, and then keeps it.
std::string tries(const Counts& c, const std::string& meanwhile) {
    return "auto trial = dv::trial::fork(w, " + id_of(c.above) + "); dv::World& t = trial.world();\n"
           "const dv::Id sum = t.create(" + id_of(c.above) + ", dv::StepRate{0});\n"
           "t.system(\"adds up\", [sum](dv::World& t) { t.set(sum, dv::StepRate{t.get<dv::StepRate>(" + id_of(c.a) + ")->hz + t.get<dv::StepRate>(" + id_of(c.b) + ")->hz}); });\n"
           "t.step();\n"
           "t.set(" + id_of(c.above) + ", dv::StepRate{t.get<dv::StepRate>(sum)->hz});\n" +
           meanwhile + "\nconst dv::trial::Result kept = trial.keep(w);\n";
}

bool kept(AgentBoard& b, const Counts& c) {
    return b.step_until([&] { return b.world->get<StepRate>(c.above)->hz == 42; });
}

// The third child, which the trial made.
Id made(AgentBoard& b, const Counts& c) {
    for (const Id kid : b.world->kids(c.above))
        if (kid != c.a && kid != c.b) return kid;
    return {};
}

} // namespace

TEST_CASE("agent system: a snippet tries something and keeps it") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Counts c(b);
    compile_as(b, kAgent, kCode + top_level("once([](dv::World& w) { " + tries(c, "") + " if (!kept) w.set(" + id_of(b.other) + ", dv::StepRate{-1}); })"));
    REQUIRE(kept(b, c));
    REQUIRE(made(b, c));
    CHECK(made(b, c).counter() < b.world->store().next_counter(0));
    CHECK(b.count(made(b, c)) == 42);
    CHECK(b.count(c.a) == 20);
    CHECK(!b.world->has_system("adds up"));
    CHECK(b.count(b.other) == 0);
}

TEST_CASE("agent system: a snippet's trial is not kept over what the turn changed meanwhile") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Counts c(b);
    const std::string meanwhile = "w.set(" + id_of(c.above) + ", dv::StepRate{5});";
    compile_as(b, kAgent, kCode + top_level("once([](dv::World& w) { " + tries(c, meanwhile) +
                                            " if (!kept && kept.changed.size() == 1 && kept.changed[0].field == \"hz\") w.set(" + id_of(b.other) + ", dv::StepRate{-1}); })"));
    REQUIRE(b.step_until([&] { return b.count(b.other) == -1; }));
    steps(b, 3);
    CHECK(b.count(c.above) == 5);
    CHECK(!made(b, c));
}

TEST_CASE("agent system: an asynchronous system tries something on its copy and hands it in") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Counts c(b);
    compile_as(b, kAgent, kCode + top_level("system(\"tries\", [](dv::World& w) { dv::pull(w); " + tries(c, "") + " if (kept) dv::push(w); }, dv::asynchronous)"));
    REQUIRE(kept(b, c));
    REQUIRE(made(b, c));
    CHECK(b.count(made(b, c)) == 42);
    CHECK(!b.world->has_system("adds up"));
}
