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
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "davinci/net/cluster.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/payloads.hpp"
#include "node_support.hpp"
#include "pad.hpp"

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
        return clang(board(id), "", "#include <string>\n#include \"agent/api.hpp\"\n#include \"davinci/framework.hpp\"\n#include \"davinci/lib/ink.hpp\"\n#include \"davinci/lib/machines.hpp\"\n"
                                    "#include \"davinci/lib/process.hpp\"\ndv::code_process::once([](dv::World& w) {\n" + body + "\n});\n").output;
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

bool advances(const MainNode& main, std::uint64_t board, const std::string& component) {
    const std::string query = "w.query<const " + component + ">().each([](dv::Id, const " + component + "& v) { dv::code_process::print(\"count=\" + std::to_string(v.value)); });";
    const std::string read = main.told(board, query);
    const auto at = read.find("count=");
    REQUIRE_MESSAGE(at != std::string::npos, read);
    const int before = std::stoi(read.substr(at + 6));
    const std::string later = "w.query<const " + component + ">().each([](dv::Id, const " + component + "& v) { if (v.value > " + std::to_string(before + 20) +
                              ") dv::code_process::print(\"advanced\"); });";
    return main.tells(board, later, "advanced");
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

TEST_CASE("other node: two independent node processes share a board while one goes away") {
    MainNode main;
    Asking asking(main.pairing());
    const std::uint64_t board = open_new(asking, "First");
    OtherNode first, second;
    first.join(main);
    second.join(main);
    const std::string both = std::string("nodes: up ") + kProcessor + " up " + kProcessor + ".";
    REQUIRE_MESSAGE(main.tells(board, kNodes, both), text_of(first.log) << text_of(second.log));
    if (!programs_run(main, board)) return;
    const std::string run_on_up = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id node, const dv::Node&) {
        const dv::Id end = dv::machines::end_to(w, dv::kMainMachine, node);
        const auto* link = end ? w.get<dv::ConnectionState>(end) : nullptr;
        if (!link || link->status != dv::ConnectionStatus::Up) return;
        dv::process::LaunchSpec spec;
        spec.argv = {"/bin/sh", "-c", "touch \"$XDG_DATA_HOME/runs\""};
        w.set(w.create(node), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
    });
)cpp";
    main.told(board, run_on_up);
    REQUIRE(within(kPatience, [&] { return std::filesystem::exists(first.dir.path + "/runs") && std::filesystem::exists(second.dir.path + "/runs"); }));
    Pad pad(main.pairing(), {}, 0, "n7-app-pad", nullptr, board);
    REQUIRE(pad.until([&] { return bool(pad.board()); }));
    pad.draw();
    const std::string count = R"cpp(
    int strokes = 0;
    w.query<const dv::ink::Stroke>().each([&](dv::Id, const dv::ink::Stroke&) { ++strokes; });
    dv::code_process::print(std::to_string(strokes) + " strokes");
)cpp";
    CHECK(main.tells(board, count, "1 strokes"));
    REQUIRE(first.node->stop() == 0);
    const std::string status = R"cpp(
    int up = 0, down = 0;
    w.query<const dv::Node>().each([&](dv::Id node, const dv::Node&) {
        const dv::Id end = dv::machines::end_to(w, dv::kMainMachine, node);
        const auto* link = end ? w.get<dv::ConnectionState>(end) : nullptr;
        if (link && link->status == dv::ConnectionStatus::Up) ++up; else ++down;
    });
    dv::code_process::print(std::to_string(up) + " up, " + std::to_string(down) + " down");
)cpp";
    REQUIRE(main.tells(board, status, "1 up, 1 down"));
    std::filesystem::remove(second.dir.path + "/runs");
    main.told(board, run_on_up);
    CHECK(within(kPatience, [&] { return std::filesystem::exists(second.dir.path + "/runs"); }));
    pad.draw();
    CHECK(main.tells(board, count, "2 strokes"));
}

TEST_CASE("other node code: two nodes run their own systems and an iPad sees both results") {
    MainNode main;
    Asking asking(main.pairing());
    const std::uint64_t board = open_new(asking, "First");
    Pad app(main.pairing(), {}, 0, "node-code-two-pad", nullptr, board);
    REQUIRE(app.until([&] { return app.machine.sync->joined() && app.board(); }));
    OtherNode first, second;
    first.join(main);
    second.join(main);
    const std::string both = std::string("nodes: up ") + kProcessor + " up " + kProcessor + ".";
    REQUIRE_MESSAGE(main.tells(board, kNodes, both), (text_of(first.log) + text_of(second.log)));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteTwo { int value = 0; };
static void mark_two(dv::World& w) { w.query<RemoteTwo>().each([](dv::Id, RemoteTwo& r) { r.value = 1; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteTwo{});
        w.system(dv::Machine{id}, "two marks", mark_two);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(
    std::vector<dv::Id> parents;
    w.query<const RemoteTwo>().each([&](dv::Id id, const RemoteTwo& r) { if (r.value == 1) parents.push_back(w.parent(id)); });
    if (parents.size() == 2 && parents[0] != parents[1]) dv::code_process::print("both nodes ran");
)cpp";
    REQUIRE_MESSAGE(main.tells(board, look, "both nodes ran"), (put.output + text_of(first.log) + text_of(second.log)));
    const Run bridge = clang(main.board(board), "", R"cpp(
struct SharedTwo { int32_t first = 0, second = 0; };
dv::code_process::once([](dv::World& w) {
    w.query<const dv::IPad>().each([&](dv::Id id, const dv::IPad&) { w.set(w.create(id), SharedTwo{}); });
});
dv::code_process::system("relay two", [](dv::World& w) {
    std::vector<dv::Id> nodes;
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { nodes.push_back(id); });
    int first = 0, second = 0;
    if (nodes.size() == 2) w.query<const RemoteTwo>().each([&](dv::Id id, const RemoteTwo& r) {
        if (w.parent(id) == nodes[0]) first = r.value;
        if (w.parent(id) == nodes[1]) second = r.value;
    });
    w.query<SharedTwo>().each([&](dv::Id, SharedTwo& r) { r.first = first; r.second = second; });
});
)cpp");
    REQUIRE_MESSAGE(bridge.code == 0, bridge.output);
    CHECK_MESSAGE(app.until([&] {
        bool found = false;
        const dv::TypeId type = app.w().store().find_type("SharedTwo");
        if (type != dv::kNoType) app.w().children(app.machine.network->machine(), [&](dv::Id id) {
            const auto* value = static_cast<const int32_t*>(app.w().store().get(id, type));
            if (value && value[0] == 1 && value[1] == 1) found = true;
        });
        return found;
    }), (bridge.output + text_of(first.log) + text_of(second.log)));
}

TEST_CASE("other node code: an empty joined board already has its code process") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const pid_t board_pid = board_process(other.node->pid);
    REQUIRE(board_pid != 0);
    const auto code_process = [&] {
        for (pid_t child : children_of(board_pid))
            if (text_of("/proc/" + std::to_string(child) + "/comm") == "davinci-code-pr\n") return child;
        return pid_t(0);
    };
    CHECK_MESSAGE(within(10s, [&] { return code_process() != 0; }), text_of(other.log));
    CHECK(agent_process(board_pid) == 0);
}

