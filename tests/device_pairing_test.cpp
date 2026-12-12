#include <doctest/doctest.h>

#include <array>
#include <memory>
#include <span>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/device.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

struct PairRig {
    std::unique_ptr<World> node = test_world(kNodeDevice, size_t(1) << 30);
    std::unique_ptr<World> ipad = test_world(kNodeDevice, size_t(1) << 30);
    sync::Timing timing{60, 2, 2};
    std::unique_ptr<sync::Server> server;
    std::unique_ptr<sync::Client> client;

    PairRig() {
        register_framework(*node);
        input::register_device_types(*node);
        register_framework(*ipad);
        input::register_device_types(*ipad);
        server = std::make_unique<sync::Server>(*node, 42, timing);
        client = std::make_unique<sync::Client>(*ipad, 3000, timing);
        connect();
        run(6);
    }

    void connect() {
        auto [node_link, ipad_link] = sync::loop_pair();
        server->attach(std::move(node_link));
        client->connect(std::move(ipad_link));
    }

    void run(int steps) {
        for (int i = 0; i < steps; ++i) {
            node->step();
            ipad->step();
        }
    }
};

Id find_ipad_device(World& w, uint64_t id) {
    Id found;
    w.query<const IPad>().each([&](Id element, const IPad& ipad) {
        if (ipad.id == id) found = element;
    });
    return found;
}

Id child_screen(World& w, Id device) {
    Id found;
    w.query<const Screen>().each([&](Id part, const Screen&) {
        if (w.parent(part) == device) found = part;
    });
    return found;
}

std::vector<uint8_t> controller_descriptor() {
    hid::Builder b;
    b.usage_page(hid::kGenericDesktop).usage(hid::kGamePad).collection(hid::kApplication);
    b.usage_page(hid::kButtonPage).usage(1).logical_min(0).logical_max(1);
    b.report_size(1).report_count(1).input(hid::kVariable);
    b.usage_page(hid::kGenericDesktop).usage(hid::kX).logical_min(-127).logical_max(127);
    b.report_size(8).report_count(1).output(hid::kVariable);
    b.end_collection();
    return b.bytes();
}

} // namespace

