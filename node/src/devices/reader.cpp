#include "devices/reader.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string_view>
#include <utility>

namespace dv::device {

namespace {

constexpr const char* kInputDir = "/dev/input";
// How long udev may take to let the node's user read a device it has just made.
constexpr std::chrono::milliseconds kGranting{1000};
constexpr std::chrono::milliseconds kLookAgain{100};
constexpr size_t kDrained = 4096;

uint64_t monotonic_ns() {
    timespec t{};
    ::clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1'000'000'000 + uint64_t(t.tv_nsec);
}

void drain(const process::Fd& fd) {
    char bytes[kDrained];
    while (::read(fd.get(), bytes, sizeof(bytes)) > 0) {}
}

void wake(const process::Fd& fd) {
    const uint64_t one = 1;
    [[maybe_unused]] const ssize_t written = ::write(fd.get(), &one, sizeof(one));
}

// Which of a device's interfaces a port names, such as the "input1" of "usb-0000:00:14.0-2/input1".
std::string_view interface_of(const Hardware& hardware) {
    const std::string_view port = hardware.port;
    return port.substr(port.rfind('/') + 1);
}

// The same device, by its serial number, though it is in another port now.
bool moved(const Hardware& was, const Hardware& is) {
    Hardware there = is;
    std::memcpy(there.port, was.port, sizeof(there.port));
    return was.serial[0] && there == was && interface_of(was) == interface_of(is);
}

auto find(const std::map<std::string, Hardware>& here, const Hardware& hardware) {
    const auto there = std::find_if(here.begin(), here.end(), [&](const auto& d) { return d.second == hardware; });
    return there != here.end() ? there : std::find_if(here.begin(), here.end(), [&](const auto& d) { return moved(hardware, d.second); });
}

} // namespace

Reader::Reader()
    : wake_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), changes_(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)), began_(monotonic_ns()),
      thread_([this] { run(); }) {}

Reader::~Reader() {
    stop_ = true;
    wake(wake_);
    thread_.join();
}

void Reader::read(std::map<Id, Hardware> parts) {
    {
        std::lock_guard lock(mutex_);
        parts_ = std::move(parts);
    }
    wake(wake_);
}

News Reader::news() {
    std::lock_guard lock(mutex_);
    return std::exchange(news_, {});
}

void Reader::run() {
    bool settled = true;
    while (!stop_) {
        std::vector<pollfd> sources{{wake_.get(), POLLIN, 0}, {changes_.get(), POLLIN, 0}};
        for (const auto& [part, reading] : readings_)
            if (reading.device) sources.push_back({reading.device->fd(), POLLIN, 0});
        ::poll(sources.data(), nfds_t(sources.size()), settled ? -1 : int(kLookAgain.count()));
        read_devices();
        if (settled && !sources[0].revents && !sources[1].revents) continue;
        drain(wake_);
        drain(changes_);
        settled = match();
    }
}

void Reader::read_devices() {
    for (auto& [part, reading] : readings_) {
        if (!reading.device) continue;
        std::vector<input::Input> done;
        const bool here = reading.device->read(done);
        hand_over(part, done);
        if (here) continue;
        reading.device.reset();
        tell(part, reading, {});
    }
}

// Has each part's device open if it is plugged in, and no other; false when it should look again soon.
bool Reader::match() {
    std::map<Id, Hardware> parts;
    {
        std::lock_guard lock(mutex_);
        parts = parts_;
    }
    for (auto at = readings_.begin(); at != readings_.end();) {
        auto& [part, reading] = *at;
        const auto wanted = parts.find(part);
        if (wanted != parts.end() && wanted->second == reading.hardware) {
            ++at;
            continue;
        }
        std::vector<input::Input> done;
        if (reading.device) reading.device->let_go(done);
        hand_over(part, done);
        at = readings_.erase(at);
    }
    bool settled = parts.empty() || ::inotify_add_watch(changes_.get(), kInputDir, IN_CREATE | IN_ATTRIB | IN_DELETE) >= 0;
    const std::map<std::string, Hardware> here = plugged_in();
    for (const auto& [part, hardware] : parts) {
        Reading& reading = readings_[part];
        reading.hardware = hardware;
        if (!reading.device && !open(part, reading, here)) settled = false;
    }
    return settled;
}

// False while its device is there and udev may still let it be read.
bool Reader::open(Id part, Reading& reading, const std::map<std::string, Hardware>& here) {
    const auto at = find(here, reading.hardware);
    HardwareState state;
    state.plugged_in = at != here.end();
    std::string why;
    if (state.plugged_in) reading.device = Evdev::open(at->first, why);
    if (reading.device) {
        {
            std::lock_guard lock(mutex_);
            news_.opened[part] = {reading.device->version(), reading.device->descriptor()};
        }
        std::vector<input::Input> held;
        reading.device->look_at_keys(held);
        hand_over(part, held);
    }
    if (why.empty()) {
        reading.refused.reset();
    } else {
        if (!reading.refused) reading.refused = Clock::now();
        if (Clock::now() - *reading.refused < kGranting) return false;
        std::snprintf(state.why, sizeof(state.why), "%s", why.c_str());
    }
    tell(part, reading, state);
    return true;
}

void Reader::tell(Id part, Reading& reading, const HardwareState& state) {
    if (reading.told == state) return;
    reading.told = state;
    std::lock_guard lock(mutex_);
    news_.states[part] = state;
}

void Reader::hand_over(Id part, std::vector<input::Input>& done) {
    std::lock_guard lock(mutex_);
    std::vector<input::Input>& unread = news_.inputs;
    for (input::Input& in : done) {
        in.source = part;
        in.time_ns -= std::min(in.time_ns, began_);
        const bool folded = input::fold(unread, in, [](input::Input& before) { return &before; }, [](const input::Input&) { return true; });
        if (!folded) unread.push_back(in);
    }
}

} // namespace dv::device
