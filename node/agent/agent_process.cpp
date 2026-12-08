#include "agent/agent_process.hpp"

#include <thread>

#include "agent/compile_service.hpp"
#include "agent/engine.hpp"

namespace dv::agent {

void run_agent_process(int argc, char** argv, const std::function<void(AgentRuntime&)>& install) {
    AgentRuntime rt(argc, argv);
    std::string error;
    std::string path = rt.args().engine.empty() ? engine_beside_executable() : rt.args().engine;
    std::unique_ptr<Engine> engine = load_engine(path, default_engine_options(), &error);
    if (!engine) quit("%s", error.c_str());
    if (install) install(rt);
    std::thread([&rt, e = engine.get()] { serve_compiles(rt, *e); }).detach();
    rt.serve();
}

} // namespace dv::agent
