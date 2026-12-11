#include "agent/agent_process.hpp"

#include <exception>
#include <thread>

#include "agent/compile_service.hpp"
#include "agent/compiled_types.hpp"
#include "agent/engine.hpp"
#include "agent/once.hpp"
#include "agent/systems.hpp"
#include "davinci/bytes.hpp"

namespace dv::agent {

namespace {

// Agent code's part of a turn: types the main process registered since the last turn are bound first, and everything
// the code left for the main process goes back with the answer.
template <class F> std::vector<std::byte> run_agent_code(AgentRuntime& rt, F&& run) {
    rt.world().rebind_types();
    run();
    return rt.commands().take();
}

// One system's turn: its behavior runs on the world, named as running so a crash disables it.
Answer run_system(AgentRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    uint64_t behavior = r.u64();
    if (r.failed() || !r.done()) return Answer{kRunSystem, encode(SystemOutcome{"the agent process could not read the system's turn", {}})};
    SystemOutcome out;
    rt.turns().set_running(behavior);
    out.commands = run_agent_code(rt, [&] {
        try {
            if (!Systems::get().run(behavior, rt.world())) out.error = "the agent process has no code for it";
        } catch (const std::exception& e) {
            out.error = std::string("it threw: ") + e.what();
        } catch (...) {
            out.error = "it threw";
        }
    });
    return Answer{kRunSystem, encode(out)};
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
    if (install) install(rt);
    std::thread([&rt, e = engine.get()] { serve_compiles(rt, *e); }).detach();
    rt.serve();
}

} // namespace dv::agent
