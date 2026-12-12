#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

std::vector<uint8_t> hid_with_input_and_output() {
    hid::Builder b;
    b.usage_page(hid::kGenericDesktop).usage(hid::kGamePad).collection(hid::kApplication);
    b.usage_page(hid::kButtonPage).usage(1).logical_min(0).logical_max(1);
    b.report_size(1).report_count(1).input(hid::kVariable);
    b.usage_page(hid::kGenericDesktop).usage(hid::kX).logical_min(-127).logical_max(127);
    b.report_size(8).report_count(1).output(hid::kVariable);
    b.end_collection();
    return b.bytes();
}

bool has_kind(const std::vector<hid::Field>& fields, hid::Field::Kind kind) {
    return std::any_of(fields.begin(), fields.end(), [kind](const hid::Field& field) { return field.kind == kind; });
}

input::HidDescription description(World& w, const std::vector<uint8_t>& bytes) {
    input::HidDescription out;
    out.descriptor = w.payloads().put(bytes.data(), bytes.size(), w.step_number());
    out.version = 3;
    out.vendor = 0x1209;
    out.product = 0x0001;
    std::memcpy(out.name, "DaVinci pad", sizeof("DaVinci pad"));
    return out;
}

void register_device_components(World& w) {
    register_framework(w);
    input::register_device_types(w);
}

} // namespace

TEST_CASE("device component types register in the same order on node and iPad") {
    auto node = test_world(0, size_t(1) << 30);
    auto ipad = test_world(1, size_t(1) << 30);
    board::Library node_library(*node);
    board::Library ipad_library(*ipad);
    node_library.open();
    ipad_library.open();

    CHECK(node->type<IPad>() == ipad->type<IPad>());
    CHECK(node->type<InputSource>() == ipad->type<InputSource>());
    CHECK(node->type<InputCategory>() == ipad->type<InputCategory>());
    CHECK(node->type<InputBinding>() == ipad->type<InputBinding>());
    CHECK(node->type<OutputPort>() == ipad->type<OutputPort>());
    CHECK(node->type<Screen>() == ipad->type<Screen>());
    CHECK(node->type<ScreenView>() == ipad->type<ScreenView>());
    CHECK(node->type<ViewState>() == ipad->type<ViewState>());
    CHECK(node->type<GpuFeatures>() == ipad->type<GpuFeatures>());
    CHECK(node->type<input::HidDescription>() == ipad->type<input::HidDescription>());
    CHECK(node->type<input::InputDevice>() == ipad->type<input::InputDevice>());
}

TEST_CASE("device components sync screen views and bidirectional HID descriptions") {
    auto node = test_world(0, size_t(1) << 30);
    auto ipad = test_world(1, size_t(1) << 30);
    register_device_components(*node);
    register_device_components(*ipad);
    sync::Server server(*node, 42);
    sync::Client client(*ipad, 3001);
    auto [node_link, ipad_link] = sync::loop_pair();
    server.attach(std::move(node_link));
    client.connect(std::move(ipad_link));
    for (int i = 0; i < 8; ++i) {
        node->step();
        ipad->step();
    }
    REQUIRE(client.joined());

    Id ipad_device = node->create();
    node->set(ipad_device, IPad{0x12345678});
    node->set(ipad_device, GpuFeatures{0x25});
    Id view = node->create();
    Id fullscreen = node->create();
    ViewState view_state;
    view_state.camera = {12.5, -4.25, 0};
    view_state.zoom = 1.75f;
    view_state.fullscreen = fullscreen;
    node->set(view, view_state);
    Id screen = node->create(ipad_device);
    node->add<OutputPort>(screen);
    Screen screen_data;
    screen_data.size = {2048, 1536};
    screen_data.scale = 2;
    screen_data.refresh_hz = 120;
    screen_data.colour = render::kSrgb;
    node->set(screen, screen_data);
    node->set(screen, ScreenView{view});

    Id controller_device = node->create();
    Id controller = node->create(controller_device);
    node->add<InputSource>(controller);
    node->add<OutputPort>(controller);
    std::vector<uint8_t> descriptor_bytes = hid_with_input_and_output();
    node->set(controller, description(*node, descriptor_bytes));
    node->set(controller, InputCategory{input::Source::Gamepad});
    node->set(controller, InputBinding{view, InputBindingTarget::Element});
    for (int i = 0; i < 10; ++i) {
        node->step();
        ipad->step();
    }

    REQUIRE(ipad->alive(screen));
    REQUIRE(ipad->alive(view));
    REQUIRE(ipad->alive(controller));
    const IPad* local_ipad = node->get<IPad>(ipad_device);
    REQUIRE(local_ipad);
    CHECK(local_ipad->id == 0x12345678);
    CHECK(ipad->get<IPad>(ipad_device) == nullptr);
    const GpuFeatures* received_features = ipad->get<GpuFeatures>(ipad_device);
    REQUIRE(received_features);
    CHECK(received_features->features == 0x25);
    const ScreenView* received_link = ipad->get<ScreenView>(screen);
    REQUIRE(received_link);
    CHECK(received_link->view == view);
    const ViewState* received_view = ipad->get<ViewState>(view);
    REQUIRE(received_view);
    CHECK(received_view->fullscreen == fullscreen);
    const Screen* received_screen = ipad->get<Screen>(screen);
    REQUIRE(received_screen);
    CHECK(received_screen->size.x == 2048);
    CHECK(received_screen->scale == 2);
    CHECK(received_screen->refresh_hz == 120);
    CHECK(received_screen->colour.red.x == doctest::Approx(render::kSrgb.red.x));
    CHECK(ipad->has<InputSource>(controller));
    const InputCategory* received_category = ipad->get<InputCategory>(controller);
    REQUIRE(received_category);
    CHECK(received_category->category == input::Source::Gamepad);
    const InputBinding* received_binding = ipad->get<InputBinding>(controller);
    REQUIRE(received_binding);
    CHECK(received_binding->target == InputBindingTarget::Element);
    CHECK(received_binding->element == view);
    CHECK(ipad->has<OutputPort>(controller));

    const input::HidDescription* received = ipad->get<input::HidDescription>(controller);
    REQUIRE(received);
    CHECK((received->version == 3 && received->vendor == 0x1209 && received->product == 0x0001));
    CHECK(std::strcmp(received->name, "DaVinci pad") == 0);
    const std::vector<std::byte>* payload = ipad->payloads().get(received->descriptor);
    REQUIRE(payload);
    REQUIRE(payload->size() == descriptor_bytes.size());
    CHECK(std::memcmp(payload->data(), descriptor_bytes.data(), descriptor_bytes.size()) == 0);
    std::vector<hid::Field> fields;
    REQUIRE(hid::read(std::span(reinterpret_cast<const uint8_t*>(payload->data()), payload->size()), fields));
    CHECK(has_kind(fields, hid::Field::Kind::Input));
    CHECK(has_kind(fields, hid::Field::Kind::Output));
}

