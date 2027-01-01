#include <doctest/doctest.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

#include "agent/code_process_controller.hpp"
#include "agent/host.hpp"
#include "agent/protocol.hpp"
#include "agent/session_record.hpp"
#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"
#include "test_code_process.hpp"
#include "test_support.hpp"

using namespace dv;
using namespace dv::code_process;

namespace {

constexpr uint64_t kCrashingBehavior = 77;
constexpr int kHighFd = 100;

constexpr auto kHangDeadline = std::chrono::seconds(3);
// How long a test waits for a process to fall asleep or wake, and how long it watches one that must not wake.
constexpr auto kSoon = std::chrono::seconds(20);
constexpr auto kWatched = std::chrono::milliseconds(50);

HostSettings hang_settings() {
    HostSettings s = test_settings();
    s.compile_deadline = kHangDeadline;
    return s;
}

bool told(Host& h, const std::string& what) {
    for (const std::string& n : h.look().notices)
        if (n.find(what) != std::string::npos) return true;
    return false;
}

// A board with one entity carrying a counter, and its code process.
struct Board {
    std::unique_ptr<SharedWorld> shared;
    std::unique_ptr<World> board;
    std::unique_ptr<Host> host;
    Id element;
    std::vector<Crash> crashes;
    std::vector<LoadResult> loads;
    std::vector<CompileResult> compiled;
    std::vector<SessionState> sessions;

    explicit Board(HostSettings s = test_settings()) {
        shared = SharedWorld::create(0, test_place(), nullptr);
        REQUIRE(shared);
        board = board_world(*shared);
        World& w = *board;
        element = w.create();
        w.set(element, agent_test::Counter{1});
        w.step();
        host = std::make_unique<Host>(*shared, std::move(s));
        host->on_crash = [this](const Crash& c) { crashes.push_back(c); };
        host->on_loaded = [this](const LoadResult& r) { loads.push_back(r); };
        host->on_compiled = [this](const CompileResult& r) { compiled.push_back(r); };
        host->on_session = [this](const SessionState& s, SessionPart) { sessions.push_back(s); };
    }
    World& world() { return *board; }

