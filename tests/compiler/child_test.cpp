#include <doctest/doctest.h>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "other_threads.hpp"
#include "snippets.hpp"
#include "two_processes.hpp"

using namespace test;
using namespace std::chrono_literals;

namespace {

// Compiles snippets with an error before each, as a session of their own would make them.
std::vector<std::vector<std::byte>> make_libraries() {
    constexpr int kSnippets = 12;
    std::unique_ptr<Compiler> compiler = open_compiler();
    std::vector<std::vector<std::byte>> made;
    for (int i = 0; i < kSnippets; ++i) {
        const Compiled refused = compiler->compile(snippets::misspelled(i));
        CHECK_FALSE(refused.ok);
        CHECK_MESSAGE(refused.diagnostics.find("stepz") != std::string::npos, refused.diagnostics);
        const Compiled c = compiler->compile(snippets::small(i));
        REQUIRE_MESSAGE(c.ok, c.diagnostics);
        REQUIRE(compiler->started(true) == "");
        made.push_back(c.code.library);
    }
    return made;
}

bool within(std::chrono::seconds limit, const std::function<bool()>& holds) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!holds()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

pid_t child_of(pid_t process) {
    const std::string id = std::to_string(process);
    std::ifstream children("/proc/" + id + "/task/" + id + "/children");
    pid_t child = 0;
    children >> child;
    return child;
}

// Ended, though whoever inherited it may not have asked how.
bool ended(pid_t process) {
    std::ifstream stat("/proc/" + std::to_string(process) + "/stat");
    std::string id, name, state;
    return !(stat >> id >> name >> state) || state == "Z";
}

} // namespace

TEST_CASE("child: beside threads that wait and stream, the same code comes out, no text is lost, and a closed connection ends at once") {
    const std::vector<std::vector<std::byte>> alone = make_libraries();
    OtherThreads others;
    CHECK(make_libraries() == alone);
    CHECK(others.lines() > 0);
    CHECK(others.wrong() == 0);
    CHECK(others.closed() > 0);
    CHECK(others.slowest_close() < 100ms);
}

TEST_CASE("child: it holds nothing of its parent's open but its answer") {
    // One this process doesn't close when it starts another program.
    int held[2];
    REQUIRE(pipe(held) == 0);
    dv::compiler::Child child;
    std::string problem;
    const std::vector<std::byte> answer = child.run(
        10s,
        [](const dv::compiler::Child::Answer& tell) {
            std::string all;
            for (const auto& file : std::filesystem::directory_iterator("/proc/self/fd")) {
                const std::string open = std::filesystem::read_symlink(file.path()).string();
                all += open.starts_with("pipe:") ? "a pipe\n" : open.ends_with("/fd") ? "this list\n" : open + "\n";
            }
            tell(std::as_bytes(std::span(all)));
        },
        &problem);
    close(held[0]);
    close(held[1]);
    CHECK(problem == "");
    std::istringstream lines(std::string(reinterpret_cast<const char*>(answer.data()), answer.size()));
    std::multiset<std::string> open;
    for (std::string line; std::getline(lines, line);) open.insert(line);
    CHECK(open == std::multiset<std::string>{"/dev/null", "/dev/null", "/dev/null", "a pipe", "this list"});
}

TEST_CASE("child: what its work throws ends it") {
    dv::compiler::Child child;
    std::string problem;
    try {
        child.run(10s, [](const dv::compiler::Child::Answer&) { throw std::runtime_error("thrown by the work"); }, &problem);
    } catch (const std::runtime_error&) {
        // Only the forked process gets here, and it must not run the other tests.
        _exit(0);
    }
    CHECK(problem == "the compiler crashed on this code (Aborted)\n");
}

TEST_CASE("child: it ends with its parent") {
    // A process whose only child would compile for longer than this test waits.
    std::unique_ptr<Compiler> compiler = open_compiler();
    const pid_t compiling = fork();
    if (compiling == 0) {
        compiler->compile(snippets::endless());
        _exit(0);
    }
    pid_t child = 0;
    CHECK(within(20s, [&] { return (child = child_of(compiling)) != 0; }));
    kill(compiling, SIGKILL);
    waitpid(compiling, nullptr, 0);
    REQUIRE(child != 0);
    CHECK(within(5s, [&] { return ended(child); }));
}
