// A second machine of the cluster: davinci-node started with a main node's link, beside that main node on this machine, each with a data folder of its own.
#include <doctest/doctest.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "davinci/net/cluster.hpp"
#include "node_support.hpp"
#include "pad.hpp"
#ifdef DV_TEST_CLIENT
#include "davinci/net/streams.hpp"
#include "stream/memory_picture.hpp"
#endif

using namespace node_run;
using namespace std::chrono_literals;

namespace {

// A machine: what its davinci-node keeps, and that program while it runs.
struct Place {
    ScratchDir dir;
    std::string log = dir.path + "/node.log";
    std::optional<Node> node;

    void start(const std::vector<std::string>& options) {
        const Variable data{"XDG_DATA_HOME", dir.path};
        node.emplace("", log, kCompileMs, options, "", program());
    }
    // Where programs have to start, in a cgroup of its own, as a machine has.
    std::string program() const {
        if (!std::getenv("DV_REQUIRE_PROGRAMS")) return node_program();
        const std::string script = dir.path + "/davinci-node";
        std::ofstream(script) << "#!/bin/sh\nexec systemd-run --user --scope --quiet -p Delegate=yes " << node_program() << " \"$@\"\n";
        std::filesystem::permissions(script, std::filesystem::perms::owner_all);
        return script;
    }
    std::string file(const std::string& name) const { return dir.path + "/davinci/" + name; }
    std::string board(std::uint64_t id) const { return board_folder(dir.path, id); }
    std::vector<pid_t> boards() const { return board_processes(node->pid); }
};

struct MainNode : Place {
    // Where it listens at first is where it listens after a restart, and its boards on the ports after it.
    std::string port = "0";

    MainNode() {
        run();
        const std::string address = found_in(log).address;
        port = address.substr(address.rfind(':') + 1);
    }
    void run() { start({"--all-interfaces", "--no-port-mapping", "--port", port}); }
    void restart() {
        node->stop();
        run();
    }
    std::string key() const { return found_in(log).key; }
    std::string link() const {
        const Variable data{"XDG_DATA_HOME", dir.path};
        return new_link();
    }
    Pairing pairing() const { return read_link(link()); }

    // What agents' code that does this once on the board prints.
    std::string told(std::uint64_t id, const std::string& body) const {
        REQUIRE_MESSAGE(attached(board(id)), text_of(log));
        return clang(board(id), "", "#include <string>\n#include \"agent/api.hpp\"\n#include \"davinci/framework.hpp\"\n#include \"davinci/lib/machines.hpp\"\n"
                                    "#include \"davinci/lib/process.hpp\"\n#include \"davinci/net/streams.hpp\"\ndv::code_process::once([](dv::World& w) {\n" + body + "\n});\n").output;
    }
    // Whether it comes to print that.
    bool tells(std::uint64_t id, const std::string& body, const std::string& what) const {
        std::string last;
        const bool came = within(kPatience, [&] { return (last = told(id, body)).find(what) != std::string::npos; });
        if (!came) MESSAGE(last);
        return came;
    }
};

struct OtherNode : Place {
    void join(const MainNode& main, const std::vector<std::string>& more = {}) {
        std::vector<std::string> options = {"--join", main.link()};
        options.insert(options.end(), more.begin(), more.end());
        start(options);
        said(log, "this machine has joined the main node ");
    }
};

#if defined(__aarch64__)
constexpr const char* kProcessor = "Arm64";
#else
constexpr const char* kProcessor = "X64";
#endif

// The other nodes on the board, each with its connection and, once it has said that itself, its processor.
constexpr const char* kNodes = R"cpp(
    std::string nodes;
    w.query<const dv::Node>().each([&](dv::Id node, const dv::Node&) {
        const dv::Id end = dv::machines::end_to(w, dv::kMainMachine, node);
        const auto* link = end ? w.get<dv::ConnectionState>(end) : nullptr;
        const auto* processor = w.get<dv::Processor>(node);
        nodes += link && link->status == dv::ConnectionStatus::Up ? " up" : " down";
        if (processor) nodes += processor->type == dv::ProcessorType::X64 ? " X64" : processor->type == dv::ProcessorType::Arm64 ? " Arm64" : " unknown";
    });
    dv::code_process::print("nodes:" + nodes + ".");
)cpp";
const std::string kUp = std::string("nodes: up ") + kProcessor + ".", kDown = std::string("nodes: down ") + kProcessor + ".";