    // Steps the board until `done`, as the board process does; false past the patience.
    template <class F> bool step_until(F&& done) {
        auto until = std::chrono::steady_clock::now() + kPatience;
        while (!done()) {
            if (std::chrono::steady_clock::now() > until) return false;
            host->poll();
            world().step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }
    bool attach() {
        return step_until([&] { return host->attached(); });
    }

    Waited call(uint32_t kind, const Writer& body) {
        if (body.size()) std::memcpy(host->message().data(), body.buf().data(), body.size());
        return host->call(kind, body.size());
    }
    Waited write(uint64_t value) {
        Writer b;
        b.id(element);
        b.u64(value);
        return call(agent_test::kWrite, b);
    }
    // Compiles and steps until the answer is back.
    CompileResult compile(const std::string& source) {
        uint64_t id = host->compile(source, 0);
        const CompileResult* got = nullptr;
        bool answered = step_until([&] {
            for (const CompileResult& r : compiled)
                if (r.id == id) got = &r;
            return got != nullptr;
        });
        REQUIRE(answered);
        return *got;
    }
};

// Whether the thread that answers turns, a process's first, is awake: its state in /proc.
bool awake(pid_t pid) {
    std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
    std::string stat((std::istreambuf_iterator<char>(f)), {});
    size_t name_end = stat.rfind(") ");
    return name_end != std::string::npos && stat[name_end + 2] == 'R';
}

template <class F> bool within(std::chrono::nanoseconds time, F&& happened) {
    auto until = std::chrono::steady_clock::now() + time;
    while (!happened()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

std::string extern_c(const char* name, int value) { return "extern \"C\" int " + std::string(name) + "() { return " + std::to_string(value) + "; }\n"; }

} // namespace

TEST_CASE("code process: portable code accepts only the same build, with or without LSE") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    std::string build = b.host->session().build;
    REQUIRE_FALSE(build.empty());
    if (build.ends_with(" with LSE")) build.resize(build.size() - 9);
    b.host->stop();
    HostSettings settings = test_settings();
    settings.with_agent = false;
    Host portable(*b.shared, settings);
    SessionState session;
    session.build = "portable:" + build;
    portable.set_session(std::move(session));
    portable.start();
    REQUIRE(within(kSoon, [&] { portable.poll(); b.world().step(); return portable.attached(); }));
    CHECK(portable.agent_process().pid() == 0);
    portable.stop();
    Host wrong(*b.shared, settings);
    session = {};
    session.build = "portable:another build";
    wrong.set_session(std::move(session));
    wrong.start();
    REQUIRE(within(kSoon, [&] { wrong.poll(); return told(wrong, "another version of DaVinci"); }));
    CHECK_FALSE(wrong.attached());
}

TEST_CASE("code process: an agentless host refuses another build before loading") {
    HostSettings settings = test_settings();
    settings.with_agent = false;
    Board b(settings);
    SessionState session;
    session.build = "another build";
    b.host->set_session(std::move(session));
    b.host->start();
    bool refused = false;
    REQUIRE(b.step_until([&] { return b.host->attached() || (refused = told(*b.host, "another version of DaVinci")); }));
    CHECK(refused);
    CHECK_FALSE(b.host->attached());
    CHECK(b.loads.empty());
}

TEST_CASE("code process: a wrong-build remote successor ends without stopping the running process") {
    HostSettings settings = test_settings();
    settings.with_agent = false;
    Board b(settings);
    b.host->start();
    REQUIRE(b.attach());
    const pid_t running = b.host->pid();
    bool refused = false;
    b.host->on_wrong_build = [&](const std::string&) { refused = true; };
    SessionState wrong;
    wrong.build = "another build";
    b.host->set_session(std::move(wrong));
    b.host->retire();
    REQUIRE(b.step_until([&] { return refused; }));
    CHECK(b.host->pid() == running);
    CHECK(b.write(7) == Waited::Answered);
    REQUIRE(b.step_until([&] { return !b.host->retiring(); }));
    b.host->set_session({});
    b.host->retire();
    REQUIRE(b.step_until([&] { return b.host->attached() && !b.host->retiring() && b.host->pid() != running; }));
}

TEST_CASE("code process: an agentless session keeps known behaviors only for the same snippet ID and source") {
    HostSettings settings = test_settings();
    settings.with_agent = false;
    Board b(settings);
    const std::string first("\0abcdefgh", 9), second("\0ijklmnop", 9), changed("\0qrstuvwx", 9);
    SessionState original;
    original.snippets.push_back(KeptSnippet{.source = first, .code = {std::byte{1}}, .id = 7, .behaviors = {11}, .functions = {12}});
    original.snippets.push_back(KeptSnippet{.source = second, .code = {std::byte{2}}, .id = 8, .behaviors = {21}, .functions = {22}});
    b.host->set_session(original);
    SessionState updated;
    updated.snippets.push_back(KeptSnippet{.source = first, .code = {std::byte{3}}, .id = 7});
    updated.snippets.push_back(KeptSnippet{.source = changed, .code = {std::byte{2}}, .id = 8});
    updated.snippets.push_back(KeptSnippet{.source = first, .code = {std::byte{1}}, .id = 9});
    b.host->set_session(updated);
    const auto& snippets = b.host->session().snippets;
    REQUIRE(snippets.size() == 3);
    CHECK(snippets[0].behaviors == std::vector<uint64_t>{11});
    CHECK(snippets[0].functions == std::vector<uint64_t>{12});
    CHECK(snippets[1].behaviors.empty());
    CHECK(snippets[1].functions.empty());
    CHECK(snippets[2].behaviors.empty());
    CHECK(snippets[2].functions.empty());
}

TEST_CASE("code process: a host without an agent attaches and takes turns") {
    HostSettings settings = test_settings();
    settings.with_agent = false;
    Board b(settings);
    SessionState session;
    KeptSnippet snippet;
    snippet.id = 1;
    snippet.code = {std::byte{1}};
    session.snippets.push_back(snippet);
    b.host->set_session(std::move(session));
    b.host->start();
    REQUIRE(b.attach());
    CHECK(b.host->session().snippets.front().code == snippet.code);
    CHECK(b.host->pid() > 0);
    CHECK(b.host->agent_process().pid() == 0);
    CHECK(b.write(7) == Waited::Answered);
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 7);
}

TEST_CASE("code process: an unreadable saved agent-code session is never saved over, and the Clang CLI is told") {
    Board b;
    World& w = b.world();
    board::Library lib(w);
    Id root = lib.open();
    Id holder = w.create(root);
    AgentSession unreadable{Hash128{0x1234, 0x5678}, {}};
    w.set(holder, unreadable);
    w.step();
    ScratchDir dir;
    std::string error;
    auto controller = CodeProcessController::open(*b.shared, w, root, dir.path, test_settings(), &error);
    REQUIRE_MESSAGE(controller, error);
    CHECK(told(controller->host(), "cannot be read"));
    controller->host().compile(extern_c("dv_not_saved", 1), 0);
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (controller->host().session().snippets.empty() && std::chrono::steady_clock::now() < until) {
        controller->poll();
        w.step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(controller->host().session().snippets.size() == 1);
    CHECK(w.get<AgentSession>(holder)->disabled == unreadable.disabled);
    size_t holders = 0;
    w.query<const AgentSession>().each([&](Handle, const AgentSession&) { ++holders; });
    CHECK(holders == 1);
}

TEST_CASE("code process: memory past the cap fails the snippet that asked for it, and the session goes on" * doctest::skip(kSanitized)) {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    CompileResult huge = b.compile("extern \"C\" char* dv_huge = new char[4ull << 30];\n");
    CHECK_FALSE(huge.ok);
    REQUIRE(b.attach());
    CompileResult after = b.compile(extern_c("dv_after_huge", 5));
    CHECK_MESSAGE(after.ok, after.diagnostics);
    CHECK(sources_of(b.host->session()) == std::vector<std::string>{extern_c("dv_after_huge", 5)});
}

TEST_CASE("code process: it says how much memory it holds, which the board process cannot read from /proc") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    CHECK(b.host->look().resident > 0);
    REQUIRE(b.compile(extern_c("dv_measured", 1)).ok);
    CHECK(b.host->look().resident > uint64_t(1) << 20);
}

TEST_CASE("code process: the board runs while it loads, and turns start once it attaches") {
    Board b;
    b.host->start();
    CHECK(b.host->state() == CodeProcessState::Starting);
    for (int i = 0; i < 3; ++i) b.world().step();
    REQUIRE(b.attach());
    CHECK(b.host->starts() == 1);

    Writer hello;
    hello.u32(0xC0FFEE);
    REQUIRE(b.call(agent_test::kEcho, hello) == Waited::Answered);
    CHECK(b.host->answer_kind() == agent_test::kEcho);
    REQUIRE(b.host->answer().size() == 4);
    CHECK(std::memcmp(b.host->answer().data(), hello.buf().data(), 4) == 0);
}

TEST_CASE("code process: what it writes during a turn is in the board's world, marked changed") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    REQUIRE(b.write(99) == Waited::Answered);
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 99);
    bool marked = false;
    for (const Change& c : b.world().step_changes()) marked |= c.id == b.element && c.type == b.world().type<agent_test::Counter>();
    CHECK(marked);
}