TEST_CASE("other node code: removing replacements leaves library systems stopped until explicitly started") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/order.hpp"
struct RemoteOwn { int system = 0, observer = 0, system_live = 0, observer_live = 0, quiet = 0, check = 0, video = 0, order = 0; };
struct RemoteOwnChild { int unused = 0; };
static void own_system(dv::World& w) { w.query<RemoteOwn>().each([](dv::Id, RemoteOwn& r) { r.system = 1; }); }
static void own_observer(dv::World& w, dv::Id id, const dv::input::Tap&) { if (auto r = w.try_write<RemoteOwn>(id)) r->observer = 1; }
static void own_emit(dv::World& w) { w.query<const RemoteOwn>().each([&](dv::Id id, const RemoteOwn&) { w.emit(id, dv::input::Tap{}); }); }
static void own_status(dv::World& w) {
    const bool system = w.has_system("dv.video.clock"), observer = w.has_observer("dv.order");
    w.query<RemoteOwn>().each([&](dv::Id id, RemoteOwn& r) {
        r.system_live = system; r.observer_live = observer;
        r.quiet = !system && !observer && !r.system && !r.observer ? r.quiet + 1 : 0;
        if (r.check == 1) {
            r.check = 2;
            const dv::Id child = w.create(w.parent(id));
            dv::video::Video v{}; v.duration = 1; v.anchor_position = 2; v.playing = 1; v.anchor_hz = 60;
            w.set(child, RemoteOwnChild{}); w.set(child, dv::Placement{}); w.set(child, v);
        }
        w.query<const RemoteOwnChild, const dv::Placement, const dv::video::Video>().each([&](dv::Id, const RemoteOwnChild&, const dv::Placement& p, const dv::video::Video& v) {
            r.order = dv::order::key_of(p) != 0; r.video = v.playing == 0;
        });
    });
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteOwn{});
        w.remove_system(dv::Machine{id}, "dv.order.made");
        w.replace_system(dv::Machine{id}, "dv.video.clock", own_system);
        w.on<dv::input::Tap>(dv::Machine{id}, "dv.order", own_observer);
        w.system(dv::Machine{id}, "own emit", own_emit);
        w.system(dv::Machine{id}, "own status", own_status);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string ran = R"cpp(w.query<const RemoteOwn>().each([](dv::Id, const RemoteOwn& r) { if (r.system && r.observer) dv::code_process::print("both replacements ran"); });)cpp";
    REQUIRE_MESSAGE(main.tells(board, ran, "both replacements ran"), (put.output + text_of(other.log)));
    main.told(board, R"cpp(w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.remove_system(dv::Machine{id}, "dv.video.clock");
        w.remove_system(dv::Machine{id}, "dv.order");
    });)cpp");
    const std::string removed = R"cpp(
    bool absent = false, stopped = false;
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        bool system = false, observer = false;
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{})) {
            system |= s.name == "dv.video.clock";
            observer |= s.name == "dv.order";
        }
        absent = !system && !observer;
    });
    w.query<const RemoteOwn>().each([&](dv::Id, const RemoteOwn& r) { stopped = !r.system_live && !r.observer_live; });
    if (absent && stopped) dv::code_process::print("both removed");
)cpp";
    REQUIRE_MESSAGE(main.tells(board, removed, "both removed"), text_of(other.log));
    main.told(board, R"cpp(w.query<RemoteOwn>().each([](dv::Id, RemoteOwn& r) { r.system = 0; r.observer = 0; r.quiet = 0; });)cpp");
    const std::string quiet = R"cpp(w.query<const RemoteOwn>().each([](dv::Id, const RemoteOwn& r) { if (r.quiet > 20) dv::code_process::print("neither replacement ran"); });)cpp";
    REQUIRE_MESSAGE(main.tells(board, quiet, "neither replacement ran"), text_of(other.log));
    main.told(board, R"cpp(w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.system(dv::Machine{id}, "dv.video.clock");
        w.system(dv::Machine{id}, "dv.order");
    });)cpp");
    const std::string restored = R"cpp(
    bool listed = false, running = false;
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        bool system = false, observer = false;
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{})) {
            if (s.name == "dv.video.clock") system = !s.code && s.on;
            if (s.name == "dv.order") observer = !s.code && s.on;
        }
        listed = system && observer;
    });
    w.query<const RemoteOwn>().each([&](dv::Id, const RemoteOwn& r) { running = r.system_live && r.observer_live; });
    if (listed && running) dv::code_process::print("library started");
)cpp";
    REQUIRE_MESSAGE(main.tells(board, restored, "library started"), text_of(other.log));
    main.told(board, R"cpp(w.query<RemoteOwn>().each([](dv::Id, RemoteOwn& r) { r.check = 1; });)cpp");
    const std::string effects = R"cpp(w.query<const RemoteOwn>().each([](dv::Id, const RemoteOwn& r) { if (r.video && r.order) dv::code_process::print("both library behaviors ran"); });)cpp";
    CHECK_MESSAGE(main.tells(board, effects, "both library behaviors ran"), text_of(other.log));
}

