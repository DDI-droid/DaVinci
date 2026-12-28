// A component of agents' code gets other fields: the board's values and all code that uses it change together between two steps, or nothing does.
#include <signal.h>

#include <algorithm>
#include <string>
#include <vector>

#include "agent/async_process.hpp"
#include "agent_code.hpp"
#include "davinci/copy.hpp"
#include "node_support.hpp"
#include "test_code_process.hpp"

using namespace agent_board;

namespace {

constexpr int kStepsBefore = 50, kStepsAfter = 50;
constexpr uint16_t kAuthor = 7, kOther = 8, kThird = 9;
// What a float is in bytes, and a Speed before and after it gets another one.
constexpr float kOneField = 4, kTwoFields = 8;
constexpr float kAsWritten = 3;

Host& host(AgentBoard& b) { return b.code_process_controller->host(); }

// A snippet from an agent, stepped until it's answered; `each` sees every step on the way.
template <class F> CompileResult sent(AgentBoard& b, const std::string& source, uint16_t agent, F&& each) {
    const uint64_t id = host(b).compile(source, agent);
    const auto answer = [&] { return std::find_if(b.compiled.begin(), b.compiled.end(), [&](const CompileResult& r) { return r.id == id; }); };
    REQUIRE(b.step_until([&] {
        each();
        return answer() != b.compiled.end();
    }));
    return *answer();
}
CompileResult sent(AgentBoard& b, const std::string& source, uint16_t agent = kAuthor) { return sent(b, source, agent, [] {}); }

// A board where `counted` has a Speed: each step every user of it that runs adds its size to `counted`'s rate, and the first one also moves its x, which `other` shows.
struct Board : AgentBoard {
    Id shown;
    std::vector<float> added, moved;

    // One that finds no Speed adds nothing.
    std::string adds_size(const std::string& name, const std::string& more = {}) {
        return system_snippet(name, counted, "const Speed* s = w.get<Speed>(" + id_of(counted) + "); if (s) r->hz += sizeof(Speed); " + more);
    }
    std::string defines(const std::string& speed) {
        return std::string(kHeaders) + speed + "struct Knock { int n = 0; };\ndv::code_process::once([](dv::World& w) { w.set(" + id_of(counted) + ", Speed{" +
               std::to_string(int(kAsWritten)) + "}); });\n";
    }

    void open_empty() {
        REQUIRE(attach());
        shown = world->create(root);
        world->set(shown, StepRate{0});
    }
    void take(const std::string& source, uint16_t agent = kAuthor);

    // Three systems and an observer that use it, each a snippet of its own.
    void fill(const std::string& speed = "struct Speed { float x = 1; };\n") {
        open_empty();
        const std::string first = "w.write<Speed>(" + id_of(counted) + ")->x += 1; w.write<dv::StepRate>(" + id_of(other) + ")->hz = float(s->x); w.send(" +
                                  id_of(counted) + ", Knock{1});";
        const std::string hears = std::string(kHeaders) + "dv::code_process::on<Knock>(\"hears\", [](dv::World& w, dv::Id id, const Knock&) { if (w.get<Speed>(id)) "
                                                          "w.write<dv::StepRate>(id)->hz += sizeof(Speed); });\n";
        for (const std::string& s : {defines(speed), adds_size("moves", first), adds_size("second"), adds_size("third"), hears}) take(s);
        run(kStepsBefore);
    }

    // What one step added, and where the x is after it.
    void look() {
        added.push_back(count() - seen_);
        moved.push_back(count(other));
        seen_ = count();
    }
    void run(int steps) {
        for (int i = 0; i < steps; ++i) {
            step();
            look();
        }
    }
    void watch_from_here() {
        added.clear();
        moved.clear();
        seen_ = count();
    }

