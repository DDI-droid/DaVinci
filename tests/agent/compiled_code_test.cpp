// Agents' code is compiled once, in the agent process; the code process loads what came of it and runs it.
#include <signal.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <utility>

#include "agent_board.hpp"
#include "compiler/snippets.hpp"
#include "node_support.hpp"

using namespace agent_board;

namespace {

// Compiling is slower beside the sanitizers, and a smaller board shows the same.
constexpr int kBoard = kSanitized ? 15 : 100;
// How long agents' systems may stand still when the code process starts again, whatever the board has.
constexpr auto kBackAtOnce = std::chrono::seconds(kSanitized ? 10 : 2);
// What a process without LLVM needs at most.
constexpr uint64_t kWithoutLlvm = uint64_t(60) << 20;

double ms(std::chrono::nanoseconds time) { return std::chrono::duration<double, std::milli>(time).count(); }

Host& host(AgentBoard& b) { return b.code_process_controller->host(); }

pid_t agent_process() { return node_run::agent_process(getpid()); }

// What a process holds in memory, in MB.
double resident_mb(pid_t pid) {
    const std::string status = node_run::text_of("/proc/" + std::to_string(pid) + "/status");
    const size_t at = status.find("VmRSS:");
    return at == std::string::npos ? 0 : std::atof(status.c_str() + at + 6) / 1024;
}

// A snippet of the compiler's tests, calling what agents' code calls.
std::string for_agents(std::string text) {
    for (const auto& [theirs, ours] : {std::pair{"compiler/api.hpp", "agent/api.hpp"}, std::pair{"test::system", "dv::code_process::system"}})
        for (size_t at; (at = text.find(theirs)) != std::string::npos;) text.replace(at, std::strlen(theirs), ours);
    return text;
}

// Adds a snippet, whose systems run in the step its answer comes in. Before it the agent process has time to take in the one before.
double sent_to_run_ms(AgentBoard& b, const std::string& source) {
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1); std::chrono::steady_clock::now() < until;) b.step();
    const auto sent = std::chrono::steady_clock::now();
    const CompileResult r = b.compile(source);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    return ms(std::chrono::steady_clock::now() - sent);
}

// The same code process as another build of DaVinci: its program with another mark of its linker.
std::string other_build(AgentBoard& b) {
    const std::string mark = host(b).session().build.substr(0, 40);
    REQUIRE(mark.size() == 40);
    std::string bytes;
    for (size_t i = 0; i < mark.size(); i += 2) bytes += char(std::stoi(mark.substr(i, 2), nullptr, 16));
    std::string program = node_run::text_of(DV_TEST_CODE_PROCESS);
    const size_t at = program.find(bytes);
    REQUIRE(at != std::string::npos);
    program[at] = char(program[at] ^ 1);
    const std::string path = b.dir.path + "/other-build";
    std::ofstream(path, std::ios::binary) << program;
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    return path;
}

// A snippet that says this to the board process as if the code process did.
std::string says(Msg kind, const std::vector<std::byte>& body) {
    Writer frame;
    frame.u32(uint32_t(kind));
    frame.u32(0);
    frame.u64(body.size());
    frame.raw(body.data(), body.size());
    std::string bytes;
    for (std::byte b : frame.buf()) bytes += std::to_string(int(b)) + ",";
    return "#include <unistd.h>\nconst unsigned char frame[] = {" + bytes + "};\nlong said = write(" + std::to_string(kControlFd) + ", frame, sizeof(frame));\n";
}

// The n-th snippet of a board: a system of its own, and a function that uses the one before it.
std::string nth(AgentBoard& b, int n) {
    const std::string number = std::to_string(n), before = n ? "added" + std::to_string(n - 1) + "()" : "0";
    return system_snippet("adds " + number, b.counted, "r->hz += 1;") + "int added" + number + "() { return " + before + " + 1; }\n";
}

// A board with n such snippets, all of them running.
void fill(AgentBoard& b, int n) {
    for (int i = 0; i < n; ++i) host(b).compile(nth(b, i), 0);
    const auto until = std::chrono::steady_clock::now() + kPatience * 3;
    while (b.compiled.size() < size_t(n) && std::chrono::steady_clock::now() < until) b.step();
    REQUIRE(b.compiled.size() == size_t(n));
    for (const CompileResult& r : b.compiled) REQUIRE_MESSAGE(r.ok, r.diagnostics);
}

// Steps until all n systems ran in one step.
void all_run(AgentBoard& b, int n) {
    REQUIRE(b.step_until([&, was = b.count()]() mutable { return b.count() - std::exchange(was, b.count()) == float(n); }));
}

