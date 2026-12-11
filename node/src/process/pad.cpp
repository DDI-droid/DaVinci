#include "davinci/process/pad.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <linux/uhid.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fstream>
#include <set>

#include "davinci/process/launcher.hpp"

namespace dv::process {

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kHidDevices = "/sys/bus/hid/devices";
constexpr const char* kPhysKey = "HID_PHYS=";
constexpr const char* kInputChildren = "/input";
constexpr const char* kRawChildren = "/hidraw";
constexpr const char* kEventPrefix = "event";
constexpr const char* kJoystickPrefix = "js";
constexpr const char* kDevDir = "/dev/";
constexpr const char* kSysDir = "/sys";
// The kernel's own uevents (not udev's), and the action the driver core sends once a driver's probe has finished.
constexpr uint32_t kKernelUevents = 1;
constexpr const char* kBindAction = "bind@";
constexpr size_t kUeventBuffer = 8192;
// INPUT_PROP_* bits as /sys/class/input/*/properties shows them, which udev's input_id reads too.
constexpr unsigned long kPropPointer = 1ul << INPUT_PROP_POINTER;
constexpr unsigned long kPropButtonpad = 1ul << INPUT_PROP_BUTTONPAD;
constexpr unsigned long kPropAccelerometer = 1ul << INPUT_PROP_ACCELEROMETER;
constexpr unsigned long kEventKeys = 1ul << EV_KEY, kEventAxes = 1ul << EV_ABS;
constexpr int kHexBase = 16;
// A node udev has not made usable yet is looked at again this often, besides each change in /dev/input.
constexpr std::chrono::milliseconds kRecheck{50};
constexpr size_t kInotifyBuffer = 4096;
constexpr int kServeEvents = 4;
constexpr uint64_t kTagDevice = 0, kTagStop = 1, kTagTimer = 2;
constexpr long kNanosPerMilli = 1000000;
constexpr long kMillisPerSecond = 1000;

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

std::vector<std::string> entries(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.') out.emplace_back(e->d_name);
        }
        ::closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool has_line(const std::string& path, const std::string& wanted) {
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        if (line == wanted) return true;
    }
    return false;
}

// As udev's input_id: accelerometers and touchpads by their input properties, devices with neither keys nor axes
// (a headset jack's switches) as plain input, everything else a joystick.
NodeClass input_class(const std::string& input_dir) {
    unsigned long props = std::strtoul(first_line(input_dir + "/properties").c_str(), nullptr, kHexBase);
    unsigned long events = std::strtoul(first_line(input_dir + "/capabilities/ev").c_str(), nullptr, kHexBase);
    if (props & kPropAccelerometer) return NodeClass::Accelerometer;
    if (props & (kPropPointer | kPropButtonpad)) return NodeClass::Touchpad;
    if (!(events & (kEventKeys | kEventAxes))) return NodeClass::Other;
    return NodeClass::Joystick;
}

void drain(int fd) {
    char buf[kInotifyBuffer];
    while (::read(fd, buf, sizeof(buf)) > 0) {}
}

bool epoll_in(int epoll, int fd, uint64_t tag) {
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = tag;
    return ::epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &ev) == 0;
}

void notify(int eventfd) {
    uint64_t one = 1;
    [[maybe_unused]] ssize_t n = ::write(eventfd, &one, sizeof(one));
}

bool write_event(int fd, const uhid_event& ev) { return ::write(fd, &ev, sizeof(ev)) == ssize_t(sizeof(ev)); }

// Listens for the kernel's device events, opened before the pad exists so its driver's bind cannot be missed.
Fd open_uevents() {
    Fd fd(::socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT));
    sockaddr_nl address{};
    address.nl_family = AF_NETLINK;
    address.nl_groups = kKernelUevents;
    if (fd && ::bind(fd.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) fd.reset();
    return fd;
}

// The device paths the driver core has bound a driver to since the last read.
void read_binds(int uevents, std::set<std::string>& bound) {
    char buf[kUeventBuffer];
    for (ssize_t n; (n = ::recv(uevents, buf, sizeof(buf) - 1, 0)) > 0;) {
        buf[n] = 0; // the first string is "action@devpath"
        if (starts_with(buf, kBindAction)) bound.insert(buf + std::strlen(kBindAction));
    }
}

} // namespace

Pad::Pad(const PadKind& kind, Fd device, std::string unique)
    : kind_(kind), device_(std::move(device)), unique_(std::move(unique)), protocol_(kind.make(unique_)) {}