    // How many of the steps had all users at this size.
    size_t steps_at(float size, int users = 4) const { return size_t(std::count(added.begin(), added.end(), float(users) * size)); }
    // Whether the x moved by one in each step.
    bool moved_on() const {
        for (size_t i = 1; i < moved.size(); ++i)
            if (moved[i] != moved[i - 1] + 1) return false;
        return true;
    }

private:
    float seen_ = 0;
};

void Board::take(const std::string& source, uint16_t agent) {
    const CompileResult r = sent(*this, source, agent);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
}

// A snippet that brings a definition of its own, after its includes.
std::string with(const std::string& defined, const std::string& snippet) { return kHeaders + defined + snippet.substr(std::string(kHeaders).size()); }

// Shows a field of `counted`'s Speed on `shown`.
std::string shows(Board& b, const std::string& name, const std::string& field) {
    return system_snippet(name, b.shown, "if (const Speed* s = w.get<Speed>(" + id_of(b.counted) + ")) r->hz = float(s->" + field + ");");
}

} // namespace

TEST_CASE("compiled code: a component gets a field while three systems and an observer use it: all go on with their values, and no step sees old and new code") {
    Board b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    b.fill();
    b.watch_from_here();
    const CompileResult r = sent(b, with("struct Speed { float x = 1; float y = 5; };\n", shows(b, "shows y", "y")), kOther, [&] { b.look(); });
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    b.run(kStepsAfter);

    // The first look was before any step.
    REQUIRE(b.added.front() == 0);
    b.added.erase(b.added.begin());
    b.moved.erase(b.moved.begin());
    CHECK(b.steps_at(kOneField) + b.steps_at(kTwoFields) == b.added.size());
    CHECK(b.steps_at(kTwoFields) >= size_t(kStepsAfter));
    CHECK(std::is_sorted(b.added.begin(), b.added.end()));
    CHECK(b.moved_on());
    CHECK(b.count(b.shown) == 5);
    CHECK(host(b).starts() == 1);

    // All of it is kept: for another code process, for a board that opens again, and for a main node that starts from the disk.
    const float x = b.count(b.other);
    SUBCASE("the code process starts again") {
        kill(host(b).pid(), SIGKILL);
        REQUIRE(b.step_until([&] { return host(b).starts() == 2; }));
    }
    SUBCASE("the board opens again") {
        b.code_process_controller.reset();
        b.open();
    }
    SUBCASE("the main node starts again from the disk") { restart_from_disk(b, saver, disk.path); }
    REQUIRE(b.attach());
    b.world->set(b.shown, StepRate{0});
    b.step();
    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(b.steps_at(kTwoFields) == size_t(kStepsAfter));
    CHECK(b.moved_on());
    CHECK(b.count(b.other) > x);
    CHECK(b.count(b.shown) == 5);
    CHECK(b.notices("no longer") == 0);
}

TEST_CASE("compiled code: where a system can't be compiled with a component's new fields nothing changes, and the author is told whose code it is and why") {
    Board b;
    b.fill();
    const SessionState before = host(b).session();
    b.watch_from_here();
    const CompileResult r = sent(b, with("struct Speed { float y = 5; };\n", shows(b, "shows y", "y")), kOther);
    CHECK_FALSE(r.ok);
    CHECK_MESSAGE(r.diagnostics.find("agent " + std::to_string(kAuthor)) != std::string::npos, r.diagnostics);
    CHECK_MESSAGE(r.diagnostics.find("no member named 'x' in") != std::string::npos, r.diagnostics);
    CHECK_MESSAGE(r.diagnostics.find("\"moves\"") != std::string::npos, r.diagnostics);
    CHECK_FALSE(b.world->has_system("shows y"));
    CHECK(sources_of(host(b).session()) == sources_of(before));

    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(b.steps_at(kOneField) == size_t(kStepsAfter));
    CHECK(b.moved_on());
    // Later code finds the component as it was.
    const CompileResult later = sent(b, shows(b, "shows x", "x"));
    CHECK_MESSAGE(later.ok, later.diagnostics);
    b.run(1);
    CHECK(b.count(b.shown) == b.count(b.other));
}