TEST_CASE("code process: a crash during a turn returns at once, names the behavior, and the code process comes back") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    REQUIRE(b.write(5) == Waited::Answered);

    Writer which;
    which.u64(kCrashingBehavior);
    CHECK(b.call(agent_test::kCrash, which) == Waited::Gone);
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].in_turn);
    CHECK(b.crashes[0].running == kCrashingBehavior);
    CHECK(b.crashes[0].what.find("signal") != std::string::npos);
    CHECK_FALSE(b.host->attached());

    // The behavior that crashed is disabled, the session says so, and the Clang CLI can read why.
    CHECK(b.host->disabled(kCrashingBehavior));
    REQUIRE(!b.sessions.empty());
    CHECK(b.sessions.back().disabled == std::vector<uint64_t>{kCrashingBehavior});
    StatusReport s = b.host->look();
    REQUIRE(s.notices.size() == 2);
    CHECK(s.notices[1].find("behavior 77 is disabled") != std::string::npos);
    CHECK(b.host->look().notices.empty());

    // The board is intact and keeps stepping; the first restart is at once.
    b.world().step();
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 5);
    REQUIRE(b.attach());
    CHECK(b.host->starts() == 2);
    REQUIRE(b.write(6) == Waited::Answered);
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 6);
}

TEST_CASE("code process: an answer bigger than a turn's message arrives whole, in parts") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    const size_t size = test_settings().turn_bytes * 3 + test_settings().turn_bytes / 2;
    Writer ask;
    ask.u64(size);
    REQUIRE(b.call(agent_test::kBig, ask) == Waited::Answered);
    CHECK(b.host->answer_kind() == agent_test::kBig);
    std::span<const std::byte> got = b.host->answer();
    REQUIRE(got.size() == size);
    bool same = true;
    for (size_t i = 0; i < size; ++i) same &= got[i] == std::byte(i % agent_test::kPattern);
    CHECK(same);
    // The next small answer comes in one part again.
    Writer hello;
    hello.u32(7);
    REQUIRE(b.call(agent_test::kEcho, hello) == Waited::Answered);
    CHECK(b.host->answer().size() == 4);
}