std::unique_ptr<Pad> Pad::create(const PadKind& kind, const std::string& unique, std::string* error) {
    auto fail = [&](const std::string& why) -> std::unique_ptr<Pad> {
        if (error) *error = why + ": " + std::strerror(errno);
        return nullptr;
    };
    Fd uevents = open_uevents();
    if (!uevents) return fail("cannot listen for the kernel's device events");
    Fd fd(::open(kUhidPath, O_RDWR | O_CLOEXEC | O_NONBLOCK));
    if (!fd) return fail(std::string("cannot open ") + kUhidPath + " (the node's user needs a udev rule for it)");
    uhid_create2_req c{};
    if (kind.descriptor.size() > sizeof(c.rd_data)) {
        errno = EINVAL;
        return fail("the descriptor of pad kind " + kind.name + " is too long");
    }
    put_text(c.name, "DaVinci " + kind.name);
    put_text(c.phys, unique);
    put_text(c.uniq, unique);
    c.rd_size = uint16_t(kind.descriptor.size());
    std::memcpy(c.rd_data, kind.descriptor.data(), kind.descriptor.size());
    c.bus = BUS_USB;
    c.vendor = kind.vendor;
    c.product = kind.product;
    c.version = kind.version;
    std::unique_ptr<Pad> pad(new Pad(kind, std::move(fd), unique));
    pad->uevents_ = std::move(uevents);
    // The thread runs before the device exists, since the driver's probe asks it questions.
    if (!pad->start()) return fail("cannot serve pad " + unique);
    uhid_event ev{};
    ev.type = UHID_CREATE2;
    std::memcpy(&ev.u.create2, &c, sizeof(c));
    if (!write_event(pad->device_.get(), ev)) return fail("cannot create pad " + unique);
    return pad;
}

bool Pad::start() {
    feedback_ready_ = Fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    stop_ = Fd(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
    if (!feedback_ready_ || !stop_) return false;
    if (kind_.cadence.count() > 0) {
        timer_ = Fd(::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK));
        long ms = long(kind_.cadence.count());
        timespec period{ms / kMillisPerSecond, (ms % kMillisPerSecond) * kNanosPerMilli};
        itimerspec every{period, period};
        if (!timer_ || ::timerfd_settime(timer_.get(), 0, &every, nullptr) != 0) return false;
    }
    thread_ = std::thread([this] { serve(); });
    return true;
}

Pad::~Pad() {
    if (thread_.joinable()) {
        notify(stop_.get());
        thread_.join();
    }
}

void Pad::serve() {
    Fd epoll(::epoll_create1(EPOLL_CLOEXEC));
    if (!epoll || !epoll_in(epoll.get(), device_.get(), kTagDevice) || !epoll_in(epoll.get(), stop_.get(), kTagStop)) return;
    if (timer_ && !epoll_in(epoll.get(), timer_.get(), kTagTimer)) return;
    for (;;) {
        epoll_event evs[kServeEvents];
        int n = ::epoll_wait(epoll.get(), evs, kServeEvents, -1);
        for (int i = 0; i < n; ++i) {
            uint64_t tag = evs[i].data.u64;
            if (tag == kTagStop) return;
            if (tag == kTagDevice) handle_events();
            if (tag == kTagTimer) {
                drain(timer_.get());
                std::lock_guard lock(mutex_);
                write_input(protocol_->input(state_));
            }
        }
    }
}

// Requests from the drivers are answered at once: each holds its driver up to 5 s, and others queue behind it.
void Pad::handle_events() {
    uhid_event ev{};
    while (::read(device_.get(), &ev, sizeof(ev)) > 0) {
        switch (ev.type) {
        case UHID_GET_REPORT:
            answer_feature(ev.u.get_report.id, ev.u.get_report.rnum, ev.u.get_report.rtype);
            break;
        case UHID_SET_REPORT:
            answer_set(ev.u.set_report.id, {ev.u.set_report.data, std::min<size_t>(ev.u.set_report.size, UHID_DATA_MAX)});
            break;
        case UHID_OUTPUT:
            take_output({ev.u.output.data, std::min<size_t>(ev.u.output.size, UHID_DATA_MAX)});
            break;
        default: // start, stop, open and close carry nothing a pad needs
            break;
        }
    }
}

void Pad::answer_feature(uint32_t request, uint8_t number, uint8_t type) {
    uhid_event reply{};
    reply.type = UHID_GET_REPORT_REPLY;
    reply.u.get_report_reply.id = request;
    std::optional<PadReport> report;
    {
        std::lock_guard lock(mutex_);
        if (type == UHID_FEATURE_REPORT) report = protocol_->feature(number);
    }
    if (report && report->size() <= UHID_DATA_MAX) {
        reply.u.get_report_reply.size = uint16_t(report->size());
        std::memcpy(reply.u.get_report_reply.data, report->data(), report->size());
    } else {
        reply.u.get_report_reply.err = EIO;
    }
    write_event(device_.get(), reply);
}