TEST_CASE("other node code: a returned asynchronous system leaves the list and stays gone after restart") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
struct RemoteReturned { int value = 0; };
static void return_remote(dv::World& w) {
    dv::pull(w);
    w.query<RemoteReturned>().each([](dv::Id, RemoteReturned& v) { v.value = 77; });
    dv::push(w);
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteReturned{});
        w.system(dv::Machine{id}, "remote returned", return_remote, dv::asynchronous);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string ran = R"cpp(w.query<const RemoteReturned>().each([](dv::Id, const RemoteReturned& v) { if (v.value == 77) dv::code_process::print("returned ran"); });)cpp";
    REQUIRE_MESSAGE(main.tells(board, ran, "returned ran"), text_of(other.log));
    const std::string gone = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        bool found = false;
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{})) found |= s.name == "remote returned";
        if (!found) dv::code_process::print("returned gone");
    });
)cpp";
    REQUIRE_MESSAGE(main.tells(board, gone, "returned gone"), text_of(other.log));
    CHECK(other.node->stop() == 0);
    other.start({});
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    CHECK_MESSAGE(main.tells(board, gone, "returned gone"), text_of(other.log));
    const Run again = clang(main.board(board), "", R"cpp(
static void reuse_remote(dv::World& w) { w.query<RemoteReturned>().each([](dv::Id, RemoteReturned& v) { v.value = 88; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "remote returned", reuse_remote); });
});
)cpp");
    REQUIRE_MESSAGE(again.code == 0, again.output);
    const std::string reused = R"cpp(w.query<const RemoteReturned>().each([](dv::Id, const RemoteReturned& v) { if (v.value == 88) dv::code_process::print("name reused"); });)cpp";
    CHECK_MESSAGE(main.tells(board, reused, "name reused"), (again.output + text_of(other.log)));
}

TEST_CASE("other node code: systems see the local system list and library") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteIntrospection { int value = 0; };
static void inspect_systems(dv::World& w) {
    bool listed = false;
    for (const auto& s : w.systems()) if (s.name == "remote introspection") listed = true;
    const bool seen = listed && w.has_system("remote introspection") && !w.library().empty();
    w.query<RemoteIntrospection>().each([&](dv::Id, RemoteIntrospection& r) { r.value = seen ? 1 : 0; });
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteIntrospection{});
        w.system(dv::Machine{id}, "remote introspection", inspect_systems);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(w.query<const RemoteIntrospection>().each([](dv::Id, const RemoteIntrospection& r) { if (r.value == 1) dv::code_process::print("introspection arrived"); });)cpp";
    CHECK_MESSAGE(main.tells(board, look, "introspection arrived"), (put.output + text_of(other.log)));
}

TEST_CASE("other node code: systems run in list order before and after replacement") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteOrder { int value = 0; };
static void first_order(dv::World& w) { w.query<RemoteOrder>().each([](dv::Id, RemoteOrder& r) { r.value = 1; }); }
static void second_order(dv::World& w) { w.query<RemoteOrder>().each([](dv::Id, RemoteOrder& r) { r.value = r.value * 10 + 2; }); }
static void third_order(dv::World& w) { w.query<RemoteOrder>().each([](dv::Id, RemoteOrder& r) { r.value = r.value * 10 + 3; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteOrder{});
        w.system(dv::Machine{id}, "order first", first_order);
        w.system(dv::Machine{id}, "order second", second_order);
        w.system(dv::Machine{id}, "order third", third_order);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const auto look = [](int expected) {
        return "w.query<const RemoteOrder>().each([](dv::Id, const RemoteOrder& r) { if (r.value == " + std::to_string(expected) +
               ") dv::code_process::print(\"order arrived\"); });";
    };
    REQUIRE_MESSAGE(main.tells(board, look(123), "order arrived"), text_of(other.log));
    const Run replace = clang(main.board(board), "", R"cpp(
static void new_second(dv::World& w) { w.query<RemoteOrder>().each([](dv::Id, RemoteOrder& r) { r.value = r.value * 10 + 4; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.replace_system(dv::Machine{id}, "order second", new_second); });
});
)cpp");
    REQUIRE_MESSAGE(replace.code == 0, replace.output);
    CHECK_MESSAGE(main.tells(board, look(143), "order arrived"), (replace.output + text_of(other.log)));
}

TEST_CASE("other node code: run-once systems leave the list after running and stay gone after restart") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include <stdexcept>
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
struct RemoteOnce { int first = 0, later = 0; };
static void once_remote(dv::World& w) { w.query<RemoteOnce>().each([](dv::Id, RemoteOnce& v) { ++v.first; }); }
static void later_remote(dv::World& w) { w.query<RemoteOnce>().each([](dv::Id, RemoteOnce& v) { ++v.later; }); }
static void failed_remote(dv::World&) { throw std::runtime_error("once deliberate failure"); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteOnce{});
        w.system(dv::Machine{id}, "remote once", once_remote, dv::once());
        w.system(dv::Machine{id}, "remote once later", later_remote, dv::once_after(0.3));
        w.system(dv::Machine{id}, "remote once failed", failed_remote, dv::once());
        w.system(dv::Machine{id}, "remote once pending", later_remote, dv::once_after(3600));
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(
    bool done = false, gone = false, failed = false;
    w.query<const RemoteOnce>().each([&](dv::Id, const RemoteOnce& v) {
        done = v.first == 1 && v.later == 1;
        dv::code_process::print("once values=" + std::to_string(v.first) + "," + std::to_string(v.later));
    });
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        bool first = false, later = false;
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{})) {
            if (s.name.starts_with("remote once")) dv::code_process::print(s.name + ": " + s.why + " crashed=" + std::to_string(s.crashed));
            if (s.name == "remote once") first = true;
            if (s.name == "remote once later") later = true;
            if (s.name == "remote once failed" && s.crashed && s.why.find("once deliberate failure") != std::string::npos) failed = true;
        }
        gone = !first && !later;
    });
    if (done && gone && failed) dv::code_process::print("once finished and failure kept");
)cpp";
    REQUIRE_MESSAGE(main.tells(board, look, "once finished and failure kept"), (put.output + text_of(other.log)));
    CHECK(other.node->stop() == 0);
    other.start({});
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    CHECK_MESSAGE(main.tells(board, look, "once finished and failure kept"), text_of(other.log));
}

TEST_CASE("other node code: an iPad still refuses code that only compiles natively") {
    MainNode main;
    Asking asking(main.pairing());
    const std::uint64_t board = open_new(asking, "First");
    Pad app(main.pairing(), {}, 0, "native-refusal-pad", nullptr, board);
    REQUIRE(app.until([&] { return app.machine.sync->joined() && app.board(); }));
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
static void native_ipad(dv::World& w) { w.remove_system("unused"); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::IPad>().each([&](dv::Id id, const dv::IPad&) { w.system(dv::Machine{id}, "native ipad", native_ipad); });
});
)cpp");
    CHECK_MESSAGE(put.output.find("for an iPad") != std::string::npos, put.output);
    app.run(10);
    CHECK_FALSE(app.w().has_system("native ipad"));
}