TEST_CASE("compiled code: new fields come with new code for the system that couldn't use them, and both are there at once") {
    Board b;
    b.fill();
    const std::string moves = "dv::code_process::replace_system(\"moves\", [](dv::World& w) {\n"
                              "    auto r = w.write<dv::StepRate>(" + id_of(b.counted) + ");\n"
                              "    if (!w.get<Speed>(" + id_of(b.counted) + ")) return;\n"
                              "    auto s = w.write<Speed>(" + id_of(b.counted) + ");\n"
                              "    s->z += 1;\n"
                              "    r->hz += sizeof(Speed);\n"
                              "    w.write<dv::StepRate>(" + id_of(b.other) + ")->hz = s->z;\n"
                              "    w.send(" + id_of(b.counted) + ", Knock{1});\n"
                              "});\n";
    const CompileResult r = sent(b, std::string(kHeaders) + "struct Speed { float y = 0; float z = 10; };\n" + moves, kOther);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(b.steps_at(kTwoFields) == size_t(kStepsAfter));
    CHECK(b.moved_on());
    // The new field started with its own value, in the step the code came in.
    CHECK(b.count(b.other) == 10 + float(kStepsAfter) + 1);
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: a field takes another type where it holds all it held; where it can't, or fields come back that were there before, nothing changes and the author is told") {
    Board b;
    b.fill("struct Speed { int x = 1; };\n");
    const CompileResult wider = sent(b, "struct Speed { double x = 1; };\n");
    REQUIRE_MESSAGE(wider.ok, wider.diagnostics);
    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(b.steps_at(sizeof(double)) == size_t(kStepsAfter));
    CHECK(b.moved_on());
    const float x = b.count(b.other);

    const CompileResult narrower = sent(b, "struct Speed { float x = 1; };\n");
    CHECK_FALSE(narrower.ok);
    CHECK_MESSAGE(narrower.diagnostics.find("Speed.x has another type") != std::string::npos, narrower.diagnostics);
    const CompileResult back = sent(b, "struct Speed { int x = 1; };\n");
    CHECK_FALSE(back.ok);
    CHECK_MESSAGE(back.diagnostics.find("Speed had exactly these fields before") != std::string::npos, back.diagnostics);
    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(b.steps_at(sizeof(double)) == size_t(kStepsAfter));
    CHECK(b.moved_on());
    CHECK(b.count(b.other) > x + kStepsAfter);
}

TEST_CASE("compiled code: a component that comes to the board only while a snippet with other fields for it is compiled still changes as one") {
    Board b;
    b.open_empty();
    host(b).compile(with(b.defines("struct Speed { float x = 1; };\n").substr(std::string(kHeaders).size()), b.adds_size("sizes")), kAuthor);
    host(b).compile(with("struct Speed { float x = 1; float y = 5; };\n", shows(b, "shows x", "x")), kOther);
    REQUIRE(b.step_until([&] { return b.compiled.size() == 2; }));
    for (const CompileResult& r : b.compiled) CHECK_MESSAGE(r.ok, r.diagnostics);
    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(std::count(b.added.begin(), b.added.end(), kTwoFields) == kStepsAfter);
    CHECK(b.count(b.shown) == kAsWritten);
}