TEST_CASE("pairing: the node creates an iPad device with parts and a linked viewer") {
    PairRig rig;
    REQUIRE(rig.client->joined());

    uint16_t number = rig.client->device();
    Id device = find_ipad_device(*rig.node, 3000);
    REQUIRE(device);
    const Connection* connection = rig.node->get<Connection>(device);
    REQUIRE(connection);
    CHECK((connection->device == number && connection->connected));
    REQUIRE(rig.node->get<sync::Paired>(device));

    Id viewer = rig.server->viewer_of(number);
    REQUIRE(viewer);
    CHECK(viewer == rig.client->viewer());
    CHECK(rig.node->parent(viewer) == device);
    CHECK(authority_of(*rig.node, device).device == kNodeDevice);
    CHECK(authority_of(*rig.node, viewer).device == number);
    const ViewState* view_state = rig.node->get<ViewState>(viewer);
    REQUIRE(view_state);
    const Viewer* old_view = rig.node->get<Viewer>(viewer);
    REQUIRE(old_view);
    CHECK(view_state->camera.x == old_view->camera.x);
    CHECK(view_state->zoom == old_view->zoom);

    Id screen = child_screen(*rig.node, device);
    REQUIRE(screen);
    CHECK(rig.node->parent(screen) == device);
    CHECK(rig.node->has<OutputPort>(screen));
    const Screen* initial_screen = rig.node->get<Screen>(screen);
    REQUIRE(initial_screen);
    CHECK(initial_screen->size.x == old_view->screen.x);
    CHECK(initial_screen->size.y == old_view->screen.y);
    CHECK(initial_screen->scale == old_view->scale);
    const ScreenView* link = rig.node->get<ScreenView>(screen);
    REQUIRE(link);
    CHECK(link->view == viewer);

    int finger_count = 0, pencil_count = 0;
    Id finger, pencil;
    for (Id part : rig.node->kids(device)) {
        const InputCategory* category = rig.node->get<InputCategory>(part);
        if (!category) continue;
        CHECK(rig.node->parent(part) == device);
        CHECK(rig.node->has<InputSource>(part));
        CHECK(rig.node->get<input::HidDescription>(part) == nullptr);
        if (category->category == input::Source::Finger) {
            ++finger_count;
            finger = part;
        }
        if (category->category == input::Source::Pencil) {
            ++pencil_count;
            pencil = part;
        }
    }
    REQUIRE(finger);
    REQUIRE(pencil);
    CHECK((finger_count == 1 && pencil_count == 1));
    CHECK(rig.ipad->alive(device));
    CHECK(rig.ipad->alive(screen));
    const Connection* ipad_connection = rig.ipad->get<Connection>(device);
    REQUIRE(ipad_connection);
    CHECK(ipad_connection->connected);
    const ScreenView* ipad_link = rig.ipad->get<ScreenView>(screen);
    REQUIRE(ipad_link);
    CHECK(ipad_link->view == viewer);
    const InputCategory* ipad_finger = rig.ipad->get<InputCategory>(finger);
    REQUIRE(ipad_finger);
    CHECK(ipad_finger->category == input::Source::Finger);
    const InputCategory* ipad_pencil = rig.ipad->get<InputCategory>(pencil);
    REQUIRE(ipad_pencil);
    CHECK(ipad_pencil->category == input::Source::Pencil);

    const Viewer* client_view = rig.ipad->get<Viewer>(viewer);
    REQUIRE(client_view);
    Viewer updated = *client_view;
    updated.camera = {14, -8, 0};
    updated.zoom = 2.5f;
    updated.screen = {1600, 900};
    updated.scale = 2;
    rig.ipad->set(viewer, updated);
    rig.run(6);
    const Viewer* node_view = rig.node->get<Viewer>(viewer);
    REQUIRE(node_view);
    CHECK(node_view->camera.x == 14);

    const Connection* before_disconnect = rig.node->get<Connection>(device);
    REQUIRE(before_disconnect);
    uint64_t last_seen = before_disconnect->last_seen_step;
    rig.client->capabilities = 0x25;
    rig.client->disconnect();
    rig.run(2);
    connection = rig.node->get<Connection>(device);
    REQUIRE(connection);
    CHECK(connection->connected == 0);
    CHECK(connection->last_seen_step >= last_seen);

    rig.connect();
    rig.run(8);
    REQUIRE(rig.client->joined());
    CHECK(rig.client->device() == number);
    CHECK(rig.server->viewer_of(number) == viewer);
    CHECK(find_ipad_device(*rig.node, 3000) == device);
    connection = rig.node->get<Connection>(device);
    REQUIRE(connection);
    CHECK(connection->connected == 1);
    CHECK(rig.node->kids(device).size() == 4);
    Id reconnected_finger, reconnected_pencil;
    for (Id part : rig.node->kids(device)) {
        const InputCategory* category = rig.node->get<InputCategory>(part);
        if (!category) continue;
        if (category->category == input::Source::Finger) reconnected_finger = part;
        if (category->category == input::Source::Pencil) reconnected_pencil = part;
    }
    CHECK(reconnected_finger == finger);
    CHECK(reconnected_pencil == pencil);
    link = rig.node->get<ScreenView>(screen);
    REQUIRE(link);
    CHECK(link->view == viewer);
    const GpuFeatures* features = rig.node->get<GpuFeatures>(device);
    REQUIRE(features);
    CHECK(features->features == 0x25);
    const Viewer* reconnected_view = rig.node->get<Viewer>(viewer);
    REQUIRE(reconnected_view);
    CHECK(reconnected_view->camera.x == 14);
    const ViewState* reconnected_state = rig.node->get<ViewState>(viewer);
    REQUIRE(reconnected_state);
    CHECK(reconnected_state->camera.x == 14);
    CHECK(reconnected_state->zoom == doctest::Approx(2.5));
    const Screen* reconnected_screen = rig.node->get<Screen>(screen);
    REQUIRE(reconnected_screen);
    CHECK(reconnected_screen->size.x == 1600);
    CHECK(reconnected_screen->size.y == 900);
    CHECK(reconnected_screen->scale == 2);
}