// How long the n-th snippet takes with an agent process that first has to take in all before it.
double by_a_new_agent_process_ms(AgentBoard& b, int n) {
    kill(agent_process(), SIGKILL);
    const auto killed = std::chrono::steady_clock::now();
    const CompileResult r = b.compile(nth(b, n));
    CHECK_MESSAGE(r.ok, r.diagnostics);
    return ms(std::chrono::steady_clock::now() - killed);
}

// Notes every part of the session that is saved from now on.
void record_saves(AgentBoard& b, std::vector<SessionPart>& saved) {
    host(b).on_session = [&saved, save = host(b).on_session](const SessionState& s, SessionPart part) {
        saved.push_back(part);
        save(s, part);
    };
}

// How many steps in a row all n systems ran in.
int ran_on(AgentBoard& b, int n, int steps) {
    int all = 0;
    for (int i = 0; i < steps; ++i) {
        const float was = b.count();
        b.step();
        all += b.count() - was == float(n);
    }
    return all;
}

} // namespace

TEST_CASE("compiled code: an error costs only its own compile, and the next snippet still sees earlier definitions") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile("int seen_before() { return 5; }\n").ok);
    const pid_t running = host(b).pid();
    const uint64_t bad = host(b).compile("int broken = no_such_name;\n", 0);
    const uint64_t later = host(b).compile("extern \"C\" int dv_uses_seen() { return seen_before(); }\n", 0);
    REQUIRE(b.step_until([&] { return b.compiled.size() == 3; }));
    CHECK(b.compiled[1].id == bad);
    CHECK_FALSE(b.compiled[1].ok);
    CHECK(b.compiled[1].diagnostics.find("no_such_name") != std::string::npos);
    CHECK(b.compiled[2].id == later);
    CHECK_MESSAGE(b.compiled[2].ok, b.compiled[2].diagnostics);
    CHECK(host(b).pid() == running);
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: the code process holds neither Clang nor LLVM" * doctest::skip(kSanitized)) {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile(system_snippet("runs", b.counted, "r->hz += 1;")).ok);
    all_run(b, 1);
    CHECK(host(b).look().resident < kWithoutLlvm);
}

TEST_CASE("compiled code: the agent process maps the board read-only and loads none of the code it compiled") {
    HostSettings settings = test_settings();
    // The kernel shows what a process holds only where it may leave a core dump.
    settings.core_dumps = true;
    AgentBoard b(settings);
    REQUIRE(b.attach());
    REQUIRE(b.compile(system_snippet("runs", b.counted, "r->hz += 1;")).ok);
    all_run(b, 1);
    // An error is answered once the snippet before is taken in, and leaves nothing to take in, so from here on it only waits.
    REQUIRE_FALSE(b.compile("int broken = no_such_name;\n").ok);
    const std::string place = "/proc/" + std::to_string(agent_process());
    int sockets = 0;
    for (const auto& file : std::filesystem::directory_iterator(place + "/fd")) {
        if (std::stoi(file.path().filename().string()) <= STDERR_FILENO) continue;
        const std::string held = std::filesystem::read_symlink(file.path()).string();
        const bool socket = held.starts_with("socket:"), watches_the_board_process = held.find("pidfd") != std::string::npos;
        // Clang keeps a header open that code only asked for with __has_include; the archive's are in headers.
        const bool header = held.find("/include/") != std::string::npos || held.find("/headers/") != std::string::npos;
        const bool board_or_copy = held.find("/memfd:davinci-world (deleted)") != std::string::npos || held.find("/memfd:davinci-copy (deleted)") != std::string::npos;
        CHECK_MESSAGE((socket || watches_the_board_process || header || board_or_copy), held);
        sockets += socket;
    }
    CHECK(sockets == 1);
    const std::string mapped = node_run::text_of(place + "/maps");
    CHECK(mapped.find("davinci-agent-process") != std::string::npos);
    std::istringstream mappings(mapped);
    std::string line;
    int boards = 0;
    while (std::getline(mappings, line)) {
        if (line.find("memfd:") == std::string::npos) continue;
        const bool board = line.find("memfd:davinci-world") != std::string::npos;
        const bool copy = line.find("memfd:davinci-copy") != std::string::npos;
        CHECK_MESSAGE((board || copy), line);
        if (board) {
            std::istringstream fields(line);
            std::string range, permissions;
            fields >> range >> permissions;
            CHECK_MESSAGE(permissions.starts_with("r--"), line);
            ++boards;
        }
    }
    CHECK(boards > 0);
}

