#include <doctest/doctest.h>
#include <signal.h>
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
#include "node_support.hpp"

using namespace node_run;

namespace {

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
    while (text_of(log).find("listening on") == std::string::npos && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::string said = text_of(log);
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

TEST_CASE("node: without --all-interfaces no iPad can reach it, so it says how to start it for one and gives no link") {
    ScratchDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    const std::string said = text_of(log);
    CHECK_MESSAGE(said.find("davinci://join") == std::string::npos, said);
    CHECK_MESSAGE(said.find("--all-interfaces") != std::string::npos, said);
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
    REQUIRE_MESSAGE(attached(board), text_of(log));
    std::string said = text_of(log);
    size_t at = said.find("1024 clients at once need");
    REQUIRE_MESSAGE(at != std::string::npos, said);
    CHECK(said.find("1024 clients at once need", at + 1) == std::string::npos);
    size_t most = said.find("it serves at most ", at);
    REQUIRE(most != std::string::npos);
    long served = std::atol(said.c_str() + most + std::strlen("it serves at most "));
    CHECK(served > 0);
    CHECK(served < 512);
}
