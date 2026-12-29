// The step handoff (doc, Q13): turn after turn against the same system in the board process, and at the node's pace. CI only.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "agent/api.hpp"
#include "agent/code_process.hpp"
#include "agent/code_process_controller.hpp"
#include "agent/host.hpp"
#include "davinci/bytes.hpp"
#include "davinci/lib/board.hpp"

namespace bench {
struct Body {
    dv::Vec3 pos, vel;
};
// How long each agent system works a turn; and, from them, their work so far and when the step's first turn began.
struct Load {
    uint64_t work_ns = 0;
    uint64_t spent_ns = 0;
    uint64_t first_at = 0;
};
// What the systems that take queries write: two that write the same one clash.
template <int> struct Own {
    double value = 0;
};
} // namespace bench
DV_FIELDS(bench::Body, pos, vel)
DV_FIELDS(bench::Load, work_ns, spent_ns, first_at)
DV_FIELDS(bench::Own<0>, value)
DV_FIELDS(bench::Own<1>, value)
DV_FIELDS(bench::Own<2>, value)
DV_FIELDS(bench::Own<3>, value)

// What the paced steps' snippets call in the code process: registers agent systems `from` up to `to`.
extern "C" void bench_add_systems(uint64_t load, int from, int to);
// ... and n systems of this kind, the numbers of Kind.
extern "C" void bench_add_kind(int kind, int n);

namespace {

using namespace dv;
using namespace dv::code_process;

enum : uint32_t { kEmpty = 1, kMove = 2 };
constexpr uint32_t kMaxRows = 100000;
constexpr int kWarmup = 200;
constexpr float kDt = 1.0f / 120;
constexpr auto kAttachPatience = std::chrono::seconds(120);

// The system both sides run: every body moves by its velocity, up to `rows` of them.
void move(World& w, uint32_t rows) {
    w.query<bench::Body>().each_chunk([&](size_t n, const Id*, bench::Body* b) {
        size_t k = std::min<size_t>(n, rows);
        for (size_t i = 0; i < k; ++i) {
            b[i].pos.x += b[i].vel.x * kDt;
            b[i].pos.y += b[i].vel.y * kDt;
            b[i].pos.z += b[i].vel.z * kDt;
        }
        rows -= uint32_t(k);
    });
}

// What the board process does after the step: reads what moved, as publishing does.
float read_back(World& w, uint32_t rows) {
    float s = 0;
    w.query<const bench::Body>().each_chunk([&](size_t n, const Id*, const bench::Body* b) {
        size_t k = std::min<size_t>(n, rows);
        for (size_t i = 0; i < k; ++i) s += b[i].pos.x + b[i].pos.y;
        rows -= uint32_t(k);
    });
    return s;
}

[[noreturn]] void run_as_code_process(int argc, char** argv) {
    run_code_process(argc, argv, [](CodeProcessRuntime& rt) {
        rt.on(kEmpty, [](auto) { return Answer{kEmpty, {}}; });
        rt.on(kMove, [&rt](std::span<const std::byte> call) {
            Reader r(call.data(), call.size());
            move(rt.world(), r.u32());
            return Answer{kMove, {}};
        });
    });
}

// The clock the turns themselves keep time with.
uint64_t now_ns() { return Turns::clock_ns(); }

struct Quantiles {
    double p50, p99, p999;
};

Quantiles quantiles(std::vector<double>& v) {
    std::sort(v.begin(), v.end());
    auto q = [&](double p) { return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))]; };
    return {q(0.5), q(0.99), q(0.999)};
}

volatile float g_sink;

void measure_turns(Host& host, World& w, const char* wait, int iters) {
    for (uint32_t rows : {0u, 10000u, kMaxRows}) {
        std::vector<double> turn, after;
        for (int i = 0; i < iters + kWarmup; ++i) {
            Writer b;
            b.u32(rows);
            std::memcpy(host.message().data(), b.buf().data(), b.size());
            uint64_t t0 = now_ns();
            if (host.call(rows ? kMove : kEmpty, b.size()) != Waited::Answered) {
                std::fprintf(stderr, "the code process died during a turn\n");
                std::exit(1);
            }
            uint64_t t1 = now_ns();
            g_sink = read_back(w, rows);
            uint64_t t2 = now_ns();
            if (i < kWarmup) continue;
            turn.push_back(double(t1 - t0) / 1000.0);
            after.push_back(double(t2 - t1) / 1000.0);
        }
        Quantiles t = quantiles(turn), a = quantiles(after);
        std::printf("RESULT handoff rows=%u wait=%s turn_us p50=%.2f p99=%.2f p999=%.2f | board_process_reads_after_us p50=%.2f p99=%.2f\n", rows, wait, t.p50,
                    t.p99, t.p999, a.p50, a.p99);
        std::fflush(stdout);
    }
}

