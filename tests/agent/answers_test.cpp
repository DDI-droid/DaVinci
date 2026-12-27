// What becomes of an agent's code reaches whoever sent it: what it printed, that it finished, and why it didn't.
#include <doctest/doctest.h>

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
