// Programs that agents' code starts on the board of the davinci-node the user runs.
#include <doctest/doctest.h>
#include <signal.h>
#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <string>

#include "node_support.hpp"
#include "pad.hpp"

using namespace node_run;
using namespace std::chrono_literals;

namespace {

// Agents' code that starts a program: a script for the shell.
std::string start_program(const std::string& script) {
    return R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", R"sh()cpp" + script + R"cpp()sh"};
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
});
)cpp";
}

constexpr const char* kPrintState = R"cpp(
#include <string>
#include "agent/api.hpp"
#include "davinci/lib/process.hpp"
dv::code_process::once([](dv::World& w) {
    w.query<const dv::process::ProcessState>().each([](dv::Id, const dv::process::ProcessState& state) {
        if (state.why[0]) dv::code_process::print(std::string("can't start: ") + state.why);
        else if (state.doing == dv::process::Doing::Ended) dv::code_process::print("ended with " + std::to_string(state.exit_code));
        else dv::code_process::print("runs");
    });
});
)cpp";

// A script that says when it runs, and writes a file when it is asked to end.
std::string writes_when_asked_to_end(const std::string& started, const std::string& kept) {
    return "trap 'echo kept > " + kept + "; exit 0' TERM; echo $$ > " + started + "; while :; do sleep 0.05; done";
}

// The pid of a program that writes it there.
pid_t pid_in(const std::string& file) {
    REQUIRE(within(kPatience, [&] { return text_of(file).ends_with("\n"); }));
    return std::stoi(text_of(file));
}

// How this process takes SIGHUP while this lives, and so how a node starts that it starts.
struct Hangup {
    void (*was)(int);
    explicit Hangup(void (*now)(int)) : was(signal(SIGHUP, now)) {}
    ~Hangup() { signal(SIGHUP, was); }
    Hangup(const Hangup&) = delete;
    Hangup& operator=(const Hangup&) = delete;
};

// What a terminal sends to everything started in it when it closes.
void close_terminal(std::initializer_list<pid_t> started_in_it) {
    for (pid_t pid : started_in_it) REQUIRE(pid > 0);
    for (pid_t pid : started_in_it) kill(pid, SIGHUP);
}

constexpr const char* kChange = R"cpp(
#include <cstdint>
#include <string>
#include "agent/api.hpp"
struct LastChange {
    int32_t value = 0;
};
dv::code_process::once([](dv::World& w) { w.set(w.create(), LastChange{42}); });
)cpp";
constexpr const char* kPrintChange = R"cpp(
dv::code_process::once([](dv::World& w) {
    w.query<const LastChange>().each([](dv::Id, const LastChange& change) { dv::code_process::print("last change: " + std::to_string(change.value)); });
});
)cpp";

// Whether the program gets that far. CI sets DV_REQUIRE_PROGRAMS where the node has a cgroup of its own, so there one that can't start fails the case.
bool program_gets_to(const std::string& board, const std::string& script, const std::string& state) {
    const Run made = clang(board, "", start_program(script));
    REQUIRE_MESSAGE(made.code == 0, made.output);
    std::string said;
    const auto has = [&](const std::string& text) { return said.find(text) != std::string::npos; };
    const bool answered = within(kPatience, [&] {
        said = clang(board, "", kPrintState).output;
        return has(state) || has("can't start: ");
    });
    REQUIRE_MESSAGE(answered, said);
    if (has(state)) return true;
    REQUIRE_MESSAGE(has("can't start: cgroup "), said);
    REQUIRE_FALSE_MESSAGE(std::getenv("DV_REQUIRE_PROGRAMS"), said);
    MESSAGE("programs can't start on this machine: " << said);
    return false;
}

} // namespace

TEST_CASE("node: agents' code starts a program on the board and reads its exit code") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    program_gets_to(board, "exit 7", "ended with 7");
}

TEST_CASE("node: when the board process crashes its program ends with it, though a stop comes before the board is open again") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log", started = dir.path + "/started";
    Node node(board, log);
    // Only a second crash has a pause after it.
    const pid_t first = next_board_process(node.pid);
    REQUIRE_MESSAGE(first > 0, text_of(log));
    REQUIRE_MESSAGE(attached(board), text_of(log));
    kill(first, SIGSEGV);
    const pid_t second = next_board_process(node.pid, first);
    REQUIRE_MESSAGE(second > 0, text_of(log));
    REQUIRE_MESSAGE(attached(board), text_of(log));
    if (!program_gets_to(board, "echo $$ > " + started + "; exec sleep 1000", "runs")) return;
    const pid_t program = pid_in(started);
    CHECK_FALSE(ended(program));

    const std::string crashed = "the board process crashed";
    kill(second, SIGSEGV);
    REQUIRE(within(kPatience, [&] { return text_of(log).find(crashed) != text_of(log).rfind(crashed); }));
    const int status = node.stop();
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK_MESSAGE(within(10s, [&] { return ended(program); }), text_of(log));
    // Without a pause the next board process would have ended it.
    CHECK_MESSAGE(text_of(log).find("starting it again from its save in 0.5 s") != std::string::npos, text_of(log));
}