TEST_CASE("other node code: native code can be ready before the node joins") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteLate { int value = 0; };
static void late_native(dv::World& w) {
    w.query<RemoteLate>().each([&](dv::Id, RemoteLate& r) {
        if (r.value < 0) w.remove_system("unused");
        r.value = 1;
    });
}
dv::code_process::on_add<dv::Node>("give late node work", [](dv::World& w, dv::Id id) {
    w.set(w.create(id), RemoteLate{});
    w.system(dv::Machine{id}, "late native", late_native);
}, dv::also_existing);
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const std::string look = R"cpp(w.query<const RemoteLate>().each([](dv::Id, const RemoteLate& r) { if (r.value == 1) dv::code_process::print("late native ran"); });)cpp";
    CHECK_MESSAGE(main.tells(board, look, "late native ran"), text_of(other.log));
}

TEST_CASE("other node code: native code need not compile for an iPad") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct NativeOnly { int value = 0; };
static void native_only(dv::World& w) {
    w.query<NativeOnly>().each([&](dv::Id, NativeOnly& v) {
        if (v.value < 0) w.remove_system("unused");
        v.value = 42;
    });
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), NativeOnly{});
        w.system(dv::Machine{id}, "native only", native_only);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(w.query<const NativeOnly>().each([](dv::Id, const NativeOnly& v) { if (v.value == 42) dv::code_process::print("native only ran"); });)cpp";
    CHECK_MESSAGE(main.tells(board, look, "native only ran"), text_of(other.log));
}

TEST_CASE("other node code: its wired result reaches an iPad without its library") {
    MainNode main;
    Asking asking(main.pairing());
    const std::uint64_t board = open_new(asking, "First");
    Pad app(main.pairing(), {}, 0, "node-code-pad", nullptr, board);
    dv::wires::Wires wires(app.w(), *app.machine.network);
    REQUIRE(app.until([&] { return app.machine.sync->joined() && app.board(); }));
    int received = 0;
    app.w().on<dv::input::Tap>([&](dv::World&, dv::Id, const dv::input::Tap&) { ++received; });
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
struct RemoteSignal { int value = 0; };
static void send_remote(dv::World& w) {
    w.query<RemoteSignal>().each([](dv::Id, RemoteSignal& signal) { signal.value = 1; });
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteSignal{});
        w.system(dv::Machine{id}, "remote sender", send_remote);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const Run bridge = clang(main.board(board), "", R"cpp(
#include "davinci/lib/routing.hpp"
#include "davinci/lib/wires.hpp"
struct SharedResult { int32_t value = 0; };
dv::code_process::once([](dv::World& w) {
    w.query<const dv::IPad>().each([&](dv::Id id, const dv::IPad&) {
        w.set(w.create(dv::kMainMachine), dv::SendTo<dv::input::Tap>{id});
        w.set(w.create(id), SharedResult{});
    });
});
dv::code_process::system("relay remote signal", [](dv::World& w) {
    bool ready = false;
    w.query<const RemoteSignal>().each([&](dv::Id, const RemoteSignal& signal) { ready |= signal.value == 1; });
    if (!ready) return;
    w.query<SharedResult>().each([](dv::Id, SharedResult& result) { result.value = 1; });
    w.query<const dv::SendTo<dv::input::Tap>>().each([&](dv::Id id, const dv::SendTo<dv::input::Tap>&) { w.emit(id, dv::input::Tap{}); });
});
)cpp");
    REQUIRE_MESSAGE(bridge.code == 0, bridge.output);
    CHECK_MESSAGE(app.until([&] {
        bool shared = false;
        const dv::TypeId type = app.w().store().find_type("SharedResult");
        if (type != dv::kNoType) app.w().children(app.machine.network->machine(), [&](dv::Id id) {
            const auto* value = static_cast<const int32_t*>(app.w().store().get(id, type));
            if (value && *value == 1) shared = true;
        });
        return received > 0 && shared;
    }), (put.output + bridge.output + text_of(other.log)));
    const std::string hash = main.told(board, R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "remote sender") dv::code_process::print("native-hash=" + std::to_string(s.code.lo) + "," + std::to_string(s.code.hi));
    });
)cpp");
    const auto pos = hash.find("native-hash=");
    REQUIRE_MESSAGE(pos != std::string::npos, hash);
    const std::string numbers = hash.substr(pos + 12);
    const auto comma = numbers.find(',');
    REQUIRE(comma != std::string::npos);
    const dv::Hash128 library{std::stoull(numbers.substr(0, comma)), std::stoull(numbers.substr(comma + 1))};
    CHECK(bool(library));
    CHECK_FALSE(app.w().payloads().has(library));
    CHECK_FALSE(app.w().payloads().being_read(library));
    CHECK(app.w().payloads().refs(library) == 0);
}

TEST_CASE("other node code: the library runs again after either machine restarts") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteRestart { int value = 0; };
static void after_restart(dv::World& w) { w.query<RemoteRestart>().each([](dv::Id, RemoteRestart& r) { ++r.value; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteRestart{});
        w.system(dv::Machine{id}, "remote restart", after_restart);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(w.query<const RemoteRestart>().each([](dv::Id, const RemoteRestart& r) { if (r.value > 20) dv::code_process::print("restart runs"); });)cpp";
    REQUIRE_MESSAGE(main.tells(board, look, "restart runs"), text_of(other.log));
    main.restart();
    REQUIRE_FALSE(pad.open(board).empty());
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    REQUIRE_MESSAGE(advances(main, board, "RemoteRestart"), text_of(other.log));
    CHECK(other.node->stop() == 0);
    other.start({});
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    CHECK_MESSAGE(advances(main, board, "RemoteRestart"), text_of(other.log));
}

TEST_CASE("other node code: an observer's error reaches its list") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include <stdexcept>
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/tree_systems.hpp"
struct RemoteEvent { int unused = 0; };
static void emit_event(dv::World& w) { w.query<const RemoteEvent>().each([&](dv::Id id, const RemoteEvent&) { w.emit(id, dv::input::Tap{}); }); }
static void fail_observer(dv::World&, dv::Id, const dv::input::Tap&) { throw std::runtime_error("observer deliberate error"); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteEvent{});
        w.on<dv::input::Tap>(dv::Machine{id}, "remote observer error", fail_observer);
        w.system(dv::Machine{id}, "remote event", emit_event);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string reason = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "remote observer error" && s.why.find("observer deliberate error") != std::string::npos) dv::code_process::print("observer error arrived");
    });
)cpp";
    CHECK_MESSAGE(main.tells(board, reason, "observer error arrived"), (put.output + text_of(other.log)));
}

