#include <doctest/doctest.h>
#include <signal.h>

#include <algorithm>

#include "agent_board.hpp"

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;

namespace obs_test {
struct Knock {
    int32_t n = 0;
};
struct Marble {
    float x = 0;
};
} // namespace obs_test
DV_FIELDS(obs_test::Knock, n)
DV_FIELDS(obs_test::Marble, x)

namespace {

using obs_test::Knock;

// A snippet with Knock as agent code defines it for itself, and an observer of it named `name` whose body runs with `k`.
std::string observer_snippet(const std::string& name, const std::string& body) {
    return std::string(kHeaders) + "#include <cstdlib>\nnamespace obs_test { struct Knock { int n; }; }\n" +
           "dv::code_process::on<obs_test::Knock>(\"" + name + "\", [](dv::World& w, dv::Id id, const obs_test::Knock& k) { " + body + " });\n";
}

} // namespace

TEST_CASE("agent observer: hears each event of its type on a node element in the step's observers, with the step it was sent at") {
    AgentBoard b;
    REQUIRE(b.attach());
    CompileResult r = b.compile(observer_snippet("count knocks", "w.write<dv::StepRate>(id)->hz += float(k.n); w.write<dv::StepRate>(" +
                                                                      id_of(b.other) + ")->hz = float(w.event_step());"));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(r.registered.observers.size() == 1);
    CHECK(r.registered.observers[0].type.name == "obs_test::Knock");
    CHECK(b.code_process_controller->observers().behavior("count knocks") == r.registered.observers[0].behavior);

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

TEST_CASE("agent observer: one that crashes the code process is disabled; the others and the board's own go on") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(observer_snippet("steady", "w.write<dv::StepRate>(id)->hz += 1;")).ok);
    CompileResult boom = b.compile(observer_snippet("boom", "if (k.n == 13) std::abort();"));
    REQUIRE_MESSAGE(boom.ok, boom.diagnostics);
    uint64_t crashed = boom.registered.observers.at(0).behavior;
    int board_heard = 0;
    b.world->on<Knock>([&](World&, Id, const Knock&) { ++board_heard; });

    b.world->emit(b.counted, Knock{13});
    REQUIRE(b.step_until([&] { return b.code_process_controller->host().disabled(crashed); }));
    CHECK(b.notices("behavior " + std::to_string(crashed) + " is disabled") == 1);
    REQUIRE(b.attach());
    float was = b.count();
    b.world->emit(b.counted, Knock{13});
    b.step();
    CHECK(b.count() == was + 1);
    CHECK(board_heard == 2);
    CHECK(b.code_process_controller->host().starts() == 2);
}

TEST_CASE("agent observer: a notice the board raises, such as BoardJoined, reaches agent code as an ordinary event") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::string snippet = std::string(kHeaders) +
                          "dv::code_process::on<dv::BoardJoined>(\"joined\", [](dv::World& w, dv::Id id, const dv::BoardJoined& d) {\n"
                          "    w.write<dv::StepRate>(id)->hz = float(d.step);\n"
                          "});\n";
    CompileResult r = b.compile(snippet);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    BoardJoined notice;
    notice.step = 41;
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
    CHECK(b.code_process_controller->host().session().disabled.empty());
}

