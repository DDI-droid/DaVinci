#include <doctest/doctest.h>

#include <xxhash.h>

#include <array>
#include <cmath>
#include <random>
#include <vector>

#include "agent_code.hpp"
#include "test_code_process.hpp"

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;

namespace {

// What agents' code of these tests starts with: two systems meet when both run at the same time, or give up.
const std::string kMeet = std::string("#include <atomic>\n#include <chrono>\n#include <cmath>\n#include <cstdlib>\n#include <thread>\n") + kHeaders + R"cpp(
using namespace dv;
using namespace dv::code_process;
bool passed(std::chrono::steady_clock::time_point from, int ms) { return std::chrono::steady_clock::now() - from > std::chrono::milliseconds(ms); }
void work(int ms) { for (const auto from = std::chrono::steady_clock::now(); !passed(from, ms);) {} }
std::atomic<int> here{0}, met{0};
bool meet() {
    const int before = met;
    if (++here == 2) {
        here = 0;
        ++met;
        return true;
    }
    for (const auto from = std::chrono::steady_clock::now(); met == before; std::this_thread::yield()) {
        if (!passed(from, 200)) continue;
        int alone = 1;
        if (here.compare_exchange_strong(alone, 0)) return false;
    }
    return true;
}
)cpp";

HostSettings on_threads(uint32_t threads) {
    HostSettings s = test_settings();
    s.threads = threads;
    return s;
}

// A board whose agents' code runs on so many threads, with one entity that has a StepRate, a SyncRate and a Placement.
struct QueryBoard : AgentBoard {
    Id e;
    explicit QueryBoard(uint32_t threads = 2) : QueryBoard(on_threads(threads)) {}
    explicit QueryBoard(HostSettings settings) : AgentBoard(std::move(settings)) {
        e = world->create(root, StepRate{0}, SyncRate{0}, Placement{});
        REQUIRE(attach());
    }
    float a() { return world->get<StepRate>(e)->hz; }
    float b() { return world->get<SyncRate>(e)->hz; }
    double c() { return world->get<Placement>(e)->pos.x; }
};

} // namespace

TEST_CASE("agent system: a system takes its queries and Commands at a snippet's top level and in a turn, as a function or a lambda, also in a fresh code process and after a restart") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
struct Made { int32_t by; };
void named(Query<StepRate> q) { q.each([](Id, StepRate& r) { r.hz += 1; }); }
static void hidden(Query<SyncRate, const StepRate> q) { q.each([](Id, SyncRate& s, const StepRate&) { s.hz += 1; }); }
system("top", [](Query<Placement> q) { q.each([](Id, Placement& p) { p.pos.x += 1; }); });
system("makes", [](Query<const Made> made, Query<const Placement, const SyncRate> q, Commands& c) {
    q.each([&](Id id, const Placement& p, const SyncRate&) { if (made.count() < 5) c.create(id, Made{int(p.pos.x)}, SyncRate{100}); });
});
once([](World& w) {
    w.system("named", named);
    w.system("hidden", hidden);
});
)cpp");
    const auto run_on = [&] {
        const float a = b.a(), s = b.b();
        const double c = b.c();
        steps(b, 10);
        CHECK(b.a() == a + 10);
        CHECK(b.b() == s + 10);
        CHECK(b.c() == c + 10);
    };
    b.step();
    run_on();
    size_t made = 0;
    b.world->query<const SyncRate>().each([&](Id id, const SyncRate& s) { made += s.hz >= 100 && b.world->parent(id) == b.e; });
    CHECK(made == 5);
    // One snippet later a function is still the same one.
    compile_as(b, 8, kHeaders + std::string("dv::code_process::once([](dv::World& w) { w.replace_system(\"named\", named); });\n"));
    reload(b);
    run_on();
    reopen(b);
    run_on();
    CHECK(info_of(*b.world, "hidden").author.agent == 7);
    CHECK(info_of(*b.world, "named").author.agent == 8);
    CHECK(b.notices("no longer loads") == 0);
}

