// Real devices of this machine's kernel on a main node's board.
#include <doctest/doctest.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <map>
#include <ostream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/payloads.hpp"
#include "device_board.hpp"

using namespace devices_test;
using input::Kind;
using input::Phase;

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint16_t kMouse = 0x02, kWheel = 0x38;
constexpr uint32_t kRelative = 0x04;
constexpr uint32_t kHat = desktop(hid::kHatSwitch);
constexpr int32_t kFar = 20000;

std::vector<uint8_t> pad() { return hid::gamepad({.buttons = 12, .hat = true, .sticks = 2, .triggers = 2}); }

// A pad whose sticks go from 0 to 255 and stand at 128, as many do.
std::vector<uint8_t> pad_with_unsigned_sticks() {
    hid::Builder d;
    d.usage_page(hid::kGenericDesktop).usage(hid::kGamePad).collection(hid::kApplication);
    d.usage(hid::kX).usage(hid::kY).logical_min(0).logical_max(255).report_size(8).report_count(2).input(hid::kVariable);
    d.usage_page(hid::kButtonPage).usage_min(1).usage_max(8).logical_max(1).report_size(1).report_count(8).input(hid::kVariable);
    d.end_collection();
    return d.bytes();
}

std::vector<uint8_t> every_key() {
    hid::Builder d;
    d.usage_page(hid::kGenericDesktop).usage(hid::kKeyboard).collection(hid::kApplication);
    d.usage_page(hid::kKeyboardKeypad).usage_min(0).usage_max(0xE7).logical_min(0).logical_max(1);
    d.report_size(1).report_count(0xE8).input(hid::kVariable).end_collection();
    return d.bytes();
}

std::vector<uint8_t> mouse() {
    hid::Builder d;
    d.usage_page(hid::kGenericDesktop).usage(kMouse).collection(hid::kApplication);
    d.usage_page(hid::kButtonPage).usage_min(1).usage_max(8).logical_min(0).logical_max(1);
    d.report_size(1).report_count(8).input(hid::kVariable);
    d.usage_page(hid::kGenericDesktop).usage(hid::kX).usage(hid::kY).usage(kWheel).logical_min(-127).logical_max(127);
    d.report_size(8).report_count(3).input(hid::kVariable | kRelative).end_collection();
    return d.bytes();
}

struct Event {
    Kind kind;
    Phase phase;
    uint32_t code;
    float x, y;
    bool operator==(const Event&) const = default;
};

std::ostream& operator<<(std::ostream& out, const Event& e) {
    return out << "kind " << int(e.kind) << " phase " << int(e.phase) << " code " << std::hex << e.code << std::dec << " " << e.x << " " << e.y;
}

Event down(uint32_t code) { return {Kind::Key, Phase::Down, code, 0, 0}; }
Event up(uint32_t code) { return {Kind::Key, Phase::Up, code, 0, 0}; }
Event axis(uint32_t code, float at) { return {Kind::Axis, Phase::Move, code, at, 0}; }
Event of(const input::Input& in) { return {in.kind, in.phase, in.code, in.delta.x, in.delta.y}; }

// One a line, so that a failure shows where they part.
std::string lines(const std::vector<Event>& events) {
    std::ostringstream out;
    for (const Event& e : events) out << e << "\n";
    return out.str();
}
std::string lines(const std::vector<std::pair<Id, input::Input>>& heard) {
    std::vector<Event> events;
    for (const auto& in : heard) events.push_back(of(in.second));
    return lines(events);
}

// The keys Linux has a code of their own for, but not the power key, which would turn this machine off.
bool key_to_try(uint16_t key) {
    constexpr uint16_t kNone[] = {0x32, 0x82, 0x83, 0x84, 0x86, 0x8D, 0x8E, 0x8F}, kPower = 0x66, kLast = 0x94, kModifiers = 0xE0;
    return key != kPower && (key <= kLast || key >= kModifiers) && std::find(std::begin(kNone), std::end(kNone), key) == std::end(kNone);
}

} // namespace

TEST_CASE("devices: a controller plugged in is listed with its name, port, serial number and numbers until it is unplugged") {
    if (!has_uhid()) return;
    Plugged controller("DaVinci listed pad", pad(), "usb-test-1/input0", "A1B2");
    const device::Hardware hardware = controller.hardware();
    CHECK(std::string(hardware.port) == "usb-test-1/input0");
    CHECK(std::string(hardware.serial) == "A1B2");
    CHECK((hardware.vendor == kVendor && hardware.product == kProduct));
    controller.unplug();
    CHECK(within(kSoon, [] { return !listed("DaVinci listed pad"); }));
}

