// A device plugged into the main node whose input is bound to an entity of an iPad's tree, between two worlds on real QUIC.
#include <doctest/doctest.h>

#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/wires.hpp"
#include "devices/devices.hpp"
#include "plugged.hpp"
#include "quic/forest.hpp"

using dv::Id;
using dv::input::Input;
using dv::input::Phase;

TEST_CASE("wire: a controller bound to an entity of an iPad's tree is heard there once, over the entity's wire") {
    if (!devices_test::has_uhid()) return;
    quic_test::Machine main = quic_test::main_node("devices-main");
    quic_test::Machine pad = quic_test::joining("devices-pad", dv::MachineKind::IPad, main);
    dv::World &w = *main.world, &pw = *pad.world;
    dv::board::Library library(w), pad_library(pw);
    library.open();
    pad_library.open();
    dv::wires::Wires wires(w, *main.network), pad_wires(pw, *pad.network);
    dv::device::Devices devices(w, library.picking());
    quic_test::Forest forest{main, {&pad}};
    const Id ipad = quic_test::join(forest, pad);
    std::vector<Input> heard;
    pw.on<Input>([&](dv::World&, Id, const Input& in) { heard.push_back(in); });

    const Id theirs = w.create(dv::machines::board_of(w, ipad));
    w.set(theirs, dv::SendTo<Input>{ipad});
    REQUIRE(forest.until([&] { return pw.has<dv::SendTo<Input>>(theirs); }));
    devices_test::Plugged controller("DaVinci pad", dv::hid::gamepad({.buttons = 12}));
    controller.file();
    const Id part = w.create(dv::kMainMachine);
    w.set(part, controller.hardware());
    w.set(part, dv::InputBinding{theirs, dv::InputBindingTarget::Element});
    REQUIRE(forest.until([&] {
        const auto* state = w.get<dv::device::HardwareState>(part);
        return state && state->plugged_in;
    }));

    controller.now({{devices_test::button(5), 1}});
    controller.now({});
    REQUIRE(forest.until([&] { return heard.size() >= 2; }));
    forest.run(100);
    REQUIRE(heard.size() == 2);
    for (const Input& in : heard) {
        CHECK(in.target == theirs);
        CHECK(in.source == part);
        CHECK(in.code == devices_test::button(5));
    }
    CHECK((heard[0].phase == Phase::Down && heard[1].phase == Phase::Up));
    CHECK(heard[0].time_ns < heard[1].time_ns);
}