TEST_CASE("compiled code: a snippet that throws as it starts leaves nothing behind, and its author is told what it threw") {
    AgentBoard b;
    REQUIRE(b.attach());
    const pid_t running = host(b).pid();
    const std::string throws = "#include <stdexcept>\n" + system_snippet("half", b.counted, "r->hz += 1;") +
                               "dv::code_process::on<dv::StepRate>(\"hears half\", [](dv::World&, dv::Id, const dv::StepRate&) {});\n"
                               "int from_half() { return 1; }\nthrow std::runtime_error(\"thrown at start\");\n";
    const CompileResult thrown = b.compile(throws);
    CHECK_FALSE(thrown.ok);
    CHECK_MESSAGE(thrown.diagnostics.find("thrown at start") != std::string::npos, thrown.diagnostics);
    CHECK(host(b).pid() == running);
    CHECK_FALSE(b.world->has_system("half"));
    CHECK(b.code_process_controller->observers().empty());
    CHECK(host(b).session().snippets.empty());
    const CompileResult uses = b.compile("extern \"C\" int dv_uses_half() { return from_half(); }\n");
    CHECK_FALSE(uses.ok);
    CHECK(uses.diagnostics.find("from_half") != std::string::npos);
    REQUIRE(b.compile(system_snippet("whole", b.counted, "r->hz += 1;")).ok);
    all_run(b, 1);
}

TEST_CASE("compiled code: when the agent process dies the systems run on, and the next snippet uses an earlier one's function") {
    AgentBoard b;
    REQUIRE(b.attach());
    fill(b, 2);
    all_run(b, 2);
    const pid_t first = agent_process();
    REQUIRE(first != 0);
    kill(first, SIGKILL);
    CHECK(ran_on(b, 2, 100) == 100);
    REQUIRE(b.step_until([&] { return agent_process() != 0 && agent_process() != first; }));
    const CompileResult next = b.compile(nth(b, 2));
    CHECK_MESSAGE(next.ok, next.diagnostics);
    all_run(b, 3);
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: a compile under way when the agent process dies is done again, once") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile("int before_it_died() { return 1; }\n").ok);
    pid_t killed = 0;
    // Well into the compile, by a process that has taken in the snippet before.
    const auto kill_in_a_compile = [&](uint64_t compiles) {
        REQUIRE(b.step_until([&] { return agent_process() != killed && agent_process() != 0 && host(b).agent_process().compiles() == compiles; }));
        for (int i = 0; i < 100; ++i) b.step();
        killed = agent_process();
        kill(killed, SIGKILL);
    };
    SUBCASE("it dies once") {
        host(b).compile(for_agents(snippets::large(0)) + "int after_it_died = before_it_died();\n", 0);
        kill_in_a_compile(2);
        REQUIRE(b.step_until([&] { return b.compiled.size() == 2; }));
        CHECK_MESSAGE(b.compiled[1].ok, b.compiled[1].diagnostics);
        CHECK(host(b).agent_process().compiles() == 3);
    }
    SUBCASE("it dies again") {
        host(b).compile(snippets::endless(), 0);
        kill_in_a_compile(2);
        kill_in_a_compile(3);
        REQUIRE(b.step_until([&] { return b.compiled.size() == 2; }));
        CHECK_FALSE(b.compiled[1].ok);
        CHECK_MESSAGE(b.compiled[1].diagnostics.starts_with("the agent process ended while compiling it: killed by signal 9"), b.compiled[1].diagnostics);
        CHECK(b.compile("extern \"C\" int dv_goes_on() { return before_it_died(); }\n").ok);
    }
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: where the compiler can't take in saved code, the sources are compiled again, and then what was sent") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile("int kept() { return 1; }\n").ok);
    SessionState broken = host(b).session();
    compiler::Code code;
    REQUIRE(compiler::decode(broken.snippets[0].code, code));
    code.source = "no C++ at all";
    broken.snippets[0].code = compiler::encode(code);
    host(b).set_session(broken);
    kill(agent_process(), SIGKILL);
    const CompileResult next = b.compile("extern \"C\" int dv_uses_kept() { return kept(); }\n");
    CHECK_MESSAGE(next.ok, next.diagnostics);
    CHECK(host(b).starts() == 2);
}