TEST_CASE("compiled code: observers of a component that gets other fields don't hear that, and hear all that happens to it after it, with its new fields") {
    AgentBoard b;
    REQUIRE(b.attach());
    const auto counter = [&] {
        const Id e = b.world->create(b.root);
        b.world->set(e, StepRate{0});
        return e;
    };
    std::string said;
    b.world->on_error = [&](const std::string& problem) { said += problem + "\n"; };
    const Id added = counter(), changed = counter(), removed = counter(), heard = counter(), stays = counter(), goes = counter();
    const auto counts = [&] { return std::vector<float>{b.count(added), b.count(changed), b.count(removed), b.count(heard)}; };
    const auto observer = [&](const std::string& call, const std::string& params, Id adds_to, const std::string& what) {
        return std::string(kHeaders) + "dv::code_process::" + call + ", [](dv::World& w, dv::Id" + params + ") { w.write<dv::StepRate>(" + id_of(adds_to) + ")->hz += " + what +
               "; });\n";
    };
    const std::string starts = "dv::code_process::once([](dv::World& w) { w.set(" + id_of(stays) + ", Speed{2}); w.set(" + id_of(goes) + ", Speed{3}); });\n";
    for (const std::string& s : {kHeaders + std::string("struct Speed { float x = 1; };\nstruct Knock { int n = 0; };\n") + starts,
                                 observer("on_add<Speed>(\"hears new\"", "", added, "1"),
                                 observer("on_set<Speed>(\"hears changed\"", ", const Speed&", changed, "sizeof(Speed)"),
                                 observer("on_remove<Speed>(\"hears removed\"", ", const Speed& s", removed, "s.x"),
                                 observer("on<Knock>(\"hears knocks\"", ", const Knock&", heard, "sizeof(Knock)")}) {
        const CompileResult r = sent(b, s);
        REQUIRE_MESSAGE(r.ok, r.diagnostics);
    }
    b.step();
    CHECK(counts() == std::vector<float>{0, 0, 0, 0});
    const CompileResult without = sent(b, "struct Speed { float y = 5; };\n");
    CHECK_FALSE(without.ok);
    CHECK_MESSAGE(without.diagnostics.find("hears removed") != std::string::npos, without.diagnostics);

    const CompileResult r = sent(b, "struct Speed { float x = 1; float y = 5; };\nstruct Knock { int n = 0; int m = 0; };\n");
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    for (int i = 0; i < 3; ++i) b.step();
    CHECK(counts() == std::vector<float>{0, 0, 0, 0});

    const std::string all = "w.write<Speed>(" + id_of(stays) + ")->y = 6; w.remove<Speed>(" + id_of(goes) + "); w.set(" + id_of(added) + ", Speed{4, 4}); w.send(" + id_of(stays) + ", Knock{1, 2});";
    const CompileResult after = sent(b, kHeaders + ("dv::code_process::once([](dv::World& w) { " + all + " });\n"));
    REQUIRE_MESSAGE(after.ok, after.diagnostics);
    CHECK(counts() == std::vector<float>{1, 2 * kTwoFields, 3, kTwoFields});
    // Nothing asks for the old fields any more, also when the main node starts again.
    CHECK(said == "");
    CHECK(host(b).starts() == 1);
    reopen(b);
    const CompileResult again = sent(b, kHeaders + ("dv::code_process::once([](dv::World& w) { w.write<Speed>(" + id_of(stays) + ")->y = 7; });\n"));
    REQUIRE_MESSAGE(again.ok, again.diagnostics);
    CHECK(counts() == std::vector<float>{1, 3 * kTwoFields, 3, kTwoFields});
    CHECK(said == "");
    CHECK(b.notices("cannot be on this board") == 0);
}

TEST_CASE("compiled code: a system that has only just come in changes with its component too, when that is next in the queue") {
    Board b;
    b.fill();
    host(b).compile(b.adds_size("fourth"), kOther);
    b.take("struct Speed { float x = 1; float y = 5; };\n");
    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(b.steps_at(kTwoFields, 5) == size_t(kStepsAfter));
    CHECK(b.moved_on());
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: of two changes in the queue the second is refused where it takes away what the first one's system uses, and names its agent") {
    Board b;
    b.open_empty();
    b.take(b.defines("struct Speed { float x = 1; };\n"));
    host(b).compile(with("struct Speed { float x = 1; float y = 5; };\n", shows(b, "shows y", "y")), kOther);
    const CompileResult second = sent(b, "struct Speed { float x = 1; float z = 6; };\n", kThird);
    CHECK_FALSE(second.ok);
    CHECK_MESSAGE(second.diagnostics.find("agent " + std::to_string(kOther)) != std::string::npos, second.diagnostics);
    CHECK_MESSAGE(second.diagnostics.find("no member named 'y'") != std::string::npos, second.diagnostics);
    REQUIRE(b.world->has_system("shows y"));
    b.world->set(b.shown, StepRate{0});
    b.run(1);
    CHECK(b.count(b.shown) == 5);
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: a function that doesn't fit new fields stops the change also where the running system only calls it") {
    Board b;
    b.open_empty();
    const std::string at = id_of(b.counted);
    b.take(b.defines("struct Speed { float x = 1; };\n"));
    b.take(std::string(kHeaders) + "void push_all(dv::World& w) { auto s = w.write<Speed>(" + at + "); s->x += 1; w.write<dv::StepRate>(" + id_of(b.other) + ")->hz = s->x; }\n", kOther);
    b.take(system_snippet("pushes", b.shown, "push_all(w);"));
    const CompileResult r = sent(b, "struct Speed { float y = 5; };\n", kThird);
    CHECK_FALSE(r.ok);
    CHECK_MESSAGE(r.diagnostics.find("agent " + std::to_string(kOther)) != std::string::npos, r.diagnostics);
    CHECK_MESSAGE(r.diagnostics.find("no member named 'x'") != std::string::npos, r.diagnostics);
    CHECK(b.notices("nothing uses") == 0);
    const float x = b.count(b.other);
    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(b.moved_on());
    CHECK(b.count(b.other) == x + float(kStepsAfter));
}

