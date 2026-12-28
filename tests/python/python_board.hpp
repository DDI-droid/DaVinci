#pragma once
// A board as the board process has it, for Python programs that dv.processes starts.
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "agent/shared_world.hpp"
#include "board_rig.hpp"
#include "davinci/copy.hpp"
#include "davinci/framework.hpp"

namespace chart {

struct LossCurve {
    float values[1000] = {};
    uint32_t count = 0;
};
// With all that a layout can have: gaps, a nested value, arrays, text, an id, a hash and defaults.
struct Run {
    dv::Vec3 at;
    double rate = 0.5;
    uint8_t kind = 3;
    char name[16] = {};
    dv::Id chart;
    dv::Hash128 picture;
    int32_t scores[3] = {};
};
struct Ball {
    float x = 0, y = 0;
};
struct Speed {
    float x = 1, y = 2;
};
// Kept in a pool of its own, not in tables.
struct Chosen {
    int32_t number = 0;
};
struct Asleep {};
struct Go {
    int32_t number = 0;
};
struct Done {
    int32_t number = 0;
    float loss = 0;
};

} // namespace chart
DV_FIELDS(chart::LossCurve, values, count)
DV_FIELDS(chart::Run, at, rate, kind, name, chart, picture, scores)
DV_FIELDS(chart::Ball, x, y)
DV_FIELDS(chart::Speed, x, y)
DV_FIELDS(chart::Chosen, number)
DV_SPARSE(chart::Chosen)
DV_TAG(chart::Asleep)
DV_FIELDS(chart::Go, number)
DV_LOCAL(chart::Go)
DV_FIELDS(chart::Done, number, loss)
DV_LOCAL(chart::Done)

namespace dv::process::test {

inline std::unique_ptr<code_process::SharedWorld> shared_world() {
    std::string error;
    auto shared = code_process::SharedWorld::create(0, code_process::WorldPlace{code_process::WorldPlace::kDefaultAddress, size_t(1) << 32}, &error);
    REQUIRE_MESSAGE(shared, error);
    return shared;
}

struct PythonBoard {
    std::vector<std::string> told;
    std::unique_ptr<code_process::SharedWorld> shared = shared_world();
    BoardRig rig{shared->make_world()};
    World& world = *rig.world;

    PythonBoard() {
        rig.processes.reset();
        SupervisorSettings settings = Rig::settings();
        settings.python = DV_PYTHON_PACKAGE;
        rig.processes = std::make_unique<Processes>(world, settings, shared.get());
        on_async_news(world, [this](const std::string& system, Author, const std::string& what, bool) { told.push_back(system + ": " + what); });
        world.type<chart::LossCurve>();
        world.type<chart::Run>();
        world.type<chart::Ball>();
        world.type<chart::Speed>();
        world.type<chart::Chosen>();
        world.type<chart::Asleep>();
        world.type<chart::Go>();
        world.type<chart::Done>();
    }

    LaunchSpec python(const std::string& script, const std::vector<std::string>& args) const {
        const char* python = std::getenv("DV_PYTHON");
        LaunchSpec spec;
        spec.argv = {python ? python : "python3", std::string(DV_PYTHON_PROGRAMS) + "/" + script};
        spec.argv.insert(spec.argv.end(), args.begin(), args.end());
        spec.log = rig.dir.path + "/" + script + ".log";
        return spec;
    }
    Id run(const std::string& script, const std::vector<std::string>& args = {}) { return rig.program(python(script, args)); }
    // Whatever writes the board does so inside a step, as copies read it between two.
    void in_step(std::function<void(World&)> write) {
        world.system("test.write", std::move(write), once());
        world.step();
    }
    std::string said(const std::string& script) const { return slurp(rig.dir.path + "/" + script + ".log"); }

    bool until(const std::function<bool()>& done) { return rig.until(done, std::chrono::seconds(60)); }
    bool ended(Id program) const { return rig.state(program) && rig.state(program)->doing == Doing::Ended; }
    bool has_program() const {
        const std::vector<World::SystemInfo> all = world.systems();
        return std::any_of(all.begin(), all.end(), [](const World::SystemInfo& s) { return s.name.rfind("dv.program.", 0) == 0; });
    }
    // Until the program ended by itself without a mistake and the board has all it handed in.
    void finish(Id program, const std::string& script) {
        const bool came = until([&] { return ended(program); });
        INFO(script << " said: " << said(script));
        REQUIRE(came);
        INFO("why: " << rig.state(program)->why);
        REQUIRE(rig.state(program)->exit_code == 0);
        REQUIRE(rig.state(program)->signal == 0);
        REQUIRE(until([&] { return !has_program(); }));
        CHECK(told.empty());
    }
};

inline std::string arg(Id id) { return std::to_string(id.v); }

inline Id only_child(World& w, Id parent) {
    REQUIRE(w.kids(parent).size() == 1);
    return *w.kids(parent).begin();
}

} // namespace dv::process::test
