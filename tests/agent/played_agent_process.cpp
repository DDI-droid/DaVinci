#include "agent_process/agent_process.hpp"
#include "played_model.hpp"

int main(int argc, char** argv) {
    const auto model = dv::agents::played_factory();
    dv::agent_process::run_agent_process(argc, argv, {}, model);
}