// Puts a program, a script for the shell, into the other node's tree.
std::string start_there(const std::string& script) {
    return R"cpp(
    dv::Id node;
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { node = id; });
    dv::process::LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", R"sh()cpp" + script + R"cpp()sh"};
    w.set(w.create(node), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
)cpp";
}

constexpr const char* kPrograms = R"cpp(
    std::string programs;
    w.query<const dv::process::DaVinciProcess>().each([&](dv::Id id, const dv::process::DaVinciProcess&) {
        const auto* state = w.get<dv::process::ProcessState>(id);
        if (!state) programs += " not started";
        else if (state->why[0]) programs += std::string(" can't start: ") + state->why;
        else if (state->doing == dv::process::Doing::Ended) programs += " ended with " + std::to_string(state->exit_code);
        else programs += " runs";
    });
    dv::code_process::print("programs:" + programs + ".");
)cpp";

// Whether programs can start on this machine; CI sets DV_REQUIRE_PROGRAMS where they can.
bool programs_run(const MainNode& main, std::uint64_t board) {
    main.told(board, start_there("exit 0"));
    std::string said;
    REQUIRE(within(kPatience, [&] { return (said = main.told(board, kPrograms)).find("ended with 0") != std::string::npos || said.find("can't start") != std::string::npos; }));
    if (said.find("can't start") == std::string::npos) return true;
    REQUIRE_FALSE_MESSAGE(std::getenv("DV_REQUIRE_PROGRAMS"), said);
    MESSAGE("programs can't start on this machine: " << said);
    return false;
}

// A program in the other node's tree that says there who it is, and ends with this code once the test lets it.
struct Waiter {
    ScratchDir dir;
    pid_t pid = 0;

    Waiter(const MainNode& main, std::uint64_t board, int code) {
        const std::string started = dir.path + "/started";
        main.told(board, start_there("echo $$ > " + started + "; while [ ! -e " + dir.path + "/go ]; do sleep 0.05; done; exit " + std::to_string(code)));
        REQUIRE(within(kPatience, [&] { return text_of(started).ends_with("\n"); }));
        pid = std::stoi(text_of(started));
    }
    void let_go() const {
        std::ofstream(dir.path + "/go") << "go";
        REQUIRE(within(kPatience, [&] { return ended(pid); }));
        // Long enough for a step of the board process that started it.
        std::this_thread::sleep_for(500ms);
    }
};

std::uint64_t opened_last(Asking& pad) {
    const std::vector<dv::net::BoardInfo> all = pad.boards();
    REQUIRE_FALSE(all.empty());
    return std::max_element(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.opened_ms < b.opened_ms; })->id;
}

// Makes a board and opens it.
std::uint64_t open_new(Asking& pad, const std::string& name) {
    const std::uint64_t board = pad.make(name);
    REQUIRE_FALSE(pad.open(board).empty());
    return board;
}

// The two machines in a home of their own, router.sh's, which needs root: the main node on "node", the other one on "home".
const auto kNeedsRouter = doctest::skip(std::getenv("DV_FAR_ROUTER") == nullptr);

struct Networks {
    Networks() { router("up"); }
    ~Networks() {
        run(std::string("bash ") + DV_TESTS_DIR + "/agent/router.sh down");
        enter("/proc/1/ns/net");
    }
    static void router(const std::string& command) {
        const Run done = run(std::string("bash ") + DV_TESTS_DIR + "/agent/router.sh " + command + " 2>&1");
        REQUIRE_MESSAGE(done.code == 0, done.output);
    }
    // What starts from now on is there.
    static void go(const std::string& place) { enter("/run/netns/far-" + place); }
    static void enter(const std::string& network) {
        const int fd = ::open(network.c_str(), O_RDONLY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        REQUIRE(::setns(fd, CLONE_NEWNET) == 0);
        ::close(fd);
    }
};

// Where the main node sees the other one, and the addresses that one has.
constexpr const char* kAddresses = R"cpp(
    std::string all;
    w.query<const dv::Node>().each([&](dv::Id node, const dv::Node&) {
        const dv::Id end = dv::machines::end_to(w, dv::kMainMachine, node);
        if (const auto* link = end ? w.get<dv::ConnectionState>(end) : nullptr) all += "seen at " + dv::machines::format(link->peer);
        if (const auto* own = w.get<dv::Addresses>(node))
            for (int i = 0; i < own->count; ++i) all += ", has " + dv::machines::format(own->list[i]);
    });
    dv::code_process::print(all + ".");
)cpp";

} // namespace

