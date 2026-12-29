#pragma once
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "agent_board.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/save.hpp"
#include "pairing.hpp"
#include "quic/forest.hpp"

// The parts a main node and an iPad are made of, and the order their systems run in.
namespace agent_board {

using Names = std::vector<std::string>;

inline std::string joined(const Names& names) {
    std::string out;
    for (const std::string& name : names) out += (out.empty() ? "" : ", ") + name;
    return out;
}

// The named systems in the order one step runs them; one that runs in several rounds counts once.
inline Names order_of(World& w, Names names) {
    std::sort(names.begin(), names.end());
    Names ran;
    for (const std::string& name : names) {
        CHECK_MESSAGE(w.has_system(name), name);
        w.system_before(name, "before " + name, [&ran, name](World&) {
            if (std::find(ran.begin(), ran.end(), name) == ran.end()) ran.push_back(name);
        });
    }
    w.step();
    for (const std::string& name : names) w.remove_system("before " + name);
    MESSAGE(joined(ran));
    return ran;
}

// Starts what an iPad's tree brings when it joins, for one that never does.
inline void start_systems(World& w) {
    for (const std::string& name : tree_systems::davincis(MachineKind::IPad)) w.system(name);
}

// A main node's parts, each opened when the test says so.
struct NodeParts {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared = SharedWorld::create(kNodeDevice, test_place(), nullptr);
    quic_test::Machine main;
    std::unique_ptr<board::Library> library;
    std::unique_ptr<save::Saver> saver;
    std::unique_ptr<wires::Wires> event_wires;
    std::unique_ptr<CodeProcessController> controller;
    pairing::Paired paired{dir.path + "/paired"};
    std::unique_ptr<pairing::Invitation> invitation;

    explicit NodeParts(bool saver_before_payloads = false) {
        quic_test::Start start;
        start.world = board_world(*shared);
        if (saver_before_payloads) {
            open_saver(*start.world);
            REQUIRE_FALSE(start.world->has_system("dv.payloads"));
        }
        main = quic_test::main_node("phases-main", std::move(start));
        main.sync.reset();
        main.world->system("test.systems", [](World&) {});
        main.world->system(World::Phase::Observers, "test.observers", [](World&) {});
    }
    ~NodeParts() {
        invitation.reset();
        controller.reset();
        event_wires.reset();
        main.sync.reset();
        saver.reset();
        library.reset();
    }
    void open_library() {
        library = std::make_unique<board::Library>(*main.world);
        library->open();
    }
    void open_saver(World& w) { saver = std::make_unique<save::Saver>(w, dir.path + "/board", 1); }
    void open_sync() {
        sync::SyncConfig config;
        config.main = true;
        main.sync = std::make_unique<sync::TreeSync>(*main.world, *main.network, config);
    }
    void open_wires() { event_wires = std::make_unique<wires::Wires>(*main.world, *main.network); }
    void open_code_process() {
        std::string error;
        controller = CodeProcessController::open(*shared, *main.world, library ? library->root() : kMainMachine, dir.path, test_settings(), &error);
        REQUIRE_MESSAGE(controller, error);
    }
    void open_pairing() {
        invitation = std::make_unique<pairing::Invitation>(*main.world, paired, main.stack->key(), dir.path + "/node.sock", [] { return std::string(); },
                                                           [](const std::string&) {});
    }
};

inline const Names kNodeOrder = {
    "dv.code_process", "dv.pairing", "dv.order.made", "dv.network", "dv.sync", "dv.receive_events", "test.systems", "test.observers", "dv.sync.stamp",
    "dv.code_process.observers", "dv.share", "dv.payloads", "dv.text.changed", "dv.derive", "dv.save", "dv.sync.send", "dv.send_events",
};
inline const Names kPadOrder = {"dv.order.made", "dv.network", "dv.sync", "dv.receive_events", "dv.payloads", "dv.text.changed", "dv.derive", "dv.sync.send",
                         "dv.send_events", "dv.scene"};

} // namespace agent_board