TEST_CASE("agent system: two systems that read and write different components run at the same time") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
system("a", [](Query<StepRate> q) { const bool both = meet(); q.each([&](Id, StepRate& r) { r.hz += both; }); });
system("b", [](Query<SyncRate> q) { const bool both = meet(); q.each([&](Id, SyncRate& s) { s.hz += both; }); });
)cpp");
    CHECK(b.step_until([&] { return b.a() >= 5 || b.notices("crashed"); }));
    CHECK(b.a() >= 5);
    CHECK(b.b() == b.a());
}

TEST_CASE("agent system: two that clash never overlap and keep their order, while a third runs beside them") {
    QueryBoard b(4);
    compile_as(b, 7, kMeet + R"cpp(
std::atomic<int> inside{0};
template <int kTimes, int kPlus> void change(Query<StepRate> q) {
    const bool alone = ++inside == 1;
    work(1);
    q.each([&](Id, StepRate& r) { r.hz = alone ? std::fmod(r.hz * kTimes + kPlus, 1009.f) : -1e9f; });
    --inside;
}
system("one", change<3, 1>);
system("two", change<5, 2>);
system("beside", [](Query<SyncRate> q) { work(3); q.each([](Id, SyncRate& s) { s.hz += 1; }); });
)cpp");
    const float beside = b.b();
    for (int i = 0; i < 100; ++i) {
        const float one = std::fmod(b.a() * 3 + 1, 1009.f), two = std::fmod(one * 5 + 2, 1009.f);
        b.step();
        REQUIRE(b.a() == two);
    }
    CHECK(b.b() == beside + 100);
}

TEST_CASE("agent system: two that clash keep their order when the component they write gets another field") {
    QueryBoard b(4);
    const auto sum = [](const std::string& more) { return std::string(kHeaders) + "struct Sum { float v = 0;" + more + " };\n"; };
    compile_as(b, 7, sum(""));
    compile_as(b, 7, kMeet + R"cpp(
std::atomic<int> inside{0};
template <int kTimes, int kPlus> void change(Query<Sum> q) {
    const bool alone = ++inside == 1;
    work(1);
    q.each([&](Id, Sum& s) { s.v = alone ? std::fmod(s.v * kTimes + kPlus, 1009.f) : -1e9f; });
    --inside;
}
system("one", change<3, 1>);
system("two", change<5, 2>);
system("shows", [](Query<const Sum, StepRate> q) { q.each([](Id, const Sum& s, StepRate& r) { r.hz = s.v; }); });
once([](World& w) { w.query<const StepRate, const SyncRate>().each([&](Id id, const StepRate&, const SyncRate&) { w.set(id, Sum{}); }); });
)cpp");
    const auto in_order = [&](bool with_three) {
        for (int i = 0; i < 20; ++i) {
            const float three = with_three ? std::fmod(b.a() * 7 + 3, 1009.f) : b.a();
            const float one = std::fmod(three * 3 + 1, 1009.f), two = std::fmod(one * 5 + 2, 1009.f);
            b.step();
            REQUIRE(b.a() == two);
        }
    };
    b.step();
    in_order(false);
    compile_as(b, 7, sum(" float more = 0;"));
    in_order(false);
    // A new one that writes it runs after the others, and what "shows" shows is from before it.
    compile_as(b, 7, std::string(kHeaders) + "dv::code_process::system(\"three\", change<7, 3>);\n");
    b.step();
    in_order(true);
}