void Pad::answer_set(uint32_t request, std::span<const uint8_t> report) {
    take_output(report);
    uhid_event reply{};
    reply.type = UHID_SET_REPORT_REPLY;
    reply.u.set_report_reply.id = request;
    write_event(device_.get(), reply);
}

void Pad::take_output(std::span<const uint8_t> report) {
    std::lock_guard lock(mutex_);
    PadFeedback before = feedback_;
    for (const PadReport& answer : protocol_->output(report, state_, feedback_)) write_input(answer);
    if (feedback_ == before) return;
    feedback_changed_ = true;
    notify(feedback_ready_.get());
}

bool Pad::write_input(const PadReport& report) {
    uhid_event ev{};
    ev.type = UHID_INPUT2;
    if (report.size() > sizeof(ev.u.input2.data)) return false;
    ev.u.input2.size = uint16_t(report.size());
    std::memcpy(ev.u.input2.data, report.data(), report.size());
    return write_event(device_.get(), ev);
}

bool Pad::send(const GamepadState& state) {
    std::lock_guard lock(mutex_);
    state_ = state;
    return kind_.cadence.count() > 0 || write_input(protocol_->input(state_));
}

std::optional<PadFeedback> Pad::take_feedback() {
    std::lock_guard lock(mutex_);
    drain(feedback_ready_.get());
    if (!feedback_changed_) return std::nullopt;
    feedback_changed_ = false;
    return feedback_;
}

// The HID device the kernel made of this pad, found by its phys, which drivers keep while they rewrite uniq.
std::optional<std::string> Pad::hid_device_dir() const {
    for (const auto& name : entries(kHidDevices)) {
        std::string dir = std::string(kHidDevices) + "/" + name;
        if (has_line(dir + "/uevent", kPhysKey + unique_)) return dir;
    }
    return std::nullopt;
}

// Every input device the driver made, each with its event node, and the hidraw node; empty if one is missing.
std::vector<PadNode> Pad::nodes() const {
    auto dir = hid_device_dir();
    if (!dir) return {};
    auto inputs = entries(*dir + kInputChildren);
    std::vector<PadNode> out;
    for (const auto& input : inputs) {
        std::string input_dir = *dir + kInputChildren + "/" + input;
        NodeClass kind = input_class(input_dir);
        bool has_event = false;
        for (const auto& child : entries(input_dir)) {
            has_event = has_event || starts_with(child, kEventPrefix);
            if (starts_with(child, kEventPrefix) || starts_with(child, kJoystickPrefix)) {
                out.push_back({std::string(kInputDir) + "/" + child, kind});
            }
        }
        if (!has_event) return {};
    }
    auto raw = entries(*dir + kRawChildren);
    if (raw.empty()) return {};
    for (const auto& node : raw) out.push_back({kDevDir + node, NodeClass::Raw});
    return out;
}

// Bound means the driver's probe has finished, so every input device it makes exists; udev may still be setting the
// nodes' permissions.
std::vector<PadNode> Pad::wait_for_nodes(std::chrono::milliseconds limit) {
    Fd changes(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK));
    if (changes) ::inotify_add_watch(changes.get(), kInputDir, IN_CREATE | IN_ATTRIB);
    std::set<std::string> bound;
    auto is_bound = [&] {
        read_binds(uevents_.get(), bound);
        auto dir = hid_device_dir();
        char real[PATH_MAX];
        return dir && ::realpath(dir->c_str(), real) && bound.count(real + std::strlen(kSysDir)) > 0;
    };
    auto usable = [](const std::vector<PadNode>& found) {
        return !found.empty() && std::all_of(found.begin(), found.end(), [](const PadNode& n) {
            return ::access(n.path.c_str(), R_OK | W_OK) == 0;
        });
    };
    for (auto deadline = Clock::now() + limit;;) {
        if (is_bound()) {
            auto found = nodes();
            if (usable(found)) {
                uevents_.reset();
                return found;
            }
        }
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (left.count() <= 0) return {};
        pollfd p[] = {{changes.get(), POLLIN, 0}, {uevents_.get(), POLLIN, 0}};
        ::poll(p, std::size(p), int(std::min(left, kRecheck).count()));
        if (changes) drain(changes.get());
    }
}

} // namespace dv::process
