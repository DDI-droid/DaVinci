#include "agent/agent_process.hpp"

#include <exception>
#include <thread>

#include "agent/compile_service.hpp"
#include "agent/engine.hpp"
#include "agent/once.hpp"
#include "agent/systems.hpp"
#include "davinci/bytes.hpp"

namespace dv::agent {

namespace {

// One system's turn: its behavior runs on the world, named as running so a crash disables it.
Answer run_system(AgentRuntime& rt, std::span<const std::byte> call) {
    Reader r(call.data(), call.size());
    uint64_t behavior = r.u64();
    SystemOutcome out;
    if (r.failed() || !r.done()) return Answer{kRunSystem, encode(SystemOutcome{"the agent process could not read the system's turn"})};
    rt.turns().set_running(behavior);
    try {
        if (!Systems::get().run(behavior, rt.world())) out.error = "the agent process has no code for it";
    } catch (const std::exception& e) {
        out.error = std::string("it threw: ") + e.what();
    } catch (...) {
        out.error = "it threw";
    }
    return Answer{kRunSystem, encode(out)};
}

} // namespace

void run_agent_process(int argc, char** argv, const std::function<void(AgentRuntime&)>& install) {
    AgentRuntime rt(argc, argv);
    std::string error;
    std::string path = rt.args().engine.empty() ? engine_beside_executable() : rt.args().engine;
    std::unique_ptr<Engine> engine = load_engine(path, default_engine_options(), &error);
    if (!engine) quit("%s", error.c_str());
    rt.on(kRunOnce, [&rt](std::span<const std::byte>) {
        auto running = [&rt](uint64_t request) { rt.turns().set_running(request ? kOnceAction | request : 0); };
        return Answer{kRunOnce, OnceQueue::get().run_all(rt.world(), running)};
    });
    rt.on(kRunSystem, [&rt](std::span<const std::byte> call) { return run_system(rt, call); });
    if (install) install(rt);
    std::thread([&rt, e = engine.get()] { serve_compiles(rt, *e); }).detach();
    rt.serve();
}

} // namespace dv::agent
