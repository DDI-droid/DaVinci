#include "davinci/process/pad.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uhid.h>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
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
// pid.codes, the open-source vendor id, and its first test product id.
constexpr uint16_t kOpenVendor = 0x1209;
constexpr uint16_t kTestProduct = 0x0001;
constexpr uint32_t kGenericVersion = 1;
constexpr uint8_t kLastHat = 7;
constexpr uint8_t kNibbleMask = 0x0F;
constexpr unsigned kByteBits = 8;
constexpr unsigned kByteMask = 0xFF;
// A node udev has not made usable yet is looked at again this often, besides each change in /dev/input.
constexpr std::chrono::milliseconds kRecheck{50};
constexpr size_t kInotifyBuffer = 4096;

// Game Pad: buttons 1-16, a hat (4 bits and 4 of padding), X Y Rx Ry as 16-bit signed, Z Rz as 8-bit unsigned.
const std::vector<uint8_t> kGenericDescriptor = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,                         // Generic Desktop, Game Pad, Application
    0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, // Buttons 1-16, 0..1
    0x75, 0x01, 0x95, 0x10, 0x81, 0x02,                         // 16 x 1 bit, Input
    0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07,             // Hat switch, 0..7
    0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14,                   // 0..315 degrees
    0x75, 0x04, 0x95, 0x01, 0x81, 0x42,                         // 4 bits, Input with a null state
    0x45, 0x00, 0x65, 0x00,                                     // physical range and unit reset
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03,                         // 4 bits of padding
    0x09, 0x30, 0x09, 0x31, 0x09, 0x33, 0x09, 0x34,             // X, Y, Rx, Ry
    0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F,                         // -32768..32767
    0x75, 0x10, 0x95, 0x04, 0x81, 0x02,                         // 4 x 16 bits, Input
    0x09, 0x32, 0x09, 0x35, 0x15, 0x00, 0x26, 0xFF, 0x00,       // Z, Rz, 0..255
    0x75, 0x08, 0x95, 0x02, 0x81, 0x02,                         // 2 x 8 bits, Input
    0xC0,                                                       // End Collection
};

void put16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(uint8_t(v & kByteMask));
    out.push_back(uint8_t(v >> kByteBits));
}

std::vector<uint8_t> encode_generic(const GamepadState& s) {
    std::vector<uint8_t> report;
    put16(report, s.buttons);
    report.push_back(uint8_t(std::min(s.hat, GamepadState::kHatCentred) & kNibbleMask));
    for (int16_t axis : {s.left_x, s.left_y, s.right_x, s.right_y}) put16(report, uint16_t(axis));
    report.push_back(s.left_trigger);
    report.push_back(s.right_trigger);
    return report;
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

const PadKind& generic_gamepad() {
    static const PadKind kind{"gamepad", kOpenVendor, kTestProduct, kGenericVersion, kGenericDescriptor, encode_generic};
    return kind;
}

const PadKind* find_pad_kind(const std::string& name) {
    return name == generic_gamepad().name ? &generic_gamepad() : nullptr;
}

std::unique_ptr<Pad> Pad::create(const PadKind& kind, const std::string& unique, std::string* error) {
    auto fail = [&](const std::string& why) -> std::unique_ptr<Pad> {
        if (error) *error = why + ": " + std::strerror(errno);
        return nullptr;
    };
    Fd fd(::open(kUhidPath, O_RDWR | O_CLOEXEC | O_NONBLOCK));
    if (!fd) return fail(std::string("cannot open ") + kUhidPath + " (the node's user needs a udev rule for it)");
    uhid_create2_req c{};
    if (kind.descriptor.size() > sizeof(c.rd_data)) {
        errno = EINVAL;
        return fail("the descriptor of pad kind " + kind.name + " is too long");
    }
    put_text(c.name, "DaVinci " + kind.name);
    put_text(c.phys, kPhys);
    put_text(c.uniq, unique);
    c.rd_size = uint16_t(kind.descriptor.size());
    std::memcpy(c.rd_data, kind.descriptor.data(), kind.descriptor.size());
    c.bus = BUS_USB;
    c.vendor = kind.vendor;
    c.product = kind.product;
    c.version = kind.version;
    uhid_event ev{};
    ev.type = UHID_CREATE2;
    std::memcpy(&ev.u.create2, &c, sizeof(c));
    if (::write(fd.get(), &ev, sizeof(ev)) != ssize_t(sizeof(ev))) return fail("cannot create pad " + unique);
    return std::unique_ptr<Pad>(new Pad(kind, std::move(fd), unique));
}

// The kernel's own events (start, open, close) carry nothing a plain gamepad needs; they are read and dropped.
bool Pad::send(const GamepadState& state) const {
    drain(fd_.get());
    std::vector<uint8_t> report = kind_.encode(state);
    uhid_event ev{};
    ev.type = UHID_INPUT2;
    if (report.size() > sizeof(ev.u.input2.data)) return false;
    ev.u.input2.size = uint16_t(report.size());
    std::memcpy(ev.u.input2.data, report.data(), report.size());
    return ::write(fd_.get(), &ev, sizeof(ev)) == ssize_t(sizeof(ev));
}

// Event, joystick and hidraw nodes of the input devices the kernel made for this pad.
std::vector<std::string> Pad::nodes() const {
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

std::vector<std::string> Pad::wait_for_nodes(std::chrono::milliseconds limit) const {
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