TEST_CASE("agent system: a system starts as soon as those it needs are done, while a longer one still runs, whichever of them was added first") {
    const std::string longer = "system(\"a\", [](Query<StepRate> q) { const bool both = meet(); q.each([&](Id, StepRate& r) { r.hz += both; }); });\n";
    const std::string needed = "system(\"b\", [](Query<SyncRate> q) { q.each([](Id, SyncRate& s) { s.hz += 1; }); });\n";
    std::string first_two;
    SUBCASE("the longer one") { first_two = longer + needed; }
    SUBCASE("the one that is needed") { first_two = needed + longer; }
    QueryBoard b;
    compile_as(b, 7, kMeet + first_two + R"cpp(
system("c", [](Query<const SyncRate, Placement> q) {
    const bool both = meet();
    q.each([&](Id, const SyncRate& s, Placement& p) { p.pos.x += both; p.pos.y = s.hz; });
});
)cpp");
    CHECK(b.step_until([&] { return b.a() >= 5 || b.notices("crashed"); }));
    CHECK(b.a() >= 5);
    CHECK(b.c() == b.a());
    CHECK(b.world->get<Placement>(b.e)->pos.y == b.b());
}

TEST_CASE("agent system: two long ones that each need a short one run at the same time") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
struct Ticks { float n = 0; };
system("b", [](Query<SyncRate> q) { q.each([](Id, SyncRate& s) { s.hz += 1; }); });
system("d", [](Query<Ticks> q) { q.each([](Id, Ticks& t) { t.n += 1; }); });
system("after b", [](Query<const SyncRate, StepRate> q) { const bool both = meet(); q.each([&](Id, const SyncRate&, StepRate& r) { r.hz += both; }); });
system("after d", [](Query<const Ticks, Placement> q) { const bool both = meet(); q.each([&](Id, const Ticks&, Placement& p) { p.pos.x += both; }); });
once([](World& w) { w.query<const StepRate, const SyncRate>().each([&](Id id, const StepRate&, const SyncRate&) { w.set(id, Ticks{}); }); });
)cpp");
    CHECK(b.step_until([&] { return b.a() >= 5 || b.notices("crashed"); }));
    CHECK(b.a() >= 5);
    CHECK(b.c() == b.a());
}

TEST_CASE("agent system: two short ones share a turn, also when nothing keeps them from running at the same time") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
std::atomic<std::thread::id> ran_on;
system("a", [](Query<StepRate> q) { ran_on = std::this_thread::get_id(); q.each([](Id, StepRate& r) { r.hz += 1; }); });
system("b", [](Query<SyncRate> q) { const bool same = ran_on.load() == std::this_thread::get_id(); q.each([&](Id, SyncRate& s) { s.hz += same; }); });
)cpp");
    // Each has its first turn alone.
    steps(b, 2);
    const float shared = b.b();
    CHECK(b.step_until([&] { return b.b() >= shared + 10; }));
}

TEST_CASE("agent system: a short one shares the turn of a long one when no other is long, as another thread would save nothing") {
    const std::string shorter = "system(\"short\", [](Query<StepRate> q) { ran_on = std::this_thread::get_id(); q.each([](Id, StepRate& r) { r.hz += 1; }); });\n";
    const std::string longer = "system(\"long\", [](Query<SyncRate> q) { work(1); const bool same = ran_on.load() == std::this_thread::get_id(); q.each([&](Id, SyncRate& s) { s.hz += same; }); });\n";
    std::string both;
    SUBCASE("the short one first") { both = shorter + longer; }
    SUBCASE("the long one first") { both = longer + shorter; }
    QueryBoard b;
    compile_as(b, 7, kMeet + "std::atomic<std::thread::id> ran_on;\n" + both);
    // Each has its first turn alone, and the long one may see where the short one ran a step before.
    steps(b, 3);
    const float shared = b.b();
    CHECK(b.step_until([&] { return b.b() >= shared + 10; }));
}

TEST_CASE("agent system: long ones that wait for each other stay with a short one on the first thread") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
std::atomic<std::thread::id> ran_on;
bool same() { return ran_on.load() == std::this_thread::get_id(); }
system("short", [](Query<StepRate> q) { ran_on = std::this_thread::get_id(); q.each([](Id, StepRate& r) { r.hz += 1; }); });
system("long", [](Query<SyncRate> q) { work(1); q.each([](Id, SyncRate& s) { s.hz += same(); }); });
system("after it", [](Query<const SyncRate, Placement> q) { work(1); q.each([](Id, const SyncRate&, Placement& p) { p.pos.x += same(); }); });
)cpp");
    // Each has its first turn alone.
    steps(b, 3);
    const float first = b.b();
    const double second = b.c();
    CHECK(b.step_until([&] { return b.b() >= first + 10; }));
    CHECK(b.step_until([&] { return b.c() >= second + 10; }));
}

