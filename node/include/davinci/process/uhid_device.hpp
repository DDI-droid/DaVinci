#pragma once
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/hid.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/process/fd.hpp"

// Virtual input devices through uhid: the kernel's own HID drivers make them real ones, which only their program sees.
namespace dv::process {

constexpr const char* kUhidPath = "/dev/uhid";
// How long a launch waits for the kernel and udev to make a device's nodes usable.
constexpr std::chrono::milliseconds kDeviceReadyTimeout{3000};

// One uhid device; dropping it unplugs it.
class UhidDevice {
public:
    // Null, with the reason in `error`, when this machine refuses it.
    static std::shared_ptr<UhidDevice> create(const input::HidDescription& description, std::span<const std::byte> descriptor, std::string* error);
    // Moves one control, by its usage with page, and sends the program a report of them all.
    void set(const hid::Value& control);
    // The next report the program sent the device; nothing when there is none.
    std::optional<input::OutputReport> read() const;
    // Its event, joystick and hidraw nodes once the event node is usable, waiting up to `limit`.
    std::vector<std::string> wait_for_nodes(std::chrono::milliseconds limit) const;
    // Its name among all uhid devices on the machine.
    const std::string& unique() const { return unique_; }

private:
    UhidDevice(Fd fd, std::string unique, std::vector<hid::Field> fields) : fd_(std::move(fd)), unique_(std::move(unique)), fields_(std::move(fields)) {}
    std::vector<std::string> nodes() const;

    Fd fd_;
    std::string unique_;
    std::vector<hid::Field> fields_;
    // Every control moved so far, as a report carries them all.
    std::vector<hid::Value> controls_;
};

} // namespace dv::process
