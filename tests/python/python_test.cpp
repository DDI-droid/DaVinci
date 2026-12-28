#include "python_board.hpp"

#include <cstring>
#include <set>
#include <utility>

#include "davinci/agent_types.hpp"

using namespace dv;
using namespace dv::process;
using namespace dv::process::test;
using namespace chart;

TEST_CASE("python: a training run pushes its loss at each of 1,000 steps, and the chart's entity has them all") {
    PythonBoard b;
    const Id chart = b.world.create(b.rig.root, LossCurve{});
    const Id program = b.run("training.py", {arg(chart)});
    std::set<uint32_t> counts;
    REQUIRE(b.until([&] {
        counts.insert(b.world.get<LossCurve>(chart)->count);
        return b.ended(program);
    }));
    b.finish(program, "training.py");
    const LossCurve& curve = *b.world.get<LossCurve>(chart);
    CHECK(curve.count == 1000);
    int wrong = 0;
    for (int i = 0; i < 1000; ++i) wrong += curve.values[i] != float(1.0 / (i + 1));
    CHECK(wrong == 0);
    // It came while the run went on, not all at its end.
    CHECK(counts.size() > 3);
}

TEST_CASE("python: two programs work on the board at once") {
    PythonBoard b;
    const Id one = b.world.create(b.rig.root, LossCurve{}), other = b.world.create(b.rig.root, LossCurve{});
    const Id programs[] = {b.run("training.py", {arg(one)}), b.run("training.py", {arg(other)})};
    for (const Id program : programs) b.finish(program, "training.py");
    CHECK(b.world.get<LossCurve>(one)->count == 1000);
    CHECK(b.world.get<LossCurve>(other)->count == 1000);
}

TEST_CASE("python: an agent's own component has its fields and its defaults") {
    PythonBoard b;
    TypeDesc written = describe<Run>();
    written.name = "Run";
    written.source = "struct Run { ... };";
    const TypeId own = register_agent_type(b.world, written);
    Run run;
    run.at = {1, 2, 3};
    run.rate = 0.25;
    std::strcpy(run.name, "first");
    run.chart = b.rig.root;
    run.picture = {7, 8};
    run.scores[2] = -5;
    const Id id = b.world.create(b.rig.root);
    b.world.set_raw(id, own, &run);
    b.finish(b.run("own_component.py", {arg(id), arg(b.rig.root)}), "own_component.py");

    const Run now = *static_cast<const Run*>(b.world.store().get(id, own));
    CHECK(now.at.x == 1);
    CHECK(now.at.y == 20);
    CHECK(now.rate == 0.125);
    CHECK(now.kind == 9);
    CHECK(std::string(now.name) == "second");
    CHECK(now.chart == id);
    CHECK(now.picture == Hash128{9, 8});
    CHECK(now.scores[0] == 4);
    CHECK(now.scores[2] == -5);
    const Run fresh = *static_cast<const Run*>(b.world.store().get(only_child(b.world, id), own));
    CHECK(fresh.rate == 0.5);
    CHECK(fresh.kind == 3);
    CHECK(fresh.scores[1] == 2);
}

TEST_CASE("python: its calls make, copy, move and delete entities as in C++") {
    PythonBoard b;
    const Id parent = b.world.create(b.rig.root);
    b.finish(b.run("calls.py", {arg(parent)}), "calls.py");
    // Left under the parent: one ball with a copy of it below, and no trace of what was deleted.
    const Id ball = only_child(b.world, parent);
    CHECK(b.world.get<Ball>(ball)->x == 5);
    CHECK_FALSE(b.world.has<Speed>(ball));
    CHECK(b.world.has<Asleep>(ball));
    const Id copy = only_child(b.world, ball);
    CHECK(b.world.get<Ball>(copy)->x == 3);
    CHECK(b.world.get<Speed>(copy)->y == 2);
    CHECK(b.world.get<Chosen>(copy)->number == 11);
}

TEST_CASE("python: it hears an event it waits for and sends one that the board hears") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root), other = b.world.create(b.rig.root);
    std::vector<Done> heard;
    b.world.on<Done>(id, "test.done", [&](World&, Id, const Done& done) { heard.push_back(done); });
    const Id program = b.run("events.py", {arg(id)});
    // It says that it listens by an event of its own.
    REQUIRE(b.until([&] { return heard.size() == 1 || b.ended(program); }));
    b.in_step([&](World& w) {
        w.send(other, Go{100});
        w.send(id, Go{41});
    });
    b.finish(program, "events.py");
    REQUIRE(heard.size() == 2);
    CHECK(heard[1].number == 42);
    CHECK(heard[1].loss == 0.5f);
}

