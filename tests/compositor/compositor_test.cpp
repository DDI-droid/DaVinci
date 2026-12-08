// The compositor under the supervisor, as the node runs it: an app's frames out, input in.
#include <doctest/doctest.h>

#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include "davinci/process/display.hpp"
#include "davinci/process/supervisor.hpp"

using namespace dv::process;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

constexpr auto kWait = 15s;
constexpr int kWidth = 320, kHeight = 200;
constexpr uint32_t kColour = 0x336699;
constexpr uint32_t kColourMask = 0x00FFFFFF;

struct Received {
    display::Frame frame;
    std::vector<int> fds;
};

bool receive_frame(int fd, Received& out, std::chrono::milliseconds wait) {
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, int(wait.count())) <= 0) return false;
    char control[CMSG_SPACE(sizeof(int) * display::kMaxPlanes)] = {};
    iovec iov{&out.frame, sizeof(out.frame)};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    if (::recvmsg(fd, &msg, 0) != ssize_t(sizeof(out.frame)) || out.frame.header.kind != display::Kind::Frame) return false;
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        size_t n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        out.fds.resize(n);
        std::memcpy(out.fds.data(), CMSG_DATA(c), n * sizeof(int));
    }
    return true;
}

uint32_t centre_pixel(const Received& r) {
    const auto& f = r.frame;
    size_t size = size_t(f.offsets[0]) + size_t(f.strides[0]) * f.height;
    void* map = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, r.fds[0], 0);
    REQUIRE(map != MAP_FAILED);
    const auto* row = reinterpret_cast<const uint8_t*>(map) + f.offsets[0] + size_t(f.strides[0]) * (f.height / 2);
    uint32_t px;
    std::memcpy(&px, row + (f.width / 2) * sizeof(uint32_t), sizeof(px));
    ::munmap(map, size);
    return px;
}

template <class M>
void send_message(int fd, const M& m) {
    REQUIRE(::send(fd, &m, sizeof(m), MSG_NOSIGNAL) == ssize_t(sizeof(m)));
}

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("compositor: an app's frames reach the node as its own buffer, and keys reach the app") {
    SupervisorSettings settings;
    settings.launcher = DV_PROCESS_LAUNCHER;
    std::string error;
    auto sup = Supervisor::open(settings, &error);
    REQUIRE_MESSAGE(sup, error);
    fs::path log = fs::temp_directory_path() / ("dv_compositor_test_" + std::to_string(::getpid()) + ".log");

    LaunchSpec s;
    s.argv = {DV_COMPOSITOR, "--size", std::to_string(kWidth) + "x" + std::to_string(kHeight), "--", DV_TEST_CLIENT, "336699"};
    s.channels = {{display::kChannelName, display::kChannelEnv}};
    s.log = log.string();
    auto launched = sup->launch(s);
    REQUIRE_MESSAGE(launched.handle, launched.error);
    int fd = sup->channel(launched.handle, display::kChannelName);

    Received frame;
    auto deadline = Clock::now() + kWait;
    bool coloured = false;
    while (!coloured && Clock::now() < deadline) {
        Received r;
        if (!receive_frame(fd, r, 1s)) continue;
        coloured = (centre_pixel(r) & kColourMask) == kColour;
        send_message(fd, display::FrameDone{{display::Kind::FrameDone, sizeof(display::FrameDone)}, r.frame.sequence});
        frame = r;
        for (int f : r.fds) ::close(f);
    }
    CHECK_MESSAGE(coloured, slurp(log.string()));
    CHECK(frame.frame.width == uint32_t(kWidth));
    CHECK(frame.frame.height == uint32_t(kHeight));
    CHECK(slurp(log.string()).find("mapped 320x200") != std::string::npos);

    display::Key k;
    k.code = KEY_A;
    k.pressed = 1;
    send_message(fd, k);
    std::vector<Event> events;
    bool keyed = false;
    for (deadline = Clock::now() + kWait; !keyed && Clock::now() < deadline;) {
        sup->poll(10, events);
        keyed = slurp(log.string()).find("key " + std::to_string(KEY_A) + " 1") != std::string::npos;
    }
    CHECK_MESSAGE(keyed, slurp(log.string()));

    REQUIRE(sup->stop(launched.handle));
    bool ended = false;
    for (deadline = Clock::now() + kWait; !ended && Clock::now() < deadline;) {
        sup->poll(10, events);
        for (const auto& e : events) ended = ended || e.kind == Event::Kind::Ended;
    }
    CHECK(ended);
    fs::remove(log);
}
