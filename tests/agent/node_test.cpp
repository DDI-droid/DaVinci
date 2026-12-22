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
#include <optional>
#include <string>
#include <thread>
#include <utility>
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

// An environment variable with another value, or none, for the nodes started while this lives.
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

// The key of the main node that opens this board, as it prints it.
std::string key_with(const std::string& board, std::vector<std::string> extra = {}) {
    static int runs = 0;
    const std::string log = board + "-" + std::to_string(++runs) + ".log";
    Node node(board, log, kCompileMs, std::move(extra));
    const std::string listening = said(log, "listening on ");
    node.stop();
    const size_t at = listening.find('#');
    REQUIRE_MESSAGE(at != std::string::npos, listening);
    return listening.substr(at + 1, listening.find(',', at) - at - 1);
}

bool only_its_owner_reads(const std::string& path) {
    using std::filesystem::perms;
    return (std::filesystem::status(path).permissions() & (perms::group_all | perms::others_all)) == perms::none;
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

TEST_CASE("node: --address says what goes into the pairing link, with the port the node listens on; one no iPad could dial stops the start before the board opens") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    {
        Node node(board, log, kCompileMs, {"--all-interfaces", "--address", "100.64.0.7"});
        const std::string link = said(log, "once for all its boards: "), listening = said(log, "listening on 0.0.0.0");
        const size_t hash = listening.find('#');
        REQUIRE_MESSAGE(hash != std::string::npos, listening);
        CHECK(link == "davinci://join?address=100.64.0.7" + listening.substr(0, hash) + "&key=" + listening.substr(hash + 1, 64));
        node.stop();
    }
    const std::string bad = "cannot put this into the pairing link: ";
    const std::vector<std::pair<std::vector<std::string>, std::string>> refused = {
        {{"--address", "100.64.0.7"}, "--address needs --all-interfaces"},
        {{"--all-interfaces", "--address", "100.64.0.700"}, bad + "100.64.0.700"},
        {{"--all-interfaces", "--address", "100.64.0.7:7700"}, bad + "100.64.0.7:7700"},
        {{"--all-interfaces", "--address", "fd7a:115c:a1e0::7"}, bad + "fd7a:115c:a1e0::7"},
        {{"--all-interfaces", "--address", "desk.example.net"}, bad + "desk.example.net"},
        {{"--all-interfaces", "--address", "127.0.0.1"}, bad + "127.0.0.1"},
    };
    for (size_t i = 0; i < refused.size(); ++i) {
        const std::string none = dir.path + "/none-" + std::to_string(i);
        Node node(none, none + ".log", kCompileMs, refused[i].first);
        said(none + ".log", refused[i].second);
        int status = 0;
        waitpid(node.pid, &status, 0);
        node.pid = 0;
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 2);
        CHECK_FALSE(std::filesystem::exists(none));
    }
}

TEST_CASE("node: every board a user opens has the one key kept in their data directory, readable by them only; --key and --cert take its place") {
    ScratchDir dir;
    const std::string first = dir.path + "/first", second = dir.path + "/second", kept = dir.path + "/data/davinci/node";
    std::string key;
    {
        const Variable data("XDG_DATA_HOME", dir.path + "/data");
        key = key_with(first);
        CHECK(key.size() == 64);
        CHECK(key_with(second) == key);
        CHECK(key_with(first) == key);
    }
    for (const std::string file : {".key", ".crt"}) {
        CAPTURE(file);
        REQUIRE(std::filesystem::exists(kept + file));
        CHECK(only_its_owner_reads(kept + file));
        CHECK_FALSE(std::filesystem::exists(first + "/node" + file));
    }
    // Without XDG_DATA_HOME it is under the home directory, and another user has another key.
    const Variable unset("XDG_DATA_HOME", std::nullopt), home("HOME", dir.path + "/home");
    CHECK(key_with(first) != key);
    CHECK(std::filesystem::exists(dir.path + "/home/.local/share/davinci/node.key"));
    CHECK(key_with(first, {"--key", kept + ".key", "--cert", kept + ".crt"}) == key);
}

TEST_CASE("node: a start that cannot write its whole key pair leaves no key, so the next start makes one") {
    ScratchDir dir;
    const Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string board = dir.path + "/board", kept = dir.path + "/data/davinci/", log = dir.path + "/node.log";
    // A folder stands where the certificate goes.
    std::filesystem::create_directories(kept + "node.crt");
    {
        Node node(board, log);
        CHECK(said(log, "cannot make the main node's key in ").find(dir.path) == 0);
        node.stop();
    }
    CHECK_FALSE(std::filesystem::exists(kept + "node.key"));
    std::filesystem::remove(kept + "node.crt");
    CHECK(key_with(board).size() == 64);
}

TEST_CASE("node: a key that has lost its certificate is kept, as every iPad is paired with it, and the node names the files it could not read") {
    ScratchDir dir;
    const Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string board = dir.path + "/board", kept = dir.path + "/data/davinci/", log = dir.path + "/node.log";
    key_with(board);
    const std::string key = text_of(kept + "node.key");
    REQUIRE_FALSE(key.empty());
    std::filesystem::remove(kept + "node.crt");
    Node node(board, log);
    const std::string why = said(log, "cannot start the network: ");
    CHECK_MESSAGE(why.find(kept + "node.crt") != std::string::npos, why);
    CHECK_MESSAGE(why.find(kept + "node.key") != std::string::npos, why);
    CHECK(text_of(kept + "node.key") == key);
    node.stop();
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