TEST_CASE("agent system: each long one has the whole deadline of a turn, on one thread and where one waits for another") {
    std::string also;
    uint32_t threads = 2;
    SUBCASE("on one thread") { threads = 1; }
    SUBCASE("where each waits for the one before it") { also = ", Placement"; }
    QueryBoard b(threads);
    compile_as(b, 7, kMeet + R"cpp(
system("one", [](Query<StepRate)cpp" + also + R"cpp(> q) { work(400); q.each([](Id, StepRate& r, auto&...) { r.hz += 1; }); });
system("two", [](Query<SyncRate)cpp" + also + R"cpp(> q) { work(400); q.each([](Id, SyncRate& s, auto&...) { s.hz += 1; }); });
system("three", [](Query<Placement> q) { work(400); q.each([](Id, Placement& p) { p.pos.x += 1; }); });
)cpp");
    // Each has its first turn alone.
    b.step();
    const float one = b.a(), two = b.b();
    const double three = b.c();
    steps(b, 4);
    CHECK(b.a() == one + 4);
    CHECK(b.b() == two + 4);
    CHECK(b.c() == three + 4);
    CHECK(b.notices("past its deadline") == 0);
}

TEST_CASE("agent system: one that first used a component on another thread, in the turn before that got another field, never asks for the old ones again") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
struct Speed { float x = 1; };
system("beside", [](Query<StepRate> q) { work(1); q.each([](Id, StepRate& r) { r.hz += 1; }); });
system("gives", [](Query<const Placement, const SyncRate> q, Commands& c) {
    work(1);
    q.each([&](Id id, const Placement& p, const SyncRate&) { if (p.pos.x > 0) c.set(id, Speed{}); });
});
)cpp");
    steps(b, 3);
    REQUIRE(b.world->store().find_type("Speed") == kNoType);
    b.world->write<Placement>(b.e)->pos.x = 1;
    b.step();
    REQUIRE(b.world->store().find_type("Speed") != kNoType);
    // The new field comes before the next step.
    Host& host = b.code_process_controller->host();
    const size_t answered = b.compiled.size();
    host.compile(kHeaders + std::string("struct Speed { float x = 1; float y = 2; };\n"), 8);
    const auto until = std::chrono::steady_clock::now() + kPatience;
    for (; b.compiled.size() == answered && std::chrono::steady_clock::now() < until; std::this_thread::sleep_for(std::chrono::milliseconds(1))) host.poll();
    REQUIRE(b.compiled.size() == answered + 1);
    REQUIRE_MESSAGE(b.compiled.back().ok, b.compiled.back().diagnostics);
    steps(b, 5);
    CHECK(b.world->store().type(b.world->store().find_type("Speed")).size == 8);
    CHECK(b.notices("other fields") == 0);
}