TEST_CASE("code process: a turn past its deadline ends the process, disables what ran, and the board goes on") {
    HostSettings s = test_settings();
    s.wait.deadline_ns = 300'000'000;
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    Writer slow;
    slow.u64(kCrashingBehavior);
    slow.u32(60'000);
    auto before = std::chrono::steady_clock::now();
    CHECK(b.call(agent_test::kSleep, slow) == Waited::Overdue);
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(30));
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].overdue);
    CHECK(b.crashes[0].in_turn);
    CHECK(b.crashes[0].what.find("turn deadline") != std::string::npos);
    CHECK(b.host->disabled(kCrashingBehavior));
    REQUIRE(b.attach());
    REQUIRE(b.write(3) == Waited::Answered);
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 3);
}

TEST_CASE("code process: a snippet that kills the process while loading leaves the session, so the next start loads") {
    Board b;
    std::string fatal = "#include <cstdlib>\nint crash_on_load = (std::abort(), 0);\n";
    b.host->set_session(session_of({extern_c("dv_load_one", 1), fatal, extern_c("dv_load_two", 2)}));
    b.host->start();
    REQUIRE(b.attach());
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].loading == (kLoadingSnippet | 1));
    CHECK(b.crashes[0].faulted == Faulted::Load);
    CHECK(sources_of(b.host->session()) == std::vector<std::string>{extern_c("dv_load_one", 1), extern_c("dv_load_two", 2)});
    REQUIRE(!b.sessions.empty());
    CHECK(b.sessions.back() == b.host->session());
    REQUIRE(!b.loads.empty());
    CHECK(b.loads.back().loaded == 2);
    bool told = false;
    for (const std::string& n : b.host->look().notices) told |= n.find("crash_on_load") != std::string::npos;
    CHECK(told);
}

TEST_CASE("code process: a crash between turns is noticed by the step's poll") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return !b.crashes.empty(); }));
    CHECK_FALSE(b.crashes[0].in_turn);
    CHECK(b.crashes[0].running == 0);
    REQUIRE(b.attach());
    CHECK(b.host->starts() == 2);
}

TEST_CASE("code process: a step wakes it early when the step before had a turn, and not when agent code runs nothing") {
    Board b;
    World& w = b.world();
    board::Library lib(w);
    Id root = lib.open();
    Id counted = w.create(root);
    w.set(counted, StepRate{0});
    ScratchDir dir;
    HostSettings s = test_settings();
    s.wait.awake_ns = 1'000'000'000;
    std::string error;
    auto controller = CodeProcessController::open(*b.shared, w, root, dir.path, s, &error);
    REQUIRE_MESSAGE(controller, error);
    auto step = [&] {
        controller->poll();
        w.step();
    };
    auto step_until = [&](auto done) {
        return within(kPatience, [&] {
            step();
            return done();
        });
    };
    REQUIRE(step_until([&] { return controller->host().attached(); }));
    pid_t pid = controller->host().pid();
    auto asleep = [pid] { return !awake(pid); };
    REQUIRE(within(kSoon, asleep));
    step();
    controller->poll();
    CHECK_FALSE(within(kWatched, [pid] { return awake(pid); }));

    controller->host().compile("#include \"davinci/framework.hpp\"\n#include \"agent/api.hpp\"\n"
                               "dv::code_process::system(\"beat\", [](dv::World& w) { w.write<dv::StepRate>(dv::Id(" +
                                   std::to_string(counted.v) + "ull))->hz += 1; });\n",
                               0);
    REQUIRE(step_until([&] { return w.has_system("beat"); }));
    step();
    float beats = w.get<StepRate>(counted)->hz;
    REQUIRE(within(kSoon, asleep));
    controller->poll();
    CHECK(within(kSoon, [pid] { return awake(pid); }));
    // No turn came of it: it sleeps again, and the next steps run the system once each, as ever.
    CHECK(within(kSoon, asleep));
    CHECK(w.get<StepRate>(counted)->hz == beats);
    for (int i = 0; i < 3; ++i) step();
    CHECK(w.get<StepRate>(counted)->hz == beats + 3);
    CHECK(controller->host().starts() == 1);
}

TEST_CASE("code process: crashes in a row back off before the next start") {
    HostSettings s = test_settings();
    s.restart.again = std::chrono::milliseconds(400);
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.host->starts() == 2; }));
    // Taken before the board process sees the crash, so the time it waits is never measured short.
    auto crashed = std::chrono::steady_clock::now();
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.crashes.size() == 2; }));
    REQUIRE(b.step_until([&] { return b.host->starts() == 3; }));
    CHECK(std::chrono::steady_clock::now() - crashed >= s.restart.again);
    REQUIRE(b.attach());
}

