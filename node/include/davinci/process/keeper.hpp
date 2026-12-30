#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/lib/input_device.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/payloads.hpp"
#include "davinci/process/display.hpp"
#include "davinci/process/fd.hpp"
#include "davinci/process/supervisor.hpp"
#include "davinci/process/uhid_device.hpp"

// The thread that has every program and its input devices follow what their entities ask for, so no step waits for a launch.
namespace dv::process {

struct DeviceWish {
    input::HidDescription description;
    std::shared_ptr<const PayloadBytes> descriptor;
    bool operator==(const DeviceWish& o) const { return description == o.description; }
};

// What a program's entity asks for.
struct Wish {
    DaVinciProcess program;
    // Rises each time the program itself is asked for anew; a program is started at most once per asking.
    uint64_t asking = 0;
    LaunchSpec spec;
    std::map<Id, DeviceWish> devices;
};

// A change in what a program does.
struct RunNews {
    Id program;
    ProcessState state;
    // The asking it followed, and whether it is used up: the program ended by itself, or could not start.
    uint64_t asking = 0;
    bool used_up = false;
};

struct News {
    std::vector<RunNews> runs;
    std::vector<std::pair<Id, std::weak_ptr<UhidDevice>>> plugged;
    // On which the processes of a program that was started ask to connect to the board, and on which its display takes input.
    std::vector<std::pair<Id, Fd>> channels, displays;
    // Input devices that could not be plugged into a running program, or taken from it.
    std::vector<std::string> problems;
};

// Takes the node's end of a channel on which a program that has just started sends its frames: its display's, or its Vulkan hook's. Any thread may call it.
using TakeFrames = std::function<void(Id program, bool hook, Fd channel)>;

// What a program's display has said of its pointer since the program started.
struct PointerNews {
    // The cursor that the program set last; null before the first.
    std::shared_ptr<const display::ReceivedCursor> cursor;
    display::PointerState state;
    // How often the display has moved it by itself, the last time to where `state` says.
    uint32_t moves = 0;
};

// What the pictures of programs' windows do for dv.processes; a node that makes none leaves them out.
struct Windows {
    TakeFrames frames;
    // Which part of a stream's picture is at a point of the entity that shows it, 0 to 1 a side; nothing while there is no picture.
    std::function<std::optional<Vec2>(Id stream, Vec2 at)> part;
    // How many pictures a second are shown of a program at most.
    std::function<float(Id program)> rate;
    std::function<PointerNews(Id program)> pointer;
    // The device file of the GPU that makes the pictures, or nothing. The keeper's thread asks for it.
    std::function<std::string()> gpu;
};

class Keeper {
public:
    // Whether the programs can connect to the board, and who takes their frames; without one a display has nobody to send them to.
    Keeper(SupervisorSettings settings, bool connects, const Windows& windows);
    // Stops every program.
    ~Keeper();
    Keeper(const Keeper&) = delete;
    Keeper& operator=(const Keeper&) = delete;

    // The program follows this wish, after those before it.
    void ask(Id program, Wish wish);
    // What happened since the last call.
    News news();

private:
    struct Plugged {
        DeviceWish wish;
        std::shared_ptr<UhidDevice> device; // null when it could not be plugged in
    };
    struct Run {
        Wish wish;
        Handle handle; // none while the program doesn't run
        LaunchSpec launched;
        bool used_up = false;
        std::map<Id, Plugged> devices;
    };

    void keep();
    void wait();
    bool open(std::string* error);
    void hear(const Event& event);
    void follow(Id program, Run& run);
    void start(Id program, Run& run);
    std::optional<std::string> launch(Run& run);
    void add_display(LaunchSpec& spec);
    void match_devices(Run& run);
    std::shared_ptr<UhidDevice> plug(Handle handle, Id device, const DeviceWish& wish);
    void tell(Id program, const Run& run, const ProcessState& state);
    void tell_plugged(Id device, const std::shared_ptr<UhidDevice>& plugged);
    Fd channel(Handle handle, const char* name) const;
    void tell_channels(Id program, Handle handle);
    void tell_problem(const std::optional<std::string>& why);

    SupervisorSettings settings_;
    bool connects_;
    TakeFrames frames_;
    std::function<std::string()> find_gpu_;
    Fd wake_;
    std::mutex mutex_; // For the three below, which both threads touch.
    std::vector<std::pair<Id, Wish>> wishes_;
    News news_;
    bool closing_ = false;
    // Only the keeper's own thread touches these.
    std::unique_ptr<Supervisor> supervisor_;
    std::optional<std::string> gpu_;
    std::map<Id, Run> runs_;
    std::thread thread_;
};

} // namespace dv::process
