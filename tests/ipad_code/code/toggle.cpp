#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/routing.hpp"

struct Lamp {
    bool on = false;
};
struct Switches {
    dv::Id lamp;
};
DV_FIELDS(Lamp, on)
DV_FIELDS(Switches, lamp)

// Tapping this toggles that.
dv::code_process::on<dv::input::Tap>("toggle", [](dv::World& w, dv::Id tapped, const dv::input::Tap& tap) {
    const Switches* it = w.get<Switches>(tapped);
    if (!it) return;
    if (auto lamp = w.try_write<Lamp>(it->lamp)) lamp->on = !lamp->on;
    if (tap.at.x < 0) __builtin_trap();
});
