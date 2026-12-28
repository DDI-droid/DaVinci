// Code that has finished or was replaced, and that nothing uses, is neither loaded nor compiled again, so a long-lived board stays quick.
#include <signal.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "agent_board.hpp"
#include "node_support.hpp"

using namespace agent_board;

namespace {

constexpr int kMany = 1000;
// A board with that many finished snippets opens, and takes the next one, about as fast as an empty one.
constexpr auto kOpensIn = std::chrono::seconds(kSanitized ? 20 : 4);

using Steady = std::chrono::steady_clock;
double ms(Steady::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

Host& host(AgentBoard& b) { return b.code_process_controller->host(); }

double resident_mb(pid_t pid) {
    const std::string status = node_run::text_of("/proc/" + std::to_string(pid) + "/status");
    const size_t at = status.find("VmRSS:");
    return at == std::string::npos ? 0 : std::atof(status.c_str() + at + 6) / 1024;
}

// Counts what each code process loads.
void watch_loads(AgentBoard& b, std::vector<uint32_t>& loads) {
    host(b).on_loaded = [&loads, before = host(b).on_loaded](const LoadResult& r) {
        before(r);
        loads.push_back(r.loaded);
    };
}

void ok(const CompileResult& r) { REQUIRE_MESSAGE(r.ok, r.diagnostics); }

// Work that is done once, with a struct and a function that later code may use.
std::string piece(AgentBoard& b, int n) {
    const std::string i = std::to_string(n);
    return std::string(kHeaders) + "#include <string>\n#include <vector>\nstruct Note" + i + " { float at = " + i + "; };\nint words" + i +
           "(const std::string& text) { std::vector<std::string> all(3, text); return int(all.size()) + " + i + "; }\n" +
           "dv::code_process::once([](dv::World& w) { w.write<dv::StepRate>(" + id_of(b.other) + ")->hz += float(words" + i + "(\"a\") - " + i + "); });\n";
}

// An observer, of one entity or of all, that adds this much to an entity's rate each time a rate becomes 7.
std::string hears_rates(const std::string& name, Id counts, Id one, const std::string& by) {
    return std::string(kHeaders) + "dv::code_process::on_set<dv::StepRate>(" + (one ? id_of(one) + ", " : "") + "\"" + name +
           "\", [](dv::World& w, dv::Id id, const dv::StepRate& r) { if (r.hz == 7) w.write<dv::StepRate>(" + id_of(counts) + ")->hz += " + by + "; });\n";
}

// A snippet's namespace, as the names in its library contain it.
std::string space(uint32_t number) {
    const std::string own = "s" + std::to_string(number), each = std::to_string(own.size()) + own;
    return "4__dv" + each + each;
}

void start_again(AgentBoard& b) {
    const size_t starts = host(b).starts();
    kill(host(b).pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return host(b).starts() == starts + 1; }));
    REQUIRE(b.attach());
}

} // namespace

