#include "devices/evdev.hpp"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <iterator>
#include <span>

#include "davinci/hid.hpp"
#include "devices/usages.hpp"

namespace dv::device {

namespace {

using input::Input;
using input::Kind;
using input::Phase;

constexpr uint16_t kMouse = 0x02, kWheel = 0x38;
constexpr uint32_t kRelative = 0x04;
constexpr uint32_t kHat = hid::usage(hid::kGenericDesktop, hid::kHatSwitch);
constexpr int32_t kHatDirections = 8;
constexpr int32_t kFarthestMotion = 32767;
constexpr int32_t kRepeat = 2;
constexpr unsigned kByteBits = 8, kAxisBits = 32, kMotionBits = 16;
constexpr size_t kEventsAtOnce = 64;

// A set of codes as the kernel gives it, a bit each.
template <unsigned kMax> struct Codes {
    std::array<uint8_t, kMax / kByteBits + 1> bits{};
    bool operator[](unsigned code) const { return bits[code / kByteBits] >> (code % kByteBits) & 1; }
};

struct Range {
    uint32_t usage = 0;
    int32_t from = 0, to = 0;
};

Input record(Kind kind, Phase phase, uint32_t usage, uint64_t time) {
    Input in;
    in.kind = kind;
    in.phase = phase;
    in.code = usage;
    in.time_ns = time;
    return in;
}

uint64_t in_ns(int64_t seconds, int64_t ns) { return uint64_t(seconds) * 1'000'000'000 + uint64_t(ns); }

uint64_t now() {
    timespec t{};
    ::clock_gettime(CLOCK_MONOTONIC, &t);
    return in_ns(t.tv_sec, t.tv_nsec);
}

// Whether nobody touching it leaves an axis in the middle of its range, as a stick, or at its start, as a trigger.
bool is_stick(uint16_t code, const Codes<ABS_MAX>& axes) {
    switch (code) {
    case ABS_X:
    case ABS_Y:
    case ABS_RX:
    case ABS_RY:
    case ABS_RUDDER:
    case ABS_WHEEL:
    case ABS_HAT0X:
    case ABS_HAT0Y: return true;
    // Where a second stick is that isn't on Rx and Ry.
    case ABS_Z:
    case ABS_RZ: return !axes[ABS_RX];
    default: return false;
    }
}

uint16_t application(const Codes<KEY_MAX>& keys, bool has_axes, bool moves) {
    for (unsigned code = BTN_GAMEPAD; code < BTN_DIGI; ++code)
        if (keys[code]) return hid::kGamePad;
    return moves ? kMouse : has_axes ? hid::kJoystick : hid::kKeyboard;
}

std::vector<uint8_t> describe(uint16_t application, const std::set<uint32_t>& buttons, const std::vector<Range>& axes, bool hat, bool moves) {
    hid::Builder d;
    const auto page = [&](uint32_t usage) -> hid::Builder& { return d.usage_page(usage >> 16); };
    const auto id = [](uint32_t usage) { return usage & 0xFFFF; };
    d.usage_page(hid::kGenericDesktop).usage(application).collection(hid::kApplication);
    d.logical_min(0).logical_max(1).report_size(1);
    for (auto first = buttons.begin(); first != buttons.end();) {
        auto last = first;
        while (std::next(last) != buttons.end() && *std::next(last) == *last + 1) ++last;
        page(*first).usage_min(id(*first)).usage_max(id(*last)).report_count(*last - *first + 1).input(hid::kVariable);
        first = std::next(last);
    }
    if (const size_t over = buttons.size() % kByteBits) d.report_count(uint32_t(kByteBits - over)).input(hid::kConstant | hid::kVariable);
    if (hat) {
        d.usage_page(hid::kGenericDesktop).usage(hid::kHatSwitch).logical_max(kHatDirections - 1).report_size(kByteBits).report_count(1);
        d.input(hid::kVariable | hid::kNullState);
    }
    for (const Range& axis : axes) {
        page(axis.usage).usage(id(axis.usage)).logical_min(axis.from).logical_max(axis.to);
        d.report_size(kAxisBits).report_count(1).input(hid::kVariable);
    }
    if (moves) {
        d.usage_page(hid::kGenericDesktop).usage(hid::kX).usage(hid::kY).usage(kWheel).logical_min(-kFarthestMotion).logical_max(kFarthestMotion);
        d.report_size(kMotionBits).report_count(3).input(hid::kVariable | kRelative);
    }
    return d.end_collection().bytes();
}

} // namespace

std::optional<Evdev> Evdev::open(const std::string& path, std::string& why) {
    Evdev device;
    device.fd_ = process::Fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
    const int fd = device.fd_.get();
    int clock = CLOCK_MONOTONIC;
    if (fd < 0 || ::ioctl(fd, EVIOCSCLOCKID, &clock) < 0) {
        why = "cannot read " + path + " (the node's user needs a udev rule for it): " + std::strerror(errno);
        return std::nullopt;
    }
    input_id identity{};
    Codes<KEY_MAX> keys;
    Codes<ABS_MAX> axes;
    Codes<REL_MAX> motion;
    ::ioctl(fd, EVIOCGID, &identity);
    ::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys.bits)), keys.bits.data());
    ::ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(axes.bits)), axes.bits.data());
    ::ioctl(fd, EVIOCGBIT(EV_REL, sizeof(motion.bits)), motion.bits.data());
    device.version_ = identity.version;

    std::set<uint32_t> buttons;
    for (uint16_t code = 0; code < KEY_MAX; ++code)
        if (keys[code] && usage_of_key(code)) buttons.insert(usage_of_key(code));
    std::vector<Range> ranges;
    for (uint16_t code = 0; code < ABS_MAX; ++code) {
        input_absinfo info{};
        if (!axes[code] || !usage_of_axis(code) || ::ioctl(fd, EVIOCGABS(code), &info) < 0) continue;
        const int32_t rest = is_stick(code, axes) ? int32_t(info.minimum + (int64_t(info.maximum) - info.minimum + 1) / 2) : info.minimum;
        device.axes_[code] = {rest, info.value};
        if (usage_of_axis(code) != kHat) ranges.push_back({usage_of_axis(code), info.minimum - rest, info.maximum - rest});
    }
    const bool hat = axes[ABS_HAT0X], moves = motion[REL_X];
    device.descriptor_ = describe(application(keys, !device.axes_.empty(), moves), buttons, ranges, hat, moves);
    return device;
}