TEST_CASE("devices: a part made for a controller says what it is, and its target hears a press, a stick and the release in order, with their time") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged controller("DaVinci pad", pad());
    const Id target = b.world->create(b.root), part = b.reading(controller, target);

    CHECK(b.world->parent(part) == kMainMachine);
    CHECK(b.world->has<InputSource>(part));
    CHECK(b.world->has<input::InputDevice>(part));
    CHECK(input::source_category(*b.world, part) == input::Source::Gamepad);
    const auto* description = b.world->get<input::HidDescription>(part);
    REQUIRE(description);
    CHECK(std::string(description->name) == "DaVinci pad");
    CHECK((description->vendor == kVendor && description->product == kProduct));
    REQUIRE(b.world->payloads().get(description->descriptor));

    controller.now({{button(1), 1}});
    controller.now({{button(1), 1}, {desktop(hid::kX), kFar}});
    controller.now({{desktop(hid::kX), kFar}});
    controller.now({});
    const std::vector<Event> expected = {down(button(1)), axis(desktop(hid::kX), kFar), up(button(1)), axis(desktop(hid::kX), 0)};
    uint64_t before = 0;
    for (const Event& e : expected) {
        const input::Input in = b.next();
        CHECK(of(in) == e);
        CHECK(in.source == part);
        CHECK(in.target == target);
        CHECK(in.time_ns > before);
        before = in.time_ns;
    }
    b.run_for(kQuiet);
    CHECK(b.heard.size() == expected.size());
}

TEST_CASE("devices: a part's description names every control its device has, so that a virtual controller with it takes the same input") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged controller("DaVinci pad", pad());
    const Id part = b.reading(controller);
    const auto* bytes = b.world->payloads().get(b.world->get<input::HidDescription>(part)->descriptor);
    REQUIRE(bytes);
    std::vector<hid::Field> fields;
    REQUIRE(hid::read({reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size()}, fields));
    std::map<uint32_t, std::pair<int32_t, int32_t>> ranges;
    for (const hid::Field& field : fields) {
        CHECK(field.application == desktop(hid::kGamePad));
        for (uint32_t usage : field.usages) ranges[usage] = {field.logical_min, field.logical_max};
    }
    std::map<uint32_t, std::pair<int32_t, int32_t>> expected;
    for (uint16_t n = 1; n <= 12; ++n) expected[button(n)] = {0, 1};
    for (uint16_t stick : {hid::kX, hid::kY, hid::kRx, hid::kRy}) expected[desktop(stick)] = {INT16_MIN, INT16_MAX};
    for (uint16_t trigger : {hid::kZ, hid::kRz}) expected[desktop(trigger)] = {0, UINT8_MAX};
    expected[kHat] = {0, 7};
    CHECK(ranges == expected);
}

TEST_CASE("devices: a stick stands at zero whatever its range, and its description says so") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged controller("DaVinci unsigned pad", pad_with_unsigned_sticks());
    const Id part = b.reading(controller, b.world->create(b.root));
    controller.now({{desktop(hid::kX), 255}, {desktop(hid::kY), 128}});
    CHECK(of(b.next()) == axis(desktop(hid::kX), 127));
    CHECK(of(b.next()) == axis(desktop(hid::kY), 0));
    const auto* bytes = b.world->payloads().get(b.world->get<input::HidDescription>(part)->descriptor);
    REQUIRE(bytes);
    std::vector<hid::Field> fields;
    REQUIRE(hid::read({reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size()}, fields));
    const auto stick = std::find_if(fields.begin(), fields.end(), [](const hid::Field& f) { return f.usages == std::vector{desktop(hid::kX)}; });
    REQUIRE(stick != fields.end());
    CHECK((stick->logical_min == -128 && stick->logical_max == 127));
}

