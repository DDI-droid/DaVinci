// A cluster and its boards with the programs the user runs: davinci-node, whose node process keeps the list and starts the boards, and iPads that ask it over QUIC.
#include <doctest/doctest.h>
#include <signal.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/net/quic/udp.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/shader.hpp"
#include "node_support.hpp"
#include "pad.hpp"

using namespace node_run;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;
namespace ink = dv::ink;

// Three iPads: one that only asks, as the node process has one connection with each key, and two that open boards.
constexpr const char *kAsker = "boards-asker", *kOne = "boards-one", *kTwo = "boards-two";

// A main node with a data folder of its own, so with a key, a list of boards and paired devices that no other test has.
struct Cluster {
    ScratchDir dir;
    Variable data{"XDG_DATA_HOME", dir.path + "/data"};
    std::string log = dir.path + "/node.log";

    std::string folder(std::uint64_t board) const { return board_folder(dir.path + "/data", board); }
};

// An iPad's things as its board has them.
size_t strokes(Pad& pad) { return pad.on_board<ink::Stroke>().size(); }

bool joined(Pad& pad) {
    return pad.until([&] { return pad.machine.sync->joined() && pad.board(); });
}

// Draws so many lines, and waits until the main node has them.
void draw(Pad& pad, int lines) {
    REQUIRE(joined(pad));
    for (int i = 0; i < lines; ++i) pad.draw();
    REQUIRE(pad.until([&] { return pad.machine.sync->outbox() == 0; }));
}

// An iPad that goes straight to a board, without asking the cluster.
quic_test::Machine pad_at(const std::string& name, const std::string& endpoint) {
    quic_test::Start start;
    start.tune = [](dv::net::QuicConfig& config) { config.limits = dv::net::default_limits(); };
    return quic_test::joining(name, dv::MachineKind::IPad, endpoint, std::move(start));
}

// Why this ask isn't done, once the main node says so.
std::string refusal(Asking& asking, std::uint32_t number) {
    std::optional<dv::net::Answer> answer;
    do answer = asking.answer(number);
    while (answer && answer->why.empty() && !answer->port);
    REQUIRE(answer);
    return answer->why;
}

// This UDP port of the machine, or any for 0, held; null while another program has it.
std::unique_ptr<dv::net::quic::UdpSocket> hold(int port) {
    sockaddr_storage at{};
    std::string error;
    REQUIRE(dv::net::quic::parse_address("0.0.0.0:" + std::to_string(port), at));
    return dv::net::quic::UdpSocket::open(at, {}, &error);
}

// The first of so many ports in a row that no program holds now.
int free_ports(int count) {
    for (int tries = 0; tries < 100; ++tries) {
        const int first = hold(0)->port();
        bool free = true;
        for (int i = 1; i < count; ++i) free = free && hold(first + i);
        if (free) return first;
    }
    FAIL("no free ports in a row");
    return 0;
}

int port_in(const std::string& endpoint) { return std::stoi(endpoint.substr(endpoint.rfind(':') + 1)); }

// Leaves the folder with a save that can't be read.
void spoil(const std::string& folder) {
    std::filesystem::create_directories(folder);
    std::ofstream(folder + "/snap-09999999999999999999.dvs") << "no snapshot";
}

const dv::net::BoardInfo* named(const std::vector<dv::net::BoardInfo>& boards, const std::string& name) {
    const auto at = std::find_if(boards.begin(), boards.end(), [&](const auto& b) { return b.name == name; });
    return at == boards.end() ? nullptr : &*at;
}

// Agent code that prints how many strokes the board has.
constexpr const char* kCountStrokes = R"cpp(
#include <string>
#include "agent/api.hpp"
#include "davinci/lib/ink.hpp"
dv::code_process::once([](dv::World& w) {
    int count = 0;
    w.query<const dv::ink::Stroke>().each([&](dv::Id, const dv::ink::Stroke&) { ++count; });
    dv::code_process::print(std::to_string(count) + " strokes\n");
});
)cpp";

