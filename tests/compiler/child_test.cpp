#include <doctest/doctest.h>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <functional>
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
        CHECK_FALSE(compiler->compile(snippets::misspelled(i)).ok);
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

// What a process has open, by descriptor.
std::vector<std::string> open_files(pid_t process) {
    std::vector<std::string> all;
    std::error_code gone;
    for (const auto& file : std::filesystem::directory_iterator("/proc/" + std::to_string(process) + "/fd", gone))
        all.push_back(std::filesystem::read_symlink(file.path(), gone).string());
    return all;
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

TEST_CASE("child: it holds nothing of its parent's open but its answer, and ends with its parent") {
    // A process that compiles for long, so that its child can be looked at.
    const pid_t compiling = fork();
    if (compiling == 0) {
        open_compiler()->compile(snippets::endless());
        _exit(0);
    }
    const auto is_child_ready = [&] {
        const pid_t child = child_of(compiling);
        std::vector<std::string> files = child ? open_files(child) : std::vector<std::string>();
        const auto pipes = std::erase_if(files, [](const std::string& file) { return file.starts_with("pipe:"); });
        return pipes == 1 && files == std::vector<std::string>(3, "/dev/null");
    };
    CHECK(within(20s, is_child_ready));
    const pid_t child = child_of(compiling);
    kill(compiling, SIGKILL);
    waitpid(compiling, nullptr, 0);
    REQUIRE(child != 0);
    CHECK(within(5s, [&] { return ended(child); }));
}
