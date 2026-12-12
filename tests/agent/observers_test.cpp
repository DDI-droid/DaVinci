#include <doctest/doctest.h>

#include "agent_board.hpp"

using namespace dv;
using namespace dv::board_process;
using namespace agent_board;

namespace obs_test {
struct Knock {
    int32_t n = 0;
};
} // namespace obs_test
DV_FIELDS(obs_test::Knock, n)

namespace {

using obs_test::Knock;

// A snippet with Knock as agent code defines it for itself, and an observer of it named `name` whose body runs with `k`.
std::string observer_snippet(const std::string& name, const std::string& body) {
    return std::string(kHeaders) + "#include <cstdlib>\nnamespace obs_test { struct Knock { int n; }; }\n" +
           "dv::board_process::on<obs_test::Knock>(\"" + name + "\", [](dv::World& w, dv::Id id, const obs_test::Knock& k) { " + body + " });\n";
}

} // namespace

TEST_CASE("agent observer: hears each event of its type on a node element in the step's observers, with the step it was sent at") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile(observer_snippet("count knocks", "w.write<dv::StepRate>(id)->hz += float(k.n); w.write<dv::StepRate>(" +
                                                                      id_of(b.other) + ")->hz = float(w.event_step());"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(r.registered.observers.size() == 1);
    CHECK(r.registered.observers[0].event.name == "obs_test::Knock");
    CHECK(b.board_process_controller->observers().behavior("count knocks") == r.registered.observers[0].behavior);

    float was = b.count();
    uint64_t sent_at = b.world->board_step();
    b.world->emit(b.counted, Knock{3});
    b.step();
    CHECK(b.count() == was + 3);
    CHECK(b.count(b.other) == float(sent_at));
}

TEST_CASE("agent observer: what it sends is heard in the next round of the same step") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile(observer_snippet("count down", "w.write<dv::StepRate>(id)->hz += float(k.n); if (k.n > 0) w.send(id, obs_test::Knock{k.n - 1});"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    std::vector<int32_t> board_heard;
    b.world->on<Knock>([&](World&, Id, const Knock& k) { board_heard.push_back(k.n); });
    float was = b.count();
    b.world->emit(b.counted, Knock{3});
    b.step();
    CHECK(b.count() == was + 6);
    CHECK(board_heard == std::vector<int32_t>{3, 2, 1, 0});
}

TEST_CASE("agent observer: one that crashes the board process is disabled; the others and the board's own go on") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(observer_snippet("steady", "w.write<dv::StepRate>(id)->hz += 1;")).ok);
    CompileResult boom = b.compile(observer_snippet("boom", "if (k.n == 13) std::abort();"));
    REQUIRE_MESSAGE(boom.ok, boom.diagnostics);
    uint64_t crashed = boom.registered.observers.at(0).behavior;
    int board_heard = 0;
    b.world->on<Knock>([&](World&, Id, const Knock&) { ++board_heard; });

    b.world->emit(b.counted, Knock{13});
    REQUIRE(b.step_until([&] { return b.board_process_controller->host().disabled(crashed); }));
    CHECK(b.notices("behavior " + std::to_string(crashed) + " is disabled") == 1);
    REQUIRE(b.attach());
    float was = b.count();
    b.world->emit(b.counted, Knock{13});
    b.step();
    CHECK(b.count() == was + 1);
    CHECK(board_heard == 2);
    CHECK(b.board_process_controller->host().starts() == 2);
}

TEST_CASE("agent observer: a notice the board raises, such as WriteDropped, reaches agent code as an ordinary event") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::string snippet = std::string(kHeaders) +
                          "dv::board_process::on<dv::WriteDropped>(\"dropped\", [](dv::World& w, dv::Id id, const dv::WriteDropped& d) {\n"
                          "    w.write<dv::StepRate>(id)->hz = float(d.step);\n"
                          "});\n";
    CompileResult r = b.compile(snippet);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    WriteDropped notice;
    notice.step = 41;
    notice.status = Status::Gone;
    b.world->emit(b.counted, notice);
    b.step();
    CHECK(b.count() == 41);
}

TEST_CASE("agent observer: one throwing on every event is reported to the Clang CLI once") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile("#include <stdexcept>\n" + observer_snippet("thrower", "throw std::runtime_error(\"no knocks\");"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    for (int i = 0; i < 5; ++i) {
        b.world->emit(b.counted, Knock{i});
        b.step();
    }
    CHECK(b.notices("observer thrower: it threw: no knocks") == 1);
    CHECK(b.board_process_controller->host().session().disabled.empty());
}