TEST_CASE("node: programs run on two boards at once, and a crash of one board ends only its own") {
    ScratchDir dir;
    const Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string first = dir.path + "/first", log = dir.path + "/node.log", started[] = {dir.path + "/one", dir.path + "/two"};
    Node node(first, log, kCompileMs, kForIPads);
    Asking asking(pairing_in(log));
    const std::uint64_t board = asking.make("Second");
    REQUIRE_MESSAGE(!asking.open(board).empty(), text_of(log));
    const std::string second = board_folder(dir.path + "/data", board);
    REQUIRE_MESSAGE((attached(first) && attached(second)), text_of(log));
    const bool runs = program_gets_to(first, "echo $$ > " + started[0] + "; exec sleep 1000", "runs");
    CHECK(program_gets_to(second, "echo $$ > " + started[1] + "; exec sleep 1000", "runs") == runs);
    if (!runs) return;
    const pid_t one = pid_in(started[0]), two = pid_in(started[1]);
    const std::vector<pid_t> boards = board_processes(node.pid);
    REQUIRE(boards.size() == 2);
    kill(boards[0], SIGSEGV);
    CHECK_MESSAGE(within(10s, [&] { return ended(one); }), text_of(log));
    CHECK_FALSE(ended(two));
    CHECK_FALSE(ended(boards[1]));
    const int status = node.stop();
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(ended(two));
}

TEST_CASE("node: a stop leaves its program the time to end as it wants to") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log", started = dir.path + "/started", kept = dir.path + "/kept";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    if (!program_gets_to(board, writes_when_asked_to_end(started, kept), "runs")) return;
    pid_in(started);
    const int status = node.stop();
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK_MESSAGE(text_of(kept) == "kept\n", text_of(log));
}

TEST_CASE("node: a stop closes the save before it waits for its programs, and says that it waits") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log", started = dir.path + "/started";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    if (!program_gets_to(board, "trap '' TERM; echo $$ > " + started + "; while :; do sleep 0.05; done", "runs")) return;
    const pid_t program = pid_in(started);
    kill(node.pid, SIGTERM);
    // Without this file the next start counts as one after a crash.
    CHECK_MESSAGE(within(5s, [&] { return std::filesystem::exists(board + "/stopped-cleanly"); }), text_of(log));
    CHECK_MESSAGE(within(1s, [&] { return text_of(log).find("waiting at most 10 s for 1 program to end") != std::string::npos; }), text_of(log));
    CHECK_FALSE(ended(program));
    kill(program, SIGKILL);
    const int status = node.stop();
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE("node: closing its terminal stops it as Ctrl-C does: the last change is saved, its program ends as it wants to, and nothing runs on") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log", started = dir.path + "/started", kept = dir.path + "/kept";
    const Hangup standard(SIG_DFL);
    {
        Node node(board, log);
        REQUIRE_MESSAGE(attached(board), text_of(log));
        const bool runs = program_gets_to(board, writes_when_asked_to_end(started, kept), "runs");
        const pid_t program = runs ? pid_in(started) : 0, its_board = board_process(node.pid), code_process = code_process_pid(board);
        const Run changed = clang(board, "", kChange);
        REQUIRE_MESSAGE(changed.code == 0, changed.output);

        close_terminal({its_board, code_process, node.pid});
        int status = 0;
        REQUIRE_MESSAGE(within(kPatience, [&] { return waitpid(node.pid, &status, WNOHANG) == node.pid; }), text_of(log));
        node.pid = 0;
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
        CHECK(within(10s, [&] { return ended(its_board) && ended(code_process); }));
        if (runs) {
            CHECK_MESSAGE(text_of(kept) == "kept\n", text_of(log));
            CHECK(ended(program));
        }
    }
    Node again(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    const std::string saved = clang(board, "", kPrintChange).output;
    CHECK_MESSAGE(saved.find("last change: 42") != std::string::npos, saved);
}

TEST_CASE("node: Ctrl-C reaches an asynchronous system's program before the node is done, yet it ends with the node and runs again with the next one") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log", began = dir.path + "/began";
    const std::string says_that_it_began = R"cpp(
#include <fstream>
#include <unistd.h>
#include "agent/api.hpp"
dv::code_process::system("stays", [](dv::World& w) {
    std::ofstream(")cpp" + began + R"cpp(", std::ios::app) << getpid() << std::endl;
    while (dv::wait(w)) {}
}, dv::asynchronous);
)cpp";
    {
        Node node(board, log);
        REQUIRE_MESSAGE(attached(board), text_of(log));
        const Run added = clang(board, "", says_that_it_began);
        REQUIRE_MESSAGE(added.code == 0, added.output);
        const pid_t program = pid_in(began), its_board = board_process(node.pid);
        REQUIRE(kill(program, SIGINT) == 0);
        // The board is still at work for some steps.
        const Run changed = clang(board, "", kChange);
        CHECK_MESSAGE(changed.code == 0, changed.output);
        kill(its_board, SIGINT);
        kill(node.pid, SIGINT);
        int status = 0;
        REQUIRE_MESSAGE(within(kPatience, [&] { return waitpid(node.pid, &status, WNOHANG) == node.pid; }), text_of(log));
        node.pid = 0;
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
        CHECK(within(10s, [&] { return ended(program); }));
    }
    Node again(board, log);
    CHECK_MESSAGE(within(kPatience, [&] {
        const std::string starts = text_of(began);
        return std::count(starts.begin(), starts.end(), '\n') == 2;
    }), text_of(log));
}

TEST_CASE("node: started with SIGHUP ignored, as nohup starts it, it goes on when its terminal closes") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    const Hangup ignored(SIG_IGN);
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    const pid_t its_board = board_process(node.pid), code_process = code_process_pid(board);
    close_terminal({its_board, code_process, node.pid});
    CHECK_FALSE_MESSAGE(within(1s, [&] { return ended(node.pid) || ended(its_board) || ended(code_process); }), text_of(log));
    const Run answered = clang(board, "", kChange);
    CHECK_MESSAGE(answered.code == 0, answered.output);
    const int status = node.stop();
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}
