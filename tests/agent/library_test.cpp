// DaVinci's own systems and observers: all of them are in its library by name, and agents' code stops them and starts them again.
#include <doctest/doctest.h>

#include <algorithm>
#include <sstream>

#include "agent_code.hpp"
#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "node_parts.hpp"
#include "node_support.hpp"

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;

namespace {

std::string now(const std::string& body) { return "dv::code_process::once([](dv::World& w) { " + body + " });\n"; }

std::string line_of(const World::LibraryInfo& s) {
    return s.name + (s.observer ? " observer " : " system ") + std::to_string(int(s.phase)) + (s.runs ? " runs" : " stopped");
}

Names sorted(Names names) {
    std::sort(names.begin(), names.end());
    return names;
}

// The names of DaVinci's library, without what the tests add.
Names library_lines(World& w) {
    Names out;
    for (const World::LibraryInfo& s : w.library())
        if (!s.name.starts_with("test.")) out.push_back(line_of(s));
    return sorted(out);
}

// A line as the test expects it: a system or an observer, its phase, and that it runs.
Names all_run(const std::string& kind, World::Phase phase, const Names& names) {
    Names out;
    for (const std::string& name : names) out.push_back(name + " " + kind + " " + std::to_string(int(phase)) + " runs");
    return out;
}

Names both(Names a, const Names& b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

using Phase = World::Phase;

// Everything of DaVinci's that runs on a main node. A new system or observer goes in here, and so is started again below.
Names on_a_main_node() {
    Names all = all_run("system", Phase::Receive, {"dv.code_process", "dv.order.made", "dv.network", "dv.sync", "dv.receive_events", "dv.processes", "dv.devices"});
    all = both(all, all_run("system", Phase::Systems, {"dv.connection_ends", "dv.streams", "dv.lifetime", "dv.text.layout", "dv.ink.shape", "dv.video.clock", "dv.load", "dv.running", "system_main_board_agent"}));
    all = both(all, all_run("system", Phase::Observers, {"dv.sync.stamp", "dv.code_process.observers", "dv.share"}));
    all = both(all, all_run("system", Phase::Publish, {"dv.payloads", "dv.text.changed", "dv.derive", "dv.save", "dv.sync.send", "dv.send_events", "dv.streams.changed"}));
    all = both(all, all_run("observer", Phase::Observers, {"dv.parent_gone", "dv.order", "dv.pairing", "dv.step_rate", "dv.let_go", "dv.ask_anew", "dv.unask", "on_join_ipad", "on_join_node", "dv.processes.input", "dv.processes.arrived", "dv.processes.asked", "dv.agents.board", "dv.agents.ipad", "dv.agents.message", "dv.voice.agent", "dv.voice.words", "dv.voice.spoken", "dv.voice.answer", "dv.voice.forget"}));
#if DV_NODE_SCENE
    all = both(all, all_run("observer", Phase::Observers, {"dv.scene"}));
    all = both(all, all_run("system", Phase::Publish, {"dv.render"}));
#endif
    return sorted(all);
}

// ... and on an iPad.
Names on_an_ipad() {
    Names all = all_run("system", Phase::Receive, {"dv.order.made", "dv.network", "dv.sync", "dv.receive_events"});
    all = both(all, all_run("system", Phase::Systems, {"dv.streams", "dv.lifetime", "dv.text.layout", "dv.ink.shape", "dv.video.clock", "dv.lasso", "dv.selection", "dv.cursor", "dv.load", "dv.running"}));
    all = both(all, all_run("system", Phase::Publish, {"dv.payloads", "dv.text.changed", "dv.derive", "dv.sync.send", "dv.send_events", "dv.streams.changed", "dv.scene"}));
    all = both(all, all_run("observer", Phase::Observers, {"dv.parent_gone", "dv.order", "dv.held", "dv.ink.cut.apply", "dv.selection.tool"}));
    return sorted(all);
}

// What runs on it before the main node has put the rest into its tree.
const Names kFromTheStart = {"dv.network", "dv.sync", "dv.load", "dv.running", "dv.payloads", "dv.sync.send"};

// Prints DaVinci's library, a line each.
const std::string kPrintLibrary = R"cpp(
    for (const dv::World::LibraryInfo& s : w.library())
        dv::code_process::print("library: " + s.name + (s.observer ? " observer " : " system ") + std::to_string(int(s.phase)) + (s.runs ? " runs" : " stopped") + "\n");
)cpp";

// Every line that kPrintLibrary marked, so also one of a part without a name.
Names lines_of(const std::string& text) {
    static const std::string kMark = "library: ";
    Names out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
        if (line.starts_with(kMark)) out.push_back(line.substr(kMark.size()));
    return sorted(out);
}

const Names kFixed = {"dv.code_process", "dv.code_process.observers", "dv.payloads", "dv.text.changed", "dv.derive", "dv.save", "dv.load", "dv.running"};

bool runs(World& w, const std::string& name) {
    const auto all = w.library();
    const auto at = std::find_if(all.begin(), all.end(), [&](const World::LibraryInfo& s) { return s.name == name; });
    REQUIRE_MESSAGE(at != all.end(), name);
    return at->runs;
}

} // namespace