TEST_CASE("python: wait returns after its time, and for its entity only") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{}), other = b.world.create(b.rig.root, Ball{});
    const Id program = b.run("waits.py", {arg(id)});
    REQUIRE(b.until([&] { return b.world.get<Ball>(id)->x == 1 || b.ended(program); }));
    // The other one changes all the time and wakes nobody.
    b.world.system("test.other", [&](World& w) { w.set(other, Ball{w.get<Ball>(other)->x + 1, 0}); });
    b.rig.run_for(std::chrono::milliseconds(500));
    b.in_step([&](World& w) { w.set(id, Ball{2, 0}); });
    b.finish(program, "waits.py");
}

TEST_CASE("python: a mistake is an exception that says what was wrong") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    b.finish(b.run("mistakes.py", {arg(id)}), "mistakes.py");
}

TEST_CASE("python: a program killed in the middle of a push leaves nothing half written") {
    constexpr int kBalls = 100000, kRounds = 5;
    int in_the_middle = 0;
    for (int round = 0; round < kRounds; ++round) {
        PythonBoard b;
        std::vector<Id> balls;
        for (int i = 0; i < kBalls; ++i) balls.push_back(b.world.create(b.rig.root, Ball{}));
        const Id program = b.run("half_push.py", {std::to_string(double(round + 1) / (kRounds + 1))});
        const bool came = b.until([&] { return b.ended(program); });
        INFO("half_push.py said: " << b.said("half_push.py"));
        REQUIRE(came);
        CHECK(b.rig.state(program)->signal == SIGALRM);
        REQUIRE(b.until([&] { return !b.has_program(); }));
        std::set<float> values;
        for (const Id ball : balls) values.insert(b.world.get<Ball>(ball)->x);
        CHECK(values.size() == 1);
        in_the_middle += values.contains(1);
        // Nobody is told of a crash: the program's entity says how it ended.
        CHECK(b.told.empty());
    }
    CHECK(in_the_middle > 0);
}

TEST_CASE("python: a program whose entity is deleted ends, and gives its copy back") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    const Id program = b.run("follows.py", {arg(id)});
    REQUIRE(b.until([&] { return b.world.get<Ball>(id)->x == 1 || b.ended(program); }));
    REQUIRE(b.has_program());
    b.in_step([&](World& w) { w.destroy(program); });
    CHECK(b.until([&] { return !b.has_program(); }));
    CHECK(b.told.empty());
    CHECK(b.world.get<Ball>(id)->x == 1);
}

TEST_CASE("python: what a program threw away with an exception isn't on the board, what it pushed is") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    const Id program = b.run("throws.py", {arg(id)});
    REQUIRE(b.until([&] { return b.ended(program); }));
    CHECK(b.rig.state(program)->exit_code == 1);
    CHECK(b.said("throws.py").find("no such model") != std::string::npos);
    CHECK(b.until([&] { return !b.has_program(); }));
    CHECK(b.world.get<Ball>(id)->x == 1);
    CHECK(b.told.empty());
}

TEST_CASE("python: a program that is asked to stop wakes from its wait, and can still hand in what it has") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    const Id program = b.run("stops.py", {arg(id)});
    REQUIRE(b.until([&] { return b.world.get<Ball>(id)->x == 1 || b.ended(program); }));
    b.in_step([&](World&) { b.rig.want(program, Wanted::Stopped); });
    b.finish(program, "stops.py");
    CHECK(b.world.get<Ball>(id)->x == 2);
}

TEST_CASE("python: a process that a program forks has a copy of its own") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    b.finish(b.run("forks.py", {arg(id)}), "forks.py");
    CHECK(b.world.get<Ball>(id)->x == 1);
    CHECK(b.world.get<Ball>(id)->y == 2);
}

TEST_CASE("python: what a program changes is in the name of the one who asked for the program") {
    PythonBoard b;
    const Id chart = b.world.create(b.rig.root, LossCurve{});
    b.world.step();
    std::set<uint16_t> authors;
    b.world.system(World::Phase::Publish, "test.authors", [&](World& w) {
        for (const Change& c : w.step_changes())
            if (c.id == chart) authors.insert(c.author.agent);
    });
    b.finish(b.run_for_agent("training.py", {arg(chart)}), "training.py");
    CHECK(authors == std::set<uint16_t>{kAgent});
}

TEST_CASE("python: what a program tells its author reaches the one who asked for the program") {
    std::vector<std::pair<uint16_t, std::string>> heard;
    PythonBoard b;
    on_async_news(b.world, [&](const std::string&, Author author, const std::string& what, bool) { heard.push_back({author.agent, what}); });
    b.finish(b.run_for_agent("tells.py"), "tells.py");
    CHECK(heard == std::vector<std::pair<uint16_t, std::string>>{{kAgent, "the loss went up"}});
}