TEST_CASE("other node code: an observer missing from loaded code leaves its reason in the list") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/tree_systems.hpp"
static void missing_observer(dv::World&, dv::Id, const dv::input::Tap&) {}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.on<dv::input::Tap>(dv::Machine{id}, "missing remote observer", missing_observer); });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const Run corrupt = clang(main.board(board), "", R"cpp(
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        auto list = dv::tree_systems::list(w, id);
        if (!list) return;
        for (auto& s : *list) if (s.name == "missing remote observer") { s.behavior = UINT64_MAX; ++s.since; }
        dv::tree_systems::set_list(w, id, *list);
    });
});
)cpp");
    REQUIRE_MESSAGE(corrupt.code == 0, corrupt.output);
    const std::string reason = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "missing remote observer" && !s.why.empty()) dv::code_process::print("missing observer reason arrived");
    });
)cpp";
    CHECK_MESSAGE(main.tells(board, reason, "missing observer reason arrived"), (corrupt.output + text_of(other.log)));
}

TEST_CASE("other node code: an already loaded observer hears events during a successor load") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run base = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/routing.hpp"
struct RemoteDuringLoad { int value = 0; };
struct RemoteAsyncDuringLoad { int value = 0; };
static void hear_during_load(dv::World& w, dv::Id id, const dv::input::Tap&) { if (auto v = w.try_write<RemoteDuringLoad>(id)) ++v->value; }
static void emit_during_load(dv::World& w) { w.query<const RemoteDuringLoad>().each([&](dv::Id id, const RemoteDuringLoad&) { w.emit(id, dv::input::Tap{}); }); }
static void async_during_load(dv::World& w) {
    dv::pull(w);
    w.query<RemoteAsyncDuringLoad>().each([](dv::Id, RemoteAsyncDuringLoad& v) { v.value = 1; });
    dv::push(w);
    while (dv::wait(w)) {}
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        const dv::Id entity = w.create(id);
        w.set(entity, RemoteDuringLoad{});
        w.set(entity, RemoteAsyncDuringLoad{});
        w.on<dv::input::Tap>(dv::Machine{id}, "hear during load", hear_during_load);
        w.system(dv::Machine{id}, "emit during load", emit_during_load);
    });
});
)cpp");
    REQUIRE_MESSAGE(base.code == 0, base.output);
    REQUIRE_MESSAGE(advances(main, board, "RemoteDuringLoad"), text_of(other.log));
    const std::string loading = other.dir.path + "/observer-loading", gate = other.dir.path + "/observer-gate";
    const std::string slow = R"cpp(
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
static int observer_gate = [] {
    const char* data = std::getenv("XDG_DATA_HOME");
    if (data && std::strcmp(data, ")cpp" + other.dir.path + R"cpp(") == 0) {
        if (FILE* f = std::fopen(")cpp" + loading + R"cpp(", "w")) std::fclose(f);
        while (access(")cpp" + gate + R"cpp(", F_OK) != 0) usleep(1000);
    }
    return 0;
}();
void observer_slow(dv::World&) {}
)cpp";
    const Run compiled = clang(main.board(board), "", slow);
    REQUIRE_MESSAGE(compiled.code == 0, compiled.output);
    const Run put = clang(main.board(board), "", R"cpp(
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "observer slow", observer_slow); });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const bool started = within(kPatience, [&] { return std::filesystem::exists(loading); });
    const Run async = started ? clang(main.board(board), "", R"cpp(
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "async during load", async_during_load, dv::asynchronous); });
});
)cpp") : Run{};
    const bool heard = started && advances(main, board, "RemoteDuringLoad");
    const bool async_ran = started && main.tells(board, R"cpp(w.query<const RemoteAsyncDuringLoad>().each([](dv::Id, const RemoteAsyncDuringLoad& v) { if (v.value == 1) dv::code_process::print("async ran while loading"); });)cpp", "async ran while loading");
    std::ofstream(gate) << "go";
    REQUIRE_MESSAGE(started, text_of(other.log));
    REQUIRE_MESSAGE(async.code == 0, async.output);
    CHECK_MESSAGE(heard, text_of(other.log));
    CHECK_MESSAGE(async_ran, text_of(other.log));
}

TEST_CASE("other node code: an observer hears events in its tree") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/routing.hpp"
struct RemoteHeard { int value = 0; };
static void hear_remote(dv::World& w, dv::Id id, const dv::input::Tap&) { if (auto mark = w.try_write<RemoteHeard>(id)) ++mark->value; }
static void emit_remote(dv::World& w) { w.query<const RemoteHeard>().each([&](dv::Id id, const RemoteHeard&) { w.emit(id, dv::input::Tap{}); }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteHeard{});
        w.on<dv::input::Tap>(dv::Machine{id}, "remote hear", hear_remote);
        w.system(dv::Machine{id}, "remote emit", emit_remote);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(w.query<const RemoteHeard>().each([](dv::Id, const RemoteHeard& r) { if (r.value > 0) dv::code_process::print("observer ran"); });)cpp";
    CHECK_MESSAGE(main.tells(board, look, "observer ran"), (put.output + text_of(other.log)));
}

TEST_CASE("other node code: its system sees only its own tree") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteIsolation { int value = 0; };
static void isolated(dv::World& w) { w.query<RemoteIsolation>().each([](dv::Id, RemoteIsolation& v) { v.value = 99; }); }
dv::code_process::once([](dv::World& w) {
    w.set(w.create(dv::kMainMachine), RemoteIsolation{5});
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteIsolation{});
        w.system(dv::Machine{id}, "isolated", isolated);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(
    int own = -1, remote = -1;
    w.query<const RemoteIsolation>().each([&](dv::Id id, const RemoteIsolation& v) {
        if (w.parent(id) == dv::kMainMachine) own = v.value; else remote = v.value;
    });
    if (own == 5 && remote == 99) dv::code_process::print("trees isolated");
)cpp";
    CHECK_MESSAGE(main.tells(board, look, "trees isolated"), (put.output + text_of(other.log)));
}

TEST_CASE("other node code: an asynchronous system changes only its node's tree") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteAsync { int value = 0; };
static void remote_async(dv::World& w) {
    dv::pull(w);
    w.query<RemoteAsync>().each([](dv::Id, RemoteAsync& r) { r.value = 77; });
    dv::push(w);
    while (dv::wait(w)) {}
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteAsync{});
        w.system(dv::Machine{id}, "remote async", remote_async, dv::asynchronous);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(w.query<const RemoteAsync>().each([](dv::Id, const RemoteAsync& r) { if (r.value == 77) dv::code_process::print("async ran"); });)cpp";
    CHECK_MESSAGE(main.tells(board, look, "async ran"), (put.output + text_of(other.log)));
}

