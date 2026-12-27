#include <doctest/doctest.h>

#include <cstring>
#include <string>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/payloads.hpp"
#include "test_world.hpp"

using namespace dv;

namespace {

// The plain gamepad the node's pads have used (node/src/process/pad.cpp), written by hand.
const std::vector<uint8_t> kPlainGamepad = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x10,
    0x81, 0x02, 0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14, 0x75, 0x04, 0x95,
    0x01, 0x81, 0x42, 0x45, 0x00, 0x65, 0x00, 0x75, 0x04, 0x95, 0x01, 0x81, 0x03, 0x09, 0x30, 0x09, 0x31, 0x09, 0x33, 0x09,
    0x34, 0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x04, 0x81, 0x02, 0x09, 0x32, 0x09, 0x35, 0x15, 0x00, 0x26,
    0xFF, 0x00, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02, 0xC0,
};

uint32_t button(uint16_t n) { return hid::usage(hid::kButtonPage, n); }
uint32_t desktop(uint16_t id) { return hid::usage(hid::kGenericDesktop, id); }

std::vector<hid::Field> fields_of(const std::vector<uint8_t>& descriptor) {
    std::vector<hid::Field> f;
    REQUIRE(hid::read(descriptor, f));
    return f;
}

} // namespace

TEST_CASE("hid: the gamepad builder writes the node's plain gamepad byte for byte") {
    CHECK(hid::gamepad({.buttons = 16, .hat = true, .sticks = 2, .triggers = 2}) == kPlainGamepad);
}

TEST_CASE("hid: reading a descriptor places each field in its report") {
    std::vector<hid::Field> f = fields_of(kPlainGamepad);
    REQUIRE(f.size() == 5);
    CHECK(f[0].application == hid::usage(hid::kGenericDesktop, hid::kGamePad));
    CHECK((f[0].offset == 0 && f[0].size == 1 && f[0].count == 16 && f[0].usages.size() == 16));
    CHECK((f[0].usages.front() == button(1) && f[0].usages.back() == button(16)));
    CHECK((f[1].offset == 16 && f[1].size == 4 && (f[1].flags & hid::kNullState) && f[1].logical_max == 7));
    CHECK((f[2].offset == 20 && (f[2].flags & hid::kConstant) && f[2].usages.empty()));
    CHECK((f[3].offset == 24 && f[3].size == 16 && f[3].count == 4 && f[3].logical_min == -32768 && f[3].logical_max == 32767));
    CHECK(f[3].usages == std::vector<uint32_t>{desktop(hid::kX), desktop(hid::kY), desktop(hid::kRx), desktop(hid::kRy)});
    CHECK((f[4].offset == 88 && f[4].size == 8 && f[4].logical_min == 0 && f[4].logical_max == 255));
    CHECK(hid::report_bytes(f, hid::Field::Kind::Input, 0) == 13);
}

