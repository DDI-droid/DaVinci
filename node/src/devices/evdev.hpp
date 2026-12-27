#pragma once
#include <linux/input.h>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "davinci/input.hpp"
#include "davinci/process/fd.hpp"

namespace dv::device {

// A device as Linux reads it (evdev), in HID usages: what it has, and what is done with it.
class Evdev {
public:
    // Nothing, with the reason in `why`, when it can't be read.
    static std::optional<Evdev> open(const std::string& path, std::string& why);

    int fd() const { return fd_.get(); }
    uint16_t version() const { return version_; }
    // Its HID descriptor, with the usages and ranges its input has here: a stick stands at zero, and its range is around that.
    const std::vector<uint8_t>& descriptor() const { return descriptor_; }
    // Appends the presses and releases that bring its keys to how they are now, such as the press of one held since before it was opened.
    void look_at_keys(std::vector<input::Input>& done);
    // Appends what was done with it since, in order, with its time on the monotonic clock; false once it is unplugged, with all it held let go.
    bool read(std::vector<input::Input>& done);
    // Appends the release of every key it holds, and the way back of every stick.
    void let_go(std::vector<input::Input>& done);

private:
    // An absolute axis: where it stands when nobody touches it, and where it is.
    struct Axis {
        int32_t rest = 0;
        int32_t at = 0;
    };

    void take(const input_event& e, std::vector<input::Input>& done);
    void catch_up(std::vector<input::Input>& done);
    void press(uint16_t code, bool down, uint64_t time, std::vector<input::Input>& done);
    void move(uint16_t code, int32_t at, uint64_t time, std::vector<input::Input>& done);
    int32_t hat() const;

    process::Fd fd_;
    uint16_t version_ = 0;
    std::vector<uint8_t> descriptor_;
    std::map<uint16_t, Axis> axes_;
    std::set<uint16_t> held_;
};

} // namespace dv::device
