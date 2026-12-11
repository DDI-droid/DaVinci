#include <doctest/doctest.h>

#include <chrono>
#include <stdexcept>
#include <thread>

#include "agent/board_agent.hpp"
#include "agent/systems.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"
#include "test_support.hpp"

using namespace dv;
using namespace dv::agent;

namespace {

// A board as the node opens it, an element whose StepRate agent code counts on, and the board's agent code.
struct AgentBoard {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared;
    std::unique_ptr<World> world;
    std::unique_ptr<board::Library> library;
    Id root, counted, other;
    std::unique_ptr<BoardAgent> agent;
    std::vector<CompileResult> compiled;
    // What a node system placed before agent code's systems saw of the count, each step.
    std::vector<float> before;

    AgentBoard() {
        shared = SharedWorld::create(0, test_place(), nullptr);
        REQUIRE(shared);
        world = board_world(*shared);
        library = std::make_unique<board::Library>(*world);
        root = library->open();
        counted = world->create(root);
        other = world->create(root);
        world->set(counted, StepRate{0});
        world->set(other, StepRate{0});
        world->system("test.before", [this](World&) { before.push_back(count()); });
        world->step();
        open();
    }

    // Opens the board's agent code as the node does when it starts.
    void open() {
        std::string error;
        agent = BoardAgent::open(*shared, *world, root, dir.path, test_settings(), &error);
        REQUIRE_MESSAGE(agent, error);
        auto prev = agent->host().on_compiled;
        agent->host().on_compiled = [this, prev](const CompileResult& r) {
            if (prev) prev(r);
            compiled.push_back(r);
        };
    }

    float count(Id e = {}) { return world->get<StepRate>(e ? e : counted)->hz; }

    void step() {
        agent->poll();
        world->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    template <class F> bool step_until(F&& done) {
        auto until = std::chrono::steady_clock::now() + kPatience;
        while (!done()) {
            if (std::chrono::steady_clock::now() > until) return false;
            step();
        }
        return true;
    }
    bool attach() {
        return step_until([&] { return agent->host().attached() && !agent->host().retiring(); });
    }
    CompileResult compile(const std::string& source) {
        uint64_t id = agent->host().compile(source, 0);
        const CompileResult* got = nullptr;
        bool answered = step_until([&] {
            for (const CompileResult& r : compiled)
                if (r.id == id) got = &r;
            return got != nullptr;
        });
        REQUIRE(answered);
        return *got;
    }
    size_t notices(const std::string& what) {
        size_t n = 0;
        for (const std::string& s : agent->host().look().notices) n += s.find(what) != std::string::npos;
        return n;
    }
};

constexpr const char* kHeaders = "#include \"davinci/framework.hpp\"\n#include \"agent/api.hpp\"\n";

std::string id_of(Id e) { return "dv::Id(" + std::to_string(e.v) + "ull)"; }

// A snippet registering system `name`, whose body runs with `r` writing the element's StepRate.
std::string system_snippet(const std::string& name, Id e, const std::string& body) {
    return std::string(kHeaders) + "dv::agent::system(\"" + name + "\", [](dv::World& w) { auto r = w.write<dv::StepRate>(" + id_of(e) +
           "); " + body + " });\n";
}

} // namespace

TEST_CASE("agent system: staged while its snippet compiles, kept only if the snippet compiled") {
    Systems& s = Systems::get();
    int runs = 0;
    std::vector<SystemEntry> kept;
    {
        Systems::Scope compiling("snippet that fails");
        s.add("ghost", [&](World&) { ++runs; });
        s.drop();
    }
    {
        Systems::Scope compiling("snippet that compiles");
        s.add("kept", [&](World&) { ++runs; });
        kept = s.commit();
    }
    auto w = World::create(0, kTestReserve);
    CHECK_FALSE(s.run(behavior_of("snippet that fails", "ghost"), *w));
    REQUIRE(kept.size() == 1);
    CHECK(kept[0] == SystemEntry{"kept", behavior_of("snippet that compiles", "kept")});
    CHECK(s.run(kept[0].behavior, *w));
    CHECK(runs == 1);
    CHECK_THROWS_AS(s.add("outside a snippet", [](World&) {}), std::logic_error);

    // A behavior is its name in its snippet's text: never 0, never a once-action's mark.
    CHECK(behavior_of("a", "x") == behavior_of("a", "x"));
    CHECK(behavior_of("a", "x") != behavior_of("b", "x"));
    CHECK(behavior_of("a", "x") != behavior_of("a", "y"));
    CHECK(behavior_of("a", "x") != 0);
    CHECK((behavior_of("a", "x") & kOnceAction) == 0);
}

TEST_CASE("agent system: runs every board step as one turn, at its place among the board's systems") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile(system_snippet("grow", b.counted, "r->hz += 1;"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(r.systems.size() == 1);
    CHECK(r.systems[0].name == "grow");
    CHECK(b.agent->systems().behavior("grow") == r.systems[0].behavior);
    CHECK(b.world->has_system("grow"));

    std::vector<float> after;
    b.world->system("test.after", [&](World&) { after.push_back(b.count()); });
    b.before.clear();
    for (int i = 0; i < 5; ++i) b.step();
    REQUIRE(b.before.size() == 5);
    REQUIRE(after.size() == 5);
    for (size_t i = 0; i < 5; ++i) CHECK(after[i] == b.before[i] + 1);
}

TEST_CASE("agent system: a later snippet's code for the same name takes over at the next step, in the same place") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult one = b.compile(system_snippet("grow", b.counted, "r->hz += 1;"));
    REQUIRE_MESSAGE(one.ok, one.diagnostics);
    std::vector<float> after;
    b.world->system("test.after", [&](World&) { after.push_back(b.count()); });
    CompileResult ten = b.compile(system_snippet("grow", b.counted, "r->hz += 10;"));
    REQUIRE_MESSAGE(ten.ok, ten.diagnostics);
    REQUIRE(ten.systems.size() == 1);
    CHECK(ten.systems[0].behavior != one.systems[0].behavior);
    CHECK(b.agent->systems().behavior("grow") == ten.systems[0].behavior);

    b.before.clear();
    after.clear();
    for (int i = 0; i < 3; ++i) b.step();
    REQUIRE(after.size() == 3);
    for (size_t i = 0; i < 3; ++i) CHECK(after[i] == b.before[i] + 10);
}

TEST_CASE("agent system: one that crashes the agent process is disabled; the others come back with the fresh process") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(system_snippet("steady", b.counted, "r->hz += 1;")).ok);
    CompileResult boom = b.compile("#include <cstdlib>\n" + system_snippet("boom", b.other, "r->hz += 1; if (r->hz >= 3) std::abort();"));
    REQUIRE_MESSAGE(boom.ok, boom.diagnostics);
    uint64_t crashed = boom.systems.at(0).behavior;

    REQUIRE(b.step_until([&] { return b.agent->host().disabled(crashed); }));
    CHECK(b.agent->host().session().disabled == std::vector<uint64_t>{crashed});
    CHECK(b.notices("behavior " + std::to_string(crashed) + " is disabled") == 1);
    CHECK(b.count(b.other) == 3);

    REQUIRE(b.attach());
    float steady = b.count();
    for (int i = 0; i < 5; ++i) b.step();
    CHECK(b.count() == steady + 5);
    CHECK(b.count(b.other) == 3);
    CHECK(b.agent->host().starts() == 2);
}

