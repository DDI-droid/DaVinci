// davinci-agent-process: the process that compiles one board's agents' C++.
#include "agent_process/agent_process.hpp"

#include <cstdlib>
#include <utility>

int main(int argc, char** argv) {
    auto value = [](const char* name) -> std::string {
        const char* text = std::getenv(name);
        return text ? text : "";
    };
    dv::agents::ModelSettings defaults;
    defaults.provider = value("DV_MODEL_PROVIDER");
    defaults.model = value("DV_MODEL_NAME");
    defaults.effort = value("DV_MODEL_EFFORT");
    defaults.instructions = value("DV_MODEL_INSTRUCTIONS");
    defaults.tools_json = value("DV_MODEL_TOOLS");
    auto routes = std::make_shared<dv::agents::ModelRoutes>();
    dv::agent_process::run_agent_process(argc, argv, {}, dv::agents::model_factory(std::move(defaults), routes), routes.get());
}