void measure_in_process(World& w, int iters) {
    for (uint32_t rows : {0u, 10000u, kMaxRows}) {
        std::vector<double> sys, after;
        for (int i = 0; i < iters + kWarmup; ++i) {
            uint64_t t0 = now_ns();
            move(w, rows);
            uint64_t t1 = now_ns();
            g_sink = read_back(w, rows);
            uint64_t t2 = now_ns();
            if (i < kWarmup) continue;
            sys.push_back(double(t1 - t0) / 1000.0);
            after.push_back(double(t2 - t1) / 1000.0);
        }
        Quantiles s = quantiles(sys), a = quantiles(after);
        std::printf("RESULT in_process rows=%u system_us p50=%.2f p99=%.2f | reads_after_us p50=%.2f p99=%.2f\n", rows, s.p50, s.p99, a.p50, a.p99);
        std::fflush(stdout);
    }
}

// Steps at the node's pace: started 60 times a second, asleep in between.
constexpr auto kStepTime = std::chrono::nanoseconds(1000000000 / 60);
constexpr int kPacedSteps = 180, kPacedWarmup = 10, kRepeats = 7;
constexpr size_t kPacedReserve = size_t(1) << 32;
constexpr uint64_t kNsPerUs = 1000;

struct Waiting {
    const char* name;
    WaitSettings wait;
};

// A step's agent systems, the work of each, and the board process's own work before the first of them.
struct Asked {
    int systems;
    uint64_t work_us, ahead_us;
};

constexpr const char* kCostNames[] = {"added p50", "added p99", "first turn called at p50", "first turn starts late p50", "first turn starts late p99",
                                      "board process CPU", "code process CPU"};
// One repeat's costs in microseconds, CPU time per step.
using Costs = std::array<double, std::size(kCostNames)>;

[[noreturn]] void fail(const std::string& what) {
    std::fprintf(stderr, "%s\n", what.c_str());
    std::exit(1);
}

void work_for(uint64_t ns) {
    for (uint64_t until = now_ns() + ns; now_ns() < until;) {
    }
}

// In the code process: the entity with the load, and what each of the paced systems does with it.
Id load_id;

template <bool kFirst> void take_turn(World& w) {
    uint64_t begin = now_ns();
    auto l = w.write<bench::Load>(load_id);
    if (kFirst) l->first_at = begin;
    work_for(l->work_ns);
    l->spent_ns += now_ns() - begin;
}

// A step's systems on several threads: those that take the World, those that take queries, and A long, B short and C long after B, or with B first; two of them are A and B.
enum Kind : int { kWorld, kQueries, kChain, kShortFirst };

void take_world(World& w) {
    w.query<bench::Own<0>, const bench::Load>().each([](Id, bench::Own<0>& own, const bench::Load& l) { work_for(l.work_ns), ++own.value; });
}

template <int kOwn> void take_queries(Query<bench::Own<kOwn>, const bench::Load> q) {
    q.each([](Id, bench::Own<kOwn>& own, const bench::Load& l) { work_for(l.work_ns), ++own.value; });
}

void short_one(Query<bench::Own<1>> q) {
    q.each([](Id, bench::Own<1>& own) { ++own.value; });
}

void after_the_short_one(Query<bench::Own<2>, const bench::Own<1>, const bench::Load> q) {
    q.each([](Id, bench::Own<2>& own, const bench::Own<1>& before, const bench::Load& l) { work_for(l.work_ns), own.value += before.value; });
}

std::string name_of(int system) { return "bench.system" + std::to_string(system); }

// The CPU time a process has used, all threads; 0 is this one.
double cpu_us(pid_t pid) {
    clockid_t clock;
    timespec t{};
    if (clock_getcpuclockid(pid, &clock) != 0 || clock_gettime(clock, &t) != 0) fail("cannot read a process's CPU time");
    return double(t.tv_sec) * 1e6 + double(t.tv_nsec) / 1000.0;
}

