#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"

// Starts a program with a window, which says how large its display is.
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {"dv_test_wayland_client", "show", "336699"};
    spec.display = {640, 360};
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
});