TEST_CASE("library: a running main node has everything of DaVinci's in it by name, and an agent stops and starts all but the eight it can't change") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    node_run::Node node(board, log, node_run::kCompileMs, {"--all-interfaces", "--no-port-mapping"});
    REQUIRE_MESSAGE(node_run::attached(board), node_run::text_of(log));
    const auto run = [&](const std::string& body) {
        const node_run::Run r = node_run::clang(board, "", kHeaders + now(body));
        CHECK_MESSAGE(r.code == 0, r.output);
        return r.output;
    };
    const Names all = lines_of(run(kPrintLibrary));
    CHECK(joined(all) == joined(on_a_main_node()));

    run("for (const auto& s : w.library()) s.observer ? w.remove_observer(s.name) : w.remove_system(s.name);");
    for (const std::string& line : lines_of(run(kPrintLibrary))) {
        const std::string name = line.substr(0, line.find(' '));
        const bool fixed = line.find(" system ") != std::string::npos && std::find(kFixed.begin(), kFixed.end(), name) != kFixed.end();
        CHECK_MESSAGE(line.ends_with(fixed ? "runs" : "stopped"), line);
    }
    run("for (const auto& s : w.library()) if (!s.runs) w.system(s.name);");
    CHECK(joined(lines_of(run(kPrintLibrary))) == joined(all));
}

TEST_CASE("library: a main node's systems run in the same order after each was stopped and started again, whichever is started first") {
    NodeParts n;
    World& w = *n.main.world;
    n.open_library();
    n.open_saver(w);
    n.open_sync();
    n.open_wires();
    n.open_code_process();
    const Names order = order_of(w, kNodeOrder);
    Names stopped;
    for (const World::SystemInfo& s : w.systems())
        if (s.name.starts_with("dv.")) stopped.push_back(s.name);
    for (const std::string& name : stopped) w.stop_system(name);
    for (const std::string& name : stopped) CHECK_FALSE(w.has_system(name));
    SUBCASE("the first first") {}
    SUBCASE("the last first") { std::reverse(stopped.begin(), stopped.end()); }
    for (const std::string& name : stopped) CHECK_MESSAGE(w.system(name), name);
    CHECK(joined(order_of(w, kNodeOrder)) == joined(order));
}

TEST_CASE("library: an iPad has everything of DaVinci's in it by name, of which only the network and sync run before it joins; each runs again in its place once it is stopped and started") {
    quic_test::Machine pad = quic_test::joining("library-pad", MachineKind::IPad, "127.0.0.1:9#" + std::string(64, 'a'));
    World& w = *pad.world;
    board::Library library(w);
    library.open();
    const wires::Wires event_wires(w, *pad.network);
    const streams::Streams record_streams(w, *pad.network);
    const render::GpuScene scene(w, library.order());
    input::LocalHolds holds{w};
    input::Router router(w, library.picking(), w.create());
    input::install(router, holds);
    ink_input::install(router, holds);
    Names running;
    for (const World::LibraryInfo& s : w.library())
        if (s.runs) running.push_back(s.name);
    CHECK(joined(sorted(running)) == joined(sorted(kFromTheStart)));
    start_systems(w);
    CHECK(joined(library_lines(w)) == joined(on_an_ipad()));
    const Names order = order_of(w, kPadOrder);

    const std::vector<World::LibraryInfo> all = w.library();
    for (const World::LibraryInfo& s : all) {
        INFO(s.name);
        s.observer ? w.stop_observer(s.name) : w.stop_system(s.name);
        CHECK_FALSE((s.observer ? w.has_observer(s.name) : w.has_system(s.name)));
        w.step();
        CHECK(w.system(s.name));
        CHECK_FALSE(w.system(s.name));
        if (s.observer) {
            CHECK(w.has_observer(s.name));
            continue;
        }
        // The step it last ran in.
        const uint64_t step = w.step_number();
        w.step();
        CHECK(w.counts_from(s.name) == step);
    }
    CHECK((w.library() == all));
    CHECK(joined(order_of(w, kPadOrder)) == joined(order));
}

