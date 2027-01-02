#include <doctest/doctest.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include "agent/cli_server.hpp"
#include "agent/protocol.hpp"
#include "test_support.hpp"

using namespace dv;
using namespace dv::code_process;

namespace {

struct Run {
    int status = -1;
    std::string output;
};

// Runs the Clang CLI alongside board steps, as the node does.
struct CliNode {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared;
    std::unique_ptr<World> board;
    std::unique_ptr<Host> host;
    std::unique_ptr<CliServer> cli;

    explicit CliNode(uid_t allowed = geteuid(), CliLimits limits = {}) {
        shared = SharedWorld::create(0, test_place(), nullptr);
        REQUIRE(shared);
        board = board_world(*shared);
        HostSettings s;
        s.program = DV_TEST_CODE_PROCESS;
        s.agent_program = DV_AGENT_PROCESS_BIN;
        s.turn_bytes = size_t(1) << 20;
        host = std::make_unique<Host>(*shared, s);
        std::string error;
        cli = CliServer::listen(dir.path, *host, &error, allowed, limits);
        REQUIRE_MESSAGE(cli, error);
        cli->view(*board);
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

    void step(int n = 5) {
        for (int i = 0; i < n; ++i) {
            host->poll();
            cli->poll();
            board->step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // Steps until `done`; false past the patience.
    template <class F> bool step_until(F&& done) {
        auto until = std::chrono::steady_clock::now() + kPatience;
        while (!done()) {
            if (std::chrono::steady_clock::now() > until) return false;
            step(1);
        }
        return true;
    }

    // A client of the node's socket that speaks frames directly, as a misbehaving one would.
    int connect() const {
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::string path = cli_socket(dir.path);
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        return fd;
    }

    // The next frame on `fd`, while the board steps.
    bool frame(int fd, Frame& f) {
        FrameReader reader;
        bool got = false;
        step_until([&] {
            reader.pump(fd);
            got = reader.next(f);
            return got;
        });
        return got;
    }
};

// The node closed this client: reading finds the end, after anything it was sent.
bool closed_by_node(int fd) {
    char buf[4096];
    for (;;) {
        ssize_t r = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (r == 0) return true;
        if (r < 0) return false;
    }
}

void send_raw(int fd, uint32_t kind, uint64_t bytes, std::span<const std::byte> body = {}) {
    struct {
        uint32_t kind, pad;
        uint64_t bytes;
    } h{kind, 0, bytes};
    REQUIRE(::send(fd, &h, sizeof(h), MSG_NOSIGNAL) == ssize_t(sizeof(h)));
    if (!body.empty()) REQUIRE(::send(fd, body.data(), body.size(), MSG_NOSIGNAL) == ssize_t(body.size()));
}

int exit_code(const Run& r) { return WIFEXITED(r.status) ? WEXITSTATUS(r.status) : -1; }

} // namespace

TEST_CASE("agent view socket: two readers wait independently for new entries") {
    CliNode node;
    const Id agent = node.board->create({}, agents::Identity{});
    const Hash128 hash = node.board->payloads().put("answer", 6, node.board->step_number());
    const Id first = node.board->create(agent, agents::Entry{{}, agent, 1, hash, uint8_t(agents::Kind::Answer)});
    node.board->set(agent, agents::History{first, 1});
    const int a = node.connect(), b = node.connect();
    const agent_view::Request request{agent, first, {}, 0, true};
    const auto body = agent_view::encode(request);
    REQUIRE(send_frame(a, agent_view::kRead, body));
    REQUIRE(send_frame(b, agent_view::kRead, body));
    node.step();
    FrameReader early;
    Frame frame;
    early.pump(a);
    CHECK_FALSE(early.next(frame));
    const Id second = node.board->create(agent, agents::Entry{first, agent, 2, hash, uint8_t(agents::Kind::Answer)});
    node.board->set(agent, agents::History{second, 2});
    for (int fd : {a, b}) {
        REQUIRE(node.frame(fd, frame));
        REQUIRE(frame.kind == agent_view::kPage);
        std::vector<agent_view::AgentInfo> agents;
        agent_view::Page page;
        REQUIRE(agent_view::decode(frame.body, agents, page));
        REQUIRE(page.entries.size() == 1);
        CHECK(page.entries[0].id == second);
        CHECK(page.entries[0].text == "answer");
    }
    close(a);
    close(b);
}

TEST_CASE("agent view socket: a state change wakes a reader without a new entry") {
    CliNode node;
    const Id agent = node.board->create({}, agents::Identity{});
    node.board->set(agent, agents::History{});
    const int fd = node.connect();
    const auto body = agent_view::encode(agent_view::Request{agent, {}, {}, 0, true});
    REQUIRE(send_frame(fd, agent_view::kRead, body));
    node.step();
    agents::History changed;
    changed.talking = 1;
    node.board->set(agent, changed);
    Frame frame;
    REQUIRE(node.frame(fd, frame));
    std::vector<agent_view::AgentInfo> agents;
    agent_view::Page page;
    REQUIRE(agent_view::decode(frame.body, agents, page));
    REQUIRE(agents.size() == 1);
    CHECK(agents[0].history.talking == 1);
    CHECK(page.entries.empty());
    close(fd);
}

TEST_CASE("agent view socket: a slow reader cannot hold another reader") {
    CliLimits limits;
    limits.pending = 1024;
    CliNode node(geteuid(), limits);
    const Id agent = node.board->create({}, agents::Identity{});
    const std::string text(4096, 'x');
    const Hash128 hash = node.board->payloads().put(text.data(), text.size(), node.board->step_number());
    const Id entry = node.board->create(agent, agents::Entry{{}, agent, 0, hash, uint8_t(agents::Kind::Answer)});
    node.board->set(agent, agents::History{entry, 1});
    const int slow = node.connect(), other = node.connect();
    REQUIRE(send_frame(slow, agent_view::kRead, agent_view::encode(agent_view::Request{agent})));
    REQUIRE(send_frame(other, agent_view::kRead, agent_view::encode(agent_view::Request{})));
    Frame answer;
    REQUIRE(node.frame(other, answer));
    CHECK(answer.kind == agent_view::kPage);
    CHECK(node.step_until([&] { return closed_by_node(slow); }));
    close(slow);
    close(other);
}

TEST_CASE("agent view socket: measure a step with and without a waiting view") {
    CliNode node;
    const Id agent = node.board->create({}, agents::Identity{});
    node.board->set(agent, agents::History{});
    constexpr int steps = 10000;
    const auto measure = [&] {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < steps; ++i) { node.cli->poll(); node.board->step(); }
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / steps;
    };
    const double without = measure();
    const int fd = node.connect();
    REQUIRE(send_frame(fd, agent_view::kRead, agent_view::encode(agent_view::Request{agent, {}, {}, 0, true})));
    node.cli->poll();
    const double with = measure();
    std::printf("agent view step: without_us=%.3f with_us=%.3f steps=%d\n", without, with, steps);
    close(fd);
}

TEST_CASE("Clang CLI: C++ goes into the board's session, and Clang's messages come back") {
    CliNode n;
    Run good = n.clang("", "extern \"C\" int dv_from_cli() { return 1; }\n");
    CHECK_MESSAGE(exit_code(good) == 0, good.output);
    Run bad = n.clang("--agent 2", "int broken = no_such_name;\n");
    CHECK(exit_code(bad) == 1);
    CHECK(bad.output.find("no_such_name") != std::string::npos);
    CHECK(n.host->session().snippets.size() == 1);
}

TEST_CASE("Clang CLI: --retire starts a fresh session with the same snippets and returns once it has taken over") {
    CliNode n;
    REQUIRE(exit_code(n.clang("", "extern \"C\" int dv_kept() { return 1; }\n")) == 0);
    Run r = n.clang("--retire");
    CHECK_MESSAGE(exit_code(r) == 0, r.output);
    CHECK(r.output.find("1 snippets loaded, 0 failed") != std::string::npos);
    CHECK(n.host->starts() == 2);
    CHECK_FALSE(n.host->retiring());
}

TEST_CASE("Clang CLI: --status reports what happened to the code process since its last look") {
    CliNode n;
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
    CHECK(r.output.find(" MB resident") != std::string::npos);
    CHECK(r.output.find("notice: the code process killed by signal 9") != std::string::npos);
    Run again = n.clang("--status");
    CHECK(again.output.find("notice:") == std::string::npos);
}

TEST_CASE("Clang CLI: no board session at the socket is an error, not a hang") {
    ScratchDir d;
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
    CliNode n;
    umask(was);
    struct stat dir_st, sock_st;
    REQUIRE(stat(cli_dir(n.dir.path).c_str(), &dir_st) == 0);
    REQUIRE(stat(cli_socket(n.dir.path).c_str(), &sock_st) == 0);
    CHECK((dir_st.st_mode & 0777) == 0700);
    CHECK((sock_st.st_mode & 0777) == 0600);
    CHECK(dir_st.st_uid == geteuid());
}

TEST_CASE("Clang CLI: an existing directory for the socket is made private again") {
    ScratchDir board;
    REQUIRE(mkdir(cli_dir(board.path).c_str(), 0755) == 0);
    auto shared = SharedWorld::create(0, test_place(), nullptr);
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
    CliNode n(geteuid() + 1);
    Run r = n.clang("", "extern \"C\" int dv_from_stranger() { return 1; }\n");
    CHECK(exit_code(r) == 2);
    CHECK(r.output.find("closed the connection") != std::string::npos);
    CHECK(n.host->session().snippets.empty());
}

TEST_CASE("Clang CLI: clients past the limit are closed as they arrive; one that left counts until its compile is done") {
    CliLimits limits;
    limits.clients = 1;
    CliNode n(geteuid(), limits);
    int first = n.connect();
    n.step();
    int second = n.connect();
    n.step();
    CHECK(closed_by_node(second));
    CHECK_FALSE(closed_by_node(first));
    close(second);
    Run busy = n.clang("--status");
    CHECK(exit_code(busy) == 2);
    CHECK(busy.output.find("serving 1 Clang CLI clients already") != std::string::npos);

    // A left-behind compile holds its place until answered; this one waits for the test, so the third client arrives meanwhile.
    std::string release = n.dir.path + "/release";
    std::string gated = "#include <cstdio>\n#include <unistd.h>\nint dv_left_behind = [] {\n"
                        "    for (int i = 0; i < 2000; ++i) {\n"
                        "        if (std::FILE* f = std::fopen(\"" + release + "\", \"r\")) { std::fclose(f); return 1; }\n"
                        "        usleep(10000);\n"
                        "    }\n"
                        "    return 0;\n"
                        "}();\n";
    std::vector<std::byte> req = encode(CompileRequest{0, 0, gated});
    send_raw(first, uint32_t(Msg::Compile), req.size(), req);
    close(first);
    n.step();
    int third = n.connect();
    n.step();
    CHECK(closed_by_node(third));
    close(third);
    CHECK(n.host->session().snippets.empty());
    std::ofstream(release) << "go";
    REQUIRE(n.step_until([&] { return n.host->session().snippets.size() == 1 && n.cli->clients() == 0; }));
    Run r = n.clang("--status");
    CHECK_MESSAGE(exit_code(r) == 0, r.output);
}

TEST_CASE("Clang CLI: a request bigger than the limit closes its client before the node reads it") {
    CliLimits limits;
    limits.frame = 4096;
    CliNode n(geteuid(), limits);
    int fd = n.connect();
    send_raw(fd, uint32_t(Msg::Compile), uint64_t(1) << 30);
    REQUIRE(n.step_until([&] { return closed_by_node(fd); }));
    close(fd);
    CHECK(n.cli->clients() == 0);
}

TEST_CASE("Clang CLI: a client that never reads its answers is dropped once they pile up past the limit") {
    CliLimits limits;
    limits.pending = size_t(1) << 20;
    CliNode n(geteuid(), limits);
    n.host->set_session(session_of({std::string(size_t(64) << 10, 'x')}));
    int fd = n.connect();
    // Written as the node reads, never blocking: the test is the node too, so a full socket would wait forever.
    FrameWriter asks;
    for (int i = 0; i < 200; ++i) asks.add(uint32_t(Msg::Ask), encode(AskRequest{}));
    REQUIRE(n.step_until([&] {
        bool open = asks.flush(fd);
        return !open || asks.empty() || n.cli->clients() == 0;
    }));
    REQUIRE(n.step_until([&] { return n.cli->clients() == 0; }));
    close(fd);
}

TEST_CASE("Clang CLI: each agent reads every notice once, from its own place") {
    CliNode n;
    n.host->notice("something happened");
    Run one = n.clang("--status --agent 1");
    Run two = n.clang("--status --agent 2");
    Run one_again = n.clang("--status --agent 1");
    CHECK(one.output.find("notice: something happened") != std::string::npos);
    CHECK(two.output.find("notice: something happened") != std::string::npos);
    CHECK(one_again.output.find("notice:") == std::string::npos);
}

TEST_CASE("Clang CLI: a malformed request is answered, and a second request before the first's answer drops the client") {
    CliNode n;
    int fd = n.connect();
    std::vector<std::byte> junk(3, std::byte(0xFF));
    send_raw(fd, uint32_t(Msg::Compile), junk.size(), junk);
    Frame f;
    REQUIRE(n.frame(fd, f));
    CompileResult r;
    REQUIRE(f.kind == uint32_t(Msg::Compiled));
    REQUIRE(decode(f.body, r));
    CHECK_FALSE(r.ok);
    CHECK(r.diagnostics.find("could not read") != std::string::npos);

    std::vector<std::byte> req = encode(CompileRequest{0, 0, "int dv_twice = 1;\n"});
    send_raw(fd, uint32_t(Msg::Compile), req.size(), req);
    send_raw(fd, uint32_t(Msg::Compile), req.size(), req);
    REQUIRE(n.step_until([&] { return closed_by_node(fd); }));
    close(fd);
}

TEST_CASE("Clang CLI: a bad agent number or a missing file is an error, and nothing joins the session") {
    CliNode n;
    Run bad_number = n.clang("--agent abc");
    CHECK(exit_code(bad_number) == 2);
    CHECK(bad_number.output.find("usage") != std::string::npos);
    Run missing = n.clang(n.dir.path + "/no_such_file.cpp");
    CHECK(exit_code(missing) == 2);
    CHECK(missing.output.find("cannot read") != std::string::npos);
    n.step(20);
    CHECK(n.host->session().snippets.empty());
}

TEST_CASE("Clang CLI: open files raised to the hard limit; more clients than they hold are cut to what fits, with the reason") {
    CliLimits fits;
    fits.clients = 1;
    std::string why;
    CHECK(fit_clients(fits, &why) == 1);
    CHECK(why.empty());
    rlimit lim{};
    REQUIRE(getrlimit(RLIMIT_NOFILE, &lim) == 0);
    CHECK((lim.rlim_cur == lim.rlim_max || lim.rlim_max == RLIM_INFINITY));

    CliLimits too_many;
    too_many.clients = size_t(1) << 40;
    size_t served = fit_clients(too_many, &why);
    CHECK(served < too_many.clients);
    CHECK(served + too_many.node_fds < lim.rlim_cur);
    CHECK_MESSAGE(why.find("it serves at most " + std::to_string(served)) != std::string::npos, why);
}