TEST_CASE("compiled code: a system that a turn handed in gets a component's new fields too, is loaded again, and stands in the way of fields it doesn't fit") {
    Board b;
    b.open_empty();
    const std::string at = id_of(b.counted);
    b.take(b.defines("struct Speed { float x = 1; };\n"));
    b.take(std::string(kHeaders) + "void adds(dv::World& w) { if (const Speed* s = w.get<Speed>(" + at + ")) w.write<dv::StepRate>(" + at + ")->hz += s->x ? sizeof(Speed) : 0; }\n" +
           "dv::code_process::once([](dv::World& w) { w.system(\"handed in\", adds); });\n");
    const auto adds_each_step = [&](float size) {
        b.watch_from_here();
        b.run(kStepsAfter);
        return b.steps_at(size, 1) == size_t(kStepsAfter);
    };
    CHECK(adds_each_step(kOneField));
    b.take("struct Speed { float x = 1; float y = 5; };\n", kOther);
    CHECK(adds_each_step(kTwoFields));
    CHECK(host(b).starts() == 1);
    reload(b);
    CHECK(adds_each_step(kTwoFields));
    const CompileResult r = sent(b, "struct Speed { float y = 5; };\n", kOther);
    CHECK_FALSE(r.ok);
    CHECK_MESSAGE(r.diagnostics.find("no member named 'x'") != std::string::npos, r.diagnostics);
    CHECK(adds_each_step(kTwoFields));
}

TEST_CASE("compiled code: a component that contains another one gets that one's new field with it, wherever it is defined, and no step misses it") {
    const std::string ball = "struct Vec { float x = 0; float y = 0; };\nstruct Ball { Vec at; };\n";
    Board b;
    b.open_empty();
    const std::string at = id_of(b.counted);
    b.take(kHeaders + ball + "dv::code_process::once([](dv::World& w) { w.set(" + at + ", Vec{1, 1}); w.set(" + at + ", Ball{{0, 2}}); });\n");
    b.take(system_snippet("rolls", b.counted, "if (!w.get<Ball>(" + at + ")) return; auto ball = w.write<Ball>(" + at + "); ball->at.x += 1; r->hz += 1; w.write<dv::StepRate>(" +
                                                  id_of(b.other) + ")->hz = ball->at.x;"));
    b.take(with(ball, system_snippet("counts", b.counted, "if (w.get<Ball>(" + at + ")) r->hz += 1;")));
    b.run(kStepsBefore);
    b.watch_from_here();
    const std::string shows = system_snippet("shows", b.shown, "if (const Ball* ball = w.get<Ball>(" + at + ")) r->hz = ball->at.y * 10 + ball->at.z;");
    const CompileResult r = sent(b, with("struct Vec { float x = 0; float y = 0; float z = 7; };\n", shows), kOther, [&] { b.look(); });
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    b.run(kStepsAfter);

    // The first look was before any step.
    b.added.erase(b.added.begin());
    b.moved.erase(b.moved.begin());
    CHECK(b.steps_at(1, 2) == b.added.size());
    CHECK(b.moved_on());
    CHECK(b.count(b.shown) == 27);
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: a turn can't give a component other fields by itself: what the board has stays, and the code's author is told once") {
    Board b;
    b.open_empty();
    const std::string at = id_of(b.counted);
    // Nothing has used this Speed when the other one comes to the board.
    b.take(std::string(kHeaders) + "struct Speed { float x = 1; };\nstruct Knock { int n = 0; };\n"
                                   "dv::code_process::on<Knock>(\"sets x\", [](dv::World& w, dv::Id id, const Knock&) { w.set(id, Speed{9}); });\n");
    b.take(with("struct Speed { float x = 1; float y = 5; };\n", shows(b, "shows y", "y")) + "dv::code_process::once([](dv::World& w) { w.set(" + at + ", Speed{2, 6}); });\n", kOther);
    // Code that uses the observer's snippet would bring it up to date, so the event comes from elsewhere.
    const TypeId knock = b.world->store().find_type("Knock");
    REQUIRE(knock != kNoType);
    for (int n = 1; n <= 3; ++n) {
        REQUIRE(b.world->send_raw(b.counted, knock, &n, sizeof(n)));
        b.run(2);
    }
    b.world->set(b.shown, StepRate{0});
    b.run(2);
    CHECK(b.count(b.shown) == 6);
    CHECK(b.notices("for agent " + std::to_string(kAuthor) + ": its observers: Speed has other fields on the board") == 1);
}