TEST_CASE("device components and HID output descriptors survive save and load") {
    ScratchDir dir;
    auto node = test_world(0, size_t(1) << 30);
    register_device_components(*node);
    std::vector<uint8_t> descriptor_bytes = hid_with_input_and_output();
    Id device, view, screen, controller;
    {
        save::Saver saver(*node, dir.path, 43, save::Config{2, 2, 1});
        device = node->create();
        node->set(device, IPad{0x87654321});
        node->set(device, GpuFeatures{0x13});
        view = node->create();
        Id fullscreen = node->create();
        ViewState view_state;
        view_state.camera = {-1.5, 7.25, 0};
        view_state.zoom = 2.25f;
        view_state.fullscreen = fullscreen;
        node->set(view, view_state);
        screen = node->create(device);
        node->add<OutputPort>(screen);
        Screen screen_data;
        screen_data.size = {1920, 1080};
        screen_data.scale = 1.5f;
        screen_data.refresh_hz = 60;
        screen_data.colour = render::kDisplayP3;
        node->set(screen, screen_data);
        node->set(screen, ScreenView{view});
        Id controller_device = node->create();
        controller = node->create(controller_device);
        node->add<InputSource>(controller);
        node->add<OutputPort>(controller);
        node->set(controller, description(*node, descriptor_bytes));
        node->set(controller, InputCategory{input::Source::Gamepad});
        node->set(controller, InputBinding{{}, InputBindingTarget::UnderPointer});
        node->step();
        saver.flush();
    }

    save::Loaded loaded = save::load(dir.path, [] {
        auto world = World::create(0, size_t(1) << 30);
        register_device_components(*world);
        return world;
    });
    REQUIRE(loaded.world);
    const IPad* loaded_ipad = loaded.world->get<IPad>(device);
    REQUIRE(loaded_ipad);
    CHECK(loaded_ipad->id == 0x87654321);
    const ScreenView* link = loaded.world->get<ScreenView>(screen);
    REQUIRE(link);
    CHECK(link->view == view);
    const Screen* loaded_screen = loaded.world->get<Screen>(screen);
    REQUIRE(loaded_screen);
    CHECK(loaded_screen->size.x == 1920);
    CHECK(loaded_screen->colour.green.y == doctest::Approx(render::kDisplayP3.green.y));
    const ViewState* loaded_view = loaded.world->get<ViewState>(view);
    REQUIRE(loaded_view);
    CHECK(loaded_view->zoom == doctest::Approx(2.25));
    const InputCategory* loaded_category = loaded.world->get<InputCategory>(controller);
    REQUIRE(loaded_category);
    CHECK(loaded_category->category == input::Source::Gamepad);
    const InputBinding* loaded_binding = loaded.world->get<InputBinding>(controller);
    REQUIRE(loaded_binding);
    CHECK(loaded_binding->target == InputBindingTarget::UnderPointer);
    CHECK_FALSE(loaded_binding->element);
    const input::HidDescription* loaded_description = loaded.world->get<input::HidDescription>(controller);
    REQUIRE(loaded_description);
    CHECK((loaded_description->version == 3 && loaded_description->vendor == 0x1209 && loaded_description->product == 0x0001));
    CHECK(std::strcmp(loaded_description->name, "DaVinci pad") == 0);
    std::vector<std::byte> payload;
    REQUIRE(save::payload_reader(dir.path)(loaded_description->descriptor, payload));
    REQUIRE(payload.size() == descriptor_bytes.size());
    CHECK(std::memcmp(payload.data(), descriptor_bytes.data(), descriptor_bytes.size()) == 0);
    std::vector<hid::Field> fields;
    REQUIRE(hid::read(std::span(reinterpret_cast<const uint8_t*>(payload.data()), payload.size()), fields));
    CHECK(has_kind(fields, hid::Field::Kind::Input));
    CHECK(has_kind(fields, hid::Field::Kind::Output));
}