TEST_CASE("other node code: an error is told on the system") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include <stdexcept>
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
static void remote_error(dv::World&) { throw std::runtime_error("deliberate remote error"); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "remote error", remote_error); });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string reason = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "remote error" && s.why.find("deliberate remote error") != std::string::npos) dv::code_process::print("error reason arrived");
    });
)cpp";
    CHECK_MESSAGE(main.tells(board, reason, "error reason arrived"), (put.output + text_of(other.log)));
    CHECK(main.tells(board, kNodes, kUp));
}

TEST_CASE("other node code: a crash is told on the system and another system goes on") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const pid_t before = board_process(other.node->pid);
    const Run put = clang(main.board(board), "", R"cpp(
#include <cstdlib>
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
struct RemoteSurvivor { int value = 0; };
struct RemoteRecovery { int value = 0; };
static void survive(dv::World& w) { w.query<RemoteSurvivor>().each([](dv::Id, RemoteSurvivor& v) { ++v.value; }); }
static void crash_remote(dv::World&) { std::abort(); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        const dv::Id entity = w.create(id);
        w.set(entity, RemoteSurvivor{});
        w.set(entity, RemoteRecovery{});
        w.system(dv::Machine{id}, "survivor", survive);
        w.system(dv::Machine{id}, "remote crash", crash_remote);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string reason = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "remote crash" && !s.why.empty()) dv::code_process::print("crash reason arrived");
    });
)cpp";
    REQUIRE_MESSAGE(main.tells(board, reason, "crash reason arrived"), (put.output + text_of(other.log)));
    CHECK_MESSAGE(advances(main, board, "RemoteSurvivor"), text_of(other.log));
    CHECK(board_process(other.node->pid) == before);
    CHECK(main.tells(board, kNodes, kUp));
    const Run corrected = clang(main.board(board), "", R"cpp(
static void recovered(dv::World& w) { w.query<RemoteRecovery>().each([](dv::Id, RemoteRecovery& v) { v.value = 1; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.replace_system(dv::Machine{id}, "remote crash", recovered); });
});
)cpp");
    REQUIRE_MESSAGE(corrected.code == 0, corrected.output);
    const std::string fixed = R"cpp(w.query<const RemoteRecovery>().each([](dv::Id, const RemoteRecovery& v) { if (v.value == 1) dv::code_process::print("recovery ran"); });)cpp";
    CHECK_MESSAGE(main.tells(board, fixed, "recovery ran"), (corrected.output + text_of(other.log)));
}

TEST_CASE("other node code: a new version replaces a system and removing it stops its changes") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run first = clang(main.board(board), "", R"cpp(
#include <chrono>
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteVersion { int value = 0; uint64_t last_step = 0, last_ns = 0, gap_steps = 0, gap_ns = 0; };
static void version_one(dv::World& w) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    w.query<RemoteVersion>().each([&](dv::Id, RemoteVersion& v) {
        v.value = 1;
        v.last_step = w.step_number();
        v.last_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    });
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteVersion{});
        w.system(dv::Machine{id}, "remote version", version_one);
    });
});
)cpp");
    REQUIRE_MESSAGE(first.code == 0, first.output);
    const auto look = [](int value) {
        return "w.query<const RemoteVersion>().each([](dv::Id, const RemoteVersion& v) { if (v.value == " + std::to_string(value) +
               ") dv::code_process::print(\"version arrived\"); });";
    };
    REQUIRE_MESSAGE(main.tells(board, look(1), "version arrived"), text_of(other.log));
    const Run second = clang(main.board(board), "", R"cpp(
static void version_two(dv::World& w) {
    const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    w.query<RemoteVersion>().each([&](dv::Id, RemoteVersion& v) {
        if (v.value == 1 && v.last_ns) {
            v.gap_steps = w.step_number() > v.last_step ? w.step_number() - v.last_step - 1 : 0;
            v.gap_ns = now - v.last_ns;
        }
        v.value = 2;
    });
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.replace_system(dv::Machine{id}, "remote version", version_two); });
});
)cpp");
    REQUIRE_MESSAGE(second.code == 0, second.output);
    REQUIRE_MESSAGE(main.tells(board, look(2), "version arrived"), (second.output + text_of(other.log)));
    const std::string gap = main.told(board, R"cpp(
    w.query<const RemoteVersion>().each([](dv::Id, const RemoteVersion& v) {
        dv::code_process::print("replacement gap: " + std::to_string(v.gap_steps) + " steps; " + std::to_string(double(v.gap_ns) / 1000000.0) + " ms between turns");
    });
)cpp");
    std::printf("%s\n", gap.c_str());
    main.told(board, R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.remove_system(dv::Machine{id}, "remote version"); });
    w.query<RemoteVersion>().each([](dv::Id, RemoteVersion& v) { v.value = 3; });
)cpp");
    REQUIRE(main.tells(board, look(3), "version arrived"));
    std::this_thread::sleep_for(1s);
    CHECK(main.told(board, look(3)).find("version arrived") != std::string::npos);
}

TEST_CASE("other node code: a latest-session load crash is reported while the old system continues") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run base = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
struct RemoteLatestLoad { int value = 0; };
static void latest_survivor(dv::World& w) { w.query<RemoteLatestLoad>().each([](dv::Id, RemoteLatestLoad& v) { ++v.value; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteLatestLoad{});
        w.system(dv::Machine{id}, "latest survivor", latest_survivor);
    });
});
)cpp");
    REQUIRE_MESSAGE(base.code == 0, base.output);
    REQUIRE_MESSAGE(advances(main, board, "RemoteLatestLoad"), text_of(other.log));
    const std::string loading = other.dir.path + "/latest-loading", gate = other.dir.path + "/latest-gate";
    const std::string bad = R"cpp(
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
static int latest_load_crash = [] {
    const char* data = std::getenv("XDG_DATA_HOME");
    if (data && std::strcmp(data, ")cpp" + other.dir.path + R"cpp(") == 0) {
        if (FILE* f = std::fopen(")cpp" + loading + R"cpp(", "w")) std::fclose(f);
        while (access(")cpp" + gate + R"cpp(", F_OK) != 0) usleep(1000);
        std::abort();
    }
    return 0;
}();
void latest_crasher(dv::World&) {}
)cpp";
    const Run compiled = clang(main.board(board), "", bad);
    REQUIRE_MESSAGE(compiled.code == 0, compiled.output);
    const Run put = clang(main.board(board), "", R"cpp(
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "latest crasher", latest_crasher); });
});
)cpp");
    const bool started = put.code == 0 && within(kPatience, [&] { return std::filesystem::exists(loading); });
    std::ofstream(gate) << "go";
    REQUIRE_MESSAGE(put.code == 0, put.output);
    REQUIRE_MESSAGE(started, text_of(other.log));
    const std::string reason = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "latest crasher" && s.crashed && !s.why.empty()) dv::code_process::print("latest load failure reported");
    });
)cpp";
    CHECK_MESSAGE(main.tells(board, reason, "latest load failure reported"), (put.output + text_of(other.log)));
    CHECK_MESSAGE(advances(main, board, "RemoteLatestLoad"), text_of(other.log));
}

