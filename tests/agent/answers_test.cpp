// What becomes of an agent's code reaches whoever sent it: what it printed, that it finished, and why it didn't.
#include <doctest/doctest.h>

#include <algorithm>

#include "agent_code.hpp"

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;

namespace answers_test {
struct Knock {
    int32_t n = 0;
};
} // namespace answers_test
DV_FIELDS(answers_test::Knock, n)

namespace {

using answers_test::Knock;

const std::string kSay = "[](dv::World&) { dv::code_process::print(\"hello\\n\"); }";

bool says(const std::string& text, const std::string& what) { return text.find(what) != std::string::npos; }

} // namespace

TEST_CASE("answers: a named system that runs once prints into its snippet's answer, which waits for it") {
    AgentBoard b;
    REQUIRE(b.attach());
    CHECK(compile_as(b, 7, kHeaders + top_level("system(\"named\", " + kSay + ", dv::once())")).output == "hello\n");
    CHECK_FALSE(b.world->has_system("named"));
    CHECK(compile_as(b, 7, kHeaders + top_level("system(\"named\", " + kSay + ", dv::once())") + top_level("once(" + kSay + ")")).output == "hello\nhello\n");
}

TEST_CASE("answers: run-once code that won't run answers its sender with the reason instead of leaving it waiting") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    SUBCASE("its name is taken") {
        CHECK(says(compile_as(b, 7, kHeaders + top_level("system(\"test.before\", " + kSay + ", dv::once())")).output, "a system named test.before already runs"));
    }
    SUBCASE("its agent is switched off while the sender waits") {
        w.system("test.switches", [](World& wd) {
            if (wd.has_system("once")) wd.enable_author(7, false);
        });
        CHECK(says(compile_as(b, 7, kHeaders + top_level("once(" + kSay + ")")).output, "this agent is switched off"));
        w.remove_system("test.switches");
        // It runs once the agent is on again, and says so to the agent, as nobody waits any more.
        w.enable_author(7, true);
        steps(b, 3);
        CHECK(b.notices("for agent 7: system once ran once: hello") == 1);
    }
    SUBCASE("it is removed before it ran") {
        w.system("test.removes", [](World& wd) { wd.remove_system("once"); });
        CHECK(says(compile_as(b, 7, kHeaders + top_level("once(" + kSay + ")")).output, "was removed before it ran"));
    }
}

TEST_CASE("answers: run-once code nobody waits for tells its agent that it ran, what it printed and that it threw") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, "#include <stdexcept>\n" + std::string(kHeaders) + "void throws(dv::World&) { throw std::runtime_error(\"nope\"); }\n" +
                         top_level("once([](dv::World& w) { w.system(\"later\", " + kSay + ", dv::once()); w.system(\"quiet\", [](dv::World&) {}, dv::once());"
                                   " w.system(\"bad\", throws, dv::once()); })"));
    steps(b, 3);
    const auto notices = b.code_process_controller->host().look().notices;
    const auto told = [&](const std::string& what) {
        int n = 0;
        for (const std::string& s : notices) n += says(s, what);
        return n;
    };
    CHECK(told("for agent 7: system later ran once: hello") == 1);
    CHECK(told("for agent 7: system quiet ran once") == 1);
    CHECK(told("for agent 7: system bad ran once: it threw: nope") == 1);
}

TEST_CASE("answers: what a system or an observer prints reaches its agent, once while it stays the same, and at most once a second") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, kHeaders + top_level("system(\"same\", " + kSay + ")") +
                         top_level("system(\"counts\", [](dv::World& w) { dv::code_process::print(\"step \" + std::to_string(w.step_number()) + \"\\n\"); })") +
                         "namespace answers_test { struct Knock { int n; }; }\n" +
                         top_level("on<answers_test::Knock>(\"hears\", [](dv::World&, dv::Id, const answers_test::Knock& k) {"
                                   " dv::code_process::print(\"knock \" + std::to_string(k.n) + \"\\n\"); })"));
    b.world->emit(b.counted, Knock{3});
    steps(b, 150);
    const auto notices = b.code_process_controller->host().look().notices;
    const auto told = [&](const std::string& what) {
        int n = 0;
        for (const std::string& s : notices) n += says(s, what);
        return n;
    };
    CHECK(told("for agent 7: system same printed: hello") == 1);
    CHECK(told("for agent 7: observer hears printed: knock 3") == 1);
    // 150 steps of 60 a second.
    CHECK(told("for agent 7: system counts printed: step ") >= 2);
    CHECK(told("for agent 7: system counts printed: step ") <= 3);

    // What was held back within a second comes with the next notice, so no step is missing.
    std::vector<uint64_t> told_steps;
    for (const std::string& s : notices)
        if (says(s, "system counts printed: "))
            for (size_t at = s.find("step "); at != std::string::npos; at = s.find("step ", at + 1)) told_steps.push_back(std::stoull(s.substr(at + 5)));
    CHECK(told_steps.size() > 60);
    for (size_t i = 1; i < told_steps.size(); ++i) CHECK(told_steps[i] == told_steps[i - 1] + 1);
}

