// A real controller on this machine plays a program through the program's virtual one.
#include <doctest/doctest.h>

#include <span>
#include <string>
#include <vector>

#include "davinci/lib/input_device.hpp"
#include "davinci/payloads.hpp"
#include "device_board.hpp"
#include "process/board_rig.hpp"

using namespace devices_test;
using process::Doing;
using process::LaunchSpec;
using process::Wanted;

TEST_CASE("programs: a controller bound to a program's virtual controller plays it, and the virtual one isn't listed as plugged in") {
    if (!has_uhid()) return;
    process::test::BoardRig b(main_world());
    device::Devices devices(*b.world, b.library.picking());
    Plugged controller("DaVinci real pad", hid::gamepad({.buttons = 12, .hat = true, .sticks = 2, .triggers = 2}));
    controller.file();
    const Id part = b.world->create(kMainMachine);
    b.world->set(part, controller.hardware());
    REQUIRE(b.until([&] { return b.world->has<input::HidDescription>(part); }));

    LaunchSpec spec;
    spec.argv = {DV_PAD_PROBE, "press"};
    spec.log = b.dir.path + "/press.log";
    spec.env = {"ASAN_OPTIONS=detect_leaks=0"};
    const Id program = b.program(spec, Wanted::Stopped);
    const auto* descriptor = b.world->payloads().get(b.world->get<input::HidDescription>(part)->descriptor);
    REQUIRE(descriptor);
    const Id game_pad = input::create_device(*b.world, program, "DaVinci game pad", kVendor, 0x0003,
                                             {reinterpret_cast<const uint8_t*>(descriptor->data()), descriptor->size()});
    REQUIRE(game_pad);
    b.world->set(part, InputBinding{game_pad, InputBindingTarget::Element});
    b.want(program, Wanted::Running);

    const auto says = [&](const char* line) { return process::test::slurp(spec.log).find(line) != std::string::npos; };
    REQUIRE_MESSAGE(b.until([&] { return says("ready\n"); }), process::test::slurp(spec.log));
    CHECK(listed("DaVinci real pad"));
    CHECK_FALSE(listed("DaVinci game pad"));
    controller.now({{button(1), 1}});
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK_MESSAGE(says("pressed\n"), process::test::slurp(spec.log));
}
