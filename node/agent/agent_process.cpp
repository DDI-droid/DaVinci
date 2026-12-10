#include "agent/agent_process.hpp"

#include <thread>

#include "agent/compile_service.hpp"
#include "agent/engine.hpp"
#include "agent/once.hpp"

namespace dv::agent {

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
    if (install) install(rt);
    std::thread([&rt, e = engine.get()] { serve_compiles(rt, *e); }).detach();
    rt.serve();
}

} // namespace dv::agent
