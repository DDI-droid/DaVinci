// The compositor under the supervisor, as the node runs it: an app's frames out, input in.
#include <doctest/doctest.h>

#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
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
constexpr auto kQuick = 3s;
constexpr auto kLongGrace = 20s;
constexpr int kWidth = 320, kHeight = 200;
constexpr int kResizedWidth = 400, kResizedHeight = 300;
constexpr const char* kColour = "336699";
constexpr uint32_t kColourValue = 0x336699;
constexpr uint32_t kColourMask = 0x00FFFFFF;
constexpr int kAppCode = 7;

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

uint32_t centre_pixel(const display::ReceivedFrame& r) {
    const auto& f = r.frame;
    size_t size = size_t(f.offsets[0]) + size_t(f.strides[0]) * f.height;
    void* map = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, r.fds[0].get(), 0);
    REQUIRE(map != MAP_FAILED);
    const auto* row = static_cast<const uint8_t*>(map) + f.offsets[0] + size_t(f.strides[0]) * (f.height / 2);
    uint32_t px;
    std::memcpy(&px, row + (f.width / 2) * sizeof(uint32_t), sizeof(px));
    ::munmap(map, size);
    return px;
}

template <class M>
void send_message(int fd, const M& m) {
    REQUIRE(::send(fd, &m, sizeof(m), MSG_NOSIGNAL) == ssize_t(sizeof(m)));
}

// One app under its own compositor, launched by the supervisor.
struct Rig {
    std::unique_ptr<Supervisor> sup;
    std::vector<Event> events;
    fs::path log;
    Handle h;
    int display = -1;

    explicit Rig(std::vector<std::string> app, std::vector<std::string> options = {}) {
        SupervisorSettings settings;
        settings.launcher = DV_PROCESS_LAUNCHER;
        std::string error;
        sup = Supervisor::open(settings, &error);
        REQUIRE_MESSAGE(sup, error);
        log = fs::temp_directory_path() / ("dv_compositor_test_" + std::to_string(::getpid()) + ".log");
        fs::remove(log);
        LaunchSpec s;
        s.argv = {DV_COMPOSITOR, "--size", std::to_string(kWidth) + "x" + std::to_string(kHeight)};
        s.argv.insert(s.argv.end(), options.begin(), options.end());
        s.argv.push_back("--");
        s.argv.push_back(DV_TEST_CLIENT);
        s.argv.insert(s.argv.end(), app.begin(), app.end());
        s.channels = {{display::kChannelName, display::kChannelEnv}};
        s.log = log.string();
        auto launched = sup->launch(s);
        REQUIRE_MESSAGE(launched.handle, launched.error);
        h = launched.handle;
        display = sup->channel(h, display::kChannelName);
    }
    ~Rig() {
        sup.reset();
        fs::remove(log);
    }

    std::string output() const { return slurp(log.string()); }

    bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = kWait) {
        for (auto deadline = Clock::now() + limit; !done();) {
            if (Clock::now() > deadline) return false;
            sup->poll(10, events);
        }
        return true;
    }

    std::optional<display::ReceivedFrame> next_frame(bool acknowledge = true) {
        std::optional<display::ReceivedFrame> got;
        until([&] {
            pollfd p{display, POLLIN, 0};
            if (::poll(&p, 1, 0) <= 0) return false;
            std::string error;
            got = display::receive_frame(display, &error);
            REQUIRE_MESSAGE((got || error.empty()), error);
            return got.has_value();
        });
        if (got && acknowledge) send_message(display, display::FrameDone{{display::Kind::FrameDone, sizeof(display::FrameDone)}, got->frame.sequence});
        return got;
    }

    const Event* ended() const {
        for (const auto& e : events) {
            if (e.process == h && e.kind == Event::Kind::Ended) return &e;
        }
        return nullptr;
    }

    const Event& wait_end() {
        REQUIRE(until([&] { return ended() != nullptr; }));
        return *ended();
    }
};

} // namespace

