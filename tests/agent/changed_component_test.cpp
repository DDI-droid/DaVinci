// A component of agents' code gets other fields: the board's values and all code that uses it change together between two steps, or nothing does.
#include <signal.h>

#include <algorithm>
#include <string>
#include <vector>

#include "agent_board.hpp"

using namespace agent_board;

namespace {

constexpr int kStepsBefore = 50, kStepsAfter = 50;
constexpr uint16_t kAuthor = 7, kOther = 8;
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

    // Three systems and an observer that use it, each a snippet of its own.
    void fill(const std::string& speed = "struct Speed { float x = 1; };\n") {
        REQUIRE(attach());
        shown = world->create(root);
        world->set(shown, StepRate{0});
        const std::string first = "w.write<Speed>(" + id_of(counted) + ")->x += 1; w.write<dv::StepRate>(" + id_of(other) + ")->hz = float(s->x); w.send(" +
                                  id_of(counted) + ", Knock{1});";
        const std::string hears = std::string(kHeaders) + "dv::code_process::on<Knock>(\"hears\", [](dv::World& w, dv::Id id, const Knock&) { if (w.get<Speed>(id)) "
                                                          "w.write<dv::StepRate>(id)->hz += sizeof(Speed); });\n";
        for (const std::string& s : {defines(speed), adds_size("moves", first), adds_size("second"), adds_size("third"), hears}) {
            const CompileResult r = sent(*this, s);
            REQUIRE_MESSAGE(r.ok, r.diagnostics);
        }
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

    // How many of the steps had all four users at this size.
    size_t steps_at(float size) const { return size_t(std::count(added.begin(), added.end(), 4 * size)); }
    // Whether the x moved by one in each step.
    bool moved_on() const {
        for (size_t i = 1; i < moved.size(); ++i)
            if (moved[i] != moved[i - 1] + 1) return false;
        return true;
    }

private:
    float seen_ = 0;
};

// A snippet that brings a definition of its own, after its includes.
std::string with(const std::string& defined, const std::string& snippet) { return kHeaders + defined + snippet.substr(std::string(kHeaders).size()); }

// Shows a field of `counted`'s Speed on `shown`.
std::string shows(Board& b, const std::string& name, const std::string& field) {
    return system_snippet(name, b.shown, "if (const Speed* s = w.get<Speed>(" + id_of(b.counted) + ")) r->hz = float(s->" + field + ");");
}

} // namespace

TEST_CASE("compiled code: a component gets a field while three systems and an observer use it: all go on with their values, and no step sees old and new code") {
    Board b;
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

    // All of it is kept: for another code process, and for a board that opens again.
    const float x = b.count(b.other);
    SUBCASE("the code process starts again") {
        kill(host(b).pid(), SIGKILL);
        REQUIRE(b.step_until([&] { return host(b).starts() == 2; }));
    }
    SUBCASE("the board opens again") {
        b.code_process_controller.reset();
        b.open();
    }
    REQUIRE(b.attach());
    b.step();
    b.watch_from_here();
    b.run(kStepsAfter);
    CHECK(b.steps_at(kTwoFields) == size_t(kStepsAfter));
    CHECK(b.moved_on());
    CHECK(b.count(b.other) > x);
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
    REQUIRE(b.attach());
    b.shown = b.world->create(b.root);
    b.world->set(b.shown, StepRate{0});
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
    // Nothing asks for the old fields any more.
    CHECK(said == "");
    CHECK(host(b).starts() == 1);
}