TEST_CASE("compiled code: an agent process that hangs itself is ended past the compile deadline, and a new one goes on with what it was asked for") {
    HostSettings settings = test_settings();
    settings.compile_deadline = std::chrono::seconds(3);
    AgentBoard b(settings);
    REQUIRE(b.attach());
    REQUIRE(b.compile("int before_it_hung() { return 1; }\n").ok);
    kill(agent_process(), SIGSTOP);
    host(b).compile("extern \"C\" int dv_after_it_hung() { return before_it_hung(); }\n", 0);
    host(b).retire();
    REQUIRE(b.attach());
    REQUIRE(b.compiled.size() == 2);
    CHECK_MESSAGE(b.compiled[1].ok, b.compiled[1].diagnostics);
    CHECK(b.notices("the agent process answered nothing for") == 1);
}

TEST_CASE("compiled code: an answer that nobody asked for counts for nothing") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_TEST_AGENT_PROCESS;
    AgentBoard b(settings);
    REQUIRE(b.attach());
    const CompileResult r = b.compile("int asked_for() { return 1; }\n");
    CHECK_MESSAGE(r.ok, r.diagnostics);
    CHECK(b.compiled.size() == 1);
}

TEST_CASE("compiled code: a code process that says again which build it is doesn't end the board process") {
    AgentBoard b;
    REQUIRE(b.attach());
    const CompileResult r = b.compile(says(Msg::Hello, encode(Hello{host(b).session().build, {}})));
    CHECK_MESSAGE(r.ok, r.diagnostics);
    CHECK(host(b).starts() == 1);
}

TEST_CASE("compiled code: a full board is back at once after a crash, and after an error the next snippet runs without loading anything again") {
    AgentBoard b;
    REQUIRE(b.attach());
    fill(b, kBoard);
    all_run(b, kBoard);

    const uint64_t compiles = host(b).agent_process().compiles();
    const auto killed = std::chrono::steady_clock::now();
    kill(host(b).pid(), SIGKILL);
    all_run(b, kBoard);
    const auto stood_still = std::chrono::steady_clock::now() - killed;
    std::printf("RESULT %d snippets: a new code process runs them all %.1f ms after the old one was killed\n", kBoard, ms(stood_still));
    CHECK(stood_still < kBackAtOnce);
    CHECK(host(b).agent_process().compiles() == compiles);

    const size_t starts = host(b).starts();
    CHECK_FALSE(b.compile("int broken = no_such_name;\n").ok);
    const auto sent = std::chrono::steady_clock::now();
    REQUIRE(b.compile(nth(b, kBoard)).ok);
    all_run(b, kBoard + 1);
    std::printf("RESULT %d snippets: after an error, the next one runs %.1f ms after it was sent\n", kBoard, ms(std::chrono::steady_clock::now() - sent));
    CHECK(host(b).starts() == starts);

    double saving = 0;
    host(b).on_session = [&, save = host(b).on_session](const SessionState& s, SessionPart part) {
        const auto from = std::chrono::steady_clock::now();
        save(s, part);
        saving += ms(std::chrono::steady_clock::now() - from);
    };
    // The first of each kind brings what the session hasn't seen yet.
    sent_to_run_ms(b, for_agents(snippets::small(1000)));
    size_t code = 0;
    for (const KeptSnippet& s : host(b).session().snippets) code += s.code.size();
    std::printf("RESULT %d snippets of %.1f MB: one more took %.2f ms to save\n", kBoard, double(code) / 1e6, saving);
    sent_to_run_ms(b, for_agents(snippets::large(2000)));
    const double ten = sent_to_run_ms(b, for_agents(snippets::small(1010))), two_hundred = sent_to_run_ms(b, for_agents(snippets::large(2001)));
    std::printf("RESULT %d snippets: 10 lines run %.0f ms after they were sent, 200 lines %.0f ms\n", kBoard, ten, two_hundred);
    std::printf("RESULT %d snippets: the code process holds %.0f MB, the agent process %.0f MB\n", kBoard, resident_mb(host(b).pid()), resident_mb(agent_process()));

    if (kSanitized) return;
    // However short a compile's deadline is, a new agent process first has the time it needs to take the board in.
    HostSettings settings = test_settings();
    settings.compile_deadline = std::chrono::milliseconds(int64_t(by_a_new_agent_process_ms(b, kBoard + 1) / 4));
    b.code_process_controller.reset();
    b.compiled.clear();
    b.open(settings);
    REQUIRE(b.attach());
    by_a_new_agent_process_ms(b, kBoard + 2);
    CHECK(b.notices("answered nothing for") == 0);
}