TEST_CASE("agent system: a snippet that fails after registering one leaves no system behind, here or in the fresh process") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::string failing = std::string(kHeaders) + "static int dv_registers = (dv::agent::system(\"ghost\", [](dv::World& w) { w.write<dv::StepRate>(" +
                          id_of(b.counted) + ")->hz += 100; }), 0);\nextern \"C\" int dv_no_such_symbol();\ndv_no_such_symbol();\n";
    CompileResult r = b.compile(failing);
    CHECK_FALSE(r.ok);
    CHECK(r.systems.empty());
    CHECK_FALSE(b.world->has_system("ghost"));
    REQUIRE(b.attach());
    float was = b.count();
    for (int i = 0; i < 5; ++i) b.step();
    CHECK(b.count() == was);
    CHECK_FALSE(b.world->has_system("ghost"));
}

TEST_CASE("agent system: the board's saved session puts its systems back in the order when the node opens the board again") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(system_snippet("grow", b.counted, "r->hz += 1;")).ok);
    b.agent.reset();
    CHECK_FALSE(b.world->has_system("grow"));
    float was = b.count();
    b.world->step();
    CHECK(b.count() == was);

    b.open();
    REQUIRE(b.attach());
    CHECK(b.world->has_system("grow"));
    was = b.count();
    for (int i = 0; i < 3; ++i) b.step();
    CHECK(b.count() == was + 3);
}

TEST_CASE("agent system: a name a board system already has is refused with a notice, and the board's own goes on") {
    AgentBoard b;
    int board_runs = 0;
    b.world->system("taken", [&](World&) { ++board_runs; });
    REQUIRE(b.attach());
    CompileResult r = b.compile(system_snippet("taken", b.counted, "r->hz += 1;"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    CHECK(b.notices("a system named taken already runs on the board") == 1);
    CHECK(b.agent->systems().behavior("taken") == 0);
    float was = b.count();
    int runs = board_runs;
    for (int i = 0; i < 3; ++i) b.step();
    CHECK(b.count() == was);
    CHECK(board_runs == runs + 3);
}

TEST_CASE("agent system: one that throws every step is told to the harness once, and keeps its place") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile("#include <stdexcept>\n" + system_snippet("thrower", b.counted, "r->hz += 1; throw std::runtime_error(\"nope\");"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    float was = b.count();
    for (int i = 0; i < 10; ++i) b.step();
    CHECK(b.count() == was + 10);
    CHECK(b.notices("system thrower: it threw: nope") == 1);
    CHECK(b.agent->host().session().disabled.empty());
}