TEST_CASE("device registration: agent code creates monitor and controller devices with their parts") {
    auto w = test_world(kNodeDevice, size_t(1) << 30);
    board::Library library(*w);
    library.open();
    Id view = w->create();
    w->set(view, ViewState{});

    Screen screen;
    screen.size = {1920, 1080};
    screen.scale = 1;
    device::Part monitor_part;
    monitor_part.screen = screen;
    monitor_part.view = view;
    std::array<device::Part, 1> monitor_parts{monitor_part};
    device::Registration monitor = device::register_device(*w, std::span<const device::Part>(monitor_parts));
    REQUIRE(monitor.device);
    REQUIRE(monitor.parts.size() == 1);
    CHECK(!w->has<IPad>(monitor.device));
    const Connection* monitor_connection = w->get<Connection>(monitor.device);
    REQUIRE(monitor_connection);
    CHECK((monitor_connection->device == kNodeDevice && monitor_connection->connected));
    Id monitor_screen = monitor.parts.front();
    CHECK(w->parent(monitor_screen) == monitor.device);
    CHECK(w->has<OutputPort>(monitor_screen));
    const ScreenView* monitor_view = w->get<ScreenView>(monitor_screen);
    REQUIRE(monitor_view);
    CHECK(monitor_view->view == view);
    const Screen* registered_screen = w->get<Screen>(monitor_screen);
    REQUIRE(registered_screen);
    CHECK(registered_screen->size.x == 1920);

    std::vector<uint8_t> descriptor = controller_descriptor();
    device::Part controller_part;
    controller_part.source = input::Source::Gamepad;
    controller_part.hid = device::HidDescriptor{"Node controller", 0x1209, 0x0001,
                                                std::span<const uint8_t>(descriptor.data(), descriptor.size()), 2};
    std::array<device::Part, 1> controller_parts{controller_part};
    device::Registration controller = device::register_device(*w, std::span<const device::Part>(controller_parts));
    REQUIRE(controller.device);
    REQUIRE(controller.parts.size() == 1);
    CHECK(!w->has<IPad>(controller.device));
    Id gamepad = controller.parts.front();
    CHECK(w->parent(gamepad) == controller.device);
    REQUIRE(w->has<InputSource>(gamepad));
    const InputCategory* category = w->get<InputCategory>(gamepad);
    REQUIRE(category);
    CHECK(category->category == input::Source::Gamepad);
    CHECK(w->has<OutputPort>(gamepad));
    CHECK_FALSE(w->has<input::InputDevice>(gamepad));
    const input::HidDescription* hid_description = w->get<input::HidDescription>(gamepad);
    REQUIRE(hid_description);
    CHECK((hid_description->vendor == 0x1209 && hid_description->product == 0x0001));
    const std::vector<std::byte>* bytes = w->payloads().get(hid_description->descriptor);
    REQUIRE(bytes);
    REQUIRE(bytes->size() == descriptor.size());

    std::vector<uint8_t> input_descriptor = hid::gamepad({.buttons = 4});
    device::Part input_only;
    input_only.source = input::Source::Gamepad;
    input_only.hid = device::HidDescriptor{"Input only", 1, 2,
                                           std::span<const uint8_t>(input_descriptor.data(), input_descriptor.size()), 0};
    std::array<device::Part, 1> input_only_parts{input_only};
    device::Registration input_only_device = device::register_device(*w, std::span<const device::Part>(input_only_parts));
    REQUIRE(input_only_device.device);
    CHECK_FALSE(w->has<OutputPort>(input_only_device.parts.front()));

    std::vector<uint8_t> malformed = {0xA1, 0x01};
    device::Part invalid;
    invalid.source = input::Source::Gamepad;
    invalid.hid = device::HidDescriptor{"Broken", 1, 2, std::span<const uint8_t>(malformed.data(), malformed.size()), 0};
    std::array<device::Part, 1> invalid_parts{invalid};
    CHECK_FALSE(device::register_device(*w, std::span<const device::Part>(invalid_parts)).device);
}