TEST_CASE("agent system: of two that run together, the one that crashes or never ends is blamed and switched off, and what the other one changed is there") {
    std::string ends, steady_ms = "0";
    SUBCASE("a crash once the other has ended") { ends = "work(50); std::abort();"; }
    SUBCASE("a crash while the other still runs") {
        ends = "std::abort();";
        steady_ms = "50";
    }
    SUBCASE("an endless loop") { ends = "for (;;) work(1);"; }
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
std::atomic<int> times{0};
system("boom", [](Query<SyncRate> q) {
    const bool both = meet();
    q.each([&](Id, SyncRate& s) { s.hz += both; });
    if (!both || ++times < 3) return;
    )cpp" + ends + R"cpp(
});
system("steady", [](Query<const StepRate> q, Commands& c) {
    const bool both = meet();
    if (both) work()cpp" + steady_ms + R"cpp();
    q.each([&](Id id, const StepRate& r) { c.set(id, StepRate{r.hz + (both ? 1000 : 1)}); });
});
)cpp");
    REQUIRE(b.step_until([&] { return info_of(*b.world, "boom").crashed || info_of(*b.world, "steady").crashed; }));
    CHECK(info_of(*b.world, "boom").crashed);
    CHECK_FALSE(info_of(*b.world, "steady").crashed);
    CHECK(b.b() == 3);
    CHECK(int(b.a()) / 1000 == 3);
    CHECK(b.code_process_controller->host().session().disabled.size() == 1);
    CHECK(b.notices("system boom: its code crashed or ran past its deadline") == 1);
    REQUIRE(b.attach());
    const float a = b.a();
    steps(b, 5);
    CHECK(b.a() == a + 5);
    CHECK(b.b() == 3);
}

TEST_CASE("agent system: of short ones that share a turn, the one that crashes is blamed, those before it count and those after it go on once the code process is back") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
system("first", [](Query<StepRate> q) { q.each([](Id, StepRate& r) { r.hz += 1; }); });
system("boom", [](Query<SyncRate> q) { q.each([](Id, SyncRate& s) { if (++s.hz == 5) std::abort(); }); });
system("last", [](Query<Placement, const SyncRate> q) { q.each([](Id, Placement& p, const SyncRate&) { p.pos.x += 1; }); });
)cpp");
    REQUIRE(b.step_until([&] { return info_of(*b.world, "boom").crashed || b.b() > 5; }));
    CHECK(b.b() == 5);
    CHECK(b.a() == 5);
    CHECK(b.c() == 4);
    CHECK_FALSE(info_of(*b.world, "first").crashed);
    CHECK_FALSE(info_of(*b.world, "last").crashed);
    CHECK(b.notices("system boom: its code crashed or ran past its deadline") == 1);
    REQUIRE(b.attach());
    const float a = b.a();
    const double c = b.c();
    steps(b, 5);
    CHECK(b.a() == a + 5);
    CHECK(b.c() == c + 5);
    CHECK(b.b() == 5);
}

TEST_CASE("agent system: one whose turn a crash took away runs as soon as the code process is back, however seldom it does") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
system("boom", [](Query<SyncRate> q) { q.each([](Id, SyncRate& s) { if (++s.hz == 2) std::abort(); }); }, every(200));
system("seldom", [](Query<Placement, const SyncRate> q) { q.each([](Id, Placement& p, const SyncRate&) { p.pos.x += 1; }); }, every(200));
)cpp");
    for (int i = 0; b.b() < 2 && i < 100'000; ++i) b.world->step();
    REQUIRE(b.b() == 2);
    REQUIRE(b.c() == 1);
    REQUIRE(b.attach());
    steps(b, 2);
    CHECK(b.c() == 2);
}

TEST_CASE("agent system: what two that share a turn change and change back is recorded as in turns of their own") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
system("up", [](Query<StepRate> q) { q.each([](Id, StepRate& r) { r.hz += 1; }); });
system("down", [](Query<StepRate> q) { q.each([](Id, StepRate& r) { r.hz -= 1; }); });
)cpp");
    int changes = 0;
    b.world->system(World::Phase::Publish, "test.changes", [&](World& w) {
        for (const Change& c : w.step_changes()) changes += c.id == b.e && c.type == w.type<StepRate>();
    });
    steps(b, 2);
    changes = 0;
    steps(b, 10);
    CHECK(changes == 10);
    CHECK(b.a() == 0);
}

