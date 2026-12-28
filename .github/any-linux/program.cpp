#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"

// Starts a program on the board, which ends with 7 once it has read the board through the archive's Python package.
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {"python3", "-c", "import davinci; w = davinci.connect(); raise SystemExit(7 if w.alive(w.root()) else 1)"};
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
});