TEST_CASE("other node code: a newer system runs after a successor crashes on load") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run base = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
struct RemoteAfterLoadCrash { int value = 0; };
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.set(w.create(id), RemoteAfterLoadCrash{}); });
});
)cpp");
    REQUIRE_MESSAGE(base.code == 0, base.output);
    const std::string loading = other.dir.path + "/crash-loading", gate = other.dir.path + "/crash-gate";
    const std::string bad = R"cpp(
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
static int crash_on_remote_load = [] {
    const char* data = std::getenv("XDG_DATA_HOME");
    if (data && std::strcmp(data, ")cpp" + other.dir.path + R"cpp(") == 0) {
        if (FILE* f = std::fopen(")cpp" + loading + R"cpp(", "w")) std::fclose(f);
        while (access(")cpp" + gate + R"cpp(", F_OK) != 0) usleep(1000);
        std::abort();
    }
    return 0;
}();
void load_crasher(dv::World&) {}
)cpp";
    const Run first = clang(main.board(board), "", bad);
    REQUIRE_MESSAGE(first.code == 0, first.output);
    const Run second = clang(main.board(board), "", R"cpp(
void after_load_crash(dv::World& w) { w.query<RemoteAfterLoadCrash>().each([](dv::Id, RemoteAfterLoadCrash& v) { v.value = 1; }); }
)cpp");
    REQUIRE_MESSAGE(second.code == 0, second.output);
    const Run start = clang(main.board(board), "", R"cpp(
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "load crasher", load_crasher); });
});
)cpp");
    REQUIRE_MESSAGE(start.code == 0, start.output);
    const bool started = within(kPatience, [&] { return std::filesystem::exists(loading); });
    if (!started) { std::ofstream(gate) << "go"; }
    REQUIRE_MESSAGE(started, text_of(other.log));
    const Run newer = clang(main.board(board), "", R"cpp(
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "after load crash", after_load_crash); });
});
)cpp");
    std::ofstream(gate) << "go";
    REQUIRE_MESSAGE(newer.code == 0, newer.output);
    const std::string look = R"cpp(
    bool ran = false, reason = false;
    w.query<const RemoteAfterLoadCrash>().each([&](dv::Id, const RemoteAfterLoadCrash& v) { ran = v.value == 1; });
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "load crasher" && !s.why.empty()) reason = true;
    });
    if (ran && reason) dv::code_process::print("newer ran and crash was reported");
)cpp";
    CHECK_MESSAGE(main.tells(board, look, "newer ran and crash was reported"), (newer.output + text_of(other.log)));
}

TEST_CASE("other node code: successive systems run as each overlapping load finishes") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run base = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteOverlap { int value = 0, first = 0, second = 0, third = 0, fourth = 0; };
void overlap_old(dv::World& w) { w.query<RemoteOverlap>().each([](dv::Id, RemoteOverlap& v) { ++v.value; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteOverlap{});
        w.system(dv::Machine{id}, "overlap old", overlap_old);
    });
});
)cpp");
    REQUIRE_MESSAGE(base.code == 0, base.output);
    REQUIRE_MESSAGE(advances(main, board, "RemoteOverlap"), text_of(other.log));
    const std::vector<std::string> names = {"first", "second", "third", "fourth"};
    struct Release {
        std::string path;
        ~Release() { for (int i = 0; i < 4; ++i) std::ofstream(path + "/release" + std::to_string(i)) << "go"; }
    } release{other.dir.path};
    const auto marker = [&](size_t i) { return other.dir.path + "/loading" + std::to_string(i); };
    const auto gate = [&](size_t i) { return other.dir.path + "/release" + std::to_string(i); };
    for (size_t i = 0; i < names.size(); ++i) {
        const std::string source = R"cpp(
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
static int overlap_init_)cpp" + names[i] + R"cpp( = [] {
    const char* data = std::getenv("XDG_DATA_HOME");
    if (data && std::strcmp(data, ")cpp" + other.dir.path + R"cpp(") == 0 && access(")cpp" + marker(i) + R"cpp(", F_OK) != 0) {
        if (FILE* f = std::fopen(")cpp" + marker(i) + R"cpp(", "w")) std::fclose(f);
        usleep(300000);
        while (access(")cpp" + gate(i) + R"cpp(", F_OK) != 0) usleep(1000);
    }
    return 0;
}();
void overlap_)cpp" + names[i] + R"cpp((dv::World& w) { w.query<RemoteOverlap>().each([](dv::Id, RemoteOverlap& v) { ++v.)cpp" + names[i] + R"cpp(; }); }
)cpp";
        const Run compiled = clang(main.board(board), "", source);
        REQUIRE_MESSAGE(compiled.code == 0, compiled.output);
    }
    const auto send = [&](size_t i) {
        const std::string source = R"cpp(dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) { w.system(dv::Machine{id}, "overlap )cpp" + names[i] + R"cpp(", overlap_)cpp" + names[i] + R"cpp(); });
});)cpp";
        return clang(main.board(board), "", source);
    };
    const auto ran = [&](size_t i) {
        const std::string query = "w.query<const RemoteOverlap>().each([](dv::Id, const RemoteOverlap& v) { if (v." + names[i] +
                                  " > 0) dv::code_process::print(\"overlap ran\"); });";
        return main.tells(board, query, "overlap ran");
    };
    const Run first = send(0);
    REQUIRE_MESSAGE(first.code == 0, first.output);
    REQUIRE_MESSAGE(within(kPatience, [&] { return std::filesystem::exists(marker(0)); }), text_of(other.log));
    for (size_t i = 1; i < names.size(); ++i) {
        const Run next = send(i);
        REQUIRE_MESSAGE(next.code == 0, next.output);
        if (i == 1) CHECK_MESSAGE(advances(main, board, "RemoteOverlap"), text_of(other.log));
        std::ofstream(gate(i - 1)) << "go";
        REQUIRE_MESSAGE(within(kPatience, [&] { return std::filesystem::exists(marker(i)); }), text_of(other.log));
        CHECK_MESSAGE(ran(i - 1), text_of(other.log));
    }
    std::ofstream(gate(3)) << "go";
    for (size_t i = 0; i < names.size(); ++i) CHECK_MESSAGE(ran(i), text_of(other.log));
}