// A board as the node opens it: the library's systems, then agent code's, in a world shared with its code process.
class PacedBoard {
public:
    PacedBoard(int place, const std::string& agent_program, const WaitSettings& wait, uint32_t threads = HostSettings{}.threads) : dir_("paced-board-" + std::to_string(place)) {
        std::string error;
        shared_ = SharedWorld::create(0, WorldPlace{WorldPlace::kDefaultAddress + size_t(place) * kPacedReserve, kPacedReserve}, &error);
        if (!shared_) fail(error);
        world_ = shared_->make_world();
        library_ = std::make_unique<board::Library>(*world_);
        Id root = library_->open();
        load_ = world_->create(root, bench::Load{}, bench::Own<0>{}, bench::Own<1>{}, bench::Own<2>{}, bench::Own<3>{});
        world_->system("bench.ahead", [this](World&) {
            uint64_t begin = now_ns();
            work_for(ahead_ns_);
            called_at_ = now_ns();
            ahead_spent_ = called_at_ - begin;
        });
        std::filesystem::create_directories(dir_);
        HostSettings s;
        s.program = "/proc/self/exe";
        s.agent_program = agent_program;
        s.wait = wait;
        s.threads = threads;
        controller_ = CodeProcessController::open(*shared_, *world_, root, dir_, s, &error);
        if (!controller_) fail(error);
        host().on_compiled = [this, before = host().on_compiled](const CompileResult& r) {
            if (before) before(r);
            if (!r.ok) fail(r.diagnostics);
            compiled_ = true;
        };
        step_until([this] { return host().attached(); });
    }

    void add_systems(int from, int to) {
        run_code("extern \"C\" void bench_add_systems(unsigned long load, int from, int to);\nbench_add_systems(" + std::to_string(load_.v) + "ul, " +
                 std::to_string(from) + ", " + std::to_string(to) + ");\n");
    }

    // The microseconds of a step with these systems, which work this long.
    Quantiles steps_with(Kind kind, int n, uint64_t work_us) {
        run_code("extern \"C\" void bench_add_kind(int kind, int n);\nbench_add_kind(" + std::to_string(kind) + ", " + std::to_string(n) + ");\n");
        world_->write<bench::Load>(load_)->work_ns = work_us * kNsPerUs;
        std::vector<double> took;
        auto next = std::chrono::steady_clock::now();
        for (int i = 0; i < kPacedWarmup + kPacedSteps; ++i) {
            const uint64_t begin = now_ns();
            step();
            if (i >= kPacedWarmup) took.push_back(double(now_ns() - begin) / 1000.0);
            next += kStepTime;
            std::this_thread::sleep_until(next);
        }
        for (int i = 0; i < n; ++i) world_->remove_system(name_of(i));
        return quantiles(took);
    }

