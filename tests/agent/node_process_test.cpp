// The node process: what it starts, and what it does when its board process ends, with the programs the user runs.
#include <doctest/doctest.h>
#include <signal.h>
#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "node_support.hpp"

using namespace node_run;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kNoBoardProcess = "the node process has no board process";
constexpr const char* kCrashed = "the board process crashed";
// What a node process that only this machine reaches says before it opens a board.
const std::string kOnlyHere = "only this machine reaches its boards; to pair an iPad, start davinci-node with --all-interfaces\n";

bool has_world(pid_t pid) { return text_of("/proc/" + std::to_string(pid) + "/maps").find("davinci-world") != std::string::npos; }

// Records the kernel's process identity and age immediately before a kill.
std::string kill_identity(pid_t pid) {
    const std::string path = "/proc/" + std::to_string(pid), stat = text_of(path + "/stat");
    std::string comm = text_of(path + "/comm");
    if (!comm.empty() && comm.back() == '\n') comm.pop_back();
    const size_t end = stat.rfind(')');
    std::istringstream fields(end == std::string::npos ? std::string() : stat.substr(end + 1));
    std::string state, skip;
    pid_t parent = -1;
    unsigned long long start = 0;
    fields >> state >> parent;
    for (int field = 5; field < 22; ++field) fields >> skip;
    const bool have_start = bool(fields >> start);
    double uptime = 0;
    std::istringstream up(text_of("/proc/uptime"));
    const long ticks = sysconf(_SC_CLK_TCK);
    const bool have_uptime = bool(up >> uptime);
    std::ostringstream out;
    out << "pid=" << pid << " comm=" << (comm.empty() ? "<unavailable>" : comm) << " parent=" << parent << " age_ms=";
    if (have_start && have_uptime && ticks > 0) out << (uptime - double(start) / double(ticks)) * 1000;
    else out << "<unavailable>";
    return out.str();
}

// What stands between the two texts, each time they are in the log.
std::vector<std::string> each_said(const std::string& log, const std::string& before, const std::string& after) {
    const std::string text = text_of(log);
    std::vector<std::string> out;
    for (size_t at = text.find(before); at != std::string::npos; at = text.find(before, at + 1)) {
        const size_t from = at + before.size();
        out.push_back(text.substr(from, text.find(after, from) - from));
    }
    return out;
}

// A node that ends by itself: its exit code, -1 if it doesn't, and everything it said.
Run ends_by_itself(const std::string& board, const std::string& log, std::vector<std::string> extra = {}) {
    Node node(board, log, kCompileMs, std::move(extra));
    int status = 0;
    if (!within(kPatience, [&] { return waitpid(node.pid, &status, WNOHANG) == node.pid; })) return {-1, text_of(log)};
    node.pid = 0;
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, text_of(log)};
}

// Agents' code with a system that counts the board's steps, and code that prints the count.
constexpr const char* kCounting = R"cpp(
#include <cstdint>
#include "agent/api.hpp"
struct Counted {
    int64_t steps = 0;
};
dv::code_process::once([](dv::World& w) { w.set(w.create(), Counted{}); });
dv::code_process::system("count", [](dv::World& w) { w.query<Counted>().each([](dv::Id, Counted& c) { c.steps += 1; }); });
)cpp";
constexpr const char* kPrintCount = R"cpp(
#include <string>
#include "agent/api.hpp"
dv::code_process::once([](dv::World& w) {
    w.query<const Counted>().each([](dv::Id, const Counted& c) { dv::code_process::print("counted " + std::to_string(c.steps) + "\n"); });
});
)cpp";

int64_t counted(const std::string& board) {
    const std::string start = "counted ", said = clang(board, "", kPrintCount).output;
    const size_t at = said.find(start);
    return at == std::string::npos ? -1 : std::atoll(said.c_str() + at + start.size());
}

} // namespace

TEST_CASE("node process: it has no world and runs no agents' code; its one child is the board process, which has both") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    const pid_t its_board = board_process(node.pid), code_process = code_process_pid(board);
    REQUIRE_MESSAGE(its_board > 0, kNoBoardProcess);
    CHECK(children_of(node.pid) == std::vector<pid_t>{its_board});
    // One child compiles agents' code, the other runs it.
    const std::vector<pid_t> children = children_of(its_board);
    REQUIRE(children.size() == 2);
    const pid_t agent_process = children[children[0] == code_process];
    CHECK(std::count(children.begin(), children.end(), code_process) == 1);
    CHECK(text_of("/proc/" + std::to_string(agent_process) + "/comm") == "davinci-agent-p\n");
    CHECK_FALSE(has_world(node.pid));
    CHECK(has_world(its_board));
    // Private memory and ELF headers only, so the next start never waits for a core dump of the world.
    CHECK(text_of("/proc/" + std::to_string(its_board) + "/coredump_filter") == "00000031\n");
    std::printf("node process: its own memory, %s; the board process's, %s\n", own_memory(node.pid).c_str(), own_memory(its_board).c_str());
}