TEST_CASE("library: an agent stops dv.lifetime and starts it again, over restarts; it does its work only while it runs") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    REQUIRE(b.attach());
    const auto expiring = [&] {
        const Id e = b.world->create(b.root);
        b.world->set(e, life::Lifetime{b.world->board_step()});
        return e;
    };
    compile_as(b, 7, kHeaders + now("w.remove_system(\"dv.lifetime\"); w.remove_observer(\"dv.parent_gone\");"));
    const auto stays_stopped = [&] {
        CHECK_FALSE(b.world->has_system("dv.lifetime"));
        CHECK_FALSE(runs(*b.world, "dv.lifetime"));
        CHECK_FALSE(b.world->has_observer("dv.parent_gone"));
        const Id parent = expiring(), child = b.world->create(parent);
        steps(b, 3);
        CHECK(b.world->alive(parent));
        b.world->destroy(parent);
        steps(b, 3);
        CHECK(b.world->alive(child));
    };
    stays_stopped();
    restart_from_disk(b, saver, disk.path);
    REQUIRE(b.attach());
    stays_stopped();

    compile_as(b, 8, kHeaders + now("w.system(\"dv.lifetime\"); w.system(\"dv.parent_gone\");"));
    const auto works = [&] {
        CHECK(runs(*b.world, "dv.lifetime"));
        const Id parent = expiring(), child = b.world->create(parent);
        steps(b, 3);
        CHECK_FALSE(b.world->alive(parent));
        CHECK_FALSE(b.world->alive(child));
    };
    works();
    restart_from_disk(b, saver, disk.path);
    REQUIRE(b.attach());
    works();
    // Its name is taken now, and a name DaVinci doesn't have is told too.
    const std::string said = compile_as(b, 8, kHeaders + now("w.system(\"dv.lifetime\"); w.system(\"dv.parent_gone\"); w.system(\"dv.nothing\");")).output;
    CHECK(times(said, "a system named dv.lifetime already runs") == 1);
    CHECK(times(said, "an observer named dv.parent_gone already runs") == 1);
    CHECK(times(said, "DaVinci's library has no system or observer named dv.nothing") == 1);
}

TEST_CASE("library: nothing of DaVinci's comes back by itself when an agent removes its version, or it ran once, or crashed; the agent starts it again") {
    AgentBoard b;
    World& w = *b.world;
    int ours = 0;
    w.system("ours", [&](World&) { ++ours; });
    REQUIRE(b.attach());
    compile_as(b, 7, "#include <cstdlib>\n" + call_snippet("replace_system", "ours", b.counted, "r->hz += 1;"));
    const int ran = ours;
    SUBCASE("removed") {
        compile_as(b, 7, kHeaders + now("w.remove_system(\"ours\");"));
        steps(b, 5);
        CHECK_FALSE(w.has_system("ours"));
    }
    SUBCASE("ran once") {
        compile_as(b, 7, kHeaders + top_level("set_how_often(\"ours\", dv::once())"));
        steps(b, 5);
        CHECK_FALSE(w.has_system("ours"));
    }
    SUBCASE("crashed") {
        compile_as(b, 7, "#include <cstdlib>\n" + call_snippet("replace_system", "ours", b.counted, "std::abort();"));
        REQUIRE(b.step_until([&] { return info_of(w, "ours").crashed; }));
        REQUIRE(b.attach());
        steps(b, 5);
        compile_as(b, 7, kHeaders + now("w.remove_system(\"ours\");"));
    }
    CHECK(ours == ran);
    CHECK_FALSE(runs(w, "ours"));
    compile_as(b, 7, kHeaders + now("w.system(\"ours\");"));
    const int before = ours;
    steps(b, 5);
    CHECK(ours == before + 5);
    CHECK(info_of(w, "ours").author.agent == 0);
}

TEST_CASE("library: what an agent set on one of DaVinci's systems without replacing it lasts over a restart, also over one that hasn't that system") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    const auto add_ours = [&] { b.world->system("ours", [](World&) {}); };
    add_ours();
    REQUIRE(b.attach());
    compile_as(b, 7, kHeaders + top_level("set_how_often(\"dv.lifetime\", dv::every(5))") + now("w.set_how_often(\"ours\", dv::every(3)); w.enable_system(\"ours\", false);"));
    restart_from_disk(b, saver, disk.path);
    REQUIRE(b.attach());
    CHECK(info_of(*b.world, "dv.lifetime").how_often == every(5));
    CHECK(info_of(*b.world, "dv.lifetime").author.agent == 0);
    CHECK_FALSE(b.world->has_system("ours"));
    restart_from_disk(b, saver, disk.path, add_ours);
    REQUIRE(b.attach());
    CHECK(info_of(*b.world, "ours").how_often == every(3));
    CHECK_FALSE(info_of(*b.world, "ours").on);

    // Started from the library it runs as DaVinci adds it.
    compile_as(b, 7, kHeaders + now("w.remove_system(\"ours\"); w.system(\"ours\");"));
    restart_from_disk(b, saver, disk.path, add_ours);
    REQUIRE(b.attach());
    CHECK(info_of(*b.world, "ours").how_often == HowOften{});
    CHECK(info_of(*b.world, "ours").on);
}

TEST_CASE("library: one of DaVinci's systems that an agent replaced stays out when it is missing at one start and there at the next") {
    AgentBoard b;
    ScratchDir disk;
    auto saver = std::make_unique<save::Saver>(*b.world, disk.path, 1);
    int ours = 0;
    const auto add_ours = [&] { b.world->system("ours", [&](World&) { ++ours; }); };
    add_ours();
    REQUIRE(b.attach());
    compile_as(b, 7, call_snippet("replace_system", "ours", b.counted, "r->hz += 1;"));
    const int ran = ours;
    restart_from_disk(b, saver, disk.path);
    REQUIRE(b.attach());
    CHECK(b.notices("for agent 7: system ours is not back") == 1);
    steps(b, 3);
    restart_from_disk(b, saver, disk.path, add_ours);
    REQUIRE(b.attach());
    steps(b, 3);
    CHECK(ours == ran);
    CHECK_FALSE(runs(*b.world, "ours"));
}
