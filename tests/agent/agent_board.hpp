#pragma once
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "agent/code_process_controller.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/save.hpp"
#include "test_support.hpp"

namespace agent_board {

using namespace dv;
using namespace dv::code_process;

// A board as the node opens it, an element whose StepRate agent code counts on, and the board's agent code.
struct AgentBoard {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared;
    std::unique_ptr<World> world;
    std::unique_ptr<board::Library> library;
    Id root, counted, other;
    std::unique_ptr<CodeProcessController> code_process_controller;
    std::vector<CompileResult> compiled;
    // What a node system placed before agent code's systems saw of the count, each step.
    std::vector<float> before;

    explicit AgentBoard(HostSettings settings = test_settings()) {
        shared = SharedWorld::create(0, test_place(), nullptr);
        REQUIRE(shared);
        world = board_world(*shared);
        library = std::make_unique<board::Library>(*world);
        root = library->open();
        counted = world->create(root);
        other = world->create(root);
        world->set(counted, StepRate{0});
        world->set(other, StepRate{0});
        world->system("test.before", [this](World&) { before.push_back(count()); });
        world->step();
        open(std::move(settings));
    }

    // Opens the board's agent code as the node does when it starts.
    void open(HostSettings settings = test_settings()) {
        std::string error;
        code_process_controller = CodeProcessController::open(*shared, *world, root, dir.path, std::move(settings), &error);
        REQUIRE_MESSAGE(code_process_controller, error);
        auto prev = code_process_controller->host().on_compiled;
        code_process_controller->host().on_compiled = [this, prev](const CompileResult& r) {
            if (prev) prev(r);
            compiled.push_back(r);
        };
    }

    float count(Id e = {}) { return world->get<StepRate>(e ? e : counted)->hz; }

    void step() {
        world->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    template <class F> bool step_until(F&& done) {
        auto until = std::chrono::steady_clock::now() + kPatience;
        while (!done()) {
            if (std::chrono::steady_clock::now() > until) return false;
            step();
        }
        return true;
    }
    bool attach() {
        return step_until([&] { return code_process_controller->host().attached() && !code_process_controller->host().retiring(); });
    }
    CompileResult compile(const std::string& source, uint16_t agent = 0) {
        uint64_t id = code_process_controller->host().compile(source, agent);
        const CompileResult* got = nullptr;
        bool answered = step_until([&] {
            for (const CompileResult& r : compiled)
                if (r.id == id) got = &r;
            return got != nullptr;
        });
        REQUIRE(answered);
        return *got;
    }
    size_t notices(const std::string& what) {
        size_t n = 0;
        for (const std::string& s : code_process_controller->host().look().notices) n += s.find(what) != std::string::npos;
        return n;
    }
};

// The main node stops, and starts again from the disk; what it adds of its own is there before its agents' code opens.
inline void restart_from_disk(AgentBoard& b, std::unique_ptr<save::Saver>& saver, const std::string& dir, const std::function<void()>& add_own = [] {},
                              HostSettings settings = test_settings()) {
    b.code_process_controller.reset();
    saver.reset();
    b.library.reset();
    b.world.reset();
    b.shared.reset();
    b.compiled.clear();
    b.shared = SharedWorld::create(0, test_place(), nullptr);
    REQUIRE(b.shared);
    save::Loaded loaded = save::load(dir, [&] { return b.shared->make_world(); });
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    CHECK(loaded.warning == "");
    b.world = std::move(loaded.world);
    b.world->payloads().backing = save::payload_reader(dir);
    b.library = std::make_unique<board::Library>(*b.world);
    b.root = b.library->open();
    saver = std::make_unique<save::Saver>(*b.world, dir, 1);
    add_own();
    b.open(std::move(settings));
}

inline constexpr const char* kHeaders = "#include \"davinci/framework.hpp\"\n#include \"agent/api.hpp\"\n";

inline std::string id_of(Id e) { return "dv::Id(" + std::to_string(e.v) + "ull)"; }

// A snippet registering system `name`, whose body runs with `r` writing the element's StepRate.
inline std::string system_snippet(const std::string& name, Id e, const std::string& body) {
    return std::string(kHeaders) + "dv::code_process::system(\"" + name + "\", [](dv::World& w) { auto r = w.write<dv::StepRate>(" + id_of(e) +
           "); " + body + " });\n";
}

} // namespace agent_board
