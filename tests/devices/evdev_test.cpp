// What Linux tells a reader that falls behind.
#include <doctest/doctest.h>

#include <map>
#include <string>
#include <vector>

#include "davinci/hid.hpp"
#include "devices/evdev.hpp"
#include "plugged.hpp"

using namespace devices_test;
using namespace dv;

TEST_CASE("evdev: when the kernel had no room for all that was done, the reader ends with the keys and sticks as they are") {
    if (!has_uhid()) return;
    Plugged controller("DaVinci pad", hid::gamepad({.buttons = 12, .hat = true, .sticks = 2}));
    std::string why;
    auto device = device::Evdev::open(controller.file(), why);
    REQUIRE_MESSAGE(device, why);
    controller.now({{button(1), 1}});
    std::vector<input::Input> done;
    REQUIRE(within(kSoon, [&] { return device->read(done) && !done.empty(); }));

    constexpr int kFarMoreThanFits = 5000;
    for (int i = 0; i < kFarMoreThanFits; ++i) controller.now({{button(1), 1}, {button(2), i % 2}, {desktop(hid::kX), i % 2 ? 20000 : -20000}});
    controller.now({{button(3), 1}, {desktop(hid::kY), 15000}, {desktop(hid::kHatSwitch), 6}});
    std::map<uint32_t, float> now;
    const auto read_all = [&] {
        REQUIRE(device->read(done));
        for (const input::Input& in : done) now[in.code] = in.kind == input::Kind::Key ? float(in.phase == input::Phase::Down) : in.delta.x;
        done.clear();
        return now[button(3)] == 1;
    };
    REQUIRE(within(kSoon, read_all));
    const std::map<uint32_t, float> expected = {{button(1), 0}, {button(2), 0}, {button(3), 1}, {desktop(hid::kX), 0}, {desktop(hid::kY), 15000},
                                                {desktop(hid::kHatSwitch), 6}};
    CHECK(now == expected);
}