// Agent code that puts a thousand lines of ink on the one iPad's board, none like another, as on a board drawn by hand.
constexpr const char* kThousandStrokes = R"cpp(
#include <vector>
#include "agent/api.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
dv::code_process::once([](dv::World& w) {
    dv::Id board;
    w.query<const dv::machines::Board>().each([&](dv::Id id, const dv::machines::Board&) { board = id; });
    int made = 0;
    w.query<const dv::ink::Stroke>().each([&](dv::Id, const dv::ink::Stroke&) { ++made; });
    for (int n = made; n < made + 1000; ++n) {
        std::vector<dv::ink::Sample> line;
        for (int i = 0; i <= 30; ++i) line.push_back({float(i) * 3, float((i * n) % 17) + float((i * n) % 997) / 100, 0.5f, float(i) * 4});
        dv::Placement at;
        at.pos.x = n % 40 * 100;
        at.pos.y = n / 40 * 40;
        dv::ink::create(w, line, dv::ink::Brush{}, dv::ink::Pen{}, at, board);
    }
});
)cpp";

// How long an iPad takes from `began` until it has joined, has what its first frame draws, and has every stroke whole.
struct Opening {
    double joined = 0, picture = 0, everything = 0;
};

Opening watch(quic_test::Machine& pad, Clock::time_point began, size_t strokes) {
    dv::World& w = *pad.world;
    const auto ms = [&] { return std::chrono::duration<double, std::milli>(Clock::now() - began).count(); };
    const auto until = [&](const auto& done) {
        REQUIRE(quic_test::wait_until(
            [&] {
                w.step();
                return done();
            },
            int(std::chrono::duration_cast<std::chrono::milliseconds>(kPatience).count())));
        return ms();
    };
    std::vector<dv::Id> without;
    const auto look = [&] {
        without.clear();
        w.query<const ink::Stroke>().each([&](dv::Id id, const ink::Stroke&) { without.push_back(id); });
        return without.size();
    };
    const auto whole = [&](dv::Id id) { return !ink::outline(w, id).empty(); };
    // The renderer needs the scene's shaders and the code each names, which a node without Slang doesn't have.
    const auto scene = [&] {
#if DV_NODE_SCENE
        const dv::Id board = dv::machines::own_board(w);
        const auto* named = board ? w.get<dv::render::SceneShaders>(board) : nullptr;
        if (!named) return false;
        bool here = true;
        for (const dv::Hash128 shader : {named->cull, named->draw, named->video}) here &= dv::render::get_shader(w, shader).has_value();
        for (const dv::Hash128 msl : named->msl) here &= !msl || w.payloads().fetch(msl, w.step_number()) != nullptr;
        return here;
#else
        return true;
#endif
    };
    Opening o;
    o.joined = until([&] { return pad.sync->joined(); });
    o.picture = until([&] {
        look();
        return scene() && std::any_of(without.begin(), without.end(), whole);
    });
    until([&] { return look() == strokes; });
    o.everything = until([&] {
        std::erase_if(without, whole);
        return without.empty();
    });
    return o;
}

} // namespace

TEST_CASE("cluster list: a new link receives an initial snapshot without asking") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking arriving(pairing_in(cluster.log), kOne);
    REQUIRE(within(kPatience, [&] {
        while (auto news = arriving.link.poll()) {
            if (news->number != 0) continue;
            const auto found = std::find_if(news->machines.begin(), news->machines.end(), [](const auto& machine) {
                return machine.kind == dv::MachineKind::IPad && machine.connected;
            });
            if (found != news->machines.end()) return true;
        }
        return false;
    }));
}

TEST_CASE("cluster list: another iPad comes and goes") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking watcher(pairing_in(cluster.log), kAsker);
    REQUIRE(watcher.answer(watcher.link.list()));
    {
        Asking arriving(pairing_in(cluster.log), kOne);
        REQUIRE(arriving.answer(arriving.link.list()));
        std::optional<dv::net::Answer> news;
        REQUIRE(within(kPatience, [&] {
            while (auto next = watcher.link.poll()) {
                if (next->number != 0) continue;
                const auto online = std::count_if(next->machines.begin(), next->machines.end(), [](const auto& m) {
                    return m.kind == dv::MachineKind::IPad && m.connected;
                });
                if (online == 2) { news = std::move(next); return true; }
            }
            return false;
        }));
        REQUIRE(news);
        REQUIRE_FALSE(news->machines.empty());
        CHECK(news->machines.front().main);
        CHECK(news->machines.front().connected);
    }
    REQUIRE(within(kPatience, [&] {
        while (auto news = watcher.link.poll()) {
            if (news->number != 0) continue;
            const auto away = std::count_if(news->machines.begin(), news->machines.end(), [](const auto& m) {
                return m.kind == dv::MachineKind::IPad && !m.connected && m.since_ms > 0;
            });
            if (away == 1) return true;
        }
        return false;
    }));
}

