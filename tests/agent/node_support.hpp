#pragma once
#include <doctest/doctest.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "agent/protocol.hpp"
#include "test_support.hpp"

extern char** environ;

// davinci-node and davinci-clang as the user runs them, each its own process.
namespace node_run {

// Hard caps on the board process of every node a test starts.
inline constexpr const char* kCompileMs = "10000";
inline constexpr const char* kMemoryMb = kSanitized ? "0" : "2048";

// davinci-node on a board directory with the real board process, under a hard open-files limit if given.
struct Node {
    pid_t pid = 0;
    Node(const std::string& board, const std::string& log, const std::string& compile_ms = kCompileMs, std::vector<std::string> extra = {},
         const std::string& open_files = {}) {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        std::vector<std::string> args = {DV_NODE, "--board", board, "--port", "0", "--board-process", DV_BOARD_PROCESS_BIN,
                                          "--board-process-compile-ms", compile_ms, "--board-process-memory-mb", kMemoryMb};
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
    ~Node() {
        if (pid) {
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
    }
};

struct Run {
    int code = -1;
    std::string output;
};

inline Run clang(const std::string& board, const std::string& args, const std::string& source = {}) {
    std::string file = board + "/../snippet.cpp";
    std::ofstream(file) << source;
    std::string cmd = std::string(DV_CLANG_CLI) + " --board " + board + " " + args + " < " + file + " 2>&1";
    Run r;
    FILE* p = popen(cmd.c_str(), "r");
    char buf[4096];
    for (size_t n; p && (n = std::fread(buf, 1, sizeof(buf), p)) > 0;) r.output.append(buf, n);
    int status = p ? pclose(p) : -1;
    r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return r;
}

// Waits until the board process has attached, by asking the Clang CLI.
inline bool attached(const std::string& board) {
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (std::chrono::steady_clock::now() < until) {
        if (std::filesystem::exists(dv::board_process::cli_socket(board)) && clang(board, "--status").output.find("attached") != std::string::npos)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

inline std::string text_of(const std::string& path) {
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), {});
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

} // namespace node_run
