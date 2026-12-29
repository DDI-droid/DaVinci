#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"

// Starts a program with a window, which says how large its display is, and an X11 launcher that leaves its window to another process.
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {"dv_test_wayland_client", "show", "336699"};
    spec.display = {640, 360};
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
    spec.argv = {"dv_test_x11_client", "launcher", "336699"};
    spec.outlives_main = true;
    w.set(w.create(dv::root(w)), dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
});