TEST_CASE("code process: the session's snippets are loaded before it attaches, every time it starts, and compiled only once") {
    Board b;
    b.host->set_session(session_of({extern_c("dv_loaded_one", 1), extern_c("dv_loaded_two", 2)}));
    b.host->start();
    REQUIRE(b.attach());
    REQUIRE(b.loads.size() == 1);
    CHECK(b.loads[0].loaded == 2);
    CHECK(b.loads[0].failed == 0);
    CHECK(b.host->agent_process().compiles() == 2);

    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.loads.size() == 2; }));
    CHECK(b.loads[1].loaded == 2);
    CHECK(b.host->agent_process().compiles() == 2);
}

TEST_CASE("code process: a source that no longer compiles gives its author a notice, and the others go on") {
    Board b;
    SessionState session = session_of({"int loads_no_more = no_such_name;\n", extern_c("dv_goes_on", 1)});
    session.snippets[0].agent = 7;
    b.host->set_session(session);
    b.host->start();
    REQUIRE(b.attach());
    CHECK(b.loads[0].failed == 1);
    CHECK(b.loads[0].loaded == 1);
    const StatusReport status = b.host->look();
    REQUIRE(status.notices.size() == 1);
    CHECK(status.notices[0].starts_with("for agent 7: "));
    CHECK(status.notices[0].find("no_such_name") != std::string::npos);
    CHECK_MESSAGE(b.compile("extern \"C\" int dv_uses_it() { return dv_goes_on(); }\n").ok, b.compiled.back().diagnostics);
}

TEST_CASE("code process: a failed snippet is undone entirely, its #include lines included") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    CHECK_FALSE(b.compile("#include <regex>\nint broken = ;\n").ok);
    // The session never saw <regex>, so code leaning on it fails.
    CompileResult leaning = b.compile("using Re = std::regex;\n");
    CHECK_FALSE(leaning.ok);
    CHECK(leaning.diagnostics.find("regex") != std::string::npos);
    CHECK(b.host->session().snippets.empty());
    CHECK(b.host->starts() == 1);
}

TEST_CASE("code process: what compiles joins the session; an error reports Clang's message and the session goes on") {
    Board b;
    b.host->start();
    CompileResult bad = b.compile("int broken = no_such_name;\n");
    CHECK_FALSE(bad.ok);
    CHECK(bad.diagnostics.find("no_such_name") != std::string::npos);
    CompileResult good = b.compile(extern_c("dv_after_error", 3));
    CHECK(good.ok);
    REQUIRE(b.host->session().snippets.size() == 1);
    CHECK(b.host->session().snippets[0].source == extern_c("dv_after_error", 3));

    // A new process after a crash loads exactly what compiled.
    size_t loads = b.loads.size();
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.loads.size() == loads + 1; }));
    CHECK(b.loads.back().loaded == 1);
    CHECK(b.loads.back().failed == 0);
}

TEST_CASE("code process: a snippet that kills the successor as it loads is dropped, the running one goes on, and what comes next compiles") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    std::string flag = "/tmp/dv-code-process-reload-trap-" + std::to_string(getpid());
    std::remove(flag.c_str());
    // Runs once fine; a fresh process loading it after the flag exists traps.
    std::string trap = "#include <cstdio>\nint reload_trap = [] { if (std::FILE* f = std::fopen(\"" + flag +
                       "\", \"r\")) { std::fclose(f); __builtin_trap(); } return 0; }();\n";
    REQUIRE(b.compile(trap).ok);
    std::FILE* f = std::fopen(flag.c_str(), "w");
    REQUIRE(f);
    std::fclose(f);
    const pid_t running = b.host->pid();
    b.host->retire();
    uint64_t later = b.host->compile(extern_c("dv_after_trap", 4), 0);
    bool done = b.step_until([&] { return b.compiled.size() == 2; });
    std::remove(flag.c_str());
    REQUIRE(done);
    CHECK(b.compiled[1].id == later);
    CHECK_MESSAGE(b.compiled[1].ok, b.compiled[1].diagnostics);
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].successor);
    CHECK(b.host->pid() == running);
    CHECK(sources_of(b.host->session()) == std::vector<std::string>{extern_c("dv_after_trap", 4)});
    // The next one has everything compiled again, without the snippet that went.
    kill(running, SIGKILL);
    REQUIRE(b.step_until([&] { return b.host->attached() && b.host->pid() != running; }));
    CHECK(b.loads.back().loaded == 1);
}