TEST_CASE("other node code: an unsupported replacement leaves its reason without stopping the old system") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run first = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
struct RemoteUnsupported { int value = 0; };
void unsupported_old(dv::World& w) { w.query<RemoteUnsupported>().each([](dv::Id, RemoteUnsupported& v) { ++v.value; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteUnsupported{});
        w.system(dv::Machine{id}, "unsupported replacement", unsupported_old);
    });
});
)cpp");
    REQUIRE_MESSAGE(first.code == 0, first.output);
    REQUIRE_MESSAGE(advances(main, board, "RemoteUnsupported"), text_of(other.log));
    const Run replace = clang(main.board(board), "", R"cpp(
void unsupported_new(dv::World& w) { w.query<RemoteUnsupported>().each([](dv::Id, RemoteUnsupported& v) { v.value = -1; }); }
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
#if defined(__aarch64__)
        w.set(id, dv::Processor{dv::ProcessorType::X64});
#else
        w.set(id, dv::Processor{dv::ProcessorType::Arm64});
#endif
        w.replace_system(dv::Machine{id}, "unsupported replacement", unsupported_new);
    });
});
)cpp");
    REQUIRE_MESSAGE(replace.code == 0, replace.output);
    const std::string reason = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "unsupported replacement" && s.why.find("processor") != std::string::npos && !s.crashed) dv::code_process::print("replacement reason arrived");
    });
)cpp";
    CHECK_MESSAGE(main.tells(board, reason, "replacement reason arrived"), (replace.output + text_of(other.log)));
    CHECK_MESSAGE(advances(main, board, "RemoteUnsupported"), text_of(other.log));
}

TEST_CASE("other node code: a different processor leaves its reason on the system list") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
static void other_processor(dv::World&) {}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
#if defined(__aarch64__)
        w.set(id, dv::Processor{dv::ProcessorType::X64});
#else
        w.set(id, dv::Processor{dv::ProcessorType::Arm64});
#endif
        w.system(dv::Machine{id}, "other processor", other_processor);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{}))
            if (s.name == "other processor" && s.why.find("processor") != std::string::npos) dv::code_process::print("processor reason arrived");
    });
)cpp";
    CHECK_MESSAGE(main.tells(board, look, "processor reason arrived"), (put.output + text_of(other.log)));
}

TEST_CASE("other node code: its system names a native library payload") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/payloads.hpp"
static void native_mark(dv::World&) {}
 dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.system(dv::Machine{id}, "native mark", native_mark);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        for (const auto& s : dv::tree_systems::list(w, id).value_or(std::vector<dv::tree_systems::Listed>{})) {
            if (s.name != "native mark" || !s.code) continue;
            const auto* bytes = w.payloads().fetch(s.code, w.step_number());
            if (!bytes || bytes->size() < 4) continue;
            const auto* p = reinterpret_cast<const unsigned char*>(bytes->data());
            if (p[0] == 0x7f && p[1] == 'E' && p[2] == 'L' && p[3] == 'F' && !s.native.empty() && s.behavior)
                dv::code_process::print("native library arrived");
        }
    });
)cpp";
    CHECK_MESSAGE(main.tells(board, look, "native library arrived"), (put.output + text_of(other.log)));
}

TEST_CASE("other node code: its board starts a code process but no agent process") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
static void idle_remote(dv::World&) {}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.system(dv::Machine{id}, "remote idle", idle_remote);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const pid_t board_pid = board_process(other.node->pid);
    REQUIRE(board_pid != 0);
    const auto code_process = [&] {
        for (pid_t child : children_of(board_pid))
            if (text_of("/proc/" + std::to_string(child) + "/comm") == "davinci-code-pr\n") return child;
        return pid_t(0);
    };
    CHECK_MESSAGE(within(10s, [&] { return code_process() != 0; }), text_of(other.log));
    CHECK(agent_process(board_pid) == 0);
}

TEST_CASE("other node code: an agent puts a system in the other node's tree and its result reaches the main node") {
    MainNode main;
    Asking pad(main.pairing());
    const std::uint64_t board = open_new(pad, "First");
    OtherNode other;
    other.join(main);
    REQUIRE_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));

    const Run put = clang(main.board(board), "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
struct RemoteMark { int value = 0; };
static void mark_remote(dv::World& w) {
    w.query<RemoteMark>().each([](dv::Id, RemoteMark& mark) { mark.value = 17; });
}
dv::code_process::once([](dv::World& w) {
    w.query<const dv::Node>().each([&](dv::Id id, const dv::Node&) {
        w.set(w.create(id), RemoteMark{});
        w.system(dv::Machine{id}, "remote mark", mark_remote);
    });
});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const std::string look = R"cpp(
    w.query<const RemoteMark>().each([](dv::Id, const RemoteMark& mark) {
        if (mark.value == 17) dv::code_process::print("remote mark arrived");
    });
)cpp";
    CHECK_MESSAGE(main.tells(board, look, "remote mark arrived"), (put.output + text_of(other.log)));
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
    const bool programs = programs_run(main, first) && programs_run(main, second);
    std::string port;
    int round = 0;
    for (const auto& order : {std::vector{first, second}, std::vector{second, first}}) {
        ++round;
        main.restart();
        const std::string at = pad.open(order.front());
        const std::string address = at.substr(0, at.find('/'));
        if (!port.empty()) CHECK(address == port);
        port = address;
        REQUIRE_FALSE(pad.open(order.back()).empty());
        for (const std::uint64_t board : order) {
            CHECK_MESSAGE(main.tells(board, kNodes, kUp), text_of(other.log));
            if (programs) {
                const std::string marker = other.dir.path + "/moved-" + std::to_string(board) + "-" + std::to_string(round);
                main.told(board, start_there("touch " + marker + "; exit " + std::to_string(10 + round)));
                CHECK_MESSAGE(within(kPatience, [&] { return std::filesystem::exists(marker); }), text_of(other.log));
                CHECK_MESSAGE(main.tells(board, kPrograms, "ended with " + std::to_string(10 + round)), text_of(other.log));
            }
        }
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

TEST_CASE("other node: unpair ends it within three seconds, its files stay, and it needs a new link to come back") {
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