namespace {

using obs_test::Marble;

constexpr const char* kCrash = "std::abort();";
constexpr const char* kForever = "for (volatile unsigned i = 0;;) i = i + 1;";
constexpr const char* kMarbles = "#include <chrono>\n#include <cstdlib>\nnamespace obs_test { struct Knock { int n; }; struct Marble { float x; }; struct Shiny { int by; }; }\n";

std::string add_to(Id counter, const std::string& what) { return "w.write<dv::StepRate>(" + id_of(counter) + ")->hz += " + what + "; "; }

// A call at a snippet's top level that names some code, such as on_set<obs_test::Marble>, for one entity if there is one.
std::string call(const std::string& what, Id entity, const std::string& name, const std::string& params, const std::string& body, const std::string& after = "") {
    return "dv::code_process::" + what + "(" + (entity ? id_of(entity) + ", " : "") + "\"" + name + "\", [](dv::World& w" + params + ") { " + body + " }" + after +
           ");\n";
}
std::string on_add(const std::string& name, const std::string& body, const std::string& after = "", Id entity = {}) {
    return call("on_add<obs_test::Marble>", entity, name, ", dv::Id id", body, after);
}
std::string on_set(const std::string& name, const std::string& body, const std::string& after = "", Id entity = {}) {
    return call("on_set<obs_test::Marble>", entity, name, ", dv::Id id, const obs_test::Marble& m", body, after);
}
std::string on_remove(const std::string& name, const std::string& body, Id entity = {}) {
    return call("on_remove<obs_test::Marble>", entity, name, ", dv::Id id, const obs_test::Marble& m", body);
}

struct MarbleBoard : AgentBoard {
    Id counter() {
        const Id e = world->create(root);
        world->set(e, StepRate{0});
        return e;
    }
    Id marble(float x) {
        const Id e = world->create(root);
        world->set(e, Marble{x});
        return e;
    }
    void send(const std::string& calls, uint16_t agent = 0) {
        const CompileResult r = compile(std::string(kHeaders) + kMarbles + calls, agent);
        REQUIRE_MESSAGE(r.ok, r.diagnostics);
    }
    std::vector<float> counts(const std::vector<Id>& of) {
        std::vector<float> out;
        for (const Id e : of) out.push_back(count(e));
        return out;
    }
    // How many notices since the last look say each of these.
    std::vector<size_t> told(const std::vector<std::string>& what) {
        std::vector<size_t> out(what.size());
        for (const std::string& notice : code_process_controller->host().look().notices)
            for (size_t i = 0; i < what.size(); ++i) out[i] += notice.find(what[i]) != std::string::npos;
        return out;
    }
    // The code process ends as if something outside had killed it, and a new one loads the session.
    void reload() {
        const size_t starts = code_process_controller->host().starts();
        kill(code_process_controller->host().pid(), SIGKILL);
        REQUIRE(step_until([&] { return code_process_controller->host().starts() > starts; }));
        REQUIRE(attach());
    }
    // The board's agent code closes; what happens meanwhile is for the test, and it opens again from what the board saved.
    template <class F> void reopen(F&& meanwhile) {
        code_process_controller.reset();
        meanwhile();
        compiled.clear();
        open();
        REQUIRE(attach());
    }
};

} // namespace

TEST_CASE("agent observer: hears components that are added, really changed and removed, with the last value, and none that a loop only visited") {
    MarbleBoard b;
    World& w = *b.world;
    std::vector<Id> marbles;
    for (int i = 0; i < 1000; ++i) marbles.push_back(b.marble(float(i)));
    const Id added = b.counter(), changed = b.counter(), newest = b.counter(), removed = b.counter(), last = b.counter();
    const std::vector<Id> all{added, changed, newest, removed, last};
    REQUIRE(b.attach());
    b.send(on_add("added", add_to(added, "1")) + on_set("changed", add_to(changed, "1") + "w.write<dv::StepRate>(" + id_of(newest) + ")->hz = m.x;") +
           on_remove("removed", add_to(removed, "1") + add_to(last, "m.x")));
    b.step();
    CHECK(b.counts(all) == std::vector<float>{0, 0, 0, 0, 0});

    w.system("loop", [&](World& wd) {
        wd.query<Marble>().each([&](Id id, Marble& m) {
            if (id == marbles[500]) m.x = 7;
        });
    }, once());
    b.step();
    CHECK(b.counts(all) == std::vector<float>{0, 1, 7, 0, 0});
    b.send("dv::code_process::once([](dv::World& w) { w.query<obs_test::Marble>().each([](dv::Id id, obs_test::Marble& m) { if (id == " + id_of(marbles[501]) +
           ") m.x = 8; }); });\n");
    CHECK(b.counts(all) == std::vector<float>{0, 2, 8, 0, 0});

    w.set(marbles[502], Marble{502});
    b.step();
    CHECK(b.counts(all) == std::vector<float>{0, 2, 8, 0, 0});
    const Id fresh = b.marble(9);
    b.step();
    CHECK(b.counts(all) == std::vector<float>{1, 3, 9, 0, 0});
    w.write<Marble>(fresh)->x = 10;
    w.remove<Marble>(fresh);
    b.step();
    CHECK(b.counts(all) == std::vector<float>{1, 3, 9, 1, 10});
    w.destroy(marbles[20]);
    b.step();
    CHECK(b.counts(all) == std::vector<float>{1, 3, 9, 2, 30});
}

