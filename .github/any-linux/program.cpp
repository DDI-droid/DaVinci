#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"

// Starts a program on the board.
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", "exit 7"};
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
});
