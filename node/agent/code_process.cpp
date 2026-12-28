#include "agent/code_process.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <thread>

#include "agent/async_process.hpp"
#include "agent/behaviors.hpp"
#include "agent/compiled_types.hpp"
#include "agent/load_service.hpp"
#include "agent/once.hpp"
#include "davinci/bytes.hpp"
#include "short_slices.hpp"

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

// Code that runs once has no later step to find them in.
void tell_missed(size_t missed, std::string& output) {
    if (!missed) return;
    if (!output.empty() && output.back() != '\n') output += '\n';
    output += std::to_string(missed) + (missed == 1 ? " payload it read wasn't" : " payloads it read weren't") + " there yet and will be in some steps: run it again\n";
}

// One system's turn: its behavior runs on the world, named as running so a crash disables it.
Answer run_system(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    const uint64_t behavior = r.u64();
    const bool once = r.u8() != 0;
    const Id entity = r.id();
    if (r.failed() || !r.done()) return Answer{kRunSystem, encode(SystemOutcome{"the code process could not read the system's turn", {}, {}})};
    SystemOutcome out;
    OnceQueue::Scope printing(OnceQueue::kReplay, &out.output);
    rt.turns().set_running(once ? kOnceAction | behavior : behavior);
    out.commands = run_agent_code(rt, [&] {
        out.error = guarded([&] { return Behaviors::get().run(behavior, rt.world(), entity); });
        if (once) tell_missed(rt.commands().missed(), out.output);
    });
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
            std::string printed;
            OnceQueue::Scope printing(OnceQueue::kReplay, &printed);
            std::string error = guarded([&] { return Behaviors::get().run(e.behavior, w, e.id, event); });
            if (!error.empty() && !failed(e.behavior)) out.errors.push_back({e.behavior, std::move(error)});
            if (!printed.empty()) out.printed.push_back({e.behavior, std::move(printed)});
        }
        w.set_event_step(World::kNoEventStep);
    });
    return Answer{kRunObservers, encode(out)};
}

Answer show_systems(CodeProcessRuntime& rt, std::span<const std::byte> call) {
    World::Mirrored board;
    if (decode(call, board)) rt.world().mirror_systems(std::move(board));
    return Answer{kShowSystems, {}};
}

// Types the last turn gave the board are bound while it still has their fields: later the old code would ask for those again.
Answer take_over(CodeProcessRuntime& rt) {
    rt.world().rebind_types();
    Behaviors::get().take_over();
    return Answer{kTakeOver, {}};
}

} // namespace

void run_code_process(int argc, char** argv, const std::function<void(CodeProcessRuntime&)>& install) {
    use_compiled_layouts();
    if (const ProgramArgs args = parse_program_args(argc, argv); !args.system.empty()) run_async_process(args, load_system);
    CodeProcessRuntime rt(argc, argv);
    rt.world().on_error = [](const std::string& why) { OnceQueue::get().print(why + "\n"); };
    rt.on(kShowSystems, [&rt](std::span<const std::byte> call) { return show_systems(rt, call); });
    rt.on(kRunSystem, [&rt](std::span<const std::byte> call) { return run_system(rt, call); });
    rt.on(kRunObservers, [&rt](std::span<const std::byte> call) { return run_observers(rt, call); });
    rt.on(kTakeOver, [&rt](std::span<const std::byte>) { return take_over(rt); });
    if (install) install(rt);
    // The step waits for each turn.
    ask_for_short_slices();
    std::thread([&rt] { serve_loads(rt); }).detach();
    rt.serve();
}

} // namespace dv::code_process
