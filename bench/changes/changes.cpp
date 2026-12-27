// What it costs to count only what agents' code really changed: a main node with sync and saving on, an iPad over QUIC, and a loop in the code process. CI only.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "agent/behaviors.hpp"
#include "agent/board_process.hpp"
#include "agent/board_process_controller.hpp"
#include "davinci/bytes.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/save.hpp"
#include "jobs.hpp"
#include "quic/forest.hpp"
#include "scratch_dir.hpp"
#include "snippets.hpp"

namespace {

using namespace dv;
using namespace dv::board_process;
using namespace changes_bench;

enum : uint32_t { kLoopTurn = 1, kMemoryTurn = 2 };
constexpr uint32_t kGroups[] = {1000, 10000, 100000};
constexpr size_t kReserve = size_t(1) << 36;
constexpr uint32_t kNever = 1u << 30;

uint64_t now_ns() { return Turns::clock_ns(); }

double cpu_ns() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return double(t.tv_sec) * 1e9 + double(t.tv_nsec);
}

// This process's own memory, the shared world left out.
uint64_t private_bytes() {
    std::ifstream in("/proc/self/status");
    for (std::string line; std::getline(in, line);)
        if (line.starts_with("RssAnon:")) return std::stoull(line.substr(8)) * 1024;
    return 0;
}

template <class T> std::span<const std::byte> bytes_of(const T& v) { return std::as_bytes(std::span(&v, 1)); }

Answer number(uint32_t kind, uint64_t n) {
    Writer w;
    w.u64(n);
    return Answer{kind, {w.buf().begin(), w.buf().end()}};
}

// Main has no compare at a turn's end.
template <class W> void end_turn(W& w) {
    if constexpr (requires { w.end_turn(); }) w.end_turn();
}

// By themselves, so that their machine code can be read.
__attribute__((noinline)) void write_each(World& w, const std::vector<Id>& ids) {
    for (Id e : ids) change(*w.write<Placement>(e));
}
__attribute__((noinline)) void visit_each(World& w) {
    w.query<const In10000, Placement>().each([](Id, const In10000&, Placement& p) { change(p); });
}
__attribute__((noinline)) void visit_tracked(World& w) {
    uint32_t n = 0;
    w.query<const In10000, Placement>().each_tracked([&](Id, const In10000&, Mut<Placement> p) { if (++n % 64 == 0) change(*p); });
}
__attribute__((noinline)) void visit_chunk(World& w) {
    w.query<const In10000, Placement>().each_chunk([](size_t n, const Id*, const In10000*, Placement* p) {
        for (size_t i = 0; i < n; ++i) change(p[i]);
    });
}
__attribute__((noinline)) void visit_sparse(World& w) {
    w.query<const In10000, Loose>().each([](Id, const In10000&, Loose& l) { change(l); });
}

