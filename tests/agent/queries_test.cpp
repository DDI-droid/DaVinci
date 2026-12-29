#include <doctest/doctest.h>

#include <cmath>

#include "agent_code.hpp"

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

TEST_CASE("agent queries: a system takes its queries and Commands at a snippet's top level and in a turn, as a function or a lambda, also in a fresh code process and after a restart") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
struct Made { int32_t by; };
void named(Query<StepRate> q) { q.each([](Id, StepRate& r) { r.hz += 1; }); }
static void hidden(Query<SyncRate, const StepRate> q) { q.each([](Id, SyncRate& s, const StepRate&) { s.hz += 1; }); }
system("top", [](Query<Placement> q) { q.each([](Id, Placement& p) { p.pos.x += 1; }); });
system("makes", [](Query<const Made> made, Query<const Placement> q, Commands& c) {
    q.each([&](Id id, const Placement& p) { if (made.count() < 5) c.create(id, Made{int(p.pos.x)}, SyncRate{100}); });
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

TEST_CASE("agent queries: two systems that read and write different components run at the same time") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
system("a", [](Query<StepRate> q) { const bool both = meet(); q.each([&](Id, StepRate& r) { r.hz += both; }); });
system("b", [](Query<SyncRate> q) { const bool both = meet(); q.each([&](Id, SyncRate& s) { s.hz += both; }); });
)cpp");
    CHECK(b.step_until([&] { return b.a() >= 5 || b.notices("crashed"); }));
    CHECK(b.a() >= 5);
    CHECK(b.b() == b.a());
}

TEST_CASE("agent queries: two that clash never overlap and keep their order, while a third runs beside them") {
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

TEST_CASE("agent queries: a system starts as soon as those it needs are done, while a longer one still runs") {
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
system("a", [](Query<StepRate> q) { const bool both = meet(); q.each([&](Id, StepRate& r) { r.hz += both; }); });
system("b", [](Query<SyncRate> q) { q.each([](Id, SyncRate& s) { s.hz += 1; }); });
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

TEST_CASE("agent queries: of two that run together, the one that crashes or never ends is blamed and switched off, and what the other one changed is there") {
    std::string ends;
    SUBCASE("a crash") { ends = "std::abort();"; }
    SUBCASE("an endless loop") { ends = "for (;;) work(1);"; }
    QueryBoard b;
    compile_as(b, 7, kMeet + R"cpp(
std::atomic<int> times{0};
system("steady", [](Query<StepRate> q) { const bool both = meet(); q.each([&](Id, StepRate& r) { r.hz += both ? 1000 : 1; }); });
system("boom", [](Query<SyncRate> q) {
    const bool both = meet();
    q.each([&](Id, SyncRate& s) { s.hz += both; });
    if (!both || ++times < 3) return;
    work(50);
    )cpp" + ends + "\n});\n");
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

TEST_CASE("agent queries: new code that arrives while two systems are out runs from the next step on, and no step loses a turn") {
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

TEST_CASE("agent queries: what Commands do comes before the next system and after those that run beside it, which never see half of it") {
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

TEST_CASE("agent queries: code that can't take queries says so when it is compiled") {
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
