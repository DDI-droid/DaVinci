#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "davinci/process/fd.hpp"

// Virtual gamepads through uhid: the kernel's own HID drivers make them real pads, which only their tree sees.
namespace dv::process {

// Buttons in SDL's controller order, by position: South is the bottom face button on every pad.
enum class PadButton : uint8_t {
    South, East, West, North, Back, Guide, Start, LeftStick, RightStick, LeftShoulder, RightShoulder,
    DpadUp, DpadDown, DpadLeft, DpadRight, Misc, Paddle1, Paddle2, Paddle3, Paddle4, Touchpad,
};
constexpr uint32_t button_bit(PadButton b) { return uint32_t(1) << uint8_t(b); }

struct PadTouch {
    bool down = false;
    float x = 0, y = 0; // 0..1 from the touchpad's top left
};

// A pad's controls in SDL's controller model: sticks with right and down positive, triggers 0..kTriggerMax, gyro in
// rad/s and accelerometer in m/s^2 on SDL's axes (x right, y up, z toward the player), two touchpad contacts.
struct GamepadState {
    static constexpr uint16_t kTriggerMax = 32767;
    uint32_t buttons = 0;
    int16_t left_x = 0, left_y = 0, right_x = 0, right_y = 0;
    uint16_t left_trigger = 0, right_trigger = 0;
    std::array<float, 3> gyro{}, accel{};
    std::array<PadTouch, 2> touch{};
    bool pressed(PadButton b) const { return (buttons & button_bit(b)) != 0; }
};

// What the app's drivers asked of a pad, for the iPad feeding it.
struct PadFeedback {
    uint16_t rumble_strong = 0, rumble_weak = 0;  // 0..65535: SDL's low and high frequency motors
    std::optional<std::array<uint8_t, 3>> light;  // lightbar colour
    std::optional<uint8_t> player_lights;         // a bit per player light, the first lowest
    bool motion = true;                           // whether the drivers want motion reports
    bool operator==(const PadFeedback&) const = default;
};

using PadReport = std::vector<uint8_t>;

// How one kind of pad talks to its drivers: library code, one instance per pad, called under the pad's lock.
class PadProtocol {
public:
    virtual ~PadProtocol() = default;
    // The input report carrying a state.
    virtual PadReport input(const GamepadState& state) = 0;
    // A feature report a driver reads; nullopt refuses it.
    virtual std::optional<PadReport> feature(uint8_t) { return std::nullopt; }
    // An output report from a driver or the app: the input reports that answer it, and what it changes in `feedback`.
    virtual std::vector<PadReport> output(std::span<const uint8_t>, const GamepadState&, PadFeedback&) { return {}; }
};

// A pad kind is data: what drivers bind to, how often the pad reports on its own (zero: when its state changes), and
// its protocol for a pad of that unique name.
struct PadKind {
    std::string name;
    uint16_t vendor = 0, product = 0;
    uint32_t version = 0;
    std::vector<uint8_t> descriptor;
    std::chrono::milliseconds cadence{0};
    std::unique_ptr<PadProtocol> (*make)(const std::string& unique) = nullptr;
};

// The kind with that name ("gamepad", "dualsense", "switch-pro"), or nullptr.
const PadKind* find_pad_kind(const std::string& name);

constexpr const char* kUhidPath = "/dev/uhid";
// How long a launch waits for the kernel and udev to make a pad's device nodes usable.
constexpr std::chrono::milliseconds kPadReadyTimeout{5000};

// What udev would call a pad's device node, which decides the tree's udev entry for it.
enum class NodeClass : uint8_t { Joystick, Accelerometer, Touchpad, Other, Raw };
struct PadNode {
    std::string path;
    NodeClass kind = NodeClass::Joystick;
};

// One uhid device, served by its own thread: it answers the drivers, sends the state, and keeps their feedback.
// Destroying it unplugs the pad.
class Pad {
public:
    // Creates the device; `unique` names it among all pads on the machine and becomes its phys.
    static std::unique_ptr<Pad> create(const PadKind& kind, const std::string& unique, std::string* error);
    ~Pad();
    Pad(const Pad&) = delete;
    Pad& operator=(const Pad&) = delete;

    // Takes a new state; a kind without a cadence sends it at once.
    bool send(const GamepadState& state);
    // The pad's event, joystick and hidraw nodes once its driver has finished with it and this user may open them,
    // waiting up to `limit`. Called once, after create.
    std::vector<PadNode> wait_for_nodes(std::chrono::milliseconds limit);
    const std::string& unique() const { return unique_; }
    // Readable while feedback is waiting; take_feedback gives the latest once.
    int feedback_fd() const { return feedback_ready_.get(); }
    std::optional<PadFeedback> take_feedback();

private:
    Pad(const PadKind& kind, Fd device, std::string unique);
    bool start();
    void serve();
    void handle_events();
    void answer_feature(uint32_t request, uint8_t number, uint8_t type);
    void answer_set(uint32_t request, std::span<const uint8_t> report);
    void take_output(std::span<const uint8_t> report);
    bool write_input(const PadReport& report);
    std::optional<std::string> hid_device_dir() const;
    std::vector<PadNode> nodes() const;

    const PadKind& kind_;
    Fd device_;
    std::string unique_;
    std::mutex mutex_;
    std::unique_ptr<PadProtocol> protocol_;
    GamepadState state_;
    PadFeedback feedback_;
    bool feedback_changed_ = false;
    Fd feedback_ready_, stop_, timer_;
    Fd uevents_; // the kernel's device events from before the pad existed until its driver is bound
    std::thread thread_;
};

} // namespace dv::process
