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
#include <thread>

#include "agent/protocol.hpp"

extern char** environ;

namespace {

constexpr auto kPatience = std::chrono::seconds(120);
// Hard caps on the agent process of every node a test starts.
constexpr const char* kCompileMs = "10000";
constexpr const char* kMemoryMb = "2048";

struct TempDir {
    std::string path;
    TempDir() {
        char tmpl[] = "/tmp/dv-node-XXXXXX";
        path = mkdtemp(tmpl);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

// davinci-node on a board directory, as the user runs it, with the real agent process.
struct Node {
    pid_t pid = 0;
    Node(const std::string& board, const std::string& log, const std::string& compile_ms = kCompileMs) {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        std::vector<std::string> args = {DV_NODE, "--board", board, "--port", "0", "--agent", DV_AGENT_BIN, "--agent-compile-ms", compile_ms,
                                          "--agent-memory-mb", kMemoryMb};
        std::vector<char*> argv;
        for (std::string& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        REQUIRE(posix_spawn(&pid, DV_NODE, &fa, nullptr, argv.data(), environ) == 0);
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

Run clang(const std::string& board, const std::string& args, const std::string& source = {}) {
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

// Waits until the node's agent process has attached, as the harness would, by asking.
bool attached(const std::string& board) {
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (std::chrono::steady_clock::now() < until) {
        if (std::filesystem::exists(dv::agent::cli_socket(board)) && clang(board, "--status").output.find("attached") != std::string::npos)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

} // namespace

TEST_CASE("node: davinci-node runs the board's agent process; C++ sent through the CLI is saved with the board and loaded again") {
    TempDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    {
        Node node(board, log);
        REQUIRE_MESSAGE(attached(board), log);
        Run ok = clang(board, "", "struct Spin { float rate; };\nextern \"C\" int dv_node_kept() { return sizeof(Spin); }\n");
        CHECK_MESSAGE(ok.code == 0, ok.output);
        Run bad = clang(board, "", "int nope = missing_name;\n");
        CHECK(bad.code == 1);
        CHECK(bad.output.find("missing_name") != std::string::npos);
        int status = node.stop();
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
    }
    Node again(board, log);
    REQUIRE(attached(board));
    Run s = clang(board, "--status");
    CHECK_MESSAGE(s.output.find("session: 1 snippets") != std::string::npos, s.output);
    Run more = clang(board, "", "extern \"C\" int dv_node_more() { Spin s{}; return int(sizeof(s)); }\n");
    CHECK_MESSAGE(more.code == 0, more.output);
}

TEST_CASE("node: the compile deadline is a node setting, and a snippet Clang never finishes is stopped by it") {
    TempDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, "2000");
    REQUIRE_MESSAGE(attached(board), log);
    auto before = std::chrono::steady_clock::now();
    Run hung = clang(board, "", "int broken( {\n");
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(30));
    CHECK(hung.code == 1);
    CHECK_MESSAGE(hung.output.find("compile deadline of 2000 ms") != std::string::npos, hung.output);
    REQUIRE(attached(board));
    Run fine = clang(board, "", "extern \"C\" int dv_after_hang() { return 1; }\n");
    CHECK_MESSAGE(fine.code == 0, fine.output);
}