TEST_CASE("devices: two controllers at once don't mix, and one without a binding goes nowhere until it has one") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged one("DaVinci pad", pad(), "usb-test-1/input0"), two("DaVinci pad", pad(), "usb-test-2/input0");
    REQUIRE(within(kSoon, [] {
        const auto here = device::plugged_in();
        return std::count_if(here.begin(), here.end(), [](const auto& d) { return std::string(d.second.name) == "DaVinci pad"; }) == 2;
    }));
    device::Hardware first = one.hardware(), second = first;
    std::snprintf(first.port, sizeof(first.port), "usb-test-1/input0");
    std::snprintf(second.port, sizeof(second.port), "usb-test-2/input0");
    const Id left = b.world->create(b.root), right = b.world->create(b.root);
    const Id left_part = b.part(first, left), right_part = b.part(second);
    REQUIRE(b.until([&] { return b.plugged_in(left_part) && b.plugged_in(right_part); }));

    two.now({{button(2), 1}});
    one.now({{button(1), 1}});
    CHECK(of(b.next()) == down(button(1)));
    two.now({});
    b.run_for(kQuiet);
    REQUIRE(b.heard.size() == 1);
    CHECK(b.heard[0].first == left);
    CHECK(b.heard[0].second.source == left_part);

    b.world->set(right_part, InputBinding{right, InputBindingTarget::Element});
    two.now({{button(3), 1}});
    CHECK(of(b.next()) == down(button(3)));
    CHECK(b.heard[1].first == right);
    CHECK(b.heard[1].second.source == right_part);
}

TEST_CASE("devices: unplugged, a controller lets go of its button and stick and its part says so; plugged into another port, it goes on") {
    if (!has_uhid()) return;
    DeviceBoard b;
    const Id target = b.world->create(b.root);
    Id part;
    {
        Plugged controller("DaVinci pad", pad(), "usb-test-1/input0", "A1B2");
        part = b.reading(controller, target);
        controller.now({{button(4), 1}, {desktop(hid::kX), kFar}});
        std::vector<Event> held = {of(b.next()), of(b.next())};
        CHECK(std::count(held.begin(), held.end(), down(button(4))) == 1);
        CHECK(std::count(held.begin(), held.end(), axis(desktop(hid::kX), kFar)) == 1);
    }
    CHECK(of(b.next()) == up(button(4)));
    CHECK(of(b.next()) == axis(desktop(hid::kX), 0));
    REQUIRE(b.world->alive(part));
    CHECK_FALSE(b.world->get<device::HardwareState>(part)->plugged_in);

    Plugged another("DaVinci pad", pad(), "usb-test-1/input0", "C3D4");
    another.file();
    b.run_for(kQuiet);
    CHECK_FALSE(b.world->get<device::HardwareState>(part)->plugged_in);

    Plugged again("DaVinci pad", pad(), "usb-test-2/input0", "A1B2");
    REQUIRE(b.until([&] { return b.plugged_in(part); }));
    again.now({{button(4), 1}});
    CHECK(of(b.next()) == down(button(4)));
    CHECK(b.heard.back().first == target);
}

TEST_CASE("devices: a part that is no device any more lets go of the button it held") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged controller("DaVinci pad", pad());
    const Id target = b.world->create(b.root), first = b.reading(controller, target);
    controller.now({{button(1), 1}});
    CHECK(of(b.next()) == down(button(1)));
    b.world->remove<device::Hardware>(first);
    CHECK(of(b.next()) == up(button(1)));
    CHECK_FALSE(b.world->has<device::HardwareState>(first));
    controller.now({});

    const Id second = b.reading(controller, target);
    controller.now({{button(2), 1}});
    CHECK(of(b.next()) == down(button(2)));
    b.world->destroy(second);
    CHECK(of(b.next()) == up(button(2)));
}

TEST_CASE("devices: between two steps a stick's positions become one, and every press stays, a D-pad's too") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged controller("DaVinci pad", pad());
    b.reading(controller, b.world->create(b.root));
    for (int32_t at = 1; at <= 20; ++at) controller.now({{desktop(hid::kX), at * 1000}});
    controller.now({{desktop(hid::kX), 20000}, {button(1), 1}});
    for (int32_t at = 1; at <= 20; ++at) controller.now({{desktop(hid::kX), 20000 - at * 1000}});
    for (int32_t direction : {0, 8, 2, 8}) controller.now({{kHat, direction}});
    std::this_thread::sleep_for(kQuiet);
    b.world->step();

    const std::vector<Event> expected = {axis(desktop(hid::kX), 20000), down(button(1)), up(button(1)), axis(desktop(hid::kX), 0),
                                         axis(kHat, 0), axis(kHat, 8), axis(kHat, 2), axis(kHat, 8)};
    CHECK(lines(b.heard) == lines(expected));
}