TEST_CASE("node process: when the board process crashes the board comes back from its save on the same port with the same key; agents' code runs again, and the old code process and agent process are gone") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    const Run made = clang(board, "", kCounting);
    REQUIRE_MESSAGE(made.code == 0, made.output);
    REQUIRE(within(kPatience, [&] { return counted(board) > 0; }));
    const int64_t steps = counted(board);
    const pid_t crashing = board_process(node.pid), code_process = code_process_pid(board), compiles = agent_process(crashing);
    REQUIRE_MESSAGE(crashing > 0, kNoBoardProcess);
    REQUIRE(code_process > 0);
    REQUIRE(compiles > 0);

    kill(crashing, SIGSEGV);
    REQUIRE_MESSAGE(next_board_process(node.pid, crashing) > 0, text_of(log));
    CHECK(within(10s, [&] { return ended(code_process) && ended(compiles); }));
    REQUIRE_MESSAGE(attached(board), text_of(log));
    CHECK(code_process_pid(board) != code_process);
    CHECK_MESSAGE(within(kPatience, [&] { return counted(board) > steps; }), text_of(log));
    const std::vector<std::string> starts = each_said(log, "listening on ", ",");
    REQUIRE_MESSAGE(starts.size() == 2, text_of(log));
    CHECK(starts[0] == starts[1]);
    CHECK_MESSAGE(count_of(text_of(log), kCrashed) == 1, text_of(log));
}

TEST_CASE("node process: a board that cannot be opened ends it with its message and exit code, and is not tried again") {
    ScratchDir dir;
    const std::string broken = dir.path + "/broken";
    std::filesystem::create_directories(broken);
    std::ofstream(broken + "/snap-00000000000000000001.dvs") << "no snapshot";
    const Run unreadable = ends_by_itself(broken, dir.path + "/unreadable.log");
    CHECK(unreadable.code == 1);
    CHECK(unreadable.output == kOnlyHere + "cannot load the board in " + broken + ": cannot read the snapshot in " + broken + "\n");

    const std::string file = dir.path + "/file";
    std::ofstream(file) << "no folder";
    const Run no_folder = ends_by_itself(file, dir.path + "/no-folder.log");
    CHECK(no_folder.code == 1);
    CHECK_MESSAGE(count_of(no_folder.output, "cannot make " + dv::code_process::cli_dir(file) + ": Not a directory\n") == 1, no_folder.output);
    CHECK_MESSAGE(count_of(no_folder.output, kCrashed) == 0, no_folder.output);

    const Run wrong = ends_by_itself(dir.path + "/none", dir.path + "/wrong.log", {"--no-such-option"});
    CHECK(wrong.code == 2);
    CHECK_MESSAGE(wrong.output.find("usage: davinci-node [--board DIR] [--port N]") == 0, wrong.output);

    const std::string log = dir.path + "/node.log";
    Node node(dir.path + "/board", log);
    const std::string listening = said(log, "listening on 127.0.0.1:"), port = listening.substr(0, listening.find('#'));
    const Run taken = ends_by_itself(dir.path + "/other", dir.path + "/taken.log", {"--port", port});
    CHECK(taken.code == 1);
    CHECK_MESSAGE(count_of(taken.output, "cannot start the network: ") == 1, taken.output);
    CHECK_MESSAGE(count_of(taken.output, kCrashed) == 0, taken.output);
}

TEST_CASE("node process: a board that crashes each time it opens is started again after growing pauses, said each time, and a stop during one ends it at once") {
    ScratchDir dir;
    const std::string log = dir.path + "/node.log";
    Node node(dir.path + "/board", log);
    pid_t opening = next_board_process(node.pid);
    REQUIRE_MESSAGE(opening > 0, kNoBoardProcess);
    std::string kills;
    const auto record_kill = [&](pid_t pid) {
        kills += kill_identity(pid);
        const auto crashed = Clock::now();
        kills += " kill_result=" + std::to_string(kill(pid, SIGSEGV)) + "\n";
        return crashed;
    };
    const auto details = [&] { return "kills:\n" + kills + "node log:\n" + text_of(log); };
    for (const std::chrono::milliseconds pause : {0ms, 500ms, 1000ms, 2000ms}) {
        const auto crashed = record_kill(opening);
        opening = next_board_process(node.pid, opening);
        REQUIRE_MESSAGE(opening > 0, details());
        const Clock::duration away = Clock::now() - crashed;
        std::printf("node process: started again %.0f ms after a crash\n", std::chrono::duration<double, std::milli>(away).count());
        CHECK_MESSAGE(away >= pause, details());
    }

    record_kill(opening);
    REQUIRE_MESSAGE(within(10s, [&] { return count_of(text_of(log), kCrashed) == 5; }), details());
    CHECK(each_said(log, "starting it again from its save in ", "\n") == std::vector<std::string>{"0.0 s", "0.5 s", "1.0 s", "2.0 s", "4.0 s"});
    const auto asked = Clock::now();
    const int status = node.stop();
    CHECK(Clock::now() - asked < 2s);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}