TEST_CASE("answers: what an observer prints is told again for a later event, and what was held back is told also when nothing more is printed") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, kHeaders + ("namespace answers_test { struct Knock { int n; }; }\n" +
                                 top_level("on<answers_test::Knock>(\"hears\", [](dv::World&, dv::Id, const answers_test::Knock& k) { dv::code_process::print(\"knock \" + std::to_string(k.n) + \"\\n\"); })")));
    const auto knock = [&](int32_t n) {
        b.world->emit(b.counted, Knock{n});
        b.step();
    };
    const std::string hears = "for agent 7: observer hears printed: ";
    knock(3);
    CHECK(b.notices(hears + "knock 3") == 1);
    steps(b, 70);
    knock(3);
    CHECK(b.notices(hears + "knock 3") == 1);
    knock(4);
    knock(5);
    CHECK(b.notices(hears) == 0);
    steps(b, 70);
    CHECK(b.notices(hears + "knock 4\nknock 5") == 1);
}

namespace {

// Agents' code that puts an entity above one that isn't its sibling, which the board refuses.
std::string misplaces(Id e, Id other) { return "dv::order::place_above(w, " + id_of(e) + ", " + id_of(other) + ");"; }

const std::string kOrder = std::string(kHeaders) + "#include \"davinci/lib/order.hpp\"\n";

} // namespace

TEST_CASE("answers: a refusal is told also to an agent whose system prints in every step, and to each of two agents in the same second") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id inner = w.create(b.other);
    w.set(b.counted, Placement{});
    w.set(inner, Placement{});
    compile_as(b, 7, kOrder + top_level("system(\"counts\", [](dv::World& w) { auto r = w.write<dv::StepRate>(" + id_of(b.counted) +
                                        "); dv::code_process::print(\"step \" + std::to_string(w.step_number()) + \"\\n\"); if (++r->hz == 10) " + misplaces(b.counted, inner) + " })"));
    steps(b, 30);
    CHECK(b.notices("not placed above") == 1);

    const std::string types = "namespace answers_test { struct Knock { int n; }; }\n";
    for (const uint16_t agent : {uint16_t(7), uint16_t(8)})
        compile_as(b, agent, kOrder + types + top_level("on<answers_test::Knock>(\"hears " + std::to_string(agent) + "\", [](dv::World& w, dv::Id, const answers_test::Knock&) { " + misplaces(b.counted, inner) + " })"));
    w.emit(b.counted, Knock{1});
    steps(b, 2);
    const auto notices = b.code_process_controller->host().look().notices;
    for (const char* agent : {"for agent 7: ", "for agent 8: "})
        CHECK(std::count_if(notices.begin(), notices.end(), [&](const std::string& s) { return s.starts_with(agent) && says(s, "not placed above"); }) == 1);
}

TEST_CASE("answers: a system whose turn is refused the same thing in every step says so once, and leaves everyone's notices where they are") {
    AgentBoard b;
    REQUIRE(b.attach());
    b.code_process_controller->host().notice("told before");
    compile_as(b, 7, kHeaders + ("void f(dv::World&) {}\n" + top_level("system(\"f\", f)") + top_level("system(\"adds\", [](dv::World& w) { w.system(\"f\", f); })")));
    steps(b, 200);
    const auto notices = b.code_process_controller->host().look().notices;
    const auto told = [&](const std::string& what) { return std::count_if(notices.begin(), notices.end(), [&](const std::string& s) { return says(s, what); }); };
    CHECK(told("told before") == 1);
    CHECK(told("already runs") == 1);
}

TEST_CASE("answers: an observer's new code that the board refuses like the code before it is told again") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id inner = w.create(b.other);
    w.set(b.counted, Placement{});
    w.set(inner, Placement{});
    for (const std::string version : {"the first", "the corrected one"}) {
        compile_as(b, 7, kOrder + "namespace answers_test { struct Knock { int n; }; }\n// " + version + "\n" +
                             top_level("on<answers_test::Knock>(\"hears\", [](dv::World& w, dv::Id, const answers_test::Knock&) { " + misplaces(b.counted, inner) + " })"));
        for (int knocks = 0; knocks < 2; ++knocks) {
            w.emit(b.counted, Knock{1});
            steps(b, 70);
        }
        CHECK_MESSAGE(b.notices("not placed above") == 1, version);
    }
}

TEST_CASE("answers: an agent whose system prints something new every second pushes out only its own notices") {
    AgentBoard b;
    REQUIRE(b.attach());
    // Each step counts as a second.
    b.world->set(b.root, StepRate{1});
    b.code_process_controller->host().tell(8, "told before");
    compile_as(b, 7, kHeaders + top_level("system(\"counts\", [](dv::World& w) { dv::code_process::print(\"step \" + std::to_string(w.step_number()) + \"\\n\"); })"));
    steps(b, 200);
    const auto notices = b.code_process_controller->host().look().notices;
    const auto told = [&](const std::string& what) { return std::count_if(notices.begin(), notices.end(), [&](const std::string& s) { return says(s, what); }); };
    CHECK(told("for agent 8: told before") == 1);
    CHECK(told("for agent 7: system counts printed: step ") == 64);
}

TEST_CASE("answers: a component whose layout the board refuses is told to whoever sent the code") {
    AgentBoard b;
    REQUIRE(b.attach());
    const std::string source = std::string(kHeaders) + "namespace dv { struct StepRate { double hz; }; }\n" +
                               "::dv::code_process::once([](::dv::World& w) { w.set(::" + id_of(b.counted) + ", dv::StepRate{3}); });\n";
    const CompileResult r = compile_as(b, 7, source);
    CHECK_MESSAGE(says(r.output, "StepRate"), r.output);
    CHECK_MESSAGE(says(r.output, "is not bound"), r.output);
    CHECK(b.count() == 0);
}