TEST_CASE("devices: both sticks moving together leave one position an axis between two steps, on either side of a press and of a D-pad's") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged controller("DaVinci pad", pad());
    b.reading(controller, b.world->create(b.root));
    constexpr uint32_t kX = desktop(hid::kX), kY = desktop(hid::kY), kRx = desktop(hid::kRx), kRy = desktop(hid::kRy);
    // Both sticks this many thousands from the middle, with whatever else is held.
    const auto sticks_at = [&](int32_t at, std::vector<hid::Value> held = {}) {
        held.insert(held.end(), {{kX, at * 1000}, {kY, at * -1000}, {kRx, at * 1000 + 5}, {kRy, at * -1000 - 5}});
        controller.now(held);
    };
    for (int32_t at = 1; at <= 20; ++at) sticks_at(at);
    sticks_at(20, {{button(1), 1}});
    for (int32_t at = 19; at >= 5; --at) sticks_at(at, {{button(1), 1}});
    sticks_at(5);
    sticks_at(5, {{kHat, 2}});
    for (int32_t at = 6; at <= 20; ++at) sticks_at(at, {{kHat, 2}});
    // One axis moves on alone, and is then the latest.
    controller.now({{kHat, 2}, {kX, 25000}, {kY, -20000}, {kRx, 20005}, {kRy, -20005}});
    std::this_thread::sleep_for(kQuiet);
    b.world->step();

    const std::vector<Event> expected = {axis(kX, 20000), axis(kY, -20000), axis(kRx, 20005), axis(kRy, -20005), down(button(1)),
                                         axis(kX, 5000), axis(kY, -5000), axis(kRx, 5005), axis(kRy, -5005), up(button(1)), axis(kHat, 2),
                                         axis(kY, -20000), axis(kRx, 20005), axis(kRy, -20005), axis(kX, 25000)};
    CHECK(lines(b.heard) == lines(expected));
    CHECK(std::is_sorted(b.heard.begin(), b.heard.end(), [](const auto& one, const auto& other) { return one.second.time_ns < other.second.time_ns; }));
}

TEST_CASE("devices: two pads whose sticks move at once leave one position an axis each, before and after a press on one of them") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged one("DaVinci first pad", pad()), two("DaVinci second pad", pad());
    const Id left = b.world->create(b.root), right = b.world->create(b.root);
    b.reading(one, left);
    b.reading(two, right);
    constexpr uint32_t kX = desktop(hid::kX), kY = desktop(hid::kY);
    // Which pad's unread input comes first is chance, so each part is read before the next begins.
    const auto both_move = [&](int32_t from, int32_t to, const std::vector<hid::Value>& held) {
        for (int32_t at = from; at <= to; ++at) {
            one.now({{kX, at * 1000}, {kY, at * -1000}});
            std::vector<hid::Value> second = {{kX, at * -1000}, {kY, at * 1000}};
            second.insert(second.end(), held.begin(), held.end());
            two.now(second);
        }
        std::this_thread::sleep_for(kQuiet);
    };
    both_move(1, 15, {});
    both_move(15, 15, {{button(1), 1}});
    both_move(16, 30, {{button(1), 1}});
    b.world->step();

    const auto heard_by = [&](Id target) {
        std::vector<std::pair<Id, input::Input>> heard;
        std::copy_if(b.heard.begin(), b.heard.end(), std::back_inserter(heard), [&](const auto& in) { return in.first == target; });
        return lines(heard);
    };
    CHECK(heard_by(left) == lines(std::vector<Event>{axis(kX, 15000), axis(kY, -15000), axis(kX, 30000), axis(kY, -30000)}));
    CHECK(heard_by(right) == lines(std::vector<Event>{axis(kX, -15000), axis(kY, 15000), down(button(1)), axis(kX, -30000), axis(kY, 30000)}));
}

TEST_CASE("devices: every key of a keyboard arrives as the usage it has") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged keys("DaVinci keyboard", every_key());
    const Id part = b.reading(keys, b.world->create(b.root));
    CHECK(input::source_category(*b.world, part) == input::Source::Keyboard);
    constexpr uint16_t kFirst = 0x04, kRightMeta = 0xE7;
    std::vector<Event> expected;
    for (uint16_t key = kFirst; key <= kRightMeta; ++key) {
        if (!key_to_try(key)) continue;
        keys.now({{keyboard(key), 1}});
        keys.now({});
        expected.insert(expected.end(), {down(keyboard(key)), up(keyboard(key))});
        // Linux drops keys when too many are unread, so each is read before the next is pressed.
        REQUIRE(b.until([&] { return b.heard.size() >= expected.size(); }));
    }
    CHECK(lines(b.heard) == lines(expected));
}