TEST_CASE("compiled code: run-once code that has finished and code that was replaced aren't loaded again, unless something uses them") {
    AgentBoard b;
    std::vector<uint32_t> loads;
    watch_loads(b, loads);
    REQUIRE(b.attach());
    ok(b.compile(piece(b, 1)));
    ok(b.compile(piece(b, 2)));
    ok(b.compile(system_snippet("runs", b.counted, "r->hz += 100;")));
    ok(b.compile(std::string(kHeaders) + "dv::code_process::replace_system(\"runs\", [](dv::World& w) { w.write<dv::StepRate>(" + id_of(b.counted) +
                 ")->hz += float(words2(\"a\")); });\n"));
    ok(b.compile("int only_defined() { return 1; }\n"));
    const Id knocked = b.world->create(b.root), brief = b.world->create(b.root);
    b.world->set(knocked, StepRate{0});
    for (const char* by : {"100", "1"}) ok(b.compile(hears_rates("hears", knocked, {}, by)));
    ok(b.compile(hears_rates("hears one", knocked, brief, "100")));
    ok(b.compile(std::string(kHeaders) + "dv::code_process::system(" + id_of(brief) + ", \"runs for one\", [](dv::World&, dv::Id) {});\n"));
    ok(b.compile(system_snippet("removed", b.counted, "r->hz += 0;")));
    b.step();
    CHECK(b.count(b.other) == 6);

    // The second piece is there for the system that uses its function; the first, the two that were replaced and the three whose systems and observer are gone have nothing left to do.
    b.world->destroy(brief);
    b.world->remove_system("removed");
    b.step();
    REQUIRE_FALSE(b.world->has_system("runs for one"));
    start_again(b);
    CHECK(loads.back() == 4);
    const float was = b.count();
    b.step();
    CHECK(b.count() == was + 5);
    CHECK(b.count(b.other) == 6);
    CHECK(b.notices("no longer") == 0);
    b.world->set(b.other, StepRate{7});
    b.step();
    CHECK(b.count(knocked) == 1);

    // Later code can keep a component that the first piece defines, for which that isn't loaded.
    const Id noted = b.world->create(b.root);
    b.world->set(noted, StepRate{0});
    ok(b.compile(system_snippet("keeps a note", noted, "if (const Note1* n = w.get<Note1>(" + id_of(noted) + ")) r->hz = n->at; else w.set(" + id_of(noted) + ", Note1{7});")));
    for (int i = 0; i < 2; ++i) b.step();
    CHECK(b.count(noted) == 7);
    start_again(b);
    CHECK(loads.back() == 5);

    // It can use all of the first piece again, which then stays.
    ok(b.compile(system_snippet("uses the first", b.other, "r->hz = float(words1(\"a\")) + Note1{}.at;")));
    b.step();
    CHECK(b.count(b.other) == 5);
    start_again(b);
    CHECK(loads.back() == 7);
    b.step();
    CHECK(b.count(b.other) == 5);
}

TEST_CASE("compiled code: a board with 1,000 finished snippets opens and compiles like an empty one") {
    AgentBoard b;
    std::vector<uint32_t> loads;
    REQUIRE(b.attach());
    ok(b.compile(piece(b, 0)));
    ok(b.compile(system_snippet("runs", b.counted, "r->hz += 1;")));
    b.step();
    // The finished one many times over, as if agents had sent that many.
    SessionState s = host(b).session();
    const KeptSnippet finished = s.snippets[0];
    compiler::Code code;
    REQUIRE(compiler::decode(finished.code, code));
    REQUIRE_FALSE(finished.behaviors.empty());
    const std::vector<std::string> names = code.names;
    const std::string own = space(code.number);
    for (uint32_t i = 0; i < kMany; ++i) {
        code.id = code.number = 100 + i;
        code.names = names;
        for (std::string& name : code.names)
            if (const size_t at = name.find(own); at != std::string::npos) name.replace(at, own.size(), space(code.number));
        KeptSnippet& k = s.snippets.emplace_back(finished);
        k.id = code.id;
        k.code = compiler::encode(code);
    }
    b.code_process_controller.reset();
    b.compiled.clear();
    b.open();
    host(b).set_session(s);
    watch_loads(b, loads);
    const auto opened = Steady::now();
    REQUIRE(b.attach());
    ok(b.compile(system_snippet("comes last", b.other, "r->hz = float(words0(\"a\"));")));
    b.step();
    const auto took = Steady::now() - opened;
    CHECK(b.count(b.other) == 3);
    CHECK(loads == std::vector<uint32_t>{1});
    CHECK(took < kOpensIn);
    std::printf("RESULT %d finished snippets: the board opens and runs one more in %.0f ms; the code process holds %.0f MB, the agent process %.0f MB\n", kMany, ms(took),
                resident_mb(host(b).pid()), resident_mb(node_run::agent_process(getpid())));
}