TEST_CASE("agent observer: whatever an agent's observers hear in a round comes in one turn, in the order it happened") {
    MarbleBoard b;
    REQUIRE(b.attach());
    const Id added = b.counter(), changed = b.counter(), knocked = b.counter();
    // What a turn queues is there only once it ended, so the same turn can't see it and a later one would.
    const std::string if_same_turn = "if (!w.has<obs_test::Shiny>(id)) ";
    const std::string after_added = "if (w.get<dv::StepRate>(" + id_of(added) + ")->hz == 1) ";
    b.send(on_set("changed", if_same_turn + after_added + add_to(changed, "1")) + on_add("added", "w.set(id, obs_test::Shiny{1}); " + add_to(added, "1")) +
           call("on<obs_test::Knock>", {}, "knocked", ", dv::Id id, const obs_test::Knock& k", if_same_turn + after_added + add_to(knocked, "float(k.n)")));
    const Id e = b.marble(1);
    b.world->emit(e, Knock{3});
    b.step();
    CHECK(b.counts({added, changed, knocked}) == std::vector<float>{1, 1, 3});
}

TEST_CASE("agent observer: one added late hears what is already there only when asked to, once, and not again when its code loads again") {
    MarbleBoard b;
    for (int i = 1; i <= 3; ++i) b.marble(float(i));
    REQUIRE(b.attach());
    const Id added = b.counter(), changed = b.counter(), sum = b.counter(), not_asked = b.counter();
    const std::vector<Id> all{added, changed, sum, not_asked};
    const std::string asked = ", dv::code_process::also_existing";
    const std::string calls = on_add("added", add_to(added, "1"), asked) + on_set("changed", add_to(changed, "1") + add_to(sum, "m.x"), asked) +
                              on_set("not asked", add_to(not_asked, "1"));
    b.send(calls, 7);
    CHECK(b.counts(all) == std::vector<float>{3, 3, 6, 0});
    b.marble(4);
    b.step();
    CHECK(b.counts(all) == std::vector<float>{4, 4, 10, 1});
    b.reload();
    b.step();
    CHECK(b.counts(all) == std::vector<float>{4, 4, 10, 1});
    b.reopen([] {});
    b.step();
    CHECK(b.counts(all) == std::vector<float>{4, 4, 10, 1});
    b.marble(5);
    b.step();
    CHECK(b.counts(all) == std::vector<float>{5, 5, 15, 2});
}

