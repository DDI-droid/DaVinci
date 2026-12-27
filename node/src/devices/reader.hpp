#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/device.hpp"
#include "devices/evdev.hpp"

namespace dv::device {

// What a device says of itself when it is opened.
struct Opened {
    uint16_t version = 0;
    std::vector<uint8_t> descriptor;
};

// What happened to the parts' devices, their input in order with the part as its source.
struct News {
    std::map<Id, Opened> opened;
    std::map<Id, HardwareState> states;
    std::vector<input::Input> inputs;
};

// The thread that opens the devices of this machine's parts as they are plugged in, and reads them.
class Reader {
public:
    Reader();
    ~Reader();
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    // The device each part is; one that no part is any more is let go.
    void read(std::map<Id, Hardware> parts);
    // What happened since it was last asked; a stick's and a mouse's unread moves are one.
    News news();

private:
    using Clock = std::chrono::steady_clock;
    // One part's device, while it is plugged in and may be read.
    struct Reading {
        Hardware hardware;
        std::optional<Evdev> device;
        std::optional<HardwareState> told;
        // Since when it can't be opened.
        std::optional<Clock::time_point> refused;
    };

    void run();
    void read_devices();
    bool match();
    bool open(Id part, Reading& reading, const std::map<std::string, Hardware>& here);
    void tell(Id part, Reading& reading, const HardwareState& state);
    void hand_over(Id part, std::vector<input::Input>& done);

    process::Fd wake_;
    process::Fd changes_;
    std::map<Id, Reading> readings_;
    // Input carries its time since this one, as an iPad's does since its board was opened.
    uint64_t began_;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    // Under the lock.
    std::map<Id, Hardware> parts_;
    News news_;
    std::thread thread_;
};

} // namespace dv::device