bool Evdev::read(std::vector<Input>& done) {
    std::array<input_event, kEventsAtOnce> events;
    bool missed = false;
    for (;;) {
        const ssize_t got = ::read(fd_.get(), events.data(), sizeof(events));
        if (got < 0 && errno == EAGAIN) {
            if (missed) catch_up(done);
            return true;
        }
        if (got <= 0) {
            let_go(done);
            return false;
        }
        for (const input_event& e : std::span(events).first(size_t(got) / sizeof(input_event))) {
            // All that follows a gap is older than what catch_up() then finds.
            missed = missed || (e.type == EV_SYN && e.code == SYN_DROPPED);
            if (!missed) take(e, done);
        }
    }
}

void Evdev::let_go(std::vector<Input>& done) {
    const uint64_t time = now();
    while (!held_.empty()) press(*held_.begin(), false, time, done);
    for (const auto& [code, axis] : axes_) move(code, axis.rest, time, done);
}

void Evdev::take(const input_event& e, std::vector<Input>& done) {
    const uint64_t time = in_ns(e.input_event_sec, e.input_event_usec * 1000);
    if (e.type == EV_KEY && e.value != kRepeat) press(e.code, e.value != 0, time, done);
    if (e.type == EV_ABS) move(e.code, e.value, time, done);
    if (e.type != EV_REL) return;
    const float by = float(e.value);
    const auto moved = [&](Kind kind, Vec2 delta) {
        done.push_back(record(kind, Phase::Move, 0, time));
        done.back().delta = delta;
    };
    if (e.code == REL_X) moved(Kind::Motion, {by, 0});
    if (e.code == REL_Y) moved(Kind::Motion, {0, by});
    if (e.code == REL_WHEEL) moved(Kind::Scroll, {0, by});
    if (e.code == REL_HWHEEL) moved(Kind::Scroll, {by, 0});
}

void Evdev::look_at_keys(std::vector<Input>& done) {
    const uint64_t time = now();
    Codes<KEY_MAX> down;
    ::ioctl(fd_.get(), EVIOCGKEY(sizeof(down.bits)), down.bits.data());
    for (uint16_t code = 0; code < KEY_MAX; ++code) press(code, down[code], time, done);
}

// Does what brings the keys and axes to where they are now, after the kernel had no room for all their events.
void Evdev::catch_up(std::vector<Input>& done) {
    look_at_keys(done);
    const uint64_t time = now();
    for (const auto& [code, axis] : axes_) {
        input_absinfo info{};
        if (::ioctl(fd_.get(), EVIOCGABS(code), &info) == 0) move(code, info.value, time, done);
    }
}

void Evdev::press(uint16_t code, bool down, uint64_t time, std::vector<Input>& done) {
    const uint32_t usage = usage_of_key(code);
    if (!usage || (down ? !held_.insert(code).second : !held_.erase(code))) return;
    done.push_back(record(Kind::Key, down ? Phase::Down : Phase::Up, usage, time));
}

void Evdev::move(uint16_t code, int32_t at, uint64_t time, std::vector<Input>& done) {
    const auto axis = axes_.find(code);
    if (axis == axes_.end() || axis->second.at == at) return;
    axis->second.at = at;
    const uint32_t usage = usage_of_axis(code);
    done.push_back(record(Kind::Axis, Phase::Move, usage, time));
    done.back().delta.x = float(usage == kHat ? hat() : at - axis->second.rest);
}

// Which way the hat points, clockwise from 0 at the top; 8 when nobody presses it.
int32_t Evdev::hat() const {
    static constexpr int32_t kDirection[3][3] = {{7, 0, 1}, {6, kHatDirections, 2}, {5, 4, 3}};
    const auto side = [&](uint16_t code) {
        const auto axis = axes_.find(code);
        return axis == axes_.end() ? 1 : std::clamp(axis->second.at, -1, 1) + 1;
    };
    return kDirection[side(ABS_HAT0Y)][side(ABS_HAT0X)];
}

} // namespace dv::device