TEST_CASE("compositor: an app's frames reach the node as its own buffer, and keys and buttons reach the app") {
    Rig r({"show", kColour});
    bool coloured = false;
    for (auto deadline = Clock::now() + kWait; !coloured && Clock::now() < deadline;) {
        auto f = r.next_frame();
        REQUIRE(f);
        coloured = (centre_pixel(*f) & kColourMask) == kColourValue;
        CHECK(f->frame.width == uint32_t(kWidth));
        CHECK(f->frame.height == uint32_t(kHeight));
    }
    CHECK_MESSAGE(coloured, r.output());
    CHECK(r.output().find("mapped 320x200") != std::string::npos);

    display::Key k;
    k.code = KEY_A;
    k.pressed = 1;
    send_message(r.display, k);
    CHECK(r.until([&] { return r.output().find("key " + std::to_string(KEY_A) + " 1") != std::string::npos; }));

    display::PointerMotion m;
    m.x = kWidth / 2;
    m.y = kHeight / 2;
    send_message(r.display, m);
    display::PointerButton b;
    b.button = BTN_LEFT;
    b.pressed = 1;
    send_message(r.display, b);
    CHECK(r.until([&] { return r.output().find("button " + std::to_string(BTN_LEFT) + " 1") != std::string::npos; }));
}

TEST_CASE("compositor: the app inherits no fd beyond stdin, stdout and stderr") {
    Rig r({"fds", kColour});
    REQUIRE(r.until([&] { return r.output().find("mapped") != std::string::npos; }));
    std::string out = r.output();
    CHECK(out.find("fd 0\nfd 1\nfd 2\n") == 0);
    CHECK(out.find("fd 3") == std::string::npos);
}

TEST_CASE("compositor: the app starts with no blocked signals, so stop reaches its SIGTERM handler") {
    Rig r({"term", kColour});
    REQUIRE(r.until([&] { return r.output().find("mapped") != std::string::npos; }));
    CHECK(r.output().find("SigBlk:\t0000000000000000") != std::string::npos);
    auto start = Clock::now();
    REQUIRE(r.sup->stop(r.h, kLongGrace));
    r.wait_end();
    CHECK(Clock::now() - start < kQuick);
    CHECK(r.output().find("term\n") != std::string::npos);
}

TEST_CASE("compositor: the tree ends the way the app ended") {
    SUBCASE("an exit code") {
        Rig r({"exit", kColour, std::to_string(kAppCode)});
        CHECK(r.wait_end().status == ExitStatus{kAppCode, 0});
    }
    SUBCASE("a signal") {
        Rig r({"signal", kColour});
        CHECK(r.wait_end().status == ExitStatus{0, SIGUSR1});
    }
    SUBCASE("the node closing the display") {
        Rig r({"show", kColour});
        REQUIRE(r.until([&] { return r.output().find("mapped") != std::string::npos; }));
        ::shutdown(r.display, SHUT_RDWR);
        CHECK(r.wait_end().status == ExitStatus{display::kDisplayClosedExit, 0});
    }
}

TEST_CASE("compositor: with --outlives-app the display stays while what a launcher started runs") {
    Rig r({"launcher", kColour}, {"--outlives-app"});
    REQUIRE(r.until([&] { return r.output().find("launched") != std::string::npos; }));
    REQUIRE(r.until([&] { return r.output().find("mapped") != std::string::npos; }));
    auto f = r.next_frame();
    REQUIRE(f);
    CHECK((centre_pixel(*f) & kColourMask) == kColourValue);
    CHECK(r.sup->state(r.h) == State::Running);
    REQUIRE(r.sup->stop(r.h));
    r.wait_end();
}

TEST_CASE("compositor: frames the node never returns are released after the timeout") {
    Rig r({"animate", kColour});
    size_t frames = 0;
    for (auto deadline = Clock::now() + kWait; frames <= display::kMaxFramesInFlight && Clock::now() < deadline;) {
        if (r.next_frame(false)) ++frames;
    }
    CHECK(frames > display::kMaxFramesInFlight);
}

TEST_CASE("compositor: a resize out of range is ignored and one in range changes the output") {
    Rig r({"show", kColour});
    REQUIRE(r.next_frame());
    send_message(r.display, display::Resize{{display::Kind::Resize, sizeof(display::Resize)}, UINT32_MAX, uint32_t(kHeight)});
    send_message(r.display, display::Resize{{display::Kind::Resize, sizeof(display::Resize)}, display::kMaxDimension + 1, 1});
    send_message(r.display, display::Resize{{display::Kind::Resize, sizeof(display::Resize)}, kResizedWidth, kResizedHeight});
    bool resized = false;
    for (auto deadline = Clock::now() + kWait; !resized && Clock::now() < deadline;) {
        auto f = r.next_frame();
        REQUIRE(f);
        resized = f->frame.width == uint32_t(kResizedWidth) && f->frame.height == uint32_t(kResizedHeight);
    }
    CHECK(resized);
    CHECK(r.sup->state(r.h) == State::Running);
}
