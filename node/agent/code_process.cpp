#include "agent/code_process.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <thread>

#include "agent/behaviors.hpp"
#include "agent/compile_service.hpp"
#include "agent/compiled_types.hpp"
#include "agent/engine.hpp"
#include "agent/once.hpp"
#include "davinci/bytes.hpp"

namespace dv::code_process {

namespace {

constexpr const char* kNoCode = "the code process has no code for it";
// What an observer is handed that hears something without bytes: a tag, or that a component was added.
alignas(std::max_align_t) constexpr std::byte kTagEvent[1] = {};

// Agent code's part of a turn: newly registered types bound first, its commands returned with the answer.
template <class F> std::vector<std::byte> run_agent_code(CodeProcessRuntime& rt, F&& run) {
    rt.world().rebind_types();
    run();
    return rt.commands().take();
}

// Why a behavior did not run through: it has no code here, or it threw; empty when it ran.
template <class F> std::string guarded(F&& run) {
    try {
        return run() ? std::string() : std::string(kNoCode);
    } catch (const std::exception& e) {
        return std::string("it threw: ") + e.what();
    } catch (...) {
        return "it threw";
    }
}

// One system's turn: its behavior runs on the world, named as running so a crash disables it.
Answer run_system(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    const uint64_t behavior = r.u64();
    const bool once = r.u8() != 0;
    if (r.failed() || !r.done()) return Answer{kRunSystem, encode(SystemOutcome{"the code process could not read the system's turn", {}, {}})};
    SystemOutcome out;
    OnceQueue::Scope printing(OnceQueue::kReplay, once ? &out.output : nullptr);
    rt.turns().set_running(once ? kOnceAction | behavior : behavior);
    out.commands = run_agent_code(rt, [&] { out.error = guarded([&] { return Behaviors::get().run_system(behavior, rt.world()); }); });
    return Answer{kRunSystem, encode(out)};
}

// One observer round, in order: each observer is named while it runs, so a crash disables only it.
Answer run_observers(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    ObserverRound round;
    ObserversOutcome out;
    if (!decode(call, round)) {
        out.errors.push_back({0, "the code process could not read the round's events"});
        return Answer{kRunObservers, encode(out)};
    }
    World& w = rt.world();
    auto failed = [&](uint64_t b) { return std::any_of(out.errors.begin(), out.errors.end(), [&](const auto& e) { return e.first == b; }); };
    out.commands = run_agent_code(rt, [&] {
        uint32_t begun = 0;
        for (const HeardEvent& e : round.events) {
            rt.turns().set_running(e.behavior);
            rt.turns().set_begun(++begun);
            w.set_event_step(e.step);
            const void* event = e.event.empty() ? kTagEvent : e.event.data();
            std::string error = guarded([&] { return Behaviors::get().run_observer(e.behavior, w, e.id, event); });
            if (!error.empty() && !failed(e.behavior)) out.errors.push_back({e.behavior, std::move(error)});
        }
        w.set_event_step(World::kNoEventStep);
    });
    return Answer{kRunObservers, encode(out)};
}

Answer show_systems(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    std::vector<World::SystemInfo> systems;
    if (decode(call, systems)) rt.world().mirror_systems(std::move(systems));
    return Answer{kShowSystems, {}};
}

} // namespace

void run_code_process(int argc, char** argv, const std::function<void(CodeProcessRuntime&)>& install) {
    CodeProcessRuntime rt(argc, argv);
    use_compiled_layouts();
    std::string error;
    std::string path = rt.args().engine.empty() ? engine_beside_executable() : rt.args().engine;
    std::unique_ptr<Engine> engine = load_engine(path, default_engine_options(), &error);
    if (!engine) quit("%s", error.c_str());
    rt.on(kShowSystems, [&rt](std::span<const std::byte> call) { return show_systems(rt, call); });
    rt.on(kRunSystem, [&rt](std::span<const std::byte> call) { return run_system(rt, call); });
    rt.on(kRunObservers, [&rt](std::span<const std::byte> call) { return run_observers(rt, call); });
    if (install) install(rt);
    std::thread([&rt, e = engine.get()] { serve_compiles(rt, *e); }).detach();
    rt.serve();
}

} // namespace dv::code_process
