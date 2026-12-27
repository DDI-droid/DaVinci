// Agents' code already compiled, for a board where Clang isn't installed: its one snippet makes a program and keeps the exit code it reads.
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"

using namespace dv;
using namespace dv::code_process;
using process::DaVinciProcess;
using process::ProcessState;

extern "C" __attribute__((visibility("default"))) void dv_start_agent_code() {
    once([](World& w) {
        process::LaunchSpec spec;
        spec.argv = {DV_PROCESS_PROBE, "exit", "7"};
        w.set(w.create(root(w)), DaVinciProcess{process::store(w, spec), process::Wanted::Running});
    });
    dv::code_process::system("test.exit_code", [](World& w) {
        w.query<const ProcessState>().each([&](Id program, const ProcessState& state) {
            if (state.doing == process::Doing::Ended && !w.has<StepRate>(program)) w.set(program, StepRate{float(state.exit_code)});
        });
    });
}
