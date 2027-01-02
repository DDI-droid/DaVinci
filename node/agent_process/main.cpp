// davinci-agent-process: the process that compiles one board's agents' C++.
#include "agent_process/agent_process.hpp"

int main(int argc, char** argv) { dv::agent_process::run_agent_process(argc, argv, {}, dv::agents::model_factory()); }