TEST_CASE("agent observer: observers and a system of one entity are given it, hear only it, and go away with it, also while it waits for them") {
    MarbleBoard b;
    World& w = *b.world;
    const Id button = b.marble(1), another = b.marble(2);
    const Id knocks = b.counter(), last = b.counter(), spins = b.counter();
    REQUIRE(b.attach());
    const std::string of_button = call("on<obs_test::Knock>", button, "start_game", ", dv::Id id, const obs_test::Knock& k", add_to(knocks, "1")) +
                                  on_remove("gone", add_to(last, "m.x"), button) +
                                  call("system", button, "spin", ", dv::Id id", add_to(spins, "w.get<obs_test::Marble>(id)->x"));
    b.send(of_button);
    const auto knock = [&] {
        for (const Id e : {button, another}) w.emit(e, Knock{1});
    };
    float spun = b.count(spins);
    const auto step_and_check = [&](float heard) {
        spun = b.count(spins);
        knock();
        b.step();
        CHECK(b.count(knocks) == heard);
        CHECK(b.count(spins) == spun + 1);
    };
    step_and_check(1);
    b.reload();
    step_and_check(2);
    b.reopen([] {});
    step_and_check(3);
    for (const World::SystemInfo& s : w.systems())
        if (s.name == "spin") CHECK(s.entity == button);

    SUBCASE("it is deleted in the step its observer would hear it in") {
        spun = b.count(spins);
        w.system_before("spin", "deletes", [&](World& wd) { wd.destroy(button); }, once());
        knock();
        b.step();
        CHECK(b.count(last) == 1);
    }
    SUBCASE("it is deleted while its code is away") {
        b.reopen([&] {
            spun = b.count(spins);
            w.destroy(button);
        });
        knock();
        b.step();
    }
    CHECK(b.count(knocks) == 3);
    CHECK(b.count(spins) == spun);
    CHECK_FALSE(w.has_system("spin"));
    CHECK(b.told({"start_game", "spin"}) == std::vector<size_t>{0, 0});

    // The button is back under its own id, as undo does it; what went with it is back once it is handed in again.
    REQUIRE(w.create_with_id(button));
    w.set(button, Marble{1});
    knock();
    b.step();
    CHECK(b.count(knocks) == 3);
    b.send(of_button);
    knock();
    b.step();
    CHECK(b.count(knocks) == 4);
    w.destroy(button);
    b.step();

    // Its names are free, and what is for an entity that isn't there is refused, by name.
    b.send(call("on<obs_test::Knock>", another, "start_game", ", dv::Id id, const obs_test::Knock& k", add_to(knocks, "10")));
    knock();
    b.step();
    CHECK(b.count(knocks) == 14);
    b.send(call("on<obs_test::Knock>", button, "end_game", ", dv::Id id, const obs_test::Knock& k", add_to(knocks, "100")) +
               call("system", button, "spin", ", dv::Id id", add_to(spins, "1")),
           7);
    CHECK(b.told({"for agent 7: observer end_game: its entity is not on the board", "for agent 7: system spin: its entity is not on the board"}) ==
          std::vector<size_t>{1, 1});
    CHECK_FALSE(w.has_system("spin"));
}

TEST_CASE("agent observer: an agent whose observer crashes or runs past its deadline is told by name, once, and its corrected code runs at once") {
    MarbleBoard b;
    const Id heard = b.counter(), steady = b.counter();
    REQUIRE(b.attach());
    std::string wrong;
    SUBCASE("a crash") { wrong = kCrash; }
    SUBCASE("a turn over its deadline") { wrong = kForever; }
    const std::string boom = on_set("boom", "if (m.x == 13) { " + wrong + " } " + add_to(heard, "1"));
    b.send(on_set("steady", add_to(steady, "1")), 7);
    b.send(boom, 7);
    const Id e = b.marble(13);
    b.step();
    CHECK(b.told({"for agent 7: observer boom: its code crashed or ran past its deadline, so it is off", "observer steady"}) == std::vector<size_t>{1, 0});
    REQUIRE(b.attach());
    const float was = b.count(steady);
    b.world->write<Marble>(e)->x = 14;
    b.step();
    CHECK(b.counts({heard, steady}) == std::vector<float>{0, was + 1});
    CHECK(b.told({"observer boom", "observer steady"}) == std::vector<size_t>{0, 0});

    // Also when it is the same text again.
    b.send(boom, 7);
    b.world->write<Marble>(e)->x = 15;
    b.step();
    CHECK(b.counts({heard, steady}) == std::vector<float>{1, was + 2});
}