TEST_CASE("compiled code: a board that opens again runs from the saved code, and what ran once doesn't run again; for another build its sources are compiled again while it steps") {
    AgentBoard b;
    REQUIRE(b.attach());
    fill(b, 3);
    REQUIRE(b.compile(std::string(kHeaders) + "dv::code_process::once([](dv::World& w) { w.write<dv::StepRate>(" + id_of(b.other) + ")->hz += 1; });\n").ok);
    all_run(b, 3);
    CHECK(b.count(b.other) == 1);
    kill(host(b).pid(), SIGKILL);
    REQUIRE(b.step_until([&] { return host(b).starts() == 2; }));
    REQUIRE(b.attach());

    HostSettings settings = test_settings();
    uint64_t compiles = 0;
    const std::string build = host(b).session().build;
    SUBCASE("the same build") {}
    SUBCASE("another build") {
        settings.program = other_build(b);
        // What ran once has finished, and nothing uses it.
        compiles = 3;
    }
    b.code_process_controller.reset();
    b.compiled.clear();
    b.open(settings);
    all_run(b, 3);
    CHECK(host(b).agent_process().compiles() == compiles);
    CHECK((host(b).session().build == build) == (compiles == 0));
    CHECK(b.count(b.other) == 1);
    const CompileResult next = b.compile(nth(b, 3));
    CHECK_MESSAGE(next.ok, next.diagnostics);
    all_run(b, 4);
}

TEST_CASE("compiled code: the native program has signed char") {
    CHECK(std::numeric_limits<char>::is_signed);
}

TEST_CASE("compiled code: a saved session from another processor is recompiled and runs") {
    AgentBoard b;
    REQUIRE(b.attach());
    fill(b, 2);
    all_run(b, 2);
    SessionState saved = host(b).session();
    saved.processor = dv::compiler::kHostProcessor == 1 ? 2 : 1;
    for (KeptSnippet& snippet : saved.snippets) {
        dv::compiler::Code code;
        REQUIRE(dv::compiler::decode(snippet.code, code));
        code.processor = saved.processor;
        snippet.code = dv::compiler::encode(code);
    }
    b.code_process_controller.reset();
    SessionRecord(*b.world, b.root).write(saved, SessionPart::Snippets);
    b.open();
    REQUIRE(b.attach());
    CHECK(host(b).agent_process().compiles() == 2);
    REQUIRE(host(b).session().processor == dv::compiler::kHostProcessor);
    for (const KeptSnippet& snippet : host(b).session().snippets) {
        dv::compiler::Code code;
        REQUIRE(dv::compiler::decode(snippet.code, code));
        REQUIRE(code.processor == dv::compiler::kHostProcessor);
        REQUIRE_FALSE(code.library.empty());
    }
    all_run(b, 2);
}

TEST_CASE("compiled code: compiles go through beside threads that wait for, read and write agents' replies all the time") {
    HostSettings settings = test_settings();
    settings.agent_program = DV_TEST_AGENT_PROCESS;
    AgentBoard b(settings);
    REQUIRE(b.attach());
    fill(b, kBoard / 3);
    all_run(b, kBoard / 3);
}

TEST_CASE("compiled code: of the session, a new snippet saves nothing but itself") {
    AgentBoard b;
    REQUIRE(b.attach());
    REQUIRE(b.compile("int first_saved() { return 1; }\n").ok);
    std::vector<SessionPart> saved;
    record_saves(b, saved);
    REQUIRE(b.compile("extern \"C\" int dv_second_saved() { return first_saved(); }\n").ok);
    CHECK(saved == std::vector{SessionPart::LastSnippet});
}

TEST_CASE("compiled code: a run of a system that counts seconds saves no snippet again and shows agents' code no list it has") {
    AgentBoard b;
    REQUIRE(b.attach());
    const std::string every = std::string(kHeaders) + "dv::code_process::system(\"counts seconds\", [](dv::World& w) { w.write<dv::StepRate>(" + id_of(b.counted) +
                              ")->hz += 1; }, dv::every(1));\n";
    REQUIRE(b.compile(every).ok);
    REQUIRE(b.compile(system_snippet("each step", b.other, "r->hz += 1;")).ok);
    const auto runs_once_more = [&] { return b.step_until([&, was = b.count()] { return b.count() == was + 1; }); };
    REQUIRE(runs_once_more());
    std::vector<SessionPart> saved;
    record_saves(b, saved);
    REQUIRE(runs_once_more());
    CHECK(saved == std::vector{SessionPart::Systems});
    // What the code process was called for last: the turn of a system, not the list.
    b.code_process_controller->poll();
    CHECK(host(b).answer_kind() != kShowSystems);
}
