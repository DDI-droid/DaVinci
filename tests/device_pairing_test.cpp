#include <doctest/doctest.h>

#include <array>
#include <memory>
#include <span>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/device.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/render/world_data.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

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

TEST_CASE("devices: after a rotation a view's screen drives render and routing; a monitor showing the same view keeps its own geometry") {
    auto w = test_world(kNodeDevice, size_t(1) << 30);
    register_framework(*w);
    input::register_device_types(*w);
    Id device = w->create();
    w->set(device, IPad{3000});
    Id viewer = w->create(device);
    w->set(viewer, ViewState{});
    Id screen = w->create(device);
    w->add<OutputPort>(screen);
    Screen upright;
    upright.size = {900, 1600};
    upright.scale = 2;
    w->set(screen, upright);
    w->set(screen, ScreenView{viewer});
    w->step();

    ViewState view = *w->get<ViewState>(viewer);
    view.camera = {14, -8, 0};
    view.zoom = 2.5f;
    w->set(viewer, view);
    Screen rotated = *w->get<Screen>(screen);
    rotated.size = {1600, 900};
    w->set(screen, rotated);
    w->step();
    const ViewState* node_view = w->get<ViewState>(viewer);
    REQUIRE(node_view);
    const Screen* node_screen = input::screen_for_view(*w, viewer);
    REQUIRE(node_screen);
    CHECK(node_screen->size.x == 1600);
    CHECK(node_screen->size.y == 900);
    Vec2d rotated_centre = input::board_point(*node_view, *node_screen, {800, 450});
    CHECK(rotated_centre.x == doctest::Approx(14));
    CHECK(rotated_centre.y == doctest::Approx(-8));
    render::ViewParams rotated_render = render::view_of(*node_view, *node_screen);
    CHECK(rotated_render.screen.x == 1600);
    CHECK(rotated_render.screen.y == 900);
    CHECK(rotated_render.scale == 2);

    Screen monitor_geometry;
    monitor_geometry.size = {1920, 1080};
    monitor_geometry.scale = 1.5f;
    device::Part monitor_part;
    monitor_part.screen = monitor_geometry;
    monitor_part.view = viewer;
    std::array<device::Part, 1> monitor_parts{monitor_part};
    device::Registration monitor = device::register_device(*w, std::span<const device::Part>(monitor_parts));
    REQUIRE(monitor.device);
    REQUIRE(monitor.parts.size() == 1);
    Id monitor_screen = monitor.parts.front();
    CHECK(w->parent(monitor_screen) == monitor.device);
    const ScreenView* monitor_link = w->get<ScreenView>(monitor_screen);
    REQUIRE(monitor_link);
    CHECK(monitor_link->view == viewer);
    w->step();
    node_screen = input::screen_for_view(*w, viewer);
    REQUIRE(node_screen);
    CHECK(node_screen->size.x == 1600);
    const Screen* node_monitor_screen = w->get<Screen>(monitor_screen);
    REQUIRE(node_monitor_screen);
    Vec2d monitor_point = input::board_point(*node_view, *node_monitor_screen, {800, 450});
    CHECK(monitor_point.x == doctest::Approx(-50));
    CHECK(monitor_point.y == doctest::Approx(-44));
    render::ViewParams monitor_render = render::view_of(*node_view, *node_monitor_screen);
    CHECK(monitor_render.screen.x == 1920);
    CHECK(monitor_render.screen.y == 1080);
    CHECK(monitor_render.scale == 1.5f);
}

TEST_CASE("device registration: agent code creates monitor and controller parts") {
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
    CHECK(!w->has<Connection>(monitor.device));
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
    const InputCategory* gamepad_category = w->get<InputCategory>(gamepad);
    REQUIRE(gamepad_category);
    CHECK(gamepad_category->category == input::Source::Gamepad);
    CHECK(input::source_category(*w, gamepad) == input::Source::Gamepad);
    CHECK(w->has<OutputPort>(gamepad));
    CHECK_FALSE(w->has<input::InputDevice>(gamepad));
    const input::HidDescription* hid_description = w->get<input::HidDescription>(gamepad);
    REQUIRE(hid_description);
    CHECK((hid_description->vendor == 0x1209 && hid_description->product == 0x0001));
    const std::vector<std::byte>* bytes = w->payloads().get(hid_description->descriptor);
    REQUIRE(bytes);
    REQUIRE(bytes->size() == descriptor.size());

    CHECK_FALSE(w->has<InputBinding>(gamepad));

    std::vector<uint8_t> input_descriptor = hid::gamepad({.buttons = 4});
    device::Part input_only;
    input_only.hid = device::HidDescriptor{"Input only", 1, 2,
                                           std::span<const uint8_t>(input_descriptor.data(), input_descriptor.size()), 0};
    std::array<device::Part, 1> input_only_parts{input_only};
    device::Registration input_only_device = device::register_device(*w, std::span<const device::Part>(input_only_parts));
    REQUIRE(input_only_device.device);
    CHECK(w->has<InputSource>(input_only_device.parts.front()));
    const InputCategory* input_only_category = w->get<InputCategory>(input_only_device.parts.front());
    REQUIRE(input_only_category);
    CHECK(input_only_category->category == input::Source::Gamepad);
    CHECK_FALSE(w->has<OutputPort>(input_only_device.parts.front()));

    std::vector<uint8_t> malformed = {0xA1, 0x01};
    device::Part invalid;
    invalid.hid = device::HidDescriptor{"Broken", 1, 2, std::span<const uint8_t>(malformed.data(), malformed.size()), 0};
    std::array<device::Part, 1> invalid_parts{invalid};
    CHECK_FALSE(device::register_device(*w, std::span<const device::Part>(invalid_parts)).device);
}
