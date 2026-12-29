#include <doctest/doctest.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "agent/protocol.hpp"
#include "compiler/snippets.hpp"
#include "node_support.hpp"
#include "pad.hpp"

using namespace node_run;

namespace {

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

// A terminal the node writes to, and all it has shown.
class Terminal {
public:
    Terminal() : fd_(posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK)) {
        REQUIRE(fd_ >= 0);
        REQUIRE(grantpt(fd_) == 0);
        REQUIRE(unlockpt(fd_) == 0);
        name = ptsname(fd_);
        reader_ = std::thread([this] {
            while (!closed_) {
                char part[4096];
                const ssize_t n = read(fd_, part, sizeof(part));
                if (n > 0) {
                    const std::lock_guard<std::mutex> guard(lock_);
                    shown_.append(part, size_t(n));
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
        });
    }
    ~Terminal() {
        closed_ = true;
        reader_.join();
        close(fd_);
    }
    Terminal(const Terminal&) = delete;
    Terminal& operator=(const Terminal&) = delete;
    std::string shown() const {
        const std::lock_guard<std::mutex> guard(lock_);
        return shown_;
    }
    bool shows(const std::string& text) const {
        return within(kPatience, [&] { return shown().find(text) != std::string::npos; });
    }
    std::string name;

private:
    int fd_;
    std::atomic<bool> closed_{false};
    mutable std::mutex lock_;
    std::string shown_;
    std::thread reader_;
};

} // namespace

TEST_CASE("node: davinci-node runs the code process; C++ sent through the CLI is saved with the board and loaded again") {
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

TEST_CASE("node: the compile deadline is a node setting, and a snippet that never finishes is stopped by it") {
    ScratchDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, "2000");
    REQUIRE_MESSAGE(attached(board), log);
    auto before = std::chrono::steady_clock::now();
    Run hung = clang(board, "", snippets::endless());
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
    std::snprintf(past, sizeof(past), "%#" PRIxPTR, dv::code_process::user_address_end() - dv::code_process::WorldPlace::kAlign);
    Node node(board, log, kCompileMs, {"--code-process-world-address", past});
    auto until = std::chrono::steady_clock::now() + kPatience;
    while (text_of(log).find("listening on") == std::string::npos && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::string said = text_of(log);
    REQUIRE_MESSAGE(said.find("listening on") != std::string::npos, said);
    CHECK(said.find("agent code is off") != std::string::npos);
    CHECK(said.find("user address range") != std::string::npos);
    CHECK(said.find("--code-process-world-address") != std::string::npos);
    for (const char* args : {"", "--status"}) {
        Run refused = clang(board, args, "extern \"C\" int dv_nowhere() { return 1; }\n");
        CHECK(refused.code == 2);
        CHECK_MESSAGE(refused.output.find("cannot be placed") != std::string::npos, refused.output);
        CHECK_MESSAGE(refused.output.find("user address range") != std::string::npos, refused.output);
        CHECK_MESSAGE(refused.output.find("--code-process-world-address") != std::string::npos, refused.output);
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

TEST_CASE("node: on a terminal it shows a code and its QR code while nothing is paired yet, and no code once something is") {
    ScratchDir dir;
    const Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string board = dir.path + "/board", start = "davinci://join?address=";
    const Terminal terminal;
    {
        Node node(board, terminal.name, kCompileMs, {"--all-interfaces"});
        REQUIRE_MESSAGE(terminal.shows("\x1b[0m"), terminal.shown());
        const std::string shown = terminal.shown(), link = shown.substr(std::min(shown.size(), shown.find(start)));
        const std::string code = part_of(link, "code");
        CHECK(code.size() == 32);
        CHECK(part_of(link, "key").size() == 64);
        CHECK(shown.find("15 minutes") != std::string::npos);
        node.stop();
    }
    // Another start, another code.
    const std::string first = part_of(terminal.shown(), "code");
    {
        const Terminal next;
        Node node(board, next.name, kCompileMs, {"--all-interfaces"});
        REQUIRE_MESSAGE(next.shows("\x1b[0m"), next.shown());
        CHECK(part_of(next.shown(), "code") != first);
        node.stop();
    }
    std::ofstream(dir.path + "/data/davinci/paired") << std::string(64, 'a') << " iPad 2026-12-27\n";
    const Terminal last;
    Node node(board, last.name, kCompileMs, {"--all-interfaces"});
    REQUIRE_MESSAGE(last.shows("davinci-node pair"), last.shown());
    CHECK(last.shown().find(start) != std::string::npos);
    CHECK(last.shown().find("code=") == std::string::npos);
    node.stop();
}

TEST_CASE("node: davinci-node pair gives the running main node's link with a new code each time, to its user only; the log never has one") {
    ScratchDir dir;
    const Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string log = dir.path + "/node.log";
    const Run none = node_command("pair");
    CHECK(none.code == 1);
    CHECK_MESSAGE(none.output.find("--all-interfaces") != std::string::npos, none.output);

    Node node(dir.path + "/board", log, kCompileMs, {"--all-interfaces"});
    const std::string known = said(log, "find it at ");
    CHECK(part_of(known, "code").empty());
    CHECK(only_its_owner_reads(dir.path + "/data/davinci/node.sock"));
    const std::string first = new_link(), second = new_link();
    for (const std::string& link : {first, second}) {
        CHECK(part_of(link, "address") == part_of(known, "address"));
        CHECK(part_of(link, "key") == part_of(known, "key"));
        CHECK(part_of(link, "code").size() == 32);
        CHECK(text_of(log).find(part_of(link, "code")) == std::string::npos);
    }
    CHECK(part_of(first, "code") != part_of(second, "code"));
    CHECK(text_of(log).find("code=") == std::string::npos);
    node.stop();
    CHECK(node_command("pair").code == 1);
}

TEST_CASE("node: davinci-node unpair lists the paired devices, and takes one off by the start of its key when that names just one") {
    ScratchDir dir;
    const Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string folder = dir.path + "/data/davinci", list = folder + "/paired";
    const Run empty = node_command("unpair");
    CHECK(empty.code == 0);
    CHECK_MESSAGE(empty.output.find("no device is paired") != std::string::npos, empty.output);

    const std::string ipad = "ab" + std::string(62, '1') + " iPad 2026-12-27\n", node = "ac" + std::string(62, '2') + " node 2026-12-26\n";
    std::ofstream(list) << ipad << node;
    const Run all = node_command("unpair");
    CHECK(all.code == 0);
    CHECK_MESSAGE(all.output.find("iPad ab1111") != std::string::npos, all.output);
    CHECK_MESSAGE(all.output.find("node ac2222") != std::string::npos, all.output);
    CHECK(node_command("unpair a").code == 1);
    CHECK(node_command("unpair b").code == 1);
    CHECK(text_of(list) == ipad + node);
    const Run off = node_command("unpair ab11");
    CHECK_MESSAGE(off.code == 0, off.output);
    CHECK(text_of(list) == node);
    CHECK(only_its_owner_reads(list));
    CHECK(node_command("forget ab11").code == 2);
}

TEST_CASE("node: with a list of paired devices it cannot read, davinci-node says so instead of starting with none, and unpair changes nothing") {
    ScratchDir dir;
    const Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string list = dir.path + "/data/davinci/paired", torn = "ab" + std::string(62, '1') + " iPad 2026-12-27\nac22\n";
    const std::string problem = "cannot read the list of paired devices " + list;
    REQUIRE(node_command("unpair").code == 0);
    std::ofstream(list) << torn;
    for (const char* command : {"unpair", "unpair ab11"}) {
        const Run run = node_command(command);
        CHECK(run.code == 1);
        CHECK_MESSAGE(run.output.find(problem) != std::string::npos, run.output);
    }
    CHECK(text_of(list) == torn);

    const std::string log = dir.path + "/node.log";
    Node node(dir.path + "/board", log, kCompileMs, {"--all-interfaces"});
    CHECK_MESSAGE(within(kPatience, [&] { return ended(node.pid); }), text_of(log));
    CHECK_MESSAGE(text_of(log).find(problem) != std::string::npos, text_of(log));
}

TEST_CASE("node: --address says what goes into the pairing link, with the port the node listens on; one no iPad could dial stops the start before the board opens") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    {
        Node node(board, log, kCompileMs, {"--all-interfaces", "--address", "100.64.0.7"});
        const Pairing given = found_in(log);
        CHECK(given.address.starts_with("100.64.0.7:"));
        // It is the port where a device that isn't paired is turned away.
        Asking here({"127.0.0.1" + given.address.substr(given.address.find(':')), given.key, {}}, "node-stranger");
        CHECK(here.boards().empty());
        CHECK_MESSAGE(here.link.not_paired(), here.link.problem());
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

TEST_CASE("node: the code process and the agent process never outlive their node, even one killed without a chance to stop it; nor does the board process, which saves and stops") {
    ScratchDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log);
    REQUIRE_MESSAGE(attached(board), log);
    pid_t code_process = code_process_pid(board), its_board = board_process(node.pid), compiles = agent_process(its_board);
    REQUIRE(code_process > 0);
    REQUIRE_MESSAGE(its_board > 0, "the node process has no board process");
    REQUIRE(compiles > 0);
    CHECK_FALSE(ended(code_process));
    kill(node.pid, SIGKILL);
    waitpid(node.pid, nullptr, 0);
    node.pid = 0;
    CHECK(within(std::chrono::seconds(10), [&] { return ended(code_process) && ended(compiles) && ended(its_board); }));
    CHECK_MESSAGE(text_of(log).find("stopped at step ") != std::string::npos, text_of(log));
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
