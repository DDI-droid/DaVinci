#include "agent/agent_process.hpp"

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

namespace dv::agent {

namespace {

constexpr const char* kNoCode = "the agent process has no code for it";
// What an observer of a tag event, which has no bytes, is handed.
alignas(std::max_align_t) constexpr std::byte kTagEvent[1] = {};

// Agent code's part of a turn: types the main process registered since the last turn are bound first, and everything
// the code left for the main process goes back with the answer.
template <class F> std::vector<std::byte> run_agent_code(AgentRuntime& rt, F&& run) {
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
Answer run_system(AgentRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    uint64_t behavior = r.u64();
    if (r.failed() || !r.done()) return Answer{kRunSystem, encode(SystemOutcome{"the agent process could not read the system's turn", {}})};
    SystemOutcome out;
    rt.turns().set_running(behavior);
    out.commands = run_agent_code(rt, [&] { out.error = guarded([&] { return Behaviors::get().run_system(behavior, rt.world()); }); });
    return Answer{kRunSystem, encode(out)};
}

// One round's observers: each event goes to its observers in order, each named as running so a crash disables it,
// with event_step() the step the event was sent at.
Answer run_observers(AgentRuntime& rt, std::span<const std::byte> call) {
    ObserverRound round;
    ObserversOutcome out;
    if (!decode(call, round)) {
        out.errors.push_back({0, "the agent process could not read the round's events"});
        return Answer{kRunObservers, encode(out)};
    }
    World& w = rt.world();
    auto failed = [&](uint64_t b) { return std::any_of(out.errors.begin(), out.errors.end(), [&](const auto& e) { return e.first == b; }); };
    out.commands = run_agent_code(rt, [&] {
        for (const HeardEvent& e : round.events)
            for (uint64_t b : e.behaviors) {
                rt.turns().set_running(b);
                w.set_event_step(e.step);
                const void* event = e.event.empty() ? kTagEvent : e.event.data();
                std::string error = guarded([&] { return Behaviors::get().run_observer(b, w, e.id, event); });
                if (!error.empty() && !failed(b)) out.errors.push_back({b, std::move(error)});
            }
        w.set_event_step(World::kNoEventStep);
    });
    return Answer{kRunObservers, encode(out)};
}

Answer run_once(AgentRuntime& rt) {
    auto running = [&rt](uint64_t request) { rt.turns().set_running(request ? kOnceAction | request : 0); };
    OnceAnswer a;
    a.commands = run_agent_code(rt, [&] { a.outputs = OnceQueue::get().run_all(rt.world(), running); });
    return Answer{kRunOnce, encode(a)};
}

} // namespace

void run_agent_process(int argc, char** argv, const std::function<void(AgentRuntime&)>& install) {
    AgentRuntime rt(argc, argv);
    use_compiled_layouts();
    std::string error;
    std::string path = rt.args().engine.empty() ? engine_beside_executable() : rt.args().engine;
    std::unique_ptr<Engine> engine = load_engine(path, default_engine_options(), &error);
    if (!engine) quit("%s", error.c_str());
    rt.on(kRunOnce, [&rt](std::span<const std::byte>) { return run_once(rt); });
    rt.on(kRunSystem, [&rt](std::span<const std::byte> call) { return run_system(rt, call); });
    rt.on(kRunObservers, [&rt](std::span<const std::byte> call) { return run_observers(rt, call); });
    if (install) install(rt);
    std::thread([&rt, e = engine.get()] { serve_compiles(rt, *e); }).detach();
    rt.serve();
}

} // namespace dv::agent
