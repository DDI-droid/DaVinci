#pragma once
#include <doctest/doctest.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "agent/protocol.hpp"
#include "test_support.hpp"

extern char** environ;

// davinci-node and davinci-clang as the user runs them, each its own process.
namespace node_run {

// Hard caps on the code process of every node a test starts.
inline constexpr const char* kCompileMs = "10000";
inline constexpr const char* kMemoryMb = kSanitized ? "0" : "2048";

// Empty when it can't be read, as the /proc files of a process that ends just then.
inline std::string text_of(const std::string& path) {
    std::ostringstream text;
    text << std::ifstream(path).rdbuf();
    return text.str();
}

// Gone, or a zombie waiting for whoever adopted it to reap it.
inline bool ended(pid_t pid) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string all;
    if (!std::getline(stat, all)) return true; // It can also be reaped between the open and the read.
    size_t paren = all.rfind(')');
    return paren != std::string::npos && paren + 2 < all.size() && all[paren + 2] == 'Z';
}

// Whether it holds within the time given.
template <class Done> bool within(std::chrono::milliseconds time, Done&& done) {
    const auto until = std::chrono::steady_clock::now() + time;
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// The processes this one started and has not yet seen end.
inline std::vector<pid_t> children_of(pid_t pid) {
    const std::string id = std::to_string(pid);
    std::ifstream children("/proc/" + id + "/task/" + id + "/children");
    return std::vector<pid_t>(std::istream_iterator<pid_t>(children), {});
}

// The board processes a node process has now, which are the same program, the one it started last at the end.
inline std::vector<pid_t> board_processes(pid_t node) {
    const auto name = [](pid_t pid) { return text_of("/proc/" + std::to_string(pid) + "/comm"); };
    std::vector<pid_t> children = children_of(node);
    std::erase_if(children, [&](pid_t child) { return name(child) != name(node); });
    return children;
}

// The one a node process has whose boards are one; 0 while it has none.
inline pid_t board_process(pid_t node) {
    const std::vector<pid_t> all = board_processes(node);
    return all.empty() ? 0 : all.front();
}

// The child of a board process that compiles agents' code; 0 while it has none.
inline pid_t agent_process(pid_t board) {
    for (pid_t child : children_of(board))
        if (text_of("/proc/" + std::to_string(child) + "/comm") == "davinci-agent-p\n") return child;
    return 0;
}

// Waits for the board process a node process starts once the one `before` has crashed; 0 if none comes.
inline pid_t next_board_process(pid_t node, pid_t before = 0) {
    pid_t now = 0;
    const bool started = within(std::chrono::seconds(10), [&] {
        now = board_process(node);
        return now != 0 && now != before;
    });
    return started ? now : 0;
}

// The memory a process holds for itself, as the kernel counts it.
inline std::string own_memory(pid_t pid) {
    std::istringstream status(text_of("/proc/" + std::to_string(pid) + "/status"));
    for (std::string line; std::getline(status, line);)
        if (line.starts_with("RssAnon:")) return line;
    return {};
}

// The main node's program; CI sets DV_ARCHIVE to try the programs that are released, which find one another.
inline std::string node_program() {
    const char* archive = std::getenv("DV_ARCHIVE");
    return archive ? archive + std::string("/davinci-node") : std::string(DV_NODE);
}

// The folder beside it with DaVinci's own shaders, as the build compiled them.
inline std::string node_shaders() { return (std::filesystem::path(node_program()).parent_path() / "shaders").string(); }

// davinci-node, with the board in this directory opened unless it is empty, with the real code process and under a hard open-files limit if given.
struct Node {
    pid_t pid = 0;
    Node(const std::string& board, const std::string& log, const std::string& compile_ms = kCompileMs, std::vector<std::string> extra = {},
         const std::string& open_files = {}, const std::string& program = node_program()) {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        std::vector<std::string> args = {program, "--port", "0", "--code-process-compile-ms", compile_ms, "--code-process-memory-mb", kMemoryMb};
        if (!std::getenv("DV_ARCHIVE")) args.insert(args.end(), {"--code-process", DV_CODE_PROCESS_BIN});
        if (!board.empty()) args.insert(args.end(), {"--board", board});
        args.insert(args.end(), extra.begin(), extra.end());
        // The shell sets both limits, then becomes the node, keeping its pid.
        if (!open_files.empty()) args.insert(args.begin(), {"/bin/sh", "-c", "ulimit -n " + open_files + " && exec \"$0\" \"$@\""});
        std::vector<char*> argv;
        for (std::string& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        REQUIRE(posix_spawn(&pid, argv[0], &fa, nullptr, argv.data(), environ) == 0);
        posix_spawn_file_actions_destroy(&fa);
    }
    // Stops it as SIGTERM does, so it saves what it has.
    int stop() {
        kill(pid, SIGTERM);
        int status = 0;
        waitpid(pid, &status, 0);
        pid = 0;
        return status;
    }
    // Kills its board processes too, which alone would still save, into a folder the test is removing.
    ~Node() {
        if (!pid) return;
        const std::vector<pid_t> boards = board_processes(pid);
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        for (const pid_t board : boards) kill(board, SIGKILL);
        for (const pid_t board : boards) within(kPatience, [&] { return ended(board); });
    }
};

// The folder of a board that was made on the list, in the data folder of its main node.
inline std::string board_folder(const std::string& data, std::uint64_t board) {
    char name[32];
    std::snprintf(name, sizeof(name), "board-%016" PRIx64, board);
    return data + "/davinci/" + name;
}

struct Run {
    int code = -1;
    std::string output;
};

inline Run run(const std::string& cmd) {
    Run r;
    FILE* p = popen(cmd.c_str(), "r");
    char buf[4096];
    for (size_t n; p && (n = std::fread(buf, 1, sizeof(buf), p)) > 0;) r.output.append(buf, n);
    int status = p ? pclose(p) : -1;
    r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return r;
}

inline Run clang(const std::string& board, const std::string& args, const std::string& source = {}) {
    std::string file = board + "/../snippet.cpp";
    std::ofstream(file) << source;
    return run(std::string(DV_CLANG_CLI) + " --board " + board + " " + args + " < " + file + " 2>&1");
}

// A command of davinci-node, such as pair, which ends by itself.
inline Run node_command(const std::string& args) { return run(std::string(DV_NODE) + " " + args + " 2>&1"); }

// An environment variable with another value, or none, for the programs started while this lives.
struct Variable {
    std::string name;
    std::optional<std::string> was;
    Variable(std::string n, const std::optional<std::string>& value) : name(std::move(n)) {
        if (const char* now = std::getenv(name.c_str())) was = now;
        put(value);
    }
    ~Variable() { put(was); }
    Variable(const Variable&) = delete;
    Variable& operator=(const Variable&) = delete;
    void put(const std::optional<std::string>& value) const {
        if (value) setenv(name.c_str(), value->c_str(), 1);
        else unsetenv(name.c_str());
    }
};

inline size_t count_of(const std::string& text, const std::string& part) {
    size_t n = 0;
    for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++n;
    return n;
}

// What a pairing link says after `name=`; empty if it doesn't have it.
inline std::string part_of(const std::string& link, const std::string& name) {
    const size_t at = link.find(name + "=");
    if (at == std::string::npos) return {};
    const size_t from = at + name.size() + 1;
    return link.substr(from, link.find_first_of("&\r\n ", from) - from);
}

inline bool only_its_owner_reads(const std::string& path) {
    using std::filesystem::perms;
    return (std::filesystem::status(path).permissions() & (perms::group_all | perms::others_all)) == perms::none;
}

// Waits until the code process has attached, by asking the Clang CLI.
inline bool attached(const std::string& board) {
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (std::chrono::steady_clock::now() < until) {
        if (std::filesystem::exists(dv::code_process::cli_socket(board)) && clang(board, "--status").output.find("attached") != std::string::npos)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

// The code process's pid, as --status gives it; 0 when it gives none.
inline pid_t code_process_pid(const std::string& board) {
    std::string out = clang(board, "--status").output;
    size_t at = out.find(", pid ");
    return at == std::string::npos ? 0 : pid_t(std::atoi(out.c_str() + at + 6));
}

// What the node wrote after `start` on its line, once it has.
inline std::string said(const std::string& log, const std::string& start) {
    const auto until = std::chrono::steady_clock::now() + kPatience;
    std::string text;
    while (std::chrono::steady_clock::now() < until) {
        text = text_of(log);
        const size_t at = text.find(start), end = text.find('\n', at);
        if (at != std::string::npos && end != std::string::npos) return text.substr(at + start.size(), end - at - start.size());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    FAIL("the node never said \"" << start << "\": " << text);
    return {};
}

// The link of a main node that runs, with a new code, as its user gets it.
inline std::string new_link() {
    const Run asked = node_command("pair");
    REQUIRE_MESSAGE(asked.code == 0, asked.output);
    const size_t at = asked.output.find("davinci://join?");
    REQUIRE_MESSAGE(at != std::string::npos, asked.output);
    return asked.output.substr(at, asked.output.find_first_of("\r\n", at) - at);
}

} // namespace node_run
