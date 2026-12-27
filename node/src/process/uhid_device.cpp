#include "davinci/process/uhid_device.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uhid.h>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fstream>

#include "davinci/process/launcher.hpp"

namespace dv::process {

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kInputClass = "/sys/class/input";
constexpr const char* kHidrawClass = "/sys/class/hidraw";
constexpr const char* kInputDevicePrefix = "input";
constexpr const char* kHidrawPrefix = "hidraw";
constexpr const char* kNodePrefixes[] = {"event", "js"};
constexpr const char* kPhys = "davinci";
// A node udev has not made usable yet is looked at again this often, besides each change in /dev/input.
constexpr std::chrono::milliseconds kRecheck{50};
constexpr size_t kInotifyBuffer = 4096;

std::string new_unique() {
    static std::atomic<uint64_t> next{1};
    return "davinci-" + std::to_string(::getpid()) + "-" + std::to_string(next++);
}

template <size_t N>
void put_text(uint8_t (&field)[N], const std::string& text) {
    std::memcpy(field, text.data(), std::min(text.size(), N - 1));
}

std::string first_line(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    return line;
}

bool starts_with(const std::string& s, const char* prefix) { return s.compare(0, std::strlen(prefix), prefix) == 0; }

bool is_node_name(const std::string& name) {
    return std::any_of(std::begin(kNodePrefixes), std::end(kNodePrefixes), [&](const char* p) { return starts_with(name, p); });
}

std::string hidraw_unique(const std::string& dir) {
    std::string unique = first_line(dir + "/device/uniq");
    if (!unique.empty()) return unique;
    unique = first_line(dir + "/uniq");
    if (!unique.empty()) return unique;
    std::ifstream uevent(dir + "/device/uevent");
    for (std::string line; std::getline(uevent, line);) {
        constexpr const char* kUniqueProperty = "HID_UNIQ=";
        if (starts_with(line, kUniqueProperty)) return line.substr(std::strlen(kUniqueProperty));
    }
    return {};
}

std::vector<std::string> entries(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (dirent* e = ::readdir(d)) out.emplace_back(e->d_name);
        ::closedir(d);
    }
    return out;
}

bool usable(const std::vector<std::string>& nodes) {
    bool has_event = std::any_of(nodes.begin(), nodes.end(), [](const std::string& n) { return n.find("/event") != std::string::npos; });
    return has_event && std::all_of(nodes.begin(), nodes.end(), [](const std::string& n) {
        return starts_with(n, "/dev/hidraw") || ::access(n.c_str(), R_OK | W_OK) == 0;
    });
}

void drain(int fd) {
    char buf[kInotifyBuffer];
    while (::read(fd, buf, sizeof(buf)) > 0) {}
}

} // namespace

std::shared_ptr<UhidDevice> UhidDevice::create(const input::HidDescription& description, std::span<const std::byte> descriptor, std::string* error) {
    const std::string name(description.name, ::strnlen(description.name, sizeof(description.name)));
    auto fail = [&](const std::string& why) -> std::shared_ptr<UhidDevice> {
        if (error) *error = why;
        return nullptr;
    };
    uhid_create2_req c{};
    std::vector<hid::Field> fields;
    if (descriptor.size() > sizeof(c.rd_data) || !hid::read({reinterpret_cast<const uint8_t*>(descriptor.data()), descriptor.size()}, fields)) {
        return fail("the input device " + name + " has a descriptor no HID driver reads");
    }
    Fd fd(::open(kUhidPath, O_RDWR | O_CLOEXEC | O_NONBLOCK));
    if (!fd) return fail(std::string("cannot open ") + kUhidPath + " (the node's user needs a udev rule for it): " + std::strerror(errno));
    std::string unique = new_unique();
    put_text(c.name, name);
    put_text(c.phys, kPhys);
    put_text(c.uniq, unique);
    c.rd_size = uint16_t(descriptor.size());
    std::memcpy(c.rd_data, descriptor.data(), descriptor.size());
    c.bus = BUS_USB;
    c.vendor = description.vendor;
    c.product = description.product;
    c.version = description.version;
    uhid_event ev{};
    ev.type = UHID_CREATE2;
    std::memcpy(&ev.u.create2, &c, sizeof(c));
    if (::write(fd.get(), &ev, sizeof(ev)) != ssize_t(sizeof(ev))) return fail("cannot create the input device " + name + ": " + std::strerror(errno));
    return std::shared_ptr<UhidDevice>(new UhidDevice(std::move(fd), std::move(unique), std::move(fields)));
}

void UhidDevice::set(const hid::Value& control) {
    const auto field = std::find_if(fields_.begin(), fields_.end(), [&](const hid::Field& f) {
        return f.kind == hid::Field::Kind::Input && std::find(f.usages.begin(), f.usages.end(), control.usage) != f.usages.end();
    });
    if (field == fields_.end()) return;
    const auto moved = std::find_if(controls_.begin(), controls_.end(), [&](const hid::Value& c) { return c.usage == control.usage; });
    if (moved == controls_.end()) controls_.push_back(control);
    else moved->value = control.value;

    const std::vector<uint8_t> report = hid::pack(fields_, field->report_id, controls_);
    uhid_event ev{};
    ev.type = UHID_INPUT2;
    ev.u.input2.size = uint16_t(std::min(report.size(), sizeof(ev.u.input2.data)));
    std::memcpy(ev.u.input2.data, report.data(), ev.u.input2.size);
    [[maybe_unused]] ssize_t n = ::write(fd_.get(), &ev, sizeof(ev));
}

std::optional<input::OutputReport> UhidDevice::read() const {
    uhid_event ev{};
    while (::read(fd_.get(), &ev, sizeof(ev)) > 0) {
        if (ev.type != UHID_OUTPUT) continue;
        input::OutputReport report;
        report.size = uint32_t(std::min<size_t>(ev.u.output.size, sizeof(report.bytes)));
        std::memcpy(report.bytes, ev.u.output.data, report.size);
        return report;
    }
    return std::nullopt;
}

// Event, joystick and hidraw nodes of the input devices the kernel made for this one.
std::vector<std::string> UhidDevice::nodes() const {
    std::vector<std::string> out;
    for (const auto& device : entries(kInputClass)) {
        std::string dir = std::string(kInputClass) + "/" + device;
        if (!starts_with(device, kInputDevicePrefix) || first_line(dir + "/uniq") != unique_) continue;
        for (const auto& child : entries(dir)) {
            if (is_node_name(child)) out.push_back(std::string(kInputDir) + "/" + child);
        }
    }
    for (const auto& device : entries(kHidrawClass)) {
        std::string dir = std::string(kHidrawClass) + "/" + device;
        if (!starts_with(device, kHidrawPrefix)) continue;
        if (hidraw_unique(dir) == unique_) out.push_back(std::string("/dev/") + device);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> UhidDevice::wait_for_nodes(std::chrono::milliseconds limit) const {
    Fd changes(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK));
    if (changes) ::inotify_add_watch(changes.get(), kInputDir, IN_CREATE | IN_ATTRIB);
    for (auto deadline = Clock::now() + limit;;) {
        auto found = nodes();
        if (usable(found)) return found;
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) return {};
        pollfd p{changes.get(), POLLIN, 0};
        ::poll(&p, changes ? 1 : 0, int(std::min(left, kRecheck).count()));
        if (changes) drain(changes.get());
    }
}

} // namespace dv::process
