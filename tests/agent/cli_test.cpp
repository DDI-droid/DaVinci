#include <doctest/doctest.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

#include "agent/cli_server.hpp"

using namespace dv;
using namespace dv::agent;

namespace {

constexpr size_t kTestReserve = size_t(1) << 32;
constexpr auto kPatience = std::chrono::seconds(120);

// A temporary directory for the board's socket and the snippets the CLI reads.
struct TempDir {
    std::string path;
    TempDir() {
        char tmpl[] = "/tmp/dv-cli-XXXXXX";
        path = mkdtemp(tmpl);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

struct Run {
    int status = -1;
    std::string output;
};

// Runs the Clang CLI as the harness does, while the board steps, as the node does.
struct Node {
    TempDir dir;
    std::unique_ptr<SharedWorld> shared;
    std::unique_ptr<World> board;
    std::unique_ptr<Host> host;
    std::unique_ptr<CliServer> cli;

    explicit Node(uid_t allowed = geteuid()) {
        shared = SharedWorld::create(0, WorldPlace{WorldPlace::kDefaultAddress, kTestReserve}, nullptr);
        REQUIRE(shared);
        board = shared->make_world();
        HostSettings s;
        s.program = DV_TEST_AGENT;
        s.engine = DV_CLANG_ENGINE;
        s.turn_bytes = size_t(1) << 20;
        host = std::make_unique<Host>(*shared, s);
        std::string error;
        cli = CliServer::listen(dir.path, *host, &error, allowed);
        REQUIRE_MESSAGE(cli, error);
        host->start();
    }

    Run clang(const std::string& args, const std::string& source = {}) {
        std::string file = dir.path + "/snippet.cpp";
        std::ofstream(file) << source;
        std::string cmd = std::string(DV_CLANG_CLI) + " --board " + dir.path + " " + args + " < " + file + " 2>&1";
        Run r;
        std::atomic<bool> done{false};
        std::thread t([&] {
            FILE* p = popen(cmd.c_str(), "r");
            char buf[4096];
            for (size_t n; p && (n = std::fread(buf, 1, sizeof(buf), p)) > 0;) r.output.append(buf, n);
            r.status = p ? pclose(p) : -1;
            done = true;
        });
        auto until = std::chrono::steady_clock::now() + kPatience;
        while (!done && std::chrono::steady_clock::now() < until) {
            host->poll();
            cli->poll();
            board->step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        t.join();
        return r;
    }
};

int exit_code(const Run& r) { return WIFEXITED(r.status) ? WEXITSTATUS(r.status) : -1; }

} // namespace

TEST_CASE("Clang CLI: C++ goes into the board's session, and Clang's messages come back") {
    Node n;
    Run good = n.clang("", "extern \"C\" int dv_from_cli() { return 1; }\n");
    CHECK_MESSAGE(exit_code(good) == 0, good.output);
    Run bad = n.clang("--agent 2", "int broken = no_such_name;\n");
    CHECK(exit_code(bad) == 1);
    CHECK(bad.output.find("no_such_name") != std::string::npos);
    CHECK(n.host->session().snippets.size() == 1);
}

TEST_CASE("Clang CLI: --retire starts a fresh session with the same snippets and returns once it has taken over") {
    Node n;
    REQUIRE(exit_code(n.clang("", "extern \"C\" int dv_kept() { return 1; }\n")) == 0);
    Run r = n.clang("--retire");
    CHECK_MESSAGE(exit_code(r) == 0, r.output);
    CHECK(r.output.find("1 snippets loaded, 0 failed") != std::string::npos);
    CHECK(n.host->starts() == 2);
    CHECK_FALSE(n.host->retiring());
}

TEST_CASE("Clang CLI: --status tells the harness what happened to the agent process since it last looked") {
    Node n;
    REQUIRE(exit_code(n.clang("", "extern \"C\" int dv_seen() { return 1; }\n")) == 0);
    kill(n.host->pid(), SIGKILL);
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (n.host->starts() < 2 && std::chrono::steady_clock::now() < until) {
        n.host->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Run r = n.clang("--status");
    CHECK_MESSAGE(exit_code(r) == 0, r.output);
    CHECK(r.output.find("session: 1 snippets") != std::string::npos);
    CHECK(r.output.find("notice: the agent process killed by signal 9") != std::string::npos);
    Run again = n.clang("--status");
    CHECK(again.output.find("notice:") == std::string::npos);
}

TEST_CASE("Clang CLI: no board session at the socket is an error, not a hang") {
    TempDir d;
    std::string cmd = std::string(DV_CLANG_CLI) + " --board " + d.path + " < /dev/null 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    REQUIRE(p);
    char buf[512];
    std::string out;
    for (size_t k; (k = std::fread(buf, 1, sizeof(buf), p)) > 0;) out.append(buf, k);
    int status = pclose(p);
    CHECK(WEXITSTATUS(status) == 2);
    CHECK(out.find("no board session") != std::string::npos);
}

TEST_CASE("Clang CLI: the socket sits in a directory only the node's user may enter, whatever the umask") {
    mode_t was = umask(0);
    Node n;
    umask(was);
    struct stat dir_st, sock_st;
    REQUIRE(stat(cli_dir(n.dir.path).c_str(), &dir_st) == 0);
    REQUIRE(stat(cli_socket(n.dir.path).c_str(), &sock_st) == 0);
    CHECK((dir_st.st_mode & 0777) == 0700);
    CHECK((sock_st.st_mode & 0777) == 0600);
    CHECK(dir_st.st_uid == geteuid());
}

TEST_CASE("Clang CLI: an existing directory for the socket is made private again") {
    TempDir board;
    REQUIRE(mkdir(cli_dir(board.path).c_str(), 0755) == 0);
    auto shared = SharedWorld::create(0, WorldPlace{WorldPlace::kDefaultAddress, kTestReserve}, nullptr);
    REQUIRE(shared);
    Host host(*shared, HostSettings{});
    std::string error;
    auto cli = CliServer::listen(board.path, host, &error);
    REQUIRE_MESSAGE(cli, error);
    struct stat st;
    REQUIRE(stat(cli_dir(board.path).c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0700);
}

TEST_CASE("Clang CLI: a process of another user is refused before it can send C++") {
    Node n(geteuid() + 1);
    Run r = n.clang("", "extern \"C\" int dv_from_stranger() { return 1; }\n");
    CHECK(exit_code(r) == 2);
    CHECK(r.output.find("closed the connection") != std::string::npos);
    CHECK(n.host->session().snippets.empty());
}