TEST_CASE("compiled code: a board that is compiled again for another build of DaVinci isn't taken for one that hangs, however many snippets it has") {
    constexpr int kSystems = 20;
    AgentBoard b;
    REQUIRE(b.attach());
    const auto from = Steady::now();
    for (int i = 0; i < kSystems; ++i) ok(b.compile(system_snippet("runs " + std::to_string(i), b.counted, "r->hz += 1;")));
    HostSettings settings = test_settings();
    settings.compile_deadline = std::chrono::milliseconds(int64_t(4 * ms(Steady::now() - from) / kSystems));
    SessionState s = host(b).session();
    s.build = "another build";
    b.code_process_controller.reset();
    b.open(settings);
    host(b).set_session(s);
    REQUIRE(b.attach());
    CHECK(b.notices("answered nothing for") == 0);
    const float was = b.count();
    b.step();
    CHECK(b.count() == was + kSystems);
}

// Printed, not checked: run with --no-skip --test-case="speed: *". Each size is a board of its own, whose snippets are all compiled for real.
TEST_CASE("speed: boards of 100, 300 and 1,000 run-once snippets" * doctest::skip()) {
    for (int n : {100, 300, 1000}) {
        AgentBoard b;
        REQUIRE(b.attach());
        const auto filling = Steady::now();
        for (int i = 0; i < n; ++i) {
            const uint64_t id = host(b).compile(piece(b, i), 0);
            while (b.compiled.empty() || b.compiled.back().id != id) b.step();
            ok(b.compiled.back());
        }
        const double filled = ms(Steady::now() - filling);
        const auto next = [&](const std::string& name) {
            const auto from = Steady::now();
            const uint64_t id = host(b).compile(system_snippet(name, b.counted, "r->hz += 1;"), 0);
            while (b.compiled.back().id != id) b.step();
            ok(b.compiled.back());
            return ms(Steady::now() - from);
        };
        next("settles");
        const double after = next("comes last");
        std::printf("RESULT %d run-once snippets: compiled in %.0f ms; one more runs after %.0f ms; the code process holds %.0f MB, the agent process %.0f MB\n", n, filled, after,
                    resident_mb(host(b).pid()), resident_mb(node_run::agent_process(getpid())));
        const SessionState s = host(b).session();
        size_t bytes = 0;
        for (const KeptSnippet& k : s.snippets) bytes += k.code.size();
        b.code_process_controller.reset();
        const auto opening = Steady::now();
        b.open();
        while (!host(b).attached()) b.step();
        const double attached = ms(Steady::now() - opening), first = next("first after opening");
        size_t kept = 0;
        for (const KeptSnippet& k : host(b).session().snippets) kept += k.code.size();
        std::printf("RESULT %d run-once snippets: the board opens in %.0f ms, one more runs %.0f ms later; the code process holds %.0f MB, the agent process %.0f MB; "
                    "%.1f MB of code were saved, now %.1f MB\n",
                    n, attached, first, resident_mb(host(b).pid()), resident_mb(node_run::agent_process(getpid())), double(bytes) / 1e6, double(kept) / 1e6);
        std::fflush(stdout);
    }
}

TEST_CASE("speed: a component that 10, 30 and 100 systems use gets a field" * doctest::skip()) {
    for (int n : {10, 30, 100}) {
        AgentBoard b;
        REQUIRE(b.attach());
        ok(b.compile(std::string(kHeaders) + "struct Speed { float x = 1; };\ndv::code_process::once([](dv::World& w) { w.set(" + id_of(b.counted) + ", Speed{2}); });\n"));
        for (int i = 0; i < n; ++i)
            ok(b.compile(system_snippet("uses " + std::to_string(i), b.counted, "if (w.get<Speed>(" + id_of(b.counted) + ")) r->hz += sizeof(Speed);")));
        std::vector<double> steps;
        const auto from = Steady::now();
        const uint64_t id = host(b).compile("struct Speed { float x = 1; float y = 5; };\n", 0);
        for (auto began = Steady::now(); b.compiled.back().id != id; began = Steady::now()) {
            b.step();
            steps.push_back(ms(Steady::now() - began));
        }
        ok(b.compiled.back());
        std::printf("RESULT a component that %d systems use gets a field: all of it runs after %.0f ms, and the longest step on the way took %.1f ms\n", n, ms(Steady::now() - from),
                    *std::max_element(steps.begin(), steps.end()));
        std::fflush(stdout);
    }
}