TEST_CASE("cluster list: a board reports who has it open") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking watcher(pairing_in(cluster.log), kAsker);
    const std::uint64_t board = watcher.make("Studio");
    std::string key;
    {
        Pad pad(pairing_in(cluster.log), {}, 0, kOne, nullptr, board);
        REQUIRE(joined(pad));
        REQUIRE(within(kPatience, [&] {
            pad.w().step();
            while (auto news = watcher.link.poll()) {
                if (news->number != 0) continue;
                for (const auto& machine : news->machines) {
                    if (machine.kind == dv::MachineKind::IPad && std::find(machine.boards.begin(), machine.boards.end(), board) != machine.boards.end()) {
                        key = machine.key;
                        return true;
                    }
                }
            }
            return false;
        }));
    }
    REQUIRE(within(kPatience, [&] {
        while (auto news = watcher.link.poll()) {
            if (news->number != 0) continue;
            for (const auto& machine : news->machines)
                if (machine.key == key && machine.boards.empty()) return true;
        }
        return false;
    }));
}

TEST_CASE("boards: two run at once with an iPad on each, and nothing of one reaches the other") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t first = asking.make("First"), second = asking.make("Second");
    Pad one(pairing_in(cluster.log), {}, 0, kOne, nullptr, first), two(pairing_in(cluster.log), {}, 0, kTwo, nullptr, second);
    draw(one, 1);
    draw(two, 2);
    one.run(200);
    two.run(200);
    CHECK(one.machine.sync->board() != two.machine.sync->board());
    CHECK(strokes(one) == 1);
    CHECK(strokes(two) == 2);
    CHECK(board_processes(node.pid).size() == 2);
    for (const auto& [board, count] : {std::pair{first, "1 strokes"}, std::pair{second, "2 strokes"}}) {
        REQUIRE_MESSAGE(attached(cluster.folder(board)), text_of(cluster.log));
        const std::string said = clang(cluster.folder(board), "", kCountStrokes).output;
        CHECK_MESSAGE(said.find(count) != std::string::npos, said);
    }
}

TEST_CASE("boards: an iPad goes from one board to the other and back, and finds its own things on each") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t first = asking.make("First"), second = asking.make("Second");
    const Pairing pairing = pairing_in(cluster.log);
    for (const auto& [board, count] : {std::pair{first, 1}, std::pair{second, 2}}) {
        Pad pad(pairing, {}, 0, kOne, nullptr, board);
        draw(pad, count);
    }
    for (const auto& [board, count] : {std::pair{first, size_t(1)}, std::pair{second, size_t(2)}}) {
        Pad back(pairing, {}, 0, kOne, nullptr, board);
        CHECK_MESSAGE(back.until([&] { return strokes(back) == count; }), text_of(cluster.log));
        back.run(100);
        CHECK(strokes(back) == count);
    }
    CHECK(asking.boards().size() == 2);
}

TEST_CASE("boards: one that crashes leaves the other alone, and comes back with what it had, where it was") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t first = asking.make("First"), second = asking.make("Second");
    const std::string where = asking.open(first);
    Pad one(pairing_in(cluster.log), {}, 0, kOne, nullptr, first);
    draw(one, 1);
    Pad two(pairing_in(cluster.log), {}, 0, kTwo, nullptr, second);
    draw(two, 1);
    const std::vector<pid_t> boards = board_processes(node.pid);
    REQUIRE(boards.size() == 2);
    const std::uint64_t first_run = one.machine.sync->run(), second_run = two.machine.sync->run();

    kill(boards[0], SIGSEGV);
    CHECK_MESSAGE(one.until([&] {
        two.w().step();
        return one.machine.sync->run() != first_run && one.machine.sync->joined();
    }), text_of(cluster.log));
    CHECK(strokes(one) == 1);
    CHECK(two.machine.sync->joined());
    CHECK(two.machine.sync->run() == second_run);
    CHECK_FALSE(ended(boards[1]));
    CHECK(asking.open(first) == where);
}

