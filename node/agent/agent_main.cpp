// davinci-agent: one board's agent process.
#include "agent/agent_process.hpp"

int main(int argc, char** argv) { dv::agent::run_agent_process(argc, argv, {}); }
