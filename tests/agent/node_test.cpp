#include <doctest/doctest.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>

#include "agent/protocol.hpp"
#include "test_support.hpp"

extern char** environ;

namespace {

// Hard caps on the board process of every node a test starts.
constexpr const char* kCompileMs = "10000";
constexpr const char* kMemoryMb = kSanitized ? "0" : "2048";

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

// Waits until the board process has attached, by asking the Clang CLI.
bool attached(const std::string& board) {
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (std::chrono::steady_clock::now() < until) {
        if (std::filesystem::exists(dv::board_process::cli_socket(board)) && clang(board, "--status").output.find("attached") != std::string::npos)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

// The board process's pid, as --status gives it; 0 when it gives none.
pid_t board_process_pid(const std::string& board) {
    std::string out = clang(board, "--status").output;
    size_t at = out.find(", pid ");
    return at == std::string::npos ? 0 : pid_t(std::atoi(out.c_str() + at + 6));
}

// Gone, or a zombie waiting for whoever adopted it to reap it.
bool ended(pid_t pid) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string all;
    if (!std::getline(stat, all)) return true; // It can also be reaped between the open and the read.
    size_t paren = all.rfind(')');
    return paren != std::string::npos && paren + 2 < all.size() && all[paren + 2] == 'Z';
}

std::string read_file(const std::string& path) {
    std::ifstream in(path);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

} // namespace

TEST_CASE("node: davinci-node runs the board process; C++ sent through the CLI is saved with the board and loaded again") {
    ScratchDir dir;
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
    ScratchDir dir;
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

TEST_CASE("node: where the board's world cannot be placed, the board runs without agent code, and the CLI says why and how") {
    ScratchDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    // The last 2 MB of the user range: whatever the address bits, the board's reserve cannot fit there.
    char past[32];
    std::snprintf(past, sizeof(past), "%#" PRIxPTR, dv::board_process::user_address_end() - dv::board_process::WorldPlace::kAlign);
    Node node(board, log, kCompileMs, {"--board-process-world-address", past});
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (read_file(log).find("listening on") == std::string::npos && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::string said = read_file(log);
    REQUIRE_MESSAGE(said.find("listening on") != std::string::npos, said);
    CHECK(said.find("agent code is off") != std::string::npos);
    CHECK(said.find("user address range") != std::string::npos);
    CHECK(said.find("--board-process-world-address") != std::string::npos);
    for (const char* args : {"", "--status"}) {
        Run refused = clang(board, args, "extern \"C\" int dv_nowhere() { return 1; }\n");
        CHECK(refused.code == 2);
        CHECK_MESSAGE(refused.output.find("cannot be placed") != std::string::npos, refused.output);
        CHECK_MESSAGE(refused.output.find("user address range") != std::string::npos, refused.output);
        CHECK_MESSAGE(refused.output.find("--board-process-world-address") != std::string::npos, refused.output);
    }
    int status = node.stop();
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE("node: a board process never outlives its node, even one killed without a chance to stop it") {
    ScratchDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), log);
    pid_t board_process = board_process_pid(board);
    REQUIRE(board_process > 0);
    CHECK_FALSE(ended(board_process));
    kill(node.pid, SIGKILL);
    waitpid(node.pid, nullptr, 0);
    node.pid = 0;
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!ended(board_process) && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(ended(board_process));
}

TEST_CASE("node: a hard limit on open files too low for 1024 Clang CLI clients serves fewer and logs why once") {
    ScratchDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, {}, "512");
    REQUIRE_MESSAGE(attached(board), read_file(log));
    std::string said = read_file(log);
    size_t at = said.find("1024 clients at once need");
    REQUIRE_MESSAGE(at != std::string::npos, said);
    CHECK(said.find("1024 clients at once need", at + 1) == std::string::npos);
    size_t most = said.find("it serves at most ", at);
    REQUIRE(most != std::string::npos);
    long served = std::atol(said.c_str() + most + std::strlen("it serves at most "));
    CHECK(served > 0);
    CHECK(served < 512);
}