// The code process: the loop's turn times its behavior with everything a turn's end does.
[[noreturn]] void run_as_agent(int argc, char** argv) {
    run_board_process(argc, argv, [](BoardProcessRuntime& rt) {
        rt.on(kLoopTurn, [&rt](std::span<const std::byte> call) {
            Reader r(call.data(), call.size());
            const uint64_t behavior = r.u64();
            rt.world().rebind_types();
            const uint64_t from = now_ns();
            Behaviors::get().run_system(behavior, rt.world());
            rt.commands().take();
            end_turn(rt.world());
            return number(kLoopTurn, now_ns() - from);
        });
        rt.on(kMemoryTurn, [](auto) { return number(kMemoryTurn, private_bytes()); });
    });
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// Named numbers, each the median of what was added under its name, printed as one line of JSON.
struct Numbers {
    std::map<std::string, std::vector<double>> of;
    void add(const std::string& name, double v) { of[name].push_back(v); }
    void print() const {
        std::ostringstream out;
        out.precision(12);
        const char* before = "@{";
        for (const auto& [name, v] : of) {
            out << before << '"' << name << "\":" << median(v);
            before = ",";
        }
        std::cout << (of.empty() ? "@{" : out.str()) << "}" << std::endl;
    }
};

struct Counters {
    double sent = 0, saved = 0;
};

class Bench {
public:
    Bench() {
        std::string error;
        shared_ = SharedWorld::create(0, WorldPlace{WorldPlace::kDefaultAddress, kReserve}, &error);
        REQUIRE_MESSAGE(shared_, error);
        open_main();
        quic_test::Start pad;
        pad.tune = [](net::QuicConfig& config) { config.limits = net::default_limits(); };
        pad.sync.timing.summary_every = kNever;
        pad_ = quic_test::joining("bench-pad", MachineKind::IPad, main_, std::move(pad));
        quic_test::Forest forest{main_, {&pad_}};
        machine_ = quic_test::join(forest, pad_);
        make_entities();
        HostSettings settings;
        settings.program = "/proc/self/exe";
        settings.engine = DV_CLANG_ENGINE;
        code_ = BoardProcessController::open(*shared_, *w_, root_, code_dir_.path, settings, &error);
        REQUIRE_MESSAGE(code_, error);
        REQUIRE(until([&] { return code_->host().attached(); }));
        drain();
    }
    ~Bench() {
        code_.reset();
        saver_.reset();
        library_.reset();
        pad_.stop();
        main_.stop();
    }

    // A new history in an empty directory, so the bytes written before do not fill the disk.
    void save_anew() {
        saver_.reset();
        saves_ = std::make_unique<ScratchDir>();
        save::Config config;
        config.snapshot_every = kNever;
        config.snapshot_bytes = 0;
        saver_ = std::make_unique<save::Saver>(*w_, saves_->path, 7, config);
        saver_->flush();
    }

    void compile() {
        const std::string source = std::string("#include \"") + DV_BENCH_JOBS + "\"\n#include \"agent/api.hpp\"\n" + R"(
dv::board_process::system("bench.loop", [](dv::World& w) {
    changes_bench::Job job;
    w.query<const changes_bench::Job>().each([&](dv::Id, const changes_bench::Job& j) { job = j; });
    changes_bench::run(w, job);
});
)";
        std::optional<CompileResult> answer;
        code_->host().on_compiled = [&, before = code_->host().on_compiled](const CompileResult& r) {
            if (before) before(r);
            answer = r;
        };
        code_->host().compile(source, 0);
        REQUIRE(until([&] { return answer.has_value(); }));
        REQUIRE_MESSAGE(answer->ok, answer->diagnostics);
        REQUIRE(answer->registered.systems.size() == 1);
        behavior_ = answer->registered.systems.front().behavior;
        drain();
    }

    // One loop, by itself and within a whole step, `times` times.
    Numbers cell(const Job& job, int times) {
        Numbers out;
        for (int i = 0; i < times; ++i) {
            w_->set(job_, job);
            w_->collect(w_->author());
            out.add("loop_us", ask(kLoopTurn, bytes_of(behavior_)) / 1e3);
            const uint64_t looped = now_ns();
            w_->collect(w_->author());
            out.add("collect_us", double(now_ns() - looped) / 1e3);
            w_->set(job_, Job{});
            drain();

            const Counters before = counted();
            w_->set(job_, job);
            const double cpu = main_cpu_;
            out.add("step_us", main_step() / 1e3);
            w_->set(job_, Job{});
            drain();
            out.add("until_there_us", (main_cpu_ - cpu) / 1e3);
            const Counters after = counted();
            out.add("sent", after.sent - before.sent);
            out.add("saved", after.saved - before.saved);
        }
        return out;
    }

    // What a step costs that no agents' code takes part in: the main process's own loops, writes and changes of structure.
    Numbers plain() {
        Numbers out;
        for (int i = 0; i < 200; ++i) out.add("idle_step_us", main_step() / 1e3);
        const auto timed = [&](const char* name, auto&& run) {
            const uint64_t from = now_ns();
            run();
            out.add(name, double(now_ns() - from) / 1e3);
        };
        const auto finish = [&](const char* collected, const char* stepped) {
            if (collected) timed(collected, [&] { w_->collect(w_->author()); });
            if (stepped) out.add(stepped, main_step() / 1e3);
            drain();
        };
        for (int i = 0; i < 15; ++i) {
            timed("each_us", [&] { visit_each(*w_); });
            finish("collect_us", "step_us");
            timed("each_tracked_us", [&] { visit_tracked(*w_); });
            finish(nullptr, nullptr);
            timed("each_chunk_us", [&] { visit_chunk(*w_); });
            finish(nullptr, nullptr);
            timed("sparse_each_us", [&] { visit_sparse(*w_); });
            finish(nullptr, nullptr);
            timed("write_us", [&] { write_each(*w_, ids_); });
            finish(nullptr, nullptr);
            Placement at;
            at.pos.x = i;
            timed("set_us", [&] { for (Id e : ids_) w_->set(e, at); });
            finish(nullptr, nullptr);
            timed("make_and_delete_us", [&] {
                std::vector<Id> made;
                for (int k = 0; k < 1000; ++k) {
                    made.push_back(w_->create(root_));
                    w_->set(made.back(), Small{1});
                    w_->set(made.back(), Loose{1});
                }
                for (Id e : made) w_->destroy(e);
            });
            finish(nullptr, nullptr);
            timed("attach_and_detach_us", [&] {
                for (int k = 0; k < 1000; ++k) w_->add<In1000>(ids_[size_t(k)]);
                for (int k = 0; k < 1000; ++k) w_->remove<In1000>(ids_[size_t(k)]);
            });
            finish(nullptr, nullptr);
        }
        return out;
    }

    // From a snippet's source to its answer: compiled, loaded and its systems named.
    Numbers compile_time(int lines) {
        const std::string source = lines == 10 ? snippets::small(small_++) : snippets::large(large_++);
        std::optional<CompileResult> answer;
        const auto before = std::exchange(code_->host().on_compiled, {});
        code_->host().on_compiled = [&](const CompileResult& r) { answer = r; };
        const uint64_t from = now_ns();
        code_->host().compile(source, 0);
        while (!answer) code_->poll();
        Numbers out;
        out.add("compile_us", double(now_ns() - from) / 1e3);
        code_->host().on_compiled = before;
        REQUIRE_MESSAGE(answer->ok, answer->diagnostics);
        return out;
    }

    Numbers memory() {
        Numbers out;
        out.add("code_process", ask(kMemoryTurn, {}));
        out.add("main_process", double(private_bytes()));
        out.add("world_heap", double(w_->store().arena->used()));
        return out;
    }

private:
    // The parts in the order the node opens them: the network, the library, saving, sync.
    void open_main() {
        main_.world = shared_->make_world();
        w_ = main_.world.get();
        register_framework(*w_);
        net::NetworkConfig network;
        network.main = true;
        net::QuicConfig config = quic_test::make_config(quic_test::make_identity("bench-main"), {"127.0.0.1:0"});
        config.accept_peer = net::Network::peer_hook(true);
        config.limits = net::default_limits();
        main_.stack = std::make_unique<net::QuicStack>(std::move(config));
        REQUIRE_MESSAGE(main_.stack->error().empty(), main_.stack->error());
        main_.network = std::make_unique<net::Network>(*w_, *main_.stack, network);
        REQUIRE_MESSAGE(main_.network->error().empty(), main_.network->error());
        library_ = std::make_unique<board::Library>(*w_);
        root_ = library_->open();
        save_anew();
        // Hash checks come once a second whatever the way; here they would fall into some steps and not others.
        sync::SyncConfig settings;
        settings.main = true;
        settings.timing.summary_every = kNever;
        main_.sync = std::make_unique<sync::TreeSync>(*w_, *main_.network, settings);
    }
    double main_step() {
        const double cpu = cpu_ns();
        const uint64_t from = now_ns();
        w_->step();
        const uint64_t to = now_ns();
        main_cpu_ += cpu_ns() - cpu;
        return double(to - from);
    }
    template <class Done> bool until(Done&& done) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(120);
        while (!done()) {
            if (std::chrono::steady_clock::now() > end) return false;
            w_->step();
            pad_.world->step();
        }
        return true;
    }
    // Steps until the iPad holds everything up to now: a value written last has reached it.
    void drain() {
        w_->set(beat_, Small{++beats_});
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(120);
        const auto there = [&] {
            const Small* s = pad_.world->get<Small>(beat_);
            return s && s->value == beats_;
        };
        while (!there()) {
            REQUIRE(std::chrono::steady_clock::now() < end);
            if (code_) main_step();
            else w_->step();
            pad_.world->step();
        }
    }
    double ask(uint32_t kind, std::span<const std::byte> call) {
        std::copy(call.begin(), call.end(), code_->host().message().begin());
        REQUIRE(code_->host().call(kind, call.size()) == Waited::Answered);
        const std::span<const std::byte> answer = code_->host().answer();
        Reader r(answer.data(), answer.size());
        return double(r.u64());
    }
    Counters counted() {
        saver_->flush();
        Counters c;
        for (const auto& f : std::filesystem::recursive_directory_iterator(saves_->path))
            if (f.is_regular_file()) c.saved += double(f.file_size());
        const auto stats = main_.stack->link_stats(main_.network->link_of(machines::end_to(*w_, kMainMachine, machine_)));
        REQUIRE(stats);
        c.sent = double(stats->record_stream_bytes);
        return c;
    }
    template <class In> void make_group(Id board, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) {
            const Id e = w_->create(board);
            Placement at;
            at.pos = {double(i % 1000) * 10, double(i / 1000) * 10, 0};
            w_->set(e, at);
            w_->set(e, Small{float(i)});
            w_->set(e, Big{});
            w_->add<In>(e);
            if (n != 10000) continue;
            w_->set(e, Loose{float(i)});
            ids_.push_back(e);
        }
        drain();
    }
    void make_entities() {
        const Id board = machines::board_of(*w_, machine_);
        REQUIRE(board);
        job_ = w_->create(root_);
        w_->set(job_, Job{});
        beat_ = w_->create(board);
        make_group<In1000>(board, kGroups[0]);
        make_group<In10000>(board, kGroups[1]);
        make_group<In100000>(board, kGroups[2]);
    }

    ScratchDir code_dir_;
    std::unique_ptr<ScratchDir> saves_;
    std::unique_ptr<SharedWorld> shared_;
    World* w_ = nullptr;
    std::unique_ptr<board::Library> library_;
    std::unique_ptr<save::Saver> saver_;
    quic_test::Machine main_, pad_;
    std::unique_ptr<BoardProcessController> code_;
    Id root_, machine_, job_, beat_;
    std::vector<Id> ids_;
    uint64_t behavior_ = 0;
    float beats_ = 0;
    double main_cpu_ = 0;
    // The next snippet of each size; a small one names a function of the one before.
    int small_ = 0, large_ = 1000;
};

} // namespace

// Answers one command a line, so that several programs can measure the same thing by turns.
TEST_CASE("serve") {
    Bench bench;
    std::cout << "@{\"ready\":1}" << std::endl;
    for (std::string line; std::getline(std::cin, line);) {
        std::istringstream in(line);
        std::string what;
        in >> what;
        if (what == "compile") bench.compile(), Numbers{}.print();
        if (what == "save_anew") bench.save_anew(), Numbers{}.print();
        if (what == "plain") bench.plain().print();
        if (what == "memory") bench.memory().print();
        if (what == "compile_time") {
            int lines = 0;
            in >> lines;
            bench.compile_time(lines).print();
        }
        if (what == "cell") {
            Job job;
            int times = 0;
            in >> job.kind >> job.rows >> job.how >> job.first >> job.every >> times;
            bench.cell(job, times).print();
        }
    }
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i)
        if (std::string(argv[i]) == "--world") run_as_agent(argc, argv);
    return doctest::Context(argc, argv).run();
}