TEST_CASE("agent observer: what happens while the code process is away is heard once it is back, once and in order, by all but the one that crashed") {
    MarbleBoard b;
    const Id boomed = b.counter(), beside = b.counter(), other = b.counter(), of_one = b.counter(), last = b.counter();
    const Id one = b.marble(0), two = b.marble(0), three = b.marble(0), brief = b.marble(0);
    REQUIRE(b.attach());
    std::string wrong;
    SUBCASE("a crash") { wrong = kCrash; }
    SUBCASE("a turn over its deadline") { wrong = kForever; }
    const auto write_down = [](Id counter) { return "auto r = w.write<dv::StepRate>(" + id_of(counter) + "); r->hz = r->hz * 10 + m.x; "; };
    b.send(on_set("boom", "if (m.x == 2) { " + wrong + " } " + write_down(boomed)) + on_set("beside it", write_down(beside)), 7);
    b.send(on_set("another agent's", write_down(other)) + on_set("of one", write_down(of_one), "", brief) + on_remove("last", write_down(last)), 8);
    const auto change = [&](Id e, float x) { b.world->write<Marble>(e)->x = x; };
    change(one, 1);
    change(two, 2);
    change(three, 3);
    b.step();
    REQUIRE_FALSE(b.code_process_controller->host().attached());
    change(one, 4);
    change(brief, 6);
    b.step();
    change(one, 5);
    b.world->destroy(brief);
    b.step();
    REQUIRE_FALSE(b.code_process_controller->host().attached());
    REQUIRE(b.attach());
    const std::vector<float> all{1, 12345, 12345, 0, 6};
    CHECK(b.counts({boomed, beside, other, of_one, last}) == all);
    b.step();
    CHECK(b.counts({boomed, beside, other, of_one, last}) == all);
}

TEST_CASE("agent observer: when a turn's deadline comes while its events go by, no observer hears one of them twice or misses one") {
    constexpr int kMany = 5000;
    MarbleBoard b;
    const Id first = b.counter(), second = b.counter();
    REQUIRE(b.attach());
    // The first event takes nearly all of the turn's time, so the deadline comes while the many short ones after it run.
    const auto wait = [](uint64_t at_first) {
        return "const auto from = std::chrono::steady_clock::now(); while (std::chrono::steady_clock::now() - from < std::chrono::nanoseconds(m.x == 0 ? " +
               std::to_string(at_first) + " : 2000)) {} ";
    };
    b.send(on_set("first", wait(test_settings().wait.deadline_ns - 5'000'000) + add_to(first, "1")) +
               on_set("second", wait(2000) + add_to(second, "1")),
           7);
    for (int i = 0; i < kMany; ++i) b.marble(float(i));
    b.step();
    CHECK(b.told({"so it is off"}) == std::vector<size_t>{1});
    REQUIRE(b.attach());
    // The one that is off heard fewer.
    CHECK(std::max(b.count(first), b.count(second)) == float(kMany));
}

TEST_CASE("agent observer: a name another agent has is refused and its author is told who has it, also after a restart; its own name an agent can give new code") {
    MarbleBoard b;
    const Id first = b.counter(), second = b.counter();
    REQUIRE(b.attach());
    const auto step = [&] {
        b.marble(1);
        b.step();
        return b.counts({first, second});
    };
    b.send(on_set("start", add_to(first, "1")), 7);
    b.send(on_set("start", add_to(second, "1")), 8);
    CHECK(b.told({"for agent 8: an observer named start already runs on the board: it is agent 7's. This one is not added; give it another name"}) ==
          std::vector<size_t>{1});
    CHECK(step() == std::vector<float>{1, 0});
    b.reload();
    CHECK(step() == std::vector<float>{2, 0});
    b.reopen([] {});
    CHECK(step() == std::vector<float>{3, 0});
    b.send(on_set("start", add_to(first, "10")), 7);
    CHECK(step() == std::vector<float>{13, 0});
    CHECK(b.told({"already runs"}) == std::vector<size_t>{0});
}