TEST_CASE("other node: it joins with a link once and is on the board that runs, comes back without the link, and is no main node") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    CHECK(text_of(other.log).find("this machine has joined the main node " + main.key().substr(0, 12)) != std::string::npos);
    CHECK_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));

    CHECK(other.node->stop() == 0);
    CHECK(main.tells(board, kNodes, kDown));
    other.start({});
    CHECK_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    CHECK(text_of(other.log).find("davinci://") == std::string::npos);
    CHECK_FALSE(std::filesystem::exists(other.file("paired")));
    CHECK_FALSE(std::filesystem::exists(other.file("boards")));

    // A folder of its own is a main node's.
    const Variable data{"XDG_DATA_HOME", other.dir.path};
    const Run with_board = node_command("--board " + other.dir.path + "/own");
    CHECK(with_board.code == 2);
    CHECK_MESSAGE(with_board.output.find(other.file("joined")) != std::string::npos, with_board.output);
}

TEST_CASE("other node: it joins every board that runs, also one opened later, starts none, and leaves which was opened last") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t second = open_new(pad, "Second"), first = open_new(pad, "First"), later = pad.make("Later");
    OtherNode other;
    other.join(main);
    for (const std::uint64_t board : {first, second}) CHECK_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    CHECK(text_of(other.log).find("the board \"First\" runs here too") != std::string::npos);
    CHECK(other.boards().size() == 2);
    CHECK(main.boards().size() == 2);
    CHECK(opened_last(pad) == first);

    REQUIRE_FALSE(pad.open(later).empty());
    CHECK_MESSAGE(main.tells(later, kNodes, kUp), text_of(other.log));
    CHECK(other.boards().size() == 3);
    CHECK(opened_last(pad) == later);
}

TEST_CASE("other node: a program in its tree runs there, and how it ended is on the main node") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    if (!programs_run(main, board)) return;

    const std::string ran = other.dir.path + "/ran";
    main.told(board, start_there("echo \"$XDG_DATA_HOME\" > " + ran + "; exit 7"));
    CHECK(main.tells(board, kPrograms, "ended with 7"));
    CHECK(text_of(ran) == other.dir.path + "\n");
}

TEST_CASE("other node: it goes on while the main node is away, and its changes arrive afterwards, also those from before it started again itself") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    if (!programs_run(main, board)) return;

    bool restarts = false;
    SUBCASE("it runs on") {}
    SUBCASE("it starts again meanwhile") { restarts = true; }
    const Waiter program(main, board, 9);
    REQUIRE(main.tells(board, kPrograms, " runs"));
    main.node->stop();
    program.let_go();
    if (restarts) {
        CHECK(other.node->stop() == 0);
        other.start({});
        std::this_thread::sleep_for(500ms);
    }
    main.run();
    REQUIRE_FALSE(pad.open(board).empty());
    CHECK_MESSAGE(main.tells(board, kPrograms, "ended with 9"), text_of(other.log));
    CHECK(main.tells(board, kNodes, kUp));
}

TEST_CASE("other node: once the main node is back with its boards opened in another order, each on the port another had, it finds every board again") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t first = open_new(pad, "First"), second = open_new(pad, "Second");
    OtherNode other;
    other.join(main);
    for (const std::uint64_t board : {first, second}) REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const std::vector<pid_t> processes = other.boards();
    std::string port;
    for (const auto& order : {std::vector{first, second}, std::vector{second, first}}) {
        main.restart();
        const std::string at = pad.open(order.front());
        if (!port.empty()) CHECK(at == port);
        port = at;
        REQUIRE_FALSE(pad.open(order.back()).empty());
        for (const std::uint64_t board : order) CHECK_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    }
    CHECK(other.boards() == processes);
}

TEST_CASE("other node: a board process of its own that crashes comes back to its board") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const pid_t before = board_process(other.node->pid);
    kill(before, SIGSEGV);
    CHECK_MESSAGE(next_board_process(other.node->pid, before) > 0, text_of(other.log));
    CHECK_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    if (!programs_run(main, board)) return;
    main.told(board, start_there("exit 3"));
    CHECK_MESSAGE(main.tells(board, kPrograms, "ended with 3"), text_of(other.log));
}