TEST_CASE("code process: a snippet that kills the process fails, stays out of the session, and the next one compiles") {
    Board b;
    b.host->start();
    REQUIRE(b.compile(extern_c("dv_before_crash", 1)).ok);
    CompileResult fatal = b.compile("#include <cstdlib>\nint crash_now = (std::abort(), 0);\n");
    CHECK_FALSE(fatal.ok);
    CHECK(fatal.diagnostics.find("while compiling it") != std::string::npos);
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.host->session().snippets.size() == 1);
    REQUIRE(b.compile(extern_c("dv_after_crash", 2)).ok);
    CHECK(b.host->session().snippets.size() == 2);
}

TEST_CASE("code process: retiring loads a fresh process beside the running one, which takes over at a step boundary") {
    Board b;
    b.host->start();
    REQUIRE(b.compile(extern_c("dv_kept_one", 1)).ok);
    REQUIRE(b.write(10) == Waited::Answered);
    pid_t old = b.host->pid();

    b.host->retire();
    CHECK(b.host->retiring());
    uint64_t held = b.host->compile(extern_c("dv_after_retire", 2), 0);
    // The running process keeps taking turns while its successor loads.
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (b.host->retiring()) {
        REQUIRE(std::chrono::steady_clock::now() < until);
        REQUIRE(b.host->attached());
        REQUIRE(b.write(11) == Waited::Answered);
        b.host->poll();
        b.world().step();
    }
    CHECK(b.host->pid() != old);
    CHECK(b.host->starts() == 2);
    CHECK(b.crashes.empty());
    REQUIRE(b.loads.size() == 2);
    CHECK(b.loads[1].loaded == 1);
    REQUIRE(b.step_until([&] { return !b.compiled.empty() && b.compiled.back().id == held; }));
    CHECK(b.compiled.back().ok);
    CHECK(b.host->session().snippets.size() == 2);
    REQUIRE(b.write(12) == Waited::Answered);
    CHECK(b.world().get<agent_test::Counter>(b.element)->value == 12);
}

TEST_CASE("code process: C++ sent while no code process runs waits for the next one") {
    HostSettings s = test_settings();
    s.restart.again = std::chrono::milliseconds(300);
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.host->starts() == 2; }));
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return b.host->state() == CodeProcessState::Waiting; }));
    CompileResult r = b.compile(extern_c("dv_while_away", 4));
    CHECK(r.ok);
    CHECK(b.host->starts() == 3);
}

TEST_CASE("code process: inherits only the world, the turn block and its control socket, nothing else the node has open") {
    // Like the node's iPad listener and a pipe, opened without close-on-exec.
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(listen(listener, 1) == 0);
    int pipe_fds[2];
    REQUIRE(pipe(pipe_fds) == 0);
    // Above the descriptors a code process is handed, which the spawn would overwrite anyway.
    auto high = [](int fd) {
        int moved = fcntl(fd, F_DUPFD, kHighFd);
        close(fd);
        return moved;
    };
    listener = high(listener);
    pipe_fds[0] = high(pipe_fds[0]);
    pipe_fds[1] = high(pipe_fds[1]);
    auto target = [](int fd) { return std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(fd)).string(); };
    std::string listener_target = target(listener), pipe_target = target(pipe_fds[0]);

    Board b;
    b.host->start();
    REQUIRE(b.attach());
    REQUIRE(b.call(agent_test::kDescriptors, Writer{}) == Waited::Answered);
    std::string fds(reinterpret_cast<const char*>(b.host->answer().data()), b.host->answer().size());
    CAPTURE(fds);
    CHECK(fds.find(listener_target) == std::string::npos);
    CHECK(fds.find(pipe_target) == std::string::npos);
    CHECK(fds.find("3 /memfd:davinci-world") != std::string::npos);
    CHECK(fds.find("4 /memfd:davinci-turns") != std::string::npos);
    close(listener);
    close(pipe_fds[0]);
    close(pipe_fds[1]);
}