TEST_CASE("hid: packing values gives the report the node's plain gamepad sends") {
    std::vector<hid::Field> f = fields_of(kPlainGamepad);
    std::vector<hid::Value> pressed = {{button(1), 1},          {button(16), 1},          {desktop(hid::kHatSwitch), 2},
                                       {desktop(hid::kX), -32768}, {desktop(hid::kY), 32767}, {desktop(hid::kRy), -1},
                                       {desktop(hid::kZ), 255}};
    CHECK(hid::pack(f, 0, pressed) == std::vector<uint8_t>{0x01, 0x80, 0x02, 0x00, 0x80, 0xFF, 0x7F, 0, 0, 0xFF, 0xFF, 0xFF, 0});
    // At rest the hat sends its null value, as the node's pad sends kHatCentred.
    CHECK(hid::pack(f, 0, {}) == std::vector<uint8_t>{0, 0, 0x08, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    std::vector<hid::Value> out_of_range = {{desktop(hid::kX), 40000}, {desktop(hid::kHatSwitch), 9}};
    std::vector<uint8_t> clamped = hid::pack(f, 0, out_of_range);
    CHECK((clamped[2] == 0x08 && clamped[3] == 0xFF && clamped[4] == 0x7F));
}

TEST_CASE("hid: a smaller gamepad pads its buttons to a byte and returns to the desktop page for its sticks") {
    std::vector<uint8_t> d = hid::gamepad({.buttons = 12, .sticks = 2});
    std::vector<hid::Field> f = fields_of(d);
    REQUIRE(f.size() == 3);
    CHECK(f[0].application == hid::usage(hid::kGenericDesktop, hid::kGamePad));
    CHECK((f[0].count == 12 && f[1].offset == 12 && f[1].count == 4 && (f[1].flags & hid::kConstant)));
    CHECK((f[2].offset == 16 && f[2].usages.front() == desktop(hid::kX)));
    std::vector<hid::Value> pressed = {{button(12), 1}};
    CHECK(hid::pack(f, 0, pressed) == std::vector<uint8_t>{0, 0x08, 0, 0, 0, 0, 0, 0, 0, 0});
}

TEST_CASE("hid: shapes past the maxima, and malformed descriptors, are refused") {
    CHECK(hid::gamepad({.sticks = 3}).empty());
    CHECK(hid::gamepad({}).empty());
    std::vector<hid::Field> f;
    CHECK_FALSE(hid::read(std::vector<uint8_t>{0x05}, f));
    CHECK_FALSE(hid::read(std::vector<uint8_t>{0xA1, 0x01}, f));
    CHECK_FALSE(hid::read(std::vector<uint8_t>{0xC0}, f));
    CHECK_FALSE(hid::read(std::vector<uint8_t>{0x29, 0x10}, f));
    CHECK_FALSE(hid::read(std::vector<uint8_t>{0x85, 0x00}, f));
    CHECK_FALSE(hid::read(std::vector<uint8_t>(hid::kMaxDescriptorBytes + 1, 0), f));
}

TEST_CASE("hid: report ids number their own reports, and array fields list the controls held") {
    hid::Builder b;
    b.usage_page(hid::kGenericDesktop).usage(hid::kGamePad).collection(hid::kApplication);
    b.report_id(3).usage_page(hid::kButtonPage).usage_min(1).usage_max(8).logical_min(1).logical_max(8);
    b.report_size(8).report_count(2).input(0);
    b.report_id(4).usage_page(hid::kGenericDesktop).usage(hid::kX).logical_min(-127).logical_max(127);
    b.report_size(8).report_count(1).input(hid::kVariable);
    b.end_collection();
    std::vector<hid::Field> f = fields_of(b.bytes());
    REQUIRE(f.size() == 2);
    CHECK((f[0].report_id == 3 && f[1].report_id == 4 && f[1].offset == 0));
    std::vector<hid::Value> held = {{button(5), 1}, {button(2), 1}};
    CHECK(hid::pack(f, 3, held) == std::vector<uint8_t>{3, 5, 2});
    CHECK(hid::pack(f, 3, {}) == std::vector<uint8_t>{3, 0, 0});
    std::vector<hid::Value> left = {{desktop(hid::kX), -2}};
    CHECK(hid::pack(f, 4, left) == std::vector<uint8_t>{4, 0xFE});
}

TEST_CASE("input devices: a key or axis event names a control and the value it takes") {
    input::Input in;
    in.kind = input::Kind::Key;
    in.code = button(3);
    in.phase = input::Phase::Down;
    const auto pressed = input::control_of(in);
    REQUIRE(pressed);
    CHECK((pressed->usage == button(3) && pressed->value == 1));
    in.phase = input::Phase::Up;
    CHECK(input::control_of(in)->value == 0);
    in.kind = input::Kind::Axis;
    in.code = desktop(hid::kX);
    in.delta.x = -32768;
    CHECK((input::control_of(in)->usage == desktop(hid::kX) && input::control_of(in)->value == -32768));
    in.kind = input::Kind::Scroll;
    CHECK_FALSE(input::control_of(in));
}

TEST_CASE("input devices: an entity carries its descriptor as a payload, and a malformed descriptor makes none") {
    auto w = test_world(0);
    board::Library lib(*w);
    Id root = lib.open();
    std::vector<uint8_t> pad = hid::gamepad({.buttons = 12, .sticks = 2});
    Id dev = input::create_device(*w, root, "Player 2", 0x1209, 0x0001, pad);
    REQUIRE(w->alive(dev));
    CHECK(w->parent(dev) == root);
    const input::HidDescription* d = w->get<input::HidDescription>(dev);
    REQUIRE(d);
    CHECK(w->has<input::InputDevice>(dev));
    CHECK((d->vendor == 0x1209 && d->product == 0x0001 && std::string(d->name) == "Player 2"));
    const std::vector<std::byte>* bytes = w->payloads().get(d->descriptor);
    REQUIRE(bytes);
    CHECK((bytes->size() == pad.size() && std::memcmp(bytes->data(), pad.data(), pad.size()) == 0));
    const uint8_t unbalanced[] = {0xA1, 0x01};
    CHECK_FALSE(bool(input::create_device(*w, root, "broken", 1, 1, unbalanced)));
}
