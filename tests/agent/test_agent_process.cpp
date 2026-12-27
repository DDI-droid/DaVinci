// The real agent process beside threads that wait for, read and write agents' replies all the time.
#include "agent_process/agent_process.hpp"
#include "compiler/other_threads.hpp"

int main(int argc, char** argv) {
    test::OtherThreads replies;
    dv::agent_process::run_agent_process(argc, argv);
}