TEST_CASE("boards: the one named with --board leaves the others alone too, when it can't be opened again after a crash") {
    const Cluster cluster;
    const std::string house = cluster.dir.path + "/house";
    const Node node(house, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log), kAsker);
    REQUIRE_MESSAGE(!asking.open_last().empty(), text_of(cluster.log));
    const pid_t crashing = board_process(node.pid);
    Pad pad(pairing_in(cluster.log), {}, 0, kOne, nullptr, asking.make("Second"));
    draw(pad, 1);
    const std::uint64_t run = pad.machine.sync->run();

    spoil(house);
    kill(crashing, SIGSEGV);
    REQUIRE_MESSAGE(within(kPatience, [&] { return count_of(text_of(cluster.log), "cannot load the board in " + house) == 1; }), text_of(cluster.log));
    pad.run(200);
    CHECK_FALSE(ended(node.pid));
    CHECK(pad.machine.sync->joined());
    CHECK(pad.machine.sync->run() == run);
    const std::vector<dv::net::BoardInfo> boards = asking.boards();
    REQUIRE(named(boards, "house"));
    CHECK(refusal(asking, asking.link.open(named(boards, "house")->id)).find("cannot open this board") != std::string::npos);
}

TEST_CASE("boards: a code that waits for an iPad goes on waiting when a board crashes") {
    const Cluster cluster;
    const Node node(cluster.dir.path + "/house", cluster.log, kCompileMs, kForIPads);
    const Pairing pairing = pairing_in(cluster.log);
    const pid_t crashing = next_board_process(node.pid);
    REQUIRE(crashing > 0);
    kill(crashing, SIGSEGV);
    REQUIRE_MESSAGE(next_board_process(node.pid, crashing) > 0, text_of(cluster.log));
    Asking asking(pairing, kOne);
    CHECK(asking.boards().size() == 1);
    CHECK_FALSE(asking.open_last().empty());
}

TEST_CASE("boards: each listens on the next port after the node process's that is free, past one that another program holds") {
    const Cluster cluster;
    const int port = free_ports(4);
    const auto taken = hold(port + 1);
    REQUIRE(taken);
    const Node node({}, cluster.log, kCompileMs, {"--all-interfaces", "--no-port-mapping", "--port", std::to_string(port)});
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::string first = asking.open(asking.make("First")), second = asking.open(asking.make("Second"));
    REQUIRE_MESSAGE(!first.empty(), text_of(cluster.log));
    REQUIRE_MESSAGE(!second.empty(), text_of(cluster.log));
    CHECK(port_in(first) > taken->port());
    CHECK(port_in(second) > port_in(first));
}

TEST_CASE("boards: an iPad whose board listens on another port after a restart, as another board has its old one, brings what it drew meanwhile") {
    const Cluster cluster;
    const std::vector<std::string> fixed = {"--all-interfaces", "--no-port-mapping", "--port", std::to_string(free_ports(3))};
    std::optional<Node> node(std::in_place, "", cluster.log, kCompileMs, fixed);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t first = asking.make("First"), second = asking.make("Second");
    Pad pad(pairing_in(cluster.log), {}, 0, kOne, nullptr, first);
    draw(pad, 1);
    const int before = port_in(pad.cluster.open(first));
    node->stop();
    pad.draw();
    node.emplace("", cluster.log, kCompileMs, fixed);
    REQUIRE(port_in(asking.open(second)) == before);
    // The board at the old port takes no connection for this one, so what was drawn waits.
    pad.run(500);
    CHECK(pad.machine.sync->other_board() == 0);
    CHECK(pad.machine.sync->outbox() != 0);

    const std::string now = pad.cluster.open(first);
    REQUIRE(port_in(now) != before);
    REQUIRE(pad.machine.network->open_board_at(now));
    const bool joined = pad.until([&] { return pad.machine.sync->joined() && pad.machine.sync->outbox() == 0; });
    CHECK_MESSAGE(joined, "the board is at " << now << ", the iPad at " << pad.machine.stack->link_stats(pad.machine.network->main_link())->peer_path);
    CHECK(pad.machine.sync->other_board() == 0);
    CHECK(strokes(pad) == 2);
}

TEST_CASE("boards: an iPad that its board has found again after a restart, on another port, keeps that connection once it is told the port") {
    const Cluster cluster;
    const std::vector<std::string> fixed = {"--all-interfaces", "--no-port-mapping", "--port", std::to_string(free_ports(3))};
    std::optional<Node> node(std::in_place, "", cluster.log, kCompileMs, fixed);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t first = asking.make("First");
    Pad pad(pairing_in(cluster.log), {}, 0, kOne, nullptr, first);
    draw(pad, 1);
    const int before = port_in(pad.cluster.open(first));
    const std::uint64_t run = pad.machine.sync->run();
    node->stop();
    const auto taken = hold(before);
    REQUIRE(taken);
    pad.draw();
    node.emplace("", cluster.log, kCompileMs, fixed);

    const std::string now = pad.cluster.open(first);
    REQUIRE(port_in(now) != before);
    REQUIRE(pad.until([&] { return pad.machine.sync->run() != run && pad.machine.sync->joined(); }));
    REQUIRE(pad.machine.network->open_board_at(now));
    draw(pad, 1);
    CHECK(strokes(pad) == 3);
}