TEST_CASE("agent system: DaVinci's own that take queries run in their place between agents'") {
    QueryBoard b;
    const auto now = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
    // Nothing keeps "one" from running beside "own" but where it runs.
    compile_as(b, 7, kMeet + R"cpp(
double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
system("one", [](Query<Placement> q) {
    const double began = now();
    work(1);
    q.each([&](Id, Placement& p) { p.pos.x = began, p.pos.y = now(); });
});
)cpp");
    double began = 0, ended = 0, last_ended = 0;
    b.world->agent_system("own", [&](Query<StepRate> q) {
        began = now();
        q.each([](Id, StepRate& r) { r.hz += 1; });
        ended = now();
    });
    compile_as(b, 7, kMeet + "system(\"two\", [](Query<const StepRate, SyncRate> q) { q.each([](Id, const StepRate& r, SyncRate& s) { s.hz = r.hz; }); });\n");
    for (int i = 0; i < 30; ++i) {
        const float before = b.a();
        b.step();
        const Vec3d one = b.world->get<Placement>(b.e)->pos;
        REQUIRE(one.x > last_ended);
        REQUIRE(one.y < began);
        REQUIRE(b.a() == before + 1);
        REQUIRE(b.b() == b.a());
        last_ended = ended;
    }
}

TEST_CASE("agent system: new code that arrives while two systems are out runs from the next step on, and no step loses a turn") {
    QueryBoard b;
    const auto pair = [&](const std::string& call, const std::string& by) {
        return kMeet + call + "(\"a\", [](Query<StepRate> q) { work(3); q.each([](Id, StepRate& r) { r.hz += " + by + "; }); });\n" + call +
               "(\"b\", [](Query<SyncRate> q) { work(3); q.each([](Id, SyncRate& s) { s.hz += " + by + "; }); });\n";
    };
    compile_as(b, 7, pair("system", "1"));
    steps(b, 10);
    for (const float by : {2.f, 1.f, 2.f}) {
        const uint64_t id = b.code_process_controller->host().compile(pair("replace_system", std::to_string(by)), 7);
        const auto until = std::chrono::steady_clock::now() + kPatience;
        for (bool taken_over = false; !taken_over;) {
            const float a = b.a(), s = b.b();
            b.step();
            taken_over = std::any_of(b.compiled.begin(), b.compiled.end(), [&](const CompileResult& r) { return r.id == id; });
            REQUIRE(b.a() - a == (taken_over ? by : 3 - by));
            REQUIRE(b.b() - s == b.a() - a);
            REQUIRE(std::chrono::steady_clock::now() < until);
        }
    }
}

TEST_CASE("agent system: what Commands do comes before the next system and after those that run beside it, which never see half of it") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
system("reads", [](Query<const SyncRate, StepRate> q) {
    q.each([](Id, const SyncRate& s, StepRate& r) {
        const float before = s.hz;
        work(6);
        r.hz = s.hz == before && r.hz >= 0 ? s.hz : -1;
    });
});
system("sets", [](Query<const Placement> q, Commands& c) {
    work(1);
    q.each([&](Id id, const Placement& p) { c.set(id, SyncRate{float(p.pos.x) + 1}); });
});
system("after", [](Query<const SyncRate, Placement> q) { q.each([](Id, const SyncRate& s, Placement& p) { p.pos.x = s.hz; }); });
)cpp");
    for (int i = 0; i < 20; ++i) {
        const double c = b.c();
        b.step();
        REQUIRE(b.c() == c + 1);
        REQUIRE(b.b() == c + 1);
        REQUIRE(b.a() == c);
    }
}