TEST_CASE("python: a program that has no connection is told what it lacks") {
    PythonBoard b;
    LaunchSpec spec = b.rig.shell("env -u DAVINCI_BOARD \"$0\" -c 'import davinci; davinci.connect()'", "outside");
    const char* python = std::getenv("DV_PYTHON");
    spec.argv.push_back(python ? python : "python3");
    const Id program = b.rig.program(spec);
    REQUIRE(b.until([&] { return b.ended(program); }));
    CHECK(slurp(spec.log).find("only a program that DaVinci started") != std::string::npos);
}

TEST_CASE("python: ids and whole numbers as NumPy has them are as good as Python's own") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    b.finish(b.run("numpy_ids.py", {arg(id)}), "numpy_ids.py");
    CHECK(b.world.get<Ball>(id)->x == 2);
}

TEST_CASE("python: a component with a bool, an enum and a gap has its values and its defaults") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Valve{false, Mode::Fast, 0.5, 9});
    b.finish(b.run("valve.py", {arg(id)}), "valve.py");
    const Valve now = *b.world.get<Valve>(id);
    CHECK(!now.open);
    CHECK(now.mode == Mode::Off);
    CHECK(now.level == 0.25);
    CHECK(now.turns == 3);
}

TEST_CASE("python: a component that gets another field while a program runs is refused until the program gets it again") {
    PythonBoard b;
    const auto shape = [&](TypeDesc written) {
        written.name = "Shape";
        written.source = "struct Shape { ... };";
        return register_agent_type(b.world, written);
    };
    const TypeId before = shape(describe<Shape>());
    const Id id = b.world.create(b.rig.root);
    const Shape first;
    b.world.set_raw(id, before, &first);
    const Id program = b.run("layouts.py", {arg(id)});
    REQUIRE(b.until([&] { return static_cast<const Shape*>(b.world.store().get(id, before))->width == 2 || b.ended(program); }));
    TypeId after = kNoType;
    b.in_step([&](World& w) {
        after = shape(describe<TallShape>());
        const TallShape tall{3, 7};
        w.set_raw(id, after, &tall);
    });
    b.finish(program, "layouts.py");
    const TallShape now = *static_cast<const TallShape*>(b.world.store().get(id, after));
    CHECK(now.width == 3);
    CHECK(now.height == 8);
}

TEST_CASE("python: a program that can't hand in the rest at its end says so") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    const Id program = b.run_for_agent("let_go.py", {arg(id)});
    REQUIRE(b.until([&] { return b.world.get<Ball>(id)->x == 1 || b.ended(program); }));
    b.world.enable_author(kAgent, false);
    REQUIRE(b.until([&] { return b.ended(program); }));
    INFO(b.said("let_go.py"));
    CHECK(b.said("let_go.py").find("since the last push") != std::string::npos);
    CHECK(b.world.get<Ball>(id)->x == 1);
}

TEST_CASE("python: the end of a program hands in what a thread that has ended left, and says nothing of one that goes on") {
    for (const char* thread : {"has ended", "goes on"}) {
        PythonBoard b;
        const Id id = b.world.create(b.rig.root, Ball{});
        b.finish(b.run("threads.py", {arg(id), thread}), "threads.py");
        CHECK(b.said("threads.py") == "");
        CHECK(b.world.get<Ball>(id)->x == (thread == std::string("has ended") ? 1 : 0));
    }
}

TEST_CASE("python: a program whose agent was off for more than the grace is told so, and connects again") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    const Id program = b.run_for_agent("reconnects.py", {arg(id)});
    REQUIRE(b.until([&] { return b.world.get<Ball>(id)->x == 1 || b.ended(program); }));
    b.world.enable_author(kAgent, false);
    REQUIRE(b.until([&] { return b.said("reconnects.py").find("connecting again") != std::string::npos || b.ended(program); }));
    b.world.enable_author(kAgent, true);
    b.finish(program, "reconnects.py");
    CHECK(b.world.get<Ball>(id)->x == 2);
}

TEST_CASE("python: a signal handler runs while the program waits for its copy") {
    PythonBoard b;
    const Id id = b.world.create(b.rig.root, Ball{});
    const Id program = b.run("interrupted.py", {arg(id)});
    REQUIRE(b.rig.reaches(program, Doing::Running));
    CHECK(b.says("interrupted.py", "the handler ran"));
    b.finish(program, "interrupted.py");
    CHECK(b.world.get<Ball>(id)->x == 1);
}

TEST_CASE("python: a program that asks for many copies at once gets a few with each step") {
    PythonBoard b;
    const Id program = b.run("asks.py", {"open"});
    REQUIRE(b.rig.reaches(program, Doing::Running));
    REQUIRE(b.says("asks.py", "asked"));
    b.world.step();
    CHECK(b.programs() > 0);
    CHECK(b.programs() < 10);
    CHECK(b.until([&] { return b.programs() == 40; }));
}

TEST_CASE("python: a program whose sockets are full holds up no step") {
    PythonBoard b;
    b.finish(b.run("asks.py", {"full"}), "asks.py");
    CHECK(b.rig.longest_step < std::chrono::seconds(1));
}
