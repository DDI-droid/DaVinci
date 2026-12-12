#pragma once
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "agent/board_process_controller.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/board.hpp"
#include "test_support.hpp"

namespace agent_board {

using namespace dv;
using namespace dv::board_process;

// A board as the node opens it, an element whose StepRate agent code counts on, and the board's agent code.
struct AgentBoard {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared;
    std::unique_ptr<World> world;
    std::unique_ptr<board::Library> library;
    Id root, counted, other;
    std::unique_ptr<BoardProcessController> board_process_controller;
    std::vector<CompileResult> compiled;
    // What a node system placed before agent code's systems saw of the count, each step.
    std::vector<float> before;

    AgentBoard() {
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
        open();
    }

    // Opens the board's agent code as the node does when it starts.
    void open() {
        std::string error;
        board_process_controller = BoardProcessController::open(*shared, *world, root, dir.path, test_settings(), &error);
        REQUIRE_MESSAGE(board_process_controller, error);
        auto prev = board_process_controller->host().on_compiled;
        board_process_controller->host().on_compiled = [this, prev](const CompileResult& r) {
            if (prev) prev(r);
            compiled.push_back(r);
        };
    }

    float count(Id e = {}) { return world->get<StepRate>(e ? e : counted)->hz; }

    void step() {
        board_process_controller->poll();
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
        return step_until([&] { return board_process_controller->host().attached() && !board_process_controller->host().retiring(); });
    }
    CompileResult compile(const std::string& source) {
        uint64_t id = board_process_controller->host().compile(source, 0);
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
        for (const std::string& s : board_process_controller->host().look().notices) n += s.find(what) != std::string::npos;
        return n;
    }
};

inline constexpr const char* kHeaders = "#include \"davinci/framework.hpp\"\n#include \"agent/api.hpp\"\n";

inline std::string id_of(Id e) { return "dv::Id(" + std::to_string(e.v) + "ull)"; }

// A snippet registering system `name`, whose body runs with `r` writing the element's StepRate.
inline std::string system_snippet(const std::string& name, Id e, const std::string& body) {
    return std::string(kHeaders) + "dv::board_process::system(\"" + name + "\", [](dv::World& w) { auto r = w.write<dv::StepRate>(" + id_of(e) +
           "); " + body + " });\n";
}

} // namespace agent_board