TEST_CASE("boards: one that has to be started is answered with \"it loads\" and then with its port, also when the iPad is away in between") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint32_t ask = asking.link.open(asking.make("First"));
    const auto loads = asking.answer(ask);
    REQUIRE(loads);
    CHECK(loads->port == 0);
    CHECK_MESSAGE(loads->why.empty(), loads->why);
    asking.link.pause();
    std::this_thread::sleep_for(100ms);
    asking.link.unpause();
    // Asked anew it may still load, and say so again.
    auto listens = asking.answer(ask);
    while (listens && !listens->port && listens->why.empty()) listens = asking.answer(ask);
    REQUIRE_MESSAGE(listens, text_of(cluster.log));
    CHECK(listens->port != 0);
    CHECK_MESSAGE(listens->why.empty(), listens->why);
}

TEST_CASE("boards: one whose process can't be started is said in the log and to who asked, and the node process goes on with the others") {
    const Cluster cluster;
    const std::string program = node_program() + "-once";
    std::filesystem::remove(program);
    std::filesystem::create_hard_link(node_program(), program);
    const Node node({}, cluster.log, kCompileMs, kForIPads, {}, program);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t second = asking.make("Second");
    REQUIRE_FALSE(asking.open(asking.make("First")).empty());
    std::filesystem::remove(program);
    CHECK(refusal(asking, asking.link.open(second)).find("cannot open this board") != std::string::npos);
    CHECK_MESSAGE(count_of(text_of(cluster.log), "cannot start the board process") == 1, text_of(cluster.log));
    CHECK_FALSE(ended(node.pid));
    CHECK(board_processes(node.pid).size() == 1);

    std::filesystem::create_hard_link(node_program(), program);
    CHECK_FALSE(asking.open(second).empty());
    std::filesystem::remove(program);
}

TEST_CASE("boards: one that can't be opened, however often an iPad asks for it, doesn't become the one that was opened last") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t broken = asking.make("Broken");
    const std::string where = asking.open(asking.make("Used"));
    REQUIRE_MESSAGE(!where.empty(), text_of(cluster.log));
    spoil(cluster.folder(broken));
    for (int i = 0; i < 2; ++i) CHECK(refusal(asking, asking.link.open(broken)).find("cannot open this board") != std::string::npos);
    const std::vector<dv::net::BoardInfo> boards = asking.boards();
    REQUIRE(boards.size() == 2);
    CHECK(named(boards, "Used")->opened_ms > named(boards, "Broken")->opened_ms);
    CHECK(asking.open_last() == where);
}

TEST_CASE("boards: one that is open is told where it listens also when the list can't keep the time, and the log says why") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t first = asking.make("First"), second = asking.make("Second");
    const std::string where = asking.open(first);
    REQUIRE_MESSAGE(!where.empty(), text_of(cluster.log));
    // A folder stands where the new list goes.
    std::filesystem::create_directory(cluster.dir.path + "/data/davinci/boards.new");
    CHECK(asking.open(first) == where);
    CHECK_FALSE(asking.open(second).empty());
    CHECK_MESSAGE(count_of(text_of(cluster.log), "cannot save when the board in ") == 2, text_of(cluster.log));
}

TEST_CASE("boards: a device that isn't paired gets no list and opens nothing, not at a board's own address either") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log), kAsker);
    const std::uint64_t board = asking.make("First");
    Asking stranger(found_in(cluster.log), "boards-stranger");
    CHECK(stranger.boards().empty());
    CHECK(stranger.link.not_paired());
    CHECK(stranger.open(board).empty());
    CHECK(board_processes(node.pid).empty());

    const std::string endpoint = asking.open(board);
    REQUIRE_MESSAGE(!endpoint.empty(), text_of(cluster.log));
    quic_test::Machine direct = pad_at("boards-stranger", endpoint);
    CHECK(quic_test::wait_until(
        [&] {
            direct.world->step();
            return direct.network->not_paired();
        },
        quic_test::kJoinMs));
    CHECK_FALSE(direct.sync->joined());
}