TEST_CASE("code process: a crash on the load thread during a turn fails that snippet and disables no behavior") {
    HostSettings s = test_settings();
    s.wait.deadline_ns = 60'000'000'000;
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    const std::string flag = "/tmp/dv-code-process-starting-" + std::to_string(getpid());
    // It says that it starts, and crashes once the turn below runs.
    uint64_t id = b.host->compile("#include <cstdio>\n#include <cstdlib>\n#include <unistd.h>\nint crash_as_it_starts = (std::fclose(std::fopen(\"" + flag +
                                      "\", \"w\")), usleep(500000), std::abort(), 0);\n",
                                  0);
    REQUIRE(b.step_until([&] { return std::filesystem::exists(flag); }));
    std::filesystem::remove(flag);
    Writer busy;
    busy.u64(kCrashingBehavior);
    busy.u32(30'000);
    CHECK(b.call(agent_test::kSleep, busy) == Waited::Gone);
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].faulted == Faulted::Load);
    CHECK_FALSE(b.host->disabled(kCrashingBehavior));
    REQUIRE(b.step_until([&] { return !b.compiled.empty(); }));
    CHECK(b.compiled[0].id == id);
    CHECK_FALSE(b.compiled[0].ok);
    CHECK(b.compiled[0].diagnostics.find("while compiling it") != std::string::npos);
    CHECK(b.host->session().snippets.empty());
}

TEST_CASE("code process: a kill from outside blames nothing: no behavior disabled, no snippet dropped") {
    HostSettings s = test_settings();
    s.wait.deadline_ns = 60'000'000'000;
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    pid_t pid = b.host->pid();
    std::thread killer([pid] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        kill(pid, SIGKILL);
    });
    Writer busy;
    busy.u64(kCrashingBehavior);
    busy.u32(30'000);
    CHECK(b.call(agent_test::kSleep, busy) == Waited::Gone);
    killer.join();
    CHECK_FALSE(b.host->disabled(kCrashingBehavior));
    CHECK(b.host->session().disabled.empty());

}

TEST_CASE("code process: a kill from outside while a snippet loads leaves the snippet in the session") {
    Board b;
    std::string slow = "#include <unistd.h>\nint slow_to_load = (sleep(3), 0);\n";
    b.host->set_session(session_of({slow}));
    b.host->start();
    // Compiled, then loading.
    REQUIRE(b.step_until([&] { return !b.sessions.empty(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    kill(b.host->pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return !b.crashes.empty(); }));
    CHECK(b.crashes[0].faulted == Faulted::None);
    CHECK(sources_of(b.host->session()) == std::vector<std::string>{slow});
}

TEST_CASE("code process: a snippet that never finishes starting is stopped at the compile deadline, and the next one compiles") {
    Board b(hang_settings());
    b.host->start();
    REQUIRE(b.attach());
    auto before = std::chrono::steady_clock::now();
    CompileResult hung = b.compile("#include <unistd.h>\nint never = (sleep(1000), 0);\n");
    CHECK(std::chrono::steady_clock::now() - before < kHangDeadline * 5);
    CHECK_FALSE(hung.ok);
    CHECK(hung.diagnostics.find("compile deadline") != std::string::npos);
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].load_overdue);
    CHECK(told(*b.host, "compile deadline"));
    CompileResult fine = b.compile(extern_c("dv_after_hang", 1));
    CHECK(fine.ok);
    CHECK(sources_of(b.host->session()) == std::vector<std::string>{extern_c("dv_after_hang", 1)});
}

TEST_CASE("code process: compiles queued behind a hung one go to the next process") {
    Board b(hang_settings());
    b.host->start();
    REQUIRE(b.attach());
    uint64_t hung = b.host->compile("#include <unistd.h>\nint never = (sleep(1000), 0);\n", 0);
    uint64_t behind = b.host->compile(extern_c("dv_queued_behind", 2), 0);
    REQUIRE(b.step_until([&] { return b.compiled.size() == 2; }));
    CHECK(b.compiled[0].id == hung);
    CHECK_FALSE(b.compiled[0].ok);
    CHECK(b.compiled[1].id == behind);
    CHECK(b.compiled[1].ok);
}

TEST_CASE("code process: a snippet that never finishes loading is dropped, and the process attaches without it") {
    Board b(hang_settings());
    std::string hang = "#include <unistd.h>\nint never_loads = (sleep(1000), 0);\n";
    b.host->set_session(session_of({extern_c("dv_loads_fine", 1), hang}));
    b.host->start();
    REQUIRE(b.attach());
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].load_overdue);
    CHECK(sources_of(b.host->session()) == std::vector<std::string>{extern_c("dv_loads_fine", 1)});
    CHECK(told(*b.host, "never_loads"));
}