TEST_CASE("devices: a mouse's buttons, motion and wheel arrive in order, its motion summed") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged device("DaVinci mouse", mouse());
    b.reading(device, b.world->create(b.root));
    for (int i = 0; i < 10; ++i) device.now({{desktop(hid::kX), 3}, {desktop(hid::kY), -2}});
    device.now({{button(1), 1}});
    device.now({{button(1), 1}, {desktop(hid::kX), 5}});
    device.now({});
    device.now({{desktop(kWheel), -1}});
    std::this_thread::sleep_for(kQuiet);
    b.world->step();
    const std::vector<Event> expected = {{Kind::Motion, Phase::Move, 0, 30, -20}, down(button(1)), {Kind::Motion, Phase::Move, 0, 5, 0},
                                         up(button(1)), {Kind::Scroll, Phase::Move, 0, 0, -1}};
    CHECK(lines(b.heard) == lines(expected));
}

TEST_CASE("devices: a part whose device the node's user may not read says why, and goes on once that is granted") {
    if (!has_uhid()) return;
    if (::geteuid() == 0) return;
    DeviceBoard b;
    Plugged controller("DaVinci pad", pad());
    const std::string file = controller.file();
    REQUIRE(::chmod(file.c_str(), 0) == 0);
    const Id part = b.part(controller.hardware(), b.world->create(b.root));
    REQUIRE(b.until([&] { return b.world->has<device::HardwareState>(part); }));
    CHECK(b.world->get<device::HardwareState>(part)->plugged_in);
    CHECK_MESSAGE(b.why(part).find("cannot read " + file) == 0, b.why(part));
    REQUIRE(::chmod(file.c_str(), S_IRUSR | S_IWUSR) == 0);
    REQUIRE(b.until([&] { return b.plugged_in(part); }));
    controller.now({{button(1), 1}});
    CHECK(of(b.next()) == down(button(1)));
}

TEST_CASE("devices: a part whose device can't be read says that it isn't plugged in once it is unplugged") {
    if (!has_uhid()) return;
    if (::geteuid() == 0) return;
    DeviceBoard b;
    // It has one file, so nothing else of it that goes makes the node look again.
    Plugged keys("DaVinci keyboard", every_key());
    REQUIRE(::chmod(keys.file().c_str(), 0) == 0);
    const Id part = b.part(keys.hardware());
    REQUIRE(b.until([&] { return b.world->has<device::HardwareState>(part); }));
    REQUIRE(b.world->get<device::HardwareState>(part)->why[0]);
    keys.unplug();
    CHECK(b.until([&] { return *b.world->get<device::HardwareState>(part) == device::HardwareState{}; }));
}

TEST_CASE("devices: a button held while the board process starts again is pressed on the new one, and released there") {
    if (!has_uhid()) return;
    Plugged controller("DaVinci pad", pad());
    {
        DeviceBoard before;
        before.reading(controller, before.world->create(before.root));
        controller.now({{button(3), 1}});
        CHECK(of(before.next()) == down(button(3)));
    }
    DeviceBoard b;
    b.reading(controller, b.world->create(b.root));
    CHECK(of(b.next()) == down(button(3)));
    controller.now({});
    CHECK(of(b.next()) == up(button(3)));
}

TEST_CASE("devices: how long a press takes from the kernel to the observer") {
    if (!has_uhid()) return;
    DeviceBoard b;
    Plugged controller("DaVinci pad", pad());
    b.reading(controller, b.world->create(b.root));
    constexpr int kPresses = 200;
    const auto measure = [&](const std::string& how, std::chrono::microseconds step) {
        std::vector<double> took;
        auto next = Clock::now();
        for (int i = 0; i < kPresses; ++i) {
            const size_t before = b.heard.size();
            next += step;
            // Anywhere between two steps, as a person presses.
            std::this_thread::sleep_until(next - step * (i % 10) / 10);
            const auto pressed = Clock::now();
            controller.now(i % 2 ? std::vector<hid::Value>{} : std::vector<hid::Value>{{button(1), 1}});
            while (b.heard.size() == before) {
                REQUIRE(Clock::now() - pressed < kSoon);
                std::this_thread::sleep_until(next);
                b.world->step();
                next += step;
            }
            took.push_back(std::chrono::duration<double, std::milli>(Clock::now() - pressed).count());
        }
        std::sort(took.begin(), took.end());
        MESSAGE("a press reaches its observer in " << took[took.size() / 2] << " ms at the median and " << took.back() << " ms at most, " << how);
    };
    measure("with the board stepping all the time", std::chrono::microseconds(0));
    measure("at 120 steps a second", std::chrono::microseconds(8333));
}