TEST_CASE("boards: a code pairs an iPad with the cluster once, then every board lets it in, a later one too; davinci-node unpair ends its connections to all of them within about a second") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    std::uint64_t first = 0;
    {
        Asking asking(pairing_in(cluster.log), kOne);
        first = asking.make("First");
    }
    Pad pad(found_in(cluster.log), {}, 0, kOne, nullptr, first);
    CHECK_MESSAGE(joined(pad), text_of(cluster.log));
    quic_test::Machine later = pad_at(kOne, pad.cluster.open(pad.cluster.make("Later")));
    CHECK_MESSAGE(pad.until([&] {
        later.world->step();
        return later.sync->joined();
    }), text_of(cluster.log));

    const Run off = node_command("unpair " + pad.machine.stack->key());
    REQUIRE_MESSAGE(off.code == 0, off.output);
    const auto began = Clock::now();
    CHECK(pad.until([&] {
        later.world->step();
        pad.cluster.link.poll();
        return pad.cluster.link.not_paired() && pad.machine.network->not_paired() && later.network->not_paired();
    }));
    const double took = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
    MESSAGE("turned away everywhere after " << took << " ms");
    CHECK(took < 2000);
}

TEST_CASE("boards: a stop saves and ends every board; the next start has the list with its names, and a board runs once it is opened again") {
    const Cluster cluster;
    std::uint64_t first = 0, second = 0;
    {
        Node node({}, cluster.log, kCompileMs, kForIPads);
        Asking asking(pairing_in(cluster.log), kAsker);
        first = asking.make("First");
        second = asking.make("Second");
        Pad one(pairing_in(cluster.log), {}, 0, kOne, nullptr, first), two(pairing_in(cluster.log), {}, 0, kTwo, nullptr, second);
        draw(one, 1);
        draw(two, 2);
        const auto renamed = asking.answer(asking.link.rename(first, "Plans for \u00e9t\u00e9"));
        REQUIRE(renamed);
        CHECK(renamed->why.empty());
        const std::vector<pid_t> boards = board_processes(node.pid);
        CHECK(boards.size() == 2);
        const int status = node.stop();
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
        for (const pid_t board : boards) CHECK(ended(board));
        for (const std::uint64_t board : {first, second}) CHECK(std::filesystem::exists(cluster.folder(board) + "/stopped-cleanly"));
    }
    const std::string log = cluster.dir.path + "/again.log";
    const Node node({}, log, kCompileMs, kForIPads);
    const Pairing known = found_in(log);
    Asking asking(known, kAsker);
    const std::vector<dv::net::BoardInfo> boards = asking.boards();
    REQUIRE(boards.size() == 2);
    CHECK(board_processes(node.pid).empty());
    const dv::net::BoardInfo *one = named(boards, "Plans for \u00e9t\u00e9"), *two = named(boards, "Second");
    REQUIRE(one);
    REQUIRE(two);
    CHECK(one->id == first);
    CHECK(two->id == second);
    CHECK_FALSE(one->runs);
    CHECK_FALSE(two->runs);
    CHECK(one->opened_ms > 0);
    CHECK(two->opened_ms > one->opened_ms);

    Pad last(known, {}, 0, kTwo);
    CHECK_MESSAGE(last.until([&] { return strokes(last) == 2; }), text_of(log));
    CHECK(board_processes(node.pid).size() == 1);
    const std::vector<dv::net::BoardInfo> now = asking.boards();
    REQUIRE(named(now, "Second"));
    CHECK(named(now, "Second")->runs);
    CHECK(named(now, "Second")->opened_ms > two->opened_ms);
}

TEST_CASE("boards: a folder named with --board is on the list under its own name, once, and runs from the start") {
    const Cluster cluster;
    const std::string elsewhere = cluster.dir.path + "/drawings of a house";
    for (const std::string& as_typed : {elsewhere, elsewhere + "/"}) {
        CAPTURE(as_typed);
        const std::string log = cluster.dir.path + (as_typed == elsewhere ? "/node.log" : "/again.log");
        Node node(as_typed, log, kCompileMs, kForIPads);
        Asking asking(pairing_in(log));
        const std::vector<dv::net::BoardInfo> boards = asking.boards();
        REQUIRE(boards.size() == 1);
        CHECK(boards.front().name == "drawings of a house");
        CHECK(boards.front().opened_ms > 0);
        CHECK_FALSE(asking.open_last().empty());
        CHECK(std::filesystem::exists(elsewhere));
        node.stop();
    }
}