    Costs measure(const Asked& a) {
        ahead_ns_ = a.ahead_us * kNsPerUs;
        world_->write<bench::Load>(load_)->work_ns = a.work_us * kNsPerUs;
        std::vector<double> added, called, late;
        double board_cpu = 0, code_cpu = 0;
        auto next = std::chrono::steady_clock::now();
        for (int i = 0; i < kPacedWarmup + kPacedSteps; ++i) {
            if (i == kPacedWarmup) {
                board_cpu = cpu_us(0);
                code_cpu = cpu_us(host().pid());
            }
            uint64_t spent = load().spent_ns;
            uint64_t begin = now_ns();
            step();
            uint64_t took = now_ns() - begin;
            if (i >= kPacedWarmup) {
                added.push_back(double(took - ahead_spent_ - (load().spent_ns - spent)) / 1000.0);
                called.push_back(double(called_at_ - begin) / 1000.0);
                late.push_back(a.systems ? double(load().first_at - called_at_) / 1000.0 : 0);
            }
            next += kStepTime;
            std::this_thread::sleep_until(next);
        }
        board_cpu = cpu_us(0) - board_cpu;
        code_cpu = cpu_us(host().pid()) - code_cpu;
        Quantiles add = quantiles(added), at = quantiles(called), first = quantiles(late);
        return {add.p50, add.p99, at.p50, first.p50, first.p99, board_cpu / kPacedSteps, code_cpu / kPacedSteps};
    }

private:
    void run_code(const std::string& source) {
        compiled_ = false;
        host().compile(source, 0);
        step_until([this] { return compiled_; });
    }
    Host& host() { return controller_->host(); }
    const bench::Load& load() { return *world_->get<bench::Load>(load_); }
    void step() { world_->step(); }
    template <class F> void step_until(F&& done) {
        auto until = std::chrono::steady_clock::now() + kAttachPatience;
        while (!done()) {
            if (std::chrono::steady_clock::now() > until) fail("the code process did not answer in time");
            step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    std::string dir_;
    std::unique_ptr<SharedWorld> shared_;
    std::unique_ptr<World> world_;
    std::unique_ptr<board::Library> library_;
    std::unique_ptr<CodeProcessController> controller_;
    Id load_;
    uint64_t ahead_ns_ = 0, ahead_spent_ = 0, called_at_ = 0;
    bool compiled_ = false;
};

std::string median_and_range(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    char text[64];
    std::snprintf(text, sizeof(text), "%.1f (%.1f-%.1f)", v[v.size() / 2], v.front(), v.back());
    return text;
}

void print_paced_header() {
    std::printf("Microseconds, median (lowest-highest) of %d repeats of %d steps at 60 a second; CPU time is per step of %.0f.\n\n", kRepeats, kPacedSteps,
                double(kStepTime.count()) / 1000.0);
    std::printf("| agent systems | each works | board process works first | waiting |");
    for (const char* name : kCostNames) std::printf(" %s |", name);
    std::printf("\n|---|---|---|---|");
    for (size_t i = 0; i < std::size(kCostNames); ++i) std::printf("---|");
    std::printf("\n");
}

void print_paced(const Asked& a, const Waiting& w, const std::vector<Costs>& repeats) {
    std::printf("| %d | %llu | %llu | %s |", a.systems, (unsigned long long)a.work_us, (unsigned long long)a.ahead_us, w.name);
    for (size_t i = 0; i < std::size(kCostNames); ++i) {
        std::vector<double> values;
        for (const Costs& c : repeats) values.push_back(c[i]);
        std::printf(" %s |", median_and_range(std::move(values)).c_str());
    }
    std::printf("\n");
    std::fflush(stdout);
}

// Every way of waiting takes its turn within each repeat, so a runner's slow spell falls on all of them.
void measure_paced(const std::string& agent_program, bool all) {
    std::vector<Waiting> waits = {{"turn 20, no early wake", WaitSettings{.turn_spin_ns = 20000, .awake_ns = 0}}, {"as built", WaitSettings{}}};
    // The first shows a late first turn and a code process that stays awake after its turns, the second a board process that sleeps during them.
    std::vector<Asked> asked = {{1, 0, 100}, {100, 30, 0}};
    if (all) {
        waits.push_back({"turn 200, no early wake", WaitSettings{.turn_spin_ns = 200000, .awake_ns = 0}});
        waits.push_back({"turn 1000, no early wake", WaitSettings{.turn_spin_ns = 1000000, .awake_ns = 0}});
        asked = {{0, 0, 0},  {1, 0, 0},   {1, 0, 100},  {1, 0, 500},  {1, 30, 0},    {1, 100, 0},
                 {10, 0, 0}, {10, 30, 0}, {10, 100, 0}, {100, 0, 0}, {100, 30, 0}, {100, 100, 0}};
    }
    std::vector<std::unique_ptr<PacedBoard>> boards;
    for (size_t i = 0; i < waits.size(); ++i) boards.push_back(std::make_unique<PacedBoard>(int(i), agent_program, waits[i].wait));
    print_paced_header();
    int systems = 0;
    for (const Asked& a : asked) {
        if (a.systems > systems)
            for (auto& b : boards) b->add_systems(systems, a.systems);
        systems = a.systems;
        std::vector<std::vector<Costs>> costs(waits.size());
        for (int r = 0; r < kRepeats; ++r)
            for (size_t i = 0; i < waits.size(); ++i) costs[i].push_back(boards[i]->measure(a));
        for (size_t i = 0; i < waits.size(); ++i) print_paced(a, waits[i], costs[i]);
    }
}

// What more threads give a step whose systems don't all clash; as many boards take turns within each repeat.
void measure_threads(const std::string& agent_program) {
    struct Row {
        const char* name;
        Kind kind;
        int systems;
        uint64_t work_us;
    };
    constexpr Row kRows[] = {{"none", kWorld, 0, 0},
                             {"1 short, takes the World", kWorld, 1, 0},
                             {"1 short, takes queries", kQueries, 1, 0},
                             {"100 short, take the World", kWorld, 100, 0},
                             {"100 short, take queries", kQueries, 100, 0},
                             {"1 short and 1 of 0.1 ms, take queries", kShortFirst, 2, 100},
                             {"1 of 0.1 ms and 1 short, take queries", kChain, 2, 100},
                             {"2 of 0.1 ms, take queries", kQueries, 2, 100},
                             {"4 of 0.1 ms, take queries", kQueries, 4, 100},
                             {"2 of 5 ms, take queries", kQueries, 2, 5000},
                             {"4 of 5 ms, take queries", kQueries, 4, 5000},
                             {"A 5 ms, B short, C 5 ms after B", kChain, 3, 5000},
                             {"B short, A 5 ms, C 5 ms after B", kShortFirst, 3, 5000}};
    constexpr uint32_t kThreads[] = {1, 2, 4};
    std::vector<std::unique_ptr<PacedBoard>> boards;
    for (const uint32_t threads : kThreads) boards.push_back(std::make_unique<PacedBoard>(int(boards.size()), agent_program, WaitSettings{}, threads));
    std::printf("Microseconds of a step, median (lowest-highest) of %d repeats of %d steps at 60 a second.\n\n| systems |", kRepeats, kPacedSteps);
    for (const uint32_t threads : kThreads) std::printf(" %u threads p50 | %u threads p99 |", threads, threads);
    std::printf("\n|---|---|---|---|---|---|---|\n");
    for (const Row& row : kRows) {
        std::vector<std::vector<double>> p50(boards.size()), p99(boards.size());
        for (int r = 0; r < kRepeats; ++r)
            for (size_t i = 0; i < boards.size(); ++i) {
                const Quantiles q = boards[i]->steps_with(row.kind, row.systems, row.work_us);
                p50[i].push_back(q.p50);
                p99[i].push_back(q.p99);
            }
        std::printf("| %s |", row.name);
        for (size_t i = 0; i < boards.size(); ++i) std::printf(" %s | %s |", median_and_range(p50[i]).c_str(), median_and_range(p99[i]).c_str());
        std::printf("\n");
        std::fflush(stdout);
    }
}

std::unique_ptr<Host> attached_host(SharedWorld& shared, const std::string& agent_program, WaitSettings wait) {
    HostSettings s;
    s.program = "/proc/self/exe";
    s.agent_program = agent_program;
    s.wait = wait;
    auto host = std::make_unique<Host>(shared, s);
    host->start();
    auto until = std::chrono::steady_clock::now() + kAttachPatience;
    while (!host->attached()) {
        if (std::chrono::steady_clock::now() > until) {
            std::fprintf(stderr, "the code process did not attach\n");
            std::exit(1);
        }
        host->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return host;
}

} // namespace

extern "C" void bench_add_systems(uint64_t load, int from, int to) {
    load_id = Id(load);
    for (int i = from; i < to; ++i) dv::code_process::system("bench.turn" + std::to_string(i), i == 0 ? take_turn<true> : take_turn<false>);
}

extern "C" void bench_add_kind(int kind, int n) {
    using dv::code_process::system;
    if (kind == kChain || kind == kShortFirst) {
        if (kind == kShortFirst) system(name_of(0), short_one);
        system(name_of(1), take_queries<0>);
        if (kind == kChain) system(name_of(0), short_one);
        if (n > 2) system(name_of(2), after_the_short_one);
        return;
    }
    for (int i = 0; i < n; ++i) {
        if (kind == kWorld) system(name_of(i), take_world);
        else if (i % 4 == 0) system(name_of(i), take_queries<0>);
        else if (i % 4 == 1) system(name_of(i), take_queries<1>);
        else if (i % 4 == 2) system(name_of(i), take_queries<2>);
        else system(name_of(i), take_queries<3>);
    }
}

int main(int argc, char** argv) {
    bool paced = false, all = false, threads = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--world") == 0) run_as_code_process(argc, argv);
        if (std::strcmp(argv[i], "--paced") == 0) paced = true;
        if (std::strcmp(argv[i], "--all") == 0) all = true;
        if (std::strcmp(argv[i], "--threads") == 0) threads = true;
    }
    std::string agent_program;
    int iters = 20000;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--agent-process") == 0) agent_program = argv[i + 1];
        if (std::strcmp(argv[i], "--steps") == 0) iters = std::atoi(argv[i + 1]);
    }
    if (paced || threads) {
        if (paced) measure_paced(agent_program, all);
        if (threads) measure_threads(agent_program);
        return 0;
    }
    std::string error;
    auto shared = SharedWorld::create(0, WorldPlace{}, &error);
    if (!shared) fail(error);
    std::unique_ptr<World> board = shared->make_world();
    World& w = *board;
    for (uint32_t i = 0; i < kMaxRows; ++i) w.set(w.create(), bench::Body{{float(i), 0, 0}, {1, 2, 3}});
    w.step();

    WaitSettings spin;
    measure_turns(*attached_host(*shared, agent_program, spin), w, "spin_then_sleep", iters);
    WaitSettings sleep_at_once{.spin_ns = 0, .turn_spin_ns = 0};
    measure_turns(*attached_host(*shared, agent_program, sleep_at_once), w, "sleep_at_once", iters);
    measure_in_process(w, iters);
    return 0;
}
