// Agents' code compiled by davinci-clang on the davinci-node the user runs, with a real device of this machine's kernel.
#include <doctest/doctest.h>

#include <memory>
#include <string>

#include "agent/node_support.hpp"
#include "davinci/hid.hpp"
#include "plugged.hpp"

using namespace node_run;

namespace {

constexpr const char* kUsePad = R"cpp(
#include <string>
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/device.hpp"
struct Presses {
    int32_t down = 0, up = 0;
};
dv::code_process::on<dv::input::Input>("count presses", [](dv::World& w, dv::Id id, const dv::input::Input& in) {
    if (in.kind != dv::input::Kind::Key || !w.has<Presses>(id)) return;
    auto presses = w.write<Presses>(id);
    ++(in.phase == dv::input::Phase::Down ? presses->down : presses->up);
});
dv::code_process::once([](dv::World& w) {
    for (const auto& [file, hardware] : dv::device::plugged_in()) {
        if (std::string(hardware.name) != "DaVinci agent pad") continue;
        const dv::Id counter = w.create(dv::root(w)), pad = w.create(dv::kMainMachine);
        w.set(counter, Presses{});
        w.set(pad, hardware);
        w.set(pad, dv::InputBinding{counter, dv::InputBindingTarget::Element});
        dv::code_process::print("made its part");
    }
});
)cpp";

constexpr const char* kPrintState = R"cpp(
dv::code_process::once([](dv::World& w) {
    w.query<const dv::device::HardwareState>().each([](dv::Id, const dv::device::HardwareState& state) {
        dv::code_process::print(state.plugged_in && !state.why[0] ? "plugged in" : std::string("not read: ") + state.why);
    });
    w.query<const Presses>().each([](dv::Id, const Presses& presses) {
        dv::code_process::print("; down " + std::to_string(presses.down) + " up " + std::to_string(presses.up));
    });
});
)cpp";

} // namespace

TEST_CASE("node: agents' code finds a controller plugged into the machine, binds it and hears it, and goes on hearing it once the node is started again") {
    if (!devices_test::has_uhid()) return;
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    auto node = std::make_unique<Node>(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    devices_test::Plugged controller("DaVinci agent pad", dv::hid::gamepad({.buttons = 12}));
    controller.file();
    const Run made = clang(board, "", kUsePad);
    REQUIRE_MESSAGE(made.code == 0, made.output);
    CHECK_MESSAGE(made.output.find("made its part") != std::string::npos, made.output);

    std::string said;
    const auto says = [&](const std::string& what) {
        return within(kPatience, [&] {
            said = clang(board, "", kPrintState).output;
            return said.find(what) != std::string::npos;
        });
    };
    const auto press = [&](int times) {
        REQUIRE_MESSAGE(says("plugged in"), said);
        for (int i = 0; i < times; ++i) {
            controller.now({{devices_test::button(1), 1}});
            controller.now({});
        }
    };
    press(3);
    CHECK_MESSAGE(says("down 3 up 3"), said);
    MESSAGE("agents' code says: " << said);

    node->stop();
    node = std::make_unique<Node>(board, log);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    press(2);
    CHECK_MESSAGE(says("down 5 up 5"), said);
}
