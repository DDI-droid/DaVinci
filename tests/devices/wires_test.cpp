// A device plugged into the main node whose input is bound to an entity of an iPad's tree, between two worlds on real QUIC.
#include <doctest/doctest.h>

#include <utility>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/wires.hpp"
#include "devices/devices.hpp"
#include "plugged.hpp"
#include "quic/forest.hpp"

using dv::Id;
using dv::input::Input;
using dv::input::Kind;
using dv::input::Phase;

namespace {

// The main node and an iPad, and what is heard there of the input raised on an entity of the iPad's tree.
struct Wired {
    quic_test::Machine main = quic_test::main_node("devices-main");
    quic_test::Machine pad = quic_test::joining("devices-pad", dv::MachineKind::IPad, main);
    dv::World &w = *main.world, &pw = *pad.world;
    dv::board::Library library{w}, pad_library{pw};
    Id root = library.open(), pad_root = pad_library.open();
    dv::wires::Wires wires{w, *main.network}, pad_wires{pw, *pad.network};
    dv::device::Devices devices{w, library.picking()};
    quic_test::Forest forest{main, {&pad}};
    Id ipad = quic_test::join(forest, pad);
    Id theirs = w.create(dv::machines::board_of(w, ipad));
    std::vector<Input> heard;

    Wired() {
        pw.on<Input>([this](dv::World&, Id, const Input& in) { heard.push_back(in); });
        w.set(theirs, dv::SendTo<Input>{ipad});
        REQUIRE(forest.until([&] { return pw.has<dv::SendTo<Input>>(theirs); }));
    }
    // Waits for that many, and then whether one too many comes.
    void hears(size_t count) {
        REQUIRE(forest.until([&] { return heard.size() >= count; }));
        forest.run(100);
        REQUIRE(heard.size() == count);
    }
};

} // namespace

TEST_CASE("wire: a controller bound to an entity of an iPad's tree is heard there once, over the entity's wire") {
    if (!devices_test::has_uhid()) return;
    Wired r;
    devices_test::Plugged controller("DaVinci pad", dv::hid::gamepad({.buttons = 12}));
    controller.file();
    const Id part = r.w.create(dv::kMainMachine);
    r.w.set(part, controller.hardware());
    r.w.set(part, dv::InputBinding{r.theirs, dv::InputBindingTarget::Element});
    REQUIRE(r.forest.until([&] {
        const auto* state = r.w.get<dv::device::HardwareState>(part);
        return state && state->plugged_in;
    }));

    controller.now({{devices_test::button(5), 1}});
    controller.now({});
    r.hears(2);
    for (const Input& in : r.heard) {
        CHECK(in.target == r.theirs);
        CHECK(in.source == part);
        CHECK(in.code == devices_test::button(5));
    }
    CHECK((r.heard[0].phase == Phase::Down && r.heard[1].phase == Phase::Up));
    CHECK(r.heard[0].time_ns < r.heard[1].time_ns);
}

TEST_CASE("wire: both sticks' positions that wait to be sent become one an axis, and every press arrives in its place, a D-pad's too") {
    Wired r;
    constexpr uint32_t kSticks[] = {devices_test::desktop(dv::hid::kX), devices_test::desktop(dv::hid::kY), devices_test::desktop(dv::hid::kRx),
                                    devices_test::desktop(dv::hid::kRy)};
    constexpr uint32_t kHat = devices_test::desktop(dv::hid::kHatSwitch), kButton = devices_test::button(1);
    std::vector<std::pair<uint32_t, float>> expected;
    const auto raise = [&](Kind kind, Phase phase, uint32_t code, float at) {
        Input in;
        in.kind = kind;
        in.phase = phase;
        in.code = code;
        in.delta.x = at;
        r.w.emit(r.theirs, in);
    };
    const auto move_sticks = [&](int from, int to) {
        for (int at = from; at <= to; ++at)
            for (uint32_t stick : kSticks) raise(Kind::Axis, Phase::Move, stick, float(at));
        for (uint32_t stick : kSticks) expected.push_back({stick, float(to)});
    };
    const auto press = [&](Kind kind, Phase phase, uint32_t code, float at) {
        raise(kind, phase, code, at);
        expected.push_back({code, at});
    };
    move_sticks(1, 20);
    press(Kind::Key, Phase::Down, kButton, 0);
    move_sticks(21, 40);
    press(Kind::Key, Phase::Up, kButton, 0);
    for (int direction : {0, 8, 2, 8}) press(Kind::Axis, Phase::Move, kHat, float(direction));
    move_sticks(41, 60);

    r.hears(expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        CHECK(r.heard[i].code == expected[i].first);
        CHECK(r.heard[i].delta.x == expected[i].second);
    }
}