TEST_CASE("boards: what can't be done is said, and the main node goes on: a name that isn't one, a board that isn't there, one that can't be opened") {
    const Cluster cluster;
    const Node node({}, cluster.log, kCompileMs, kForIPads);
    Asking asking(pairing_in(cluster.log));
    const auto refused = [&](std::uint32_t number, const std::string& why) {
        const std::string said = refusal(asking, number);
        CHECK_MESSAGE(said.find(why) != std::string::npos, said);
    };
    const std::uint64_t board = asking.make("First");
    for (const std::string& name : {std::string(), std::string("two\nlines")}) {
        refused(asking.link.make(name), "one line that isn't empty");
        refused(asking.link.rename(board, name), "one line that isn't empty");
    }
    refused(asking.link.rename(board + 1, "Other"), "no such board");
    refused(asking.link.open(board + 1), "no such board");
    spoil(cluster.folder(board));
    refused(asking.link.open(board), "cannot open this board");

    const std::vector<dv::net::BoardInfo> boards = asking.boards();
    REQUIRE(boards.size() == 1);
    CHECK(boards.front().name == "First");
    CHECK_FALSE(boards.front().runs);
    CHECK_FALSE(asking.open(asking.make("Second")).empty());
}

TEST_CASE("boards: from the ask to the first picture of a board with ten thousand strokes, one that runs and one that has to be started" * doctest::skip(kSanitized)) {
    const Cluster cluster;
    const std::string name = "n7-app-pad", folder = cluster.dir.path + "/board";
    constexpr size_t kStrokes = 10000;
    const auto print = [](const char* what, const Opening& o) {
        std::printf("boards: %s: joined %.0f ms, first picture %.0f ms, every stroke %.0f ms\n", what, o.joined, o.picture, o.everything);
    };
    {
        Node node(folder, cluster.log, kCompileMs, kForIPads);
        REQUIRE_MESSAGE(attached(folder), text_of(cluster.log));
        std::string endpoint;
        {
            Pad maker(pairing_in(cluster.log), {}, 0, name);
            REQUIRE(joined(maker));
            for (size_t made = 0; made < kStrokes; made += 1000) {
                const Run run = clang(folder, "", kThousandStrokes);
                REQUIRE_MESSAGE(run.code == 0, run.output);
            }
            REQUIRE(maker.until([&] { return strokes(maker) == kStrokes; }));
            std::unordered_set<dv::Hash128, dv::Hash128Hash> outlines;
            maker.w().query<const ink::Stroke>().each([&](dv::Id, const ink::Stroke& stroke) { outlines.insert(stroke.outline); });
            CHECK(outlines.size() == kStrokes);
            endpoint = maker.cluster.open_last();
        }

        Clock::time_point began = Clock::now();
        quic_test::Machine direct = pad_at(name, endpoint);
        print("without asking, as before", watch(direct, began, kStrokes));
        direct.stop();

        began = Clock::now();
        Asking asking(found_in(cluster.log));
        const std::string running = asking.open_last();
        std::printf("boards: the answer for one that runs came after %.0f ms\n", std::chrono::duration<double, std::milli>(Clock::now() - began).count());
        quic_test::Machine asked = pad_at(name, running);
        print("one that runs", watch(asked, began, kStrokes));
        asked.stop();

        REQUIRE_FALSE(asking.open(asking.make("Second")).empty());
        std::printf("boards: the node process with two boards, %s\n", own_memory(node.pid).c_str());
        node.stop();
    }
    const std::string log = cluster.dir.path + "/again.log";
    const Node node({}, log, kCompileMs, kForIPads);
    Asking asking(found_in(log));
    const std::vector<dv::net::BoardInfo> boards = asking.boards();
    REQUIRE(named(boards, "board"));
    const Clock::time_point began = Clock::now();
    const std::string started = asking.open(named(boards, "board")->id);
    REQUIRE_MESSAGE(!started.empty(), text_of(log));
    std::printf("boards: the answer for one that has to be started came after %.0f ms\n", std::chrono::duration<double, std::milli>(Clock::now() - began).count());
    quic_test::Machine pad = pad_at(name, started);
    print("one that has to be started", watch(pad, began, kStrokes));
}