TEST_CASE("code process: a retire never waits forever on a hung compile or a hung load") {
    Board b(hang_settings());
    b.host->start();
    REQUIRE(b.attach());
    b.host->compile("#include <unistd.h>\nint never = (sleep(1000), 0);\n", 0);
    b.host->retire();
    REQUIRE(b.step_until([&] { return !b.host->retiring() && b.host->attached(); }));
    CHECK(b.host->session().snippets.empty());
}

TEST_CASE("code process: an answer in parts that never ends is cut off at the answer limit") {
    HostSettings s = test_settings();
    s.answer_limit = s.turn_bytes * 4;
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    Writer endless;
    endless.u32(uint32_t(s.turn_bytes));
    endless.u32(0);
    CHECK(b.call(agent_test::kEndlessParts, endless) == Waited::Broken);
    CHECK(b.host->answer().empty());
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].broken);
    CHECK(b.crashes[0].what.find("more than") != std::string::npos);
    REQUIRE(b.attach());
}

TEST_CASE("code process: an answer in slow parts is held to one deadline for the whole turn") {
    HostSettings s = test_settings();
    s.wait.deadline_ns = 500'000'000;
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    Writer slow;
    slow.u32(1024);
    slow.u32(100);
    auto before = std::chrono::steady_clock::now();
    CHECK(b.call(agent_test::kEndlessParts, slow) == Waited::Overdue);
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(5));
    CHECK(b.host->answer().empty());
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].overdue);
}

TEST_CASE("code process: a fault ends the turn at once and the process is killed, never waited on") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    pid_t old = b.host->pid();
    auto before = std::chrono::steady_clock::now();
    CHECK(b.call(agent_test::kFaultAndHang, Writer{}) == Waited::Gone);
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(1));
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].faulted == Faulted::Turn);
    CHECK(kill(old, 0) != 0);
}

TEST_CASE("code process: with core dumps kept, a faulted process finishes its dump on its own while the board goes on") {
    HostSettings s = test_settings();
    s.core_dumps = true;
    Board b(s);
    b.host->start();
    REQUIRE(b.attach());
    pid_t old = b.host->pid();
    CHECK(b.call(agent_test::kFaultAndHang, Writer{}) == Waited::Gone);
    REQUIRE(b.crashes.size() == 1);
    CHECK(b.crashes[0].what.find("core dump") != std::string::npos);
    // Still writing its dump, as far as the node can tell; a new process takes over meanwhile.
    CHECK(kill(old, 0) == 0);
    REQUIRE(b.attach());
    CHECK(b.host->pid() != old);
    // Once it ends, the next poll reaps it.
    kill(old, SIGKILL);
    REQUIRE(b.step_until([&] { return waitpid(old, nullptr, WNOHANG) < 0; }));
}

TEST_CASE("code process: the running one dying while a successor loads hands over to the successor, which attaches") {
    Board b;
    b.host->start();
    REQUIRE(b.attach());
    std::string flag = "/tmp/dv-code-process-slow-reload-" + std::to_string(getpid());
    std::remove(flag.c_str());
    // Loads at once the first time; a fresh process loading it after the flag exists takes two seconds.
    std::string slow = "#include <cstdio>\n#include <unistd.h>\nint slow_reload = [] { if (std::FILE* f = std::fopen(\"" + flag +
                       "\", \"r\")) { std::fclose(f); usleep(2000000); } return 0; }();\n";
    REQUIRE(b.compile(slow).ok);
    std::FILE* f = std::fopen(flag.c_str(), "w");
    REQUIRE(f);
    std::fclose(f);
    pid_t first = b.host->pid();
    b.host->retire();
    REQUIRE(b.step_until([&] { return b.host->starts() == 2; }));
    kill(first, SIGKILL);
    bool attached = b.step_until([&] { return b.host->attached() && b.host->pid() != first; });
    std::remove(flag.c_str());
    REQUIRE(attached);
    REQUIRE(b.crashes.size() == 1);
    CHECK_FALSE(b.crashes[0].successor);
    CHECK_FALSE(b.host->retiring());
    CHECK(b.host->starts() == 2);
    CHECK(sources_of(b.host->session()) == std::vector<std::string>{slow});
    CHECK(b.host->session().disabled.empty());
}

TEST_CASE("code process: started from a node thread that then ends, it lives on, attached") {
    Board b;
    std::thread([&] { b.host->start(); }).join();
    REQUIRE(b.attach());
    pid_t pid = b.host->pid();
    for (int i = 0; i < 20; ++i) {
        b.host->poll();
        b.world().step();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(b.crashes.empty());
    CHECK(b.host->attached());
    CHECK(b.host->pid() == pid);
    CHECK(b.host->starts() == 1);
}
