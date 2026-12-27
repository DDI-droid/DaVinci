#pragma once
#include <doctest/doctest.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uhid.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/device.hpp"
#include "davinci/process/fd.hpp"

// Devices plugged into this machine, made through uhid: the kernel's own HID drivers read them as they read one on a cable.
namespace devices_test {

constexpr uint16_t kVendor = 0x1209, kProduct = 0x0002;
constexpr std::chrono::milliseconds kSoon{10000};

constexpr uint32_t button(uint16_t n) { return dv::hid::usage(dv::hid::kButtonPage, n); }
constexpr uint32_t desktop(uint16_t id) { return dv::hid::usage(dv::hid::kGenericDesktop, id); }
constexpr uint32_t keyboard(uint16_t id) { return dv::hid::usage(dv::hid::kKeyboardKeypad, id); }

// CI sets DV_REQUIRE_UHID, so there a missing /dev/uhid fails instead of skipping.
inline bool has_uhid() {
    if (::access("/dev/uhid", R_OK | W_OK) == 0) return true;
    REQUIRE_FALSE(std::getenv("DV_REQUIRE_UHID"));
    MESSAGE("no usable /dev/uhid: device tests skipped");
    return false;
}

template <class Done> bool within(std::chrono::milliseconds time, Done&& done) {
    const auto until = std::chrono::steady_clock::now() + time;
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

// Which plugged-in device has this name, and the file it is read from.
inline std::optional<std::pair<std::string, dv::device::Hardware>> listed(const std::string& name) {
    for (const auto& device : dv::device::plugged_in())
        if (name == device.second.name) return device;
    return std::nullopt;
}

class Plugged {
public:
    Plugged(const std::string& name, const std::vector<uint8_t>& descriptor, const std::string& port = "usb-test-1/input0", const std::string& serial = {})
        : name_(name), fd_(::open("/dev/uhid", O_RDWR | O_CLOEXEC | O_NONBLOCK)) {
        REQUIRE(fd_);
        REQUIRE(dv::hid::read(descriptor, fields_));
        uhid_create2_req device{};
        name.copy(reinterpret_cast<char*>(device.name), sizeof(device.name) - 1);
        port.copy(reinterpret_cast<char*>(device.phys), sizeof(device.phys) - 1);
        serial.copy(reinterpret_cast<char*>(device.uniq), sizeof(device.uniq) - 1);
        std::copy(descriptor.begin(), descriptor.end(), device.rd_data);
        device.rd_size = uint16_t(descriptor.size());
        device.bus = BUS_USB;
        device.vendor = kVendor;
        device.product = kProduct;
        uhid_event made{};
        made.type = UHID_CREATE2;
        std::memcpy(&made.u.create2, &device, sizeof(device));
        REQUIRE(::write(fd_.get(), &made, sizeof(made)) == ssize_t(sizeof(made)));
    }

    // Its entry in the list, once it is there.
    dv::device::Hardware hardware() const {
        std::optional<std::pair<std::string, dv::device::Hardware>> found;
        REQUIRE(within(kSoon, [&] { return (found = listed(name_)).has_value(); }));
        return found->second;
    }
    // The file it is read from, once this user may read it.
    std::string file() const {
        std::string path;
        REQUIRE(within(kSoon, [&] {
            const auto found = listed(name_);
            if (found) path = found->first;
            return found && ::access(path.c_str(), R_OK) == 0;
        }));
        return path;
    }
    // One report: these controls so, and every other at rest.
    void now(const std::vector<dv::hid::Value>& controls) {
        const std::vector<uint8_t> report = dv::hid::pack(fields_, 0, controls);
        uhid_event sent{};
        sent.type = UHID_INPUT2;
        sent.u.input2.size = uint16_t(report.size());
        std::copy(report.begin(), report.end(), sent.u.input2.data);
        REQUIRE(::write(fd_.get(), &sent, sizeof(sent)) == ssize_t(sizeof(sent)));
    }
    void unplug() { fd_.reset(); }

private:
    std::string name_;
    dv::process::Fd fd_;
    std::vector<dv::hid::Field> fields_;
};

} // namespace devices_test