TEST_CASE("other node: unpair ends it within a second, its files stay, and it needs a new link to come back") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    {
        const Variable data{"XDG_DATA_HOME", main.dir.path};
        const std::string all = node_command("unpair").output, node = all.substr(all.find("node ") + 5, 64);
        REQUIRE_MESSAGE(node_command("unpair " + node).code == 0, all);
    }
    const std::string told = "doesn't know this machine; run davinci-node pair there, then davinci-node --join '<link>' here";
    // The main node looks once a second, and the other one then saves its boards.
    CHECK_MESSAGE(within(3s, [&] { return ended(other.node->pid); }), text_of(other.log));
    CHECK(WEXITSTATUS(other.node->stop()) == 1);
    CHECK(count_of(text_of(other.log), told) == 1);
    CHECK(std::filesystem::exists(other.file("joined")));
    CHECK(std::filesystem::exists(other.board(board)));

    other.start({});
    CHECK(within(kPatience, [&] { return ended(other.node->pid); }));
    CHECK(count_of(text_of(other.log), told) == 2);
    other.start({"--join", main.link()});
    CHECK_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
}

TEST_CASE("far reach: what another node changes while its network is cut arrives once the network is back" * kNeedsRouter) {
    const Networks networks;
    Networks::go("node");
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    Networks::go("home");
    OtherNode other;
    other.join(main, {"--all-interfaces"});
    REQUIRE_MESSAGE(main.tells(board, kAddresses, "has 10.7.0.3:"), text_of(other.log));

    Networks::router("cut");
    REQUIRE(run("ip -n far-home link add extra type dummy && ip -n far-home addr add 10.8.0.3/24 dev extra && ip -n far-home link set extra up").code == 0);
    std::this_thread::sleep_for(3s);
    CHECK(main.told(board, kAddresses).find("10.8.0.3") == std::string::npos);
    CHECK(other.boards().size() == 1);
    Networks::router("mend");
    CHECK_MESSAGE(main.tells(board, kAddresses, "has 10.8.0.3:"), text_of(other.log));
}

TEST_CASE("far reach: another node uses the faster of two networks it shares with the main node, the other one while that is unplugged, and then the faster one again" * kNeedsRouter) {
    const Networks networks;
    Networks::router("plug");
    Networks::go("node");
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    Networks::go("home");
    OtherNode other;
    other.join(main);
    CHECK_MESSAGE(main.tells(board, kAddresses, "seen at 10.9.0.2:"), text_of(other.log));
    Networks::router("unplug");
    CHECK_MESSAGE(main.tells(board, kAddresses, "seen at 10.7.0.3:"), text_of(other.log));
    Networks::router("plug");
    CHECK_MESSAGE(main.tells(board, kAddresses, "seen at 10.9.0.2:"), text_of(other.log));
}

#ifdef DV_TEST_CLIENT
TEST_CASE("other node: the window of a program in its tree shows on an iPad that agents' code has wired to it by hand") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    // Listens too, so the iPad connects to it.
    other.join(main, {"--all-interfaces"});
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    if (!programs_run(main, board)) return;

    Pad shows(main.pairing(), {}, 0, "other-node-pad", nullptr, board);
    dv::streams::Streams streams(shows.w(), *shows.machine.network);
    REQUIRE(shows.until([&] { return shows.board() != dv::Id{}; }));
    const std::string made = main.told(board, R"cpp(
    dv::Id node;
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { node = id; });
    dv::process::LaunchSpec spec;
    spec.argv = {")cpp" DV_TEST_CLIENT R"cpp(", "show", "336699"};
    spec.display = {320, 200};
    const dv::Id program = w.create(node), stream = w.create(program), window = w.create(dv::Id()cpp" + std::to_string(shows.board().v) + R"cpp(ull));
    w.set(program, dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
    w.set(stream, dv::StreamSource{});
    w.set(window, dv::Placement{});
    w.set(window, dv::StreamSink{stream});
    w.set(window, dv::RenderOn{dv::RenderMethod::Process});
    dv::machines::connect(w, dv::machines::machine_of(w, window), node);
)cpp");
    REQUIRE_MESSAGE(shows.until([&] { return !shows.on_board<dv::StreamSink>().empty(); }), made);
    dv::streams::Consumer records = streams.consumer(shows.on_board<dv::StreamSink>().front());
    streamtest::MemoryPicture pixels;
    dv::surface::Follower follower(pixels);
    CHECK_MESSAGE(shows.until([&] {
        while (const auto record = records.next())
            if (!follower.take(record->bytes->bytes())) records.begin_again();
        return !pixels.shown.empty();
    }), main.told(board, kPrograms) << text_of(other.log));
    REQUIRE_FALSE(pixels.shown.empty());
    const streamtest::MemoryPicture::Shown& window = pixels.shown.back();
    CHECK((window.head.surface.width == 320 && window.head.surface.height == 200));
    CHECK((window.rgba[0] == 0x33 && window.rgba[1] == 0x66 && window.rgba[2] == 0x99));
}
#endif
