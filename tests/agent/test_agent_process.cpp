// The real agent process beside threads that wait for, read and write agents' replies all the time; it first says what nobody asked for.
#include "agent_process/agent_process.hpp"
#include "agent/protocol.hpp"
#include "agent/wire.hpp"
#include "compiler/other_threads.hpp"

int main(int argc, char** argv) {
    using namespace dv::code_process;
    send_frame(kFirstFd, uint32_t(Msg::Code), encode(CompiledCode{uint64_t(-1), false, "nobody asked for this", {}, false}));
    test::OtherThreads replies;
    dv::agent_process::run_agent_process(argc, argv);
}
