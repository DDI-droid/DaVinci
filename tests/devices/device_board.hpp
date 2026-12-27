#pragma once
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/input.hpp"
#include "davinci/lib/board.hpp"
#include "devices/devices.hpp"
#include "plugged.hpp"
#include "test_world.hpp"

namespace devices_test {

using namespace dv;

// Longer than a report takes to arrive, for what must not happen.
constexpr std::chrono::milliseconds kQuiet{300};

// The main node's world, with its machine's entity before the board's root as the node has it.
inline std::unique_ptr<World> main_world() {
    auto w = test_world(kNodeDevice, size_t(1) << 30);
    register_framework(*w);
    REQUIRE(w->create_with_id(kMainMachine));
    return w;
}

// A main node's board with dv.devices on it, and what its entities hear.
struct DeviceBoard {
    std::unique_ptr<World> world = main_world();
    board::Library library{*world};
    Id root = library.open();
    device::Devices devices{*world, library.picking()};
    std::vector<std::pair<Id, input::Input>> heard;

    DeviceBoard() {
        world->on<input::Input>([this](World& w, Id target, const input::Input& in) {
            CHECK(in.step == w.step_number());
            heard.push_back({target, in});
        });
    }

    // A part that is this device, as agents' code makes it, its input bound to the target if there is one.
    Id part(const device::Hardware& hardware, Id target = {}) {
        const Id id = world->create(kMainMachine);
        world->set(id, hardware);
        if (target) world->set(id, InputBinding{target, InputBindingTarget::Element});
        return id;
    }
    // The part of a device plugged in now, once it is read.
    Id reading(const Plugged& device, Id target = {}) {
        device.file();
        const Id id = part(device.hardware(), target);
        REQUIRE_MESSAGE(until([&] { return plugged_in(id); }), why(id));
        return id;
    }
    bool plugged_in(Id part) const {
        const device::HardwareState* state = world->get<device::HardwareState>(part);
        return state && state->plugged_in && !state->why[0];
    }
    std::string why(Id part) const {
        const device::HardwareState* state = world->get<device::HardwareState>(part);
        return state ? state->why : "its part says nothing of it";
    }

    template <class Done> bool until(Done&& done, std::chrono::milliseconds time = kSoon) {
        return within(time, [&] {
            world->step();
            return done();
        });
    }
    void run_for(std::chrono::milliseconds time) {
        until([] { return false; }, time);
    }
    // The next input heard, which must come.
    input::Input next() {
        REQUIRE((read_ < heard.size() || until([&] { return read_ < heard.size(); })));
        return heard[read_++].second;
    }

private:
    size_t read_ = 0;
};

} // namespace devices_test