TEST_CASE("compiled code: an asynchronous system can't give a component other fields by itself either") {
    using agent_test::Counter;
    AgentBoard b;
    World& w = *b.world;
    TypeDesc brought_by_agents = describe<Counter>();
    brought_by_agents.source = "struct Counter { unsigned long value; };";
    const TypeId counter = w.component(brought_by_agents);
    const Id id = w.create();
    w.set(id, Counter{7});
    std::vector<std::string> told;
    on_async_news(w, [&](const std::string&, Author, const std::string& what, bool) { told.push_back(what); });
    const auto start = [&](const CopyStart& copy) { return run_in_own_process(*b.shared, DV_TEST_ASYNC_SYSTEM, "brings another counter", copy); };
    async_system(w, "other", start, Author{kLocalDevice, kAuthor});
    REQUIRE(b.step_until([&] { return !told.empty() || w.store().find_type(brought_by_agents.name) != counter; }));
    CHECK(w.store().find_type(brought_by_agents.name) == counter);
    REQUIRE(w.get<Counter>(id));
    CHECK(w.get<Counter>(id)->value == 7);
    REQUIRE(told.size() == 1);
    CHECK_MESSAGE(told[0].find("the board can't have its " + brought_by_agents.name) != std::string::npos, told[0]);
    w.remove_system("other");
}

TEST_CASE("compiled code: a system that is off since it crashed doesn't stand in a component's way") {
    Board b;
    b.open_empty();
    b.take(b.defines("struct Speed { float x = 1; };\n"));
    host(b).compile("#include <cstdlib>\n" + b.adds_size("crashes", "if (s && s->x) std::abort();"), kOther);
    REQUIRE(b.step_until([&] { return !host(b).session().disabled.empty(); }));
    b.take("struct Speed { float y = 5; };\n");
    b.take(shows(b, "shows y", "y"));
    b.run(1);
    CHECK(b.count(b.shown) == 5);
}

TEST_CASE("compiled code: later code never gets what a refused snippet defined, also when another agent process compiles it") {
    Board b;
    b.open_empty();
    b.take(b.defines("struct Speed { float x = 1; };\n"));
    const CompileResult refused = sent(b, "struct Speed { int x = 1; };\nint value() { return 1; }\n");
    REQUIRE_FALSE(refused.ok);
    kill(node_run::agent_process(getpid()), SIGKILL);
    b.take("int value() { return 2; }\n");
    b.take(system_snippet("shows value", b.shown, "r->hz = float(value());"));
    b.run(1);
    CHECK(b.count(b.shown) == 2);
}