namespace {

// Every row, value and parent of the entities of a random plan, in the store's own order, and what the steps recorded of them.
class Ends {
public:
    explicit Ends(World& world) : w_(world), types_{w_.type<agent_test::A>(), w_.type<agent_test::B>(), w_.type<agent_test::C>(), w_.type<agent_test::D>()} {
        w_.system(World::Phase::Publish, "test.record", [this](World&) {
            for (const Change& c : w_.step_changes())
                if (planned(c.type)) add(c.id, c.type, c.author.agent);
            for (const LoggedOp& o : w_.step_ops())
                if (planned(o.op.type)) add(o.op.op, o.op.type, o.op.id, o.op.other, o.author.agent);
        });
    }
    uint64_t now() {
        const Store& s = w_.store();
        for (size_t i = 1; i < s.tables.n; ++i) {
            const Table& t = s.tables[i];
            if (std::none_of(t.types, t.types + t.ntypes, [&](TypeId type) { return planned(type); })) continue;
            for (uint32_t row = 0; row < t.rows; ++row) add(t.ids[row], s.parent(t.ids[row]));
            for (uint32_t c = 0; c < t.ntypes; ++c)
                if (planned(t.types[c])) hash_ = XXH3_64bits_withSeed(t.cols[c].data, size_t(t.rows) * t.cols[c].elem, hash_);
        }
        return hash_;
    }

private:
    bool planned(TypeId t) const { return std::ranges::find(types_, t) != types_.end(); }
    template <class... Ts> void add(const Ts&... values) { ((hash_ = XXH3_64bits_withSeed(&values, sizeof(values), hash_)), ...); }

    World& w_;
    std::array<TypeId, 4> types_;
    uint64_t hash_ = 0;
};

void fill(World& w, uint32_t seed) {
    std::mt19937 random(seed);
    for (int i = 0; i < 200; ++i) {
        const Id e = w.create({}, agent_test::A{random()});
        if (i % 2) w.set(e, agent_test::B{random()});
        if (i % 3) w.set(e, agent_test::C{random()});
        if (i % 5) w.set(e, agent_test::D{random()});
    }
}

void remove_plan(World& w) {
    for (const World::SystemInfo& s : w.systems())
        if (s.name.starts_with("plan ")) w.remove_system(s.name);
    std::vector<Id> gone;
    const auto all = [&](Id id, const auto&) { gone.push_back(id); };
    w.query<const agent_test::A>().each(all);
    w.query<const agent_test::B>().each(all);
    w.query<const agent_test::C>().each(all);
    w.query<const agent_test::D>().each(all);
    for (const Id id : gone)
        if (w.alive(id)) w.destroy(id);
}

} // namespace

TEST_CASE("agent system: random plans of systems end in the same world with the same record on 1 to 8 threads") {
    constexpr uint32_t kPlans = 150;
    std::vector<uint64_t> on_one_thread;
    for (const uint32_t threads : {1, 2, 3, 8}) {
        CAPTURE(threads);
        QueryBoard b(threads);
        Ends ends(*b.world);
        std::vector<uint64_t> each;
        for (uint32_t seed = 1; seed <= kPlans; ++seed) {
            compile_as(b, 7, "extern \"C\" void agent_test_add_plan(unsigned seed);\nagent_test_add_plan(" + std::to_string(seed) + ");\n");
            fill(*b.world, seed);
            steps(b, 6);
            REQUIRE(b.notices("crashed") == 0);
            each.push_back(ends.now());
            remove_plan(*b.world);
        }
        if (on_one_thread.empty()) on_one_thread = each;
        CHECK(each == on_one_thread);
    }
}

TEST_CASE("agent system: code that can't take queries says so when it is compiled") {
    QueryBoard b;
    const CompileResult captures = b.compile(kMeet + "void add(World& w) { int n = 2; w.system(\"x\", [n](Query<StepRate> q) { q.each([&](Id, StepRate& r) { r.hz += n; }); }); }\n");
    CHECK_FALSE(captures.ok);
    CHECK(captures.diagnostics.find("a system or an observer is a plain function") != std::string::npos);
    const CompileResult beside = b.compile(kMeet + "system(\"x\", [](Query<StepRate>) {}, asynchronous);\n");
    CHECK_FALSE(beside.ok);
    const CompileResult odd = b.compile(kMeet + "system(\"x\", [](Query<StepRate>&, int) {});\n");
    CHECK_FALSE(odd.ok);
    CHECK(odd.diagnostics.find("a system takes World&, or queries by value and at most one Commands&") != std::string::npos);
}
