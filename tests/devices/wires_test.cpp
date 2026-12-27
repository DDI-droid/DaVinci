// Input of devices plugged into the main node, bound to entities of an iPad's tree, between two worlds on real QUIC.
#include <doctest/doctest.h>

#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/machines.hpp"
#include "devices/devices.hpp"
#include "plugged.hpp"
#include "quic/wires_rig.hpp"

using devices_test::button;
using devices_test::desktop;
using dv::Id;
using dv::input::Input;
using dv::input::Kind;
using dv::input::Phase;
using quic_test::Said;

namespace {

constexpr uint32_t kX = desktop(dv::hid::kX), kY = desktop(dv::hid::kY), kRx = desktop(dv::hid::kRx), kRy = desktop(dv::hid::kRy);
constexpr uint32_t kHat = desktop(dv::hid::kHatSwitch);
// Stands for an event of another type among the input.
constexpr uint32_t kSaid = 1;

// What one event was, and on which entity.
struct Heard {
    Id on;
    uint32_t code = 0;
    float at = 0;
};

// The main node with its devices and an iPad, and what is heard on the iPad, in order.
struct Wired {
    quic_test::Rig rig;
    dv::World& w = rig.w();
    dv::device::Devices devices{w, rig.main.library.picking()};
    std::vector<Heard> heard;
    std::vector<Input> inputs;

    Wired() {
        rig.pw().on<Input>([this](dv::World&, Id id, const Input& in) {
            heard.push_back({id, in.code, in.delta.x});
            inputs.push_back(in);
        });
        rig.pw().on<Said>([this](dv::World&, Id id, const Said& said) { heard.push_back({id, kSaid, float(said.number)}); });
    }
    // An entity of the iPad's tree whose input goes there.
    Id wired() { return rig.wired<Input>(rig.pad_machine); }
    void raise(Id on, Id source, Kind kind, Phase phase, uint32_t code, float at) {
        Input in;
        in.kind = kind;
        in.phase = phase;
        in.code = code;
        in.source = source;
        in.delta.x = at;
        w.emit(on, in);
    }
    void move(Id on, Id source, uint32_t axis, int at) { raise(on, source, Kind::Axis, Phase::Move, axis, float(at)); }
    // Waits for all of these, and then whether one too many comes.
    void hears(const std::vector<Heard>& expected) {
        rig.settled([&] { return heard.size() >= expected.size(); });
        REQUIRE(heard.size() == expected.size());
        for (size_t i = 0; i < expected.size(); ++i) {
            CHECK(heard[i].on == expected[i].on);
            CHECK(heard[i].code == expected[i].code);
            CHECK(heard[i].at == expected[i].at);
        }
    }
};

} // namespace

TEST_CASE("wire: a controller bound to an entity of an iPad's tree is heard there once, over the entity's wire") {
    if (!devices_test::has_uhid()) return;
    Wired r;
    const Id ship = r.wired(), part = r.w.create(dv::kMainMachine);
    devices_test::Plugged controller("DaVinci pad", dv::hid::gamepad({.buttons = 12}));
    controller.file();
    r.w.set(part, controller.hardware());
    r.w.set(part, dv::InputBinding{ship, dv::InputBindingTarget::Element});
    REQUIRE(r.rig.forest.until([&] {
        const auto* state = r.w.get<dv::device::HardwareState>(part);
        return state && state->plugged_in;
    }));

    controller.now({{button(5), 1}});
    controller.now({});
    r.hears({{ship, button(5)}, {ship, button(5)}});
    for (const Input& in : r.inputs) {
        CHECK(in.target == ship);
        CHECK(in.source == part);
    }
    CHECK((r.inputs[0].phase == Phase::Down && r.inputs[1].phase == Phase::Up));
    CHECK(r.inputs[0].time_ns < r.inputs[1].time_ns);
}

TEST_CASE("wire: both sticks' positions that wait to be sent become one an axis, and every press arrives in its place, a D-pad's too") {
    Wired r;
    const Id ship = r.wired(), pad = r.w.create(dv::kMainMachine);
    std::vector<Heard> expected;
    const auto move_sticks = [&](int from, int to) {
        for (int at = from; at <= to; ++at)
            for (uint32_t axis : {kX, kY, kRx, kRy}) r.move(ship, pad, axis, at);
        for (uint32_t axis : {kX, kY, kRx, kRy}) expected.push_back({ship, axis, float(to)});
    };
    const auto press = [&](Kind kind, Phase phase, uint32_t code, float at) {
        r.raise(ship, pad, kind, phase, code, at);
        expected.push_back({ship, code, at});
    };
    move_sticks(1, 20);
    press(Kind::Key, Phase::Down, button(1), 0);
    move_sticks(21, 40);
    press(Kind::Key, Phase::Up, button(1), 0);
    for (int direction : {0, 8, 2, 8}) press(Kind::Axis, Phase::Move, kHat, float(direction));
    move_sticks(41, 60);
    r.hears(expected);
}

TEST_CASE("wire: two pads' sticks that move at once become one position an axis each, and neither passes a press on the other") {
    Wired r;
    struct Player {
        Id ship, pad;
    };
    const Player one{r.wired(), r.w.create(dv::kMainMachine)}, two{r.wired(), r.w.create(dv::kMainMachine)};
    std::vector<Heard> expected;
    const auto both_move = [&](int from, int to) {
        for (int at = from; at <= to; ++at)
            for (const Player& player : {one, two})
                for (uint32_t axis : {kX, kY}) r.move(player.ship, player.pad, axis, at);
        for (const Player& player : {one, two})
            for (uint32_t axis : {kX, kY}) expected.push_back({player.ship, axis, float(to)});
    };
    both_move(1, 20);
    r.raise(two.ship, two.pad, Kind::Key, Phase::Down, button(1), 0);
    expected.push_back({two.ship, button(1)});
    both_move(21, 40);
    r.hears(expected);
}

TEST_CASE("wire: a stick's positions don't pass an event of another type, nor the words that go before it") {
    Wired r;
    const Id ship = r.wired(), pad = r.w.create(dv::kMainMachine);
    r.w.set(ship, dv::SendTo<Said>{r.rig.pad_machine});
    REQUIRE(r.rig.forest.until([&] { return r.rig.pw().has<dv::SendTo<Said>>(ship); }));
    const quic_test::Bytes words(1000, std::byte{7});
    r.move(ship, pad, kX, 1);
    r.move(ship, pad, kX, 2);
    r.w.emit(ship, Said{3, r.w.payloads().put(words.data(), words.size())});
    r.move(ship, pad, kX, 4);
    r.move(ship, pad, kX, 5);
    r.hears({{ship, kX, 2}, {ship, kSaid, 3}, {ship, kX, 5}});
    CHECK((r.rig.pad.words == std::vector<quic_test::Bytes>{words}));
}
