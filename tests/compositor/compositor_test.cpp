// The compositor under the supervisor, as the node runs it: an app's frames out, input in.
#include <doctest/doctest.h>

#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <variant>
#include <vector>

#include "../process/vk_frames.hpp"
#include "davinci/process/display.hpp"
#include "davinci/process/hook.hpp"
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
constexpr size_t kKeptFrames = 4;
// Longer than a second finger waits to be one of two that scroll.
constexpr auto kOneFinger = 200ms;
// What the test app asks for in its modes (tests/compositor/client.cpp).
constexpr double kHintX = 11, kHintY = 22;
constexpr double kRegionLow = 10, kRegionHigh = 50;
constexpr uint32_t kCursorSide = 16;
constexpr int32_t kHotspotX = 3, kHotspotY = 4;

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

uint32_t pixel(int fd, size_t offset, uint32_t stride, uint32_t width, uint32_t height) {
    size_t size = offset + size_t(stride) * height;
    void* map = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    REQUIRE(map != MAP_FAILED);
    const auto* row = static_cast<const uint8_t*>(map) + offset + size_t(stride) * (height / 2);
    uint32_t px;
    std::memcpy(&px, row + (width / 2) * sizeof(uint32_t), sizeof(px));
    ::munmap(map, size);
    return px;
}

// Every pixel of a cursor's picture, after its size.
std::vector<uint32_t> picture_of(const display::ReceivedCursor& c) {
    REQUIRE(c.cursor.kind == display::CursorKind::Image);
    std::vector<uint32_t> all{c.cursor.width, c.cursor.height};
    for (uint32_t y = 0; y < c.cursor.height; ++y)
        for (uint32_t x = 0; x < c.cursor.width; ++x) {
            uint32_t p = 0;
            REQUIRE(::pread(c.image.get(), &p, sizeof(p), off_t(y * c.cursor.stride + x * sizeof(p))) == ssize_t(sizeof(p)));
            all.push_back(p);
        }
    return all;
}

uint32_t centre_pixel(const display::ReceivedFrame& r) {
    const auto& f = r.frame;
    return pixel(r.fds[0].get(), f.offsets[0], f.strides[0], f.width, f.height);
}

template <class M>
void send_message(int fd, const M& m) {
    REQUIRE(::send(fd, &m, sizeof(m), MSG_NOSIGNAL) == ssize_t(sizeof(m)));
}

void tap(int fd, uint32_t code) {
    display::Key k;
    k.code = code;
    k.pressed = 1;
    send_message(fd, k);
    k.pressed = 0;
    send_message(fd, k);
}

void send_text(int fd, const display::TextEdit& edit) {
    auto packet = display::text_message(edit);
    REQUIRE(packet);
    REQUIRE(::send(fd, packet->data(), packet->size(), MSG_NOSIGNAL) == ssize_t(packet->size()));
}

display::Keymap layout(const char* name) {
    display::Keymap m;
    std::strncpy(m.layout, name, sizeof(m.layout) - 1);
    return m;
}

display::Pen pen(uint32_t flags, double x, double y) {
    display::Pen p;
    p.flags = flags;
    p.x = x;
    p.y = y;
    return p;
}

display::Touch touch(display::TouchPhase phase, int32_t id, double x, double y, bool more = false) {
    display::Touch t;
    t.phase = phase;
    t.id = id;
    t.x = x;
    t.y = y;
    t.more = more ? 1 : 0;
    return t;
}

// One app under its own compositor, launched by the supervisor; everything the compositor sends is collected.
struct Rig {
    std::unique_ptr<Supervisor> sup;
    std::vector<Event> events;
    fs::path log;
    Handle h;
    int display = -1;
    bool acknowledge = true;
    bool closed = false;
    std::vector<display::ReceivedFrame> frames;
    size_t came = 0;
    std::vector<display::ReceivedCursor> cursors;
    std::vector<display::PointerState> pointers;

    // `extend` adds what the app needs beyond the display, such as its own channels or a Vulkan layer.
    explicit Rig(std::vector<std::string> app, std::vector<std::string> options = {}, const char* client = DV_TEST_CLIENT,
                 const std::function<void(LaunchSpec&)>& extend = {}) {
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
        s.argv.push_back(client);
        s.argv.insert(s.argv.end(), app.begin(), app.end());
        s.channels = {{display::kChannelName, display::kChannelEnv}};
        if (extend) extend(s);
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
    bool printed(const std::string& line) const { return output().find(line + "\n") != std::string::npos; }

    // A display that has ended since it sent the frame takes no answer; any other answer that fails is an error.
    void answer(uint64_t sequence) {
        const display::FrameDone done{{display::Kind::FrameDone, sizeof(display::FrameDone)}, sequence};
        const bool sent = ::send(display, &done, sizeof(done), MSG_NOSIGNAL) == ssize_t(sizeof(done));
        pollfd p{display, 0, 0};
        REQUIRE((sent || (::poll(&p, 1, 0) == 1 && (p.revents & POLLHUP))));
    }

    void keep(display::Message&& m) {
        if (auto* f = std::get_if<display::ReceivedFrame>(&m)) {
            if (acknowledge) answer(f->frame.sequence);
            ++came;
            frames.push_back(std::move(*f));
            if (frames.size() > kKeptFrames) frames.erase(frames.begin());
        } else if (auto* c = std::get_if<display::ReceivedCursor>(&m)) {
            cursors.push_back(std::move(*c));
        } else if (auto* p = std::get_if<display::PointerState>(&m)) {
            pointers.push_back(*p);
        }
    }

    // Reads every message waiting on the display channel; each must pass the node's checks.
    void pump() {
        closed = closed || ended() != nullptr; // the supervisor closes its channel ends when the tree ends
        while (!closed) {
            pollfd p{display, POLLIN, 0};
            if (::poll(&p, 1, 0) <= 0) return;
            std::string error;
            auto m = display::receive(display, &error);
            if (m) {
                keep(std::move(*m));
                continue;
            }
            closed = (p.revents & POLLHUP) != 0;
            REQUIRE_MESSAGE((closed || error.empty()), error);
            if (error.empty()) return;
        }
    }

    bool until(const std::function<bool()>& done, std::chrono::milliseconds limit = kWait) {
        for (auto deadline = Clock::now() + limit;;) {
            pump();
            if (done()) return true;
            if (Clock::now() > deadline) return false;
            sup->poll(10, events);
        }
    }

    void run_for(std::chrono::milliseconds time) {
        until([] { return false; }, time);
    }

    bool until_printed(const std::string& line) {
        bool seen = until([&] { return printed(line); });
        if (!seen) MESSAGE(output());
        return seen;
    }

    // The oldest frame not yet looked at; frames that arrived while waiting for something else count.
    std::optional<display::ReceivedFrame> next_frame() {
        if (!until([&] { return !frames.empty(); })) return std::nullopt;
        auto f = std::move(frames.front());
        frames.erase(frames.begin());
        return f;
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
    CHECK(r.printed("mapped 320x200"));

    display::Key k;
    k.code = KEY_A;
    k.pressed = 1;
    send_message(r.display, k);
    CHECK(r.until_printed("key " + std::to_string(KEY_A) + " 1"));

    display::PointerMotion m;
    m.x = kWidth / 2;
    m.y = kHeight / 2;
    send_message(r.display, m);
    display::PointerButton b;
    b.button = BTN_LEFT;
    b.pressed = 1;
    send_message(r.display, b);
    CHECK(r.until_printed("button " + std::to_string(BTN_LEFT) + " 1"));
}

TEST_CASE("compositor: keys follow the keyboard's layout, and text reaches an app without text-input on spare keys") {
    Rig r({"show", kColour});
    REQUIRE(r.until_printed("keyboard-enter"));
    tap(r.display, KEY_Y);
    CHECK(r.until_printed("keysym y"));

    send_message(r.display, layout("de"));
    tap(r.display, KEY_Y);
    CHECK(r.until_printed("keysym z"));

    display::TextEdit typed;
    typed.commit = "é€ж";
    send_text(r.display, typed);
    CHECK(r.until_printed("keysym é"));
    CHECK(r.until_printed("keysym €"));
    CHECK(r.until_printed("keysym ж"));
}

TEST_CASE("compositor: an app's text-input-v3 field takes commits and compositions") {
    Rig r({"text", kColour});
    REQUIRE(r.until_printed("text-enabled"));

    display::TextEdit edit;
    edit.delete_before = 1;
    edit.commit = "héllo";
    edit.preedit = "に";
    edit.preedit_cursor_begin = 0;
    edit.preedit_cursor_end = 3;
    send_text(r.display, edit);
    CHECK(r.until_printed("delete 1 0"));
    CHECK(r.until_printed("commit héllo"));
    CHECK(r.until_printed("preedit に 0 3"));
    CHECK(r.until_printed("text-done"));
    CHECK(r.output().find("keysym") == std::string::npos);
}

TEST_CASE("compositor: a locked pointer gets raw motion only, and the lock ends where the app hints") {
    Rig r({"lock", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    display::PointerMotion enter;
    enter.x = 100;
    enter.y = 80;
    send_message(r.display, enter);
    REQUIRE(r.until_printed("locked"));
    REQUIRE(r.until([&] { return !r.pointers.empty() && r.pointers.back().constraint == display::Constraint::Locked; }));

    display::PointerMotion ignored;
    ignored.x = 150;
    ignored.y = 90;
    send_message(r.display, ignored);
    display::PointerRelative raw;
    raw.dx = 5;
    raw.dy = -3;
    raw.dx_raw = 6;
    raw.dy_raw = -4;
    send_message(r.display, raw);
    send_message(r.display, raw);
    CHECK(r.until_printed("unlock-requested"));
    CHECK(r.printed("relative 5.0 -3.0 6.0 -4.0"));
    REQUIRE(r.until([&] { return r.pointers.back().constraint == display::Constraint::None; }));
    CHECK(r.pointers.back().x == doctest::Approx(kHintX));
    CHECK(r.pointers.back().y == doctest::Approx(kHintY));
    CHECK_FALSE(r.printed("motion 150.0 90.0"));
}

TEST_CASE("compositor: a confined pointer stays inside the app's region") {
    Rig r({"confine", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    display::PointerMotion m;
    m.x = 100;
    m.y = 100;
    send_message(r.display, m);
    REQUIRE(r.until_printed("confined"));
    REQUIRE(r.until([&] { return !r.pointers.empty() && r.pointers.back().constraint == display::Constraint::Confined; }));
    size_t before = r.pointers.size();
    m.x = 200;
    m.y = 150;
    send_message(r.display, m);
    REQUIRE(r.until([&] { return r.pointers.size() > before; }));
    for (const auto& p : r.pointers) {
        CHECK(p.constraint == display::Constraint::Confined);
        CHECK(p.x >= kRegionLow);
        CHECK(p.x <= kRegionHigh);
        CHECK(p.y >= kRegionLow);
        CHECK(p.y <= kRegionHigh);
    }
}

TEST_CASE("compositor: the pen reaches a tablet-v2 app with pressure, tilt, rotation and buttons") {
    Rig r({"pen", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    REQUIRE(r.until_printed("tool pen"));
    REQUIRE(r.until_printed("tool eraser"));

    display::Pen hover = pen(display::kPenNear, 100, 80);
    hover.distance = 0.5;
    send_message(r.display, hover);
    CHECK(r.until_printed("pen-in pen"));
    CHECK(r.until_printed("pen-motion 100.0 80.0"));
    CHECK(r.until_printed("pen-distance 32767"));

    display::Pen stroke = pen(display::kPenNear | display::kPenDown, 101, 81);
    stroke.pressure = 1.0;
    stroke.tilt_x = 10;
    stroke.tilt_y = -20;
    stroke.rotation = 45;
    send_message(r.display, stroke);
    CHECK(r.until_printed("pen-down"));
    CHECK(r.until_printed("pen-pressure 65535"));
    CHECK(r.until_printed("pen-tilt 10.0 -20.0"));
    CHECK(r.until_printed("pen-rotation 45.0"));

    stroke.buttons = display::kPenBarrel;
    send_message(r.display, stroke);
    CHECK(r.until_printed("pen-button " + std::to_string(BTN_STYLUS) + " 1"));

    send_message(r.display, pen(0, 101, 81));
    CHECK(r.until_printed("pen-button " + std::to_string(BTN_STYLUS) + " 0"));
    CHECK(r.until_printed("pen-up"));
    CHECK(r.until_printed("pen-out"));

    send_message(r.display, pen(display::kPenNear | display::kPenEraser, 60, 60));
    CHECK(r.until_printed("pen-in eraser"));
}

TEST_CASE("compositor: over an app without tablet-v2 the pen drives the pointer") {
    Rig r({"show", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    send_message(r.display, pen(display::kPenNear, 50, 50));
    CHECK(r.until_printed("pointer-enter 50.0 50.0"));
    send_message(r.display, pen(display::kPenNear, 60, 55));
    CHECK(r.until_printed("motion 60.0 55.0"));
    send_message(r.display, pen(display::kPenNear | display::kPenDown, 60, 55));
    CHECK(r.until_printed("button " + std::to_string(BTN_LEFT) + " 1"));
    send_message(r.display, pen(display::kPenNear, 50, 50));
    CHECK(r.until_printed("button " + std::to_string(BTN_LEFT) + " 0"));
}

TEST_CASE("compositor: native multitouch reaches the app, contacts of one instant in one frame") {
    Rig r({"show", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    send_message(r.display, touch(display::TouchPhase::Down, 1, 10, 20, true));
    send_message(r.display, touch(display::TouchPhase::Down, 2, 30, 40));
    CHECK(r.until_printed("touch-down 1 10.0 20.0"));
    CHECK(r.until_printed("touch-down 2 30.0 40.0"));
    REQUIRE(r.until_printed("touch-frame"));
    std::string out = r.output();
    CHECK(out.find("touch-frame") > out.find("touch-down 2"));

    send_message(r.display, touch(display::TouchPhase::Move, 1, 15, 25));
    CHECK(r.until_printed("touch-motion 1 15.0 25.0"));
    send_message(r.display, touch(display::TouchPhase::Up, 1, 15, 25));
    CHECK(r.until_printed("touch-up 1"));
    send_message(r.display, touch(display::TouchPhase::Cancel, 2, 30, 40));
    CHECK(r.until_printed("touch-cancel"));
}

TEST_CASE("compositor: over an app that doesn't listen for touch a finger is its mouse, and so is one that code says is") {
    const std::string pressed = "button " + std::to_string(BTN_LEFT) + " 1", released = "button " + std::to_string(BTN_LEFT) + " 0";
    const char* app = "mouse";
    display::TouchAs as = display::TouchAs::Either;
    SUBCASE("it doesn't listen") {}
    SUBCASE("code says so") {
        app = "show";
        as = display::TouchAs::Mouse;
    }
    Rig r({app, kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    display::Touch down = touch(display::TouchPhase::Down, 1, 100, 80);
    down.as = as;
    send_message(r.display, down);
    REQUIRE(r.until_printed(pressed));
    CHECK(r.printed("pointer-enter 100.0 80.0"));
    send_message(r.display, touch(display::TouchPhase::Move, 1, 110, 90));
    CHECK(r.until_printed("motion 110.0 90.0"));
    CHECK_FALSE(r.printed(released));
    send_message(r.display, touch(display::TouchPhase::Up, 1, 110, 90));
    CHECK(r.until_printed(released));
    CHECK(r.output().find("touch-") == std::string::npos);
}

TEST_CASE("compositor: a finger that only taps clicks where it came down") {
    Rig r({"mouse", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    send_message(r.display, touch(display::TouchPhase::Down, 1, 100, 80));
    send_message(r.display, touch(display::TouchPhase::Up, 1, 100, 80));
    CHECK(r.until_printed("button " + std::to_string(BTN_LEFT) + " 0"));
    CHECK(r.output().find("pointer-enter 100.0 80.0\nbutton " + std::to_string(BTN_LEFT) + " 1\n") != std::string::npos);
}

TEST_CASE("compositor: a finger that is the mouse moves it along every place it was at, also while a second finger could still make it a scroll") {
    Rig r({"mouse", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    send_message(r.display, touch(display::TouchPhase::Down, 1, 100, 80));
    send_message(r.display, touch(display::TouchPhase::Move, 1, 104, 82));
    send_message(r.display, touch(display::TouchPhase::Move, 1, 110, 86));
    send_message(r.display, touch(display::TouchPhase::Move, 1, 118, 95));
    send_message(r.display, touch(display::TouchPhase::Move, 1, 121, 108));
    CHECK(r.until_printed("motion 121.0 108.0"));
    const std::string whole = "pointer-enter 100.0 80.0\nbutton " + std::to_string(BTN_LEFT) + " 1\nmotion 104.0 82.0\nmotion 110.0 86.0\nmotion 118.0 95.0\nmotion 121.0 108.0\n";
    CHECK_MESSAGE(r.output().find(whole) != std::string::npos, r.output());
}

TEST_CASE("compositor: two fingers over an app that doesn't listen for touch scroll as they move, and click nothing") {
    Rig r({"mouse", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    send_message(r.display, touch(display::TouchPhase::Down, 1, 100, 80));
    send_message(r.display, touch(display::TouchPhase::Down, 2, 140, 80));
    send_message(r.display, touch(display::TouchPhase::Move, 1, 100, 60, true));
    send_message(r.display, touch(display::TouchPhase::Move, 2, 140, 60));
    CHECK(r.until_printed("axis 0 10.0"));
    CHECK(r.printed("axis-source " + std::to_string(uint32_t(display::AxisSource::Finger))));
    send_message(r.display, touch(display::TouchPhase::Up, 1, 100, 60));
    send_message(r.display, touch(display::TouchPhase::Up, 2, 140, 60));
    CHECK(r.until_printed("axis-stop 0"));
    r.run_for(kOneFinger);
    CHECK(r.output().find("button") == std::string::npos);
}

TEST_CASE("compositor: scrolling reaches the app by wheel steps and by finger") {
    Rig r({"show", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    display::PointerMotion m;
    m.x = 10;
    m.y = 10;
    send_message(r.display, m);
    REQUIRE(r.until_printed("pointer-enter 10.0 10.0"));

    display::PointerAxis wheel;
    wheel.dy = 15;
    wheel.steps120_y = 120;
    send_message(r.display, wheel);
    CHECK(r.until_printed("axis120 0 120"));
    CHECK(r.until_printed("axis 0 15.0"));

    display::PointerAxis finger;
    finger.source = display::AxisSource::Finger;
    finger.dx = -4;
    send_message(r.display, finger);
    CHECK(r.until_printed("axis 1 -4.0"));
    send_message(r.display, display::PointerAxis{{display::Kind::PointerAxis, sizeof(display::PointerAxis)}, 0, display::AxisSource::Finger});
    CHECK(r.until_printed("axis-stop 0"));
    CHECK(r.until_printed("axis-stop 1"));
}

TEST_CASE("compositor: the cursor the app sets reaches the node to draw on the iPad, and an arrow before that") {
    display::PointerMotion m;
    m.x = 20;
    m.y = 20;
    SUBCASE("a named shape") {
        Rig r({"cursor-shape", kColour});
        REQUIRE(r.until_printed("mapped 320x200"));
        REQUIRE(r.until([&] { return !r.cursors.empty(); }));
        const std::vector<uint32_t> arrow = picture_of(r.cursors.back());
        CHECK(std::count_if(arrow.begin() + 2, arrow.end(), [](uint32_t p) { return p >> 24 == 255; }) > 0);
        CHECK(r.cursors.size() == 1);
        send_message(r.display, m);
        REQUIRE(r.until([&] { return r.cursors.size() == 2; }));
        CHECK(picture_of(r.cursors.back()) != arrow);
    }
    SUBCASE("none, over many frames") {
        Rig r({"animate", kColour});
        REQUIRE(r.until([&] { return r.came > 5; }));
        CHECK(r.cursors.size() == 1);
    }
    SUBCASE("an image, then none") {
        Rig r({"cursor-image", kColour});
        REQUIRE(r.until_printed("mapped 320x200"));
        send_message(r.display, m);
        REQUIRE(r.until([&] { return r.came > 0 && !r.cursors.empty() && r.cursors.back().cursor.width == kCursorSide; }));
        // No arrow comes after it, also when the app was faster than the first frame.
        r.run_for(100ms);
        const auto& c = r.cursors.back();
        REQUIRE(c.cursor.kind == display::CursorKind::Image);
        CHECK(c.cursor.width == kCursorSide);
        CHECK(c.cursor.height == kCursorSide);
        CHECK(c.cursor.hotspot_x == kHotspotX);
        CHECK(c.cursor.hotspot_y == kHotspotY);
        CHECK((pixel(c.image.get(), 0, c.cursor.stride, c.cursor.width, c.cursor.height) & kColourMask) == kColourValue);

        display::PointerButton b;
        b.button = BTN_LEFT;
        b.pressed = 1;
        send_message(r.display, b);
        CHECK(r.until([&] { return r.cursors.back().cursor.kind == display::CursorKind::Hidden; }));
    }
}

TEST_CASE("compositor: an X11 app runs through Xwayland, fills the output, and gets keys and buttons") {
    Rig r({"show", kColour}, {}, DV_TEST_X11_CLIENT);
    REQUIRE(r.until_printed("configured 320x200"));
    bool coloured = false;
    for (auto deadline = Clock::now() + kWait; !coloured && Clock::now() < deadline;) {
        auto f = r.next_frame();
        if (!f) break;
        coloured = (centre_pixel(*f) & kColourMask) == kColourValue;
    }
    CHECK_MESSAGE(coloured, r.output());

    tap(r.display, KEY_A);
    CHECK(r.until_printed("key " + std::to_string(KEY_A) + " 1"));
    display::PointerMotion m;
    m.x = kWidth / 2;
    m.y = kHeight / 2;
    send_message(r.display, m);
    display::PointerButton b;
    b.button = BTN_LEFT;
    b.pressed = 1;
    send_message(r.display, b);
    CHECK(r.until_printed("x-button 1 1"));
}

TEST_CASE("compositor: only clients holding the tree's cookie reach its X display") {
    Rig r({"authority", kColour}, {}, DV_TEST_X11_CLIENT);
    REQUIRE(r.until_printed("stranger refused"));
    CHECK(r.printed("own connected"));
    CHECK_FALSE(r.printed("stranger connected"));
}

TEST_CASE("compositor: with --outlives-app an X11 launcher's display ends when what it started ends") {
    Rig r({"launcher", kColour}, {"--outlives-app"}, DV_TEST_X11_CLIENT);
    REQUIRE(r.until_printed("launched"));
    REQUIRE(r.until_printed("configured 320x200"));
    CHECK(r.wait_end().status == ExitStatus{0, 0});
}

TEST_CASE("compositor: the app inherits no fd beyond stdin, stdout and stderr") {
    Rig r({"fds", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    std::string out = r.output();
    CHECK(out.find("fd 0\nfd 1\nfd 2\n") == 0);
    CHECK(out.find("fd 3") == std::string::npos);
}

TEST_CASE("compositor: the app gets its own channels from the launch spec, such as the Vulkan hook's, never the display") {
    Rig r({"fds", kColour}, {}, DV_TEST_CLIENT, [](LaunchSpec& s) {
        s.channels.push_back({"hook", "DV_TEST_HOOK_FD"});
        s.channels.push_back({"more", "DV_TEST_MORE_FD"});
    });
    REQUIRE(r.until_printed("mapped 320x200"));
    std::string out = r.output();
    CHECK(out.find("fd 0\nfd 1\nfd 2\nfd 4\nfd 5\n") == 0);
    CHECK(out.find("fd 3") == std::string::npos);
}

TEST_CASE("compositor: the app starts with no blocked signals, so stop reaches its SIGTERM handler") {
    Rig r({"term", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    CHECK(r.output().find("SigBlk:\t0000000000000000") != std::string::npos);
    auto start = Clock::now();
    REQUIRE(r.sup->stop(r.h, kLongGrace));
    r.wait_end();
    CHECK(Clock::now() - start < kQuick);
    CHECK(r.printed("term"));
}

TEST_CASE("compositor: a thread that the graphics driver starts takes none of its signals") {
    Rig r({"save", kColour}, {}, DV_TEST_CLIENT, [](LaunchSpec& s) {
        s.env = {"WLR_RENDERER=auto"};
        s.preload = {{PreloadKind::Library, DV_DRIVER_PROBE, ""}};
    });
    REQUIRE(r.until_printed("mapped 320x200"));
    REQUIRE(r.printed("dv-driver-probe thread"));
    REQUIRE(r.sup->stop(r.h, kLongGrace));
    CHECK(r.wait_end().status == ExitStatus{0, 0});
    CHECK(r.printed("saved"));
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
        REQUIRE(r.until_printed("mapped 320x200"));
        ::shutdown(r.display, SHUT_RDWR);
        r.closed = true;
        CHECK(r.wait_end().status == ExitStatus{display::kDisplayClosedExit, 0});
    }
}

TEST_CASE("compositor: with --outlives-app the display stays while what a launcher started runs") {
    Rig r({"launcher", kColour}, {"--outlives-app"});
    REQUIRE(r.until_printed("launched"));
    REQUIRE(r.until_printed("mapped 320x200"));
    auto f = r.next_frame();
    REQUIRE(f);
    CHECK((centre_pixel(*f) & kColourMask) == kColourValue);
    CHECK(r.sup->state(r.h) == State::Running);
    REQUIRE(r.sup->stop(r.h));
    r.wait_end();
}

TEST_CASE("compositor: frames the node never returns are released after the timeout") {
    Rig r({"animate", kColour});
    r.acknowledge = false;
    size_t frames = 0;
    for (auto deadline = Clock::now() + kWait; frames <= display::kMaxFramesInFlight && Clock::now() < deadline;) {
        if (r.next_frame()) ++frames;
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

TEST_CASE("compositor: the app's picture stays when its output takes another rate or size") {
    Rig r({"show", kColour});
    const auto coloured = [](const display::ReceivedFrame& f) { return (centre_pixel(f) & kColourMask) == kColourValue; };
    REQUIRE(r.until([&] { return !r.frames.empty() && coloured(r.frames.back()); }));
    r.frames.clear();
    display::Resize m;
    m.width = kWidth;
    m.height = kHeight;
    SUBCASE("rate") { m.rate = 120; }
    SUBCASE("size") {
        m.width = kResizedWidth;
        m.height = kResizedHeight;
    }
    send_message(r.display, m);
    const auto next = r.next_frame();
    REQUIRE(next);
    CHECK(coloured(*next));
}

TEST_CASE("compositor: the output shows as many frames a second as the node says") {
    Rig r({"animate", kColour});
    REQUIRE(r.until([&] { return r.came > 10; }));
    const auto in_a_second = [&] {
        const size_t before = r.came;
        r.run_for(1s);
        return double(r.came - before);
    };
    const double at_60 = in_a_second();
    display::Resize faster;
    faster.width = kWidth;
    faster.height = kHeight;
    faster.rate = 120;
    send_message(r.display, faster);
    r.run_for(100ms);
    const double at_120 = in_a_second();
    MESSAGE(at_60 << " frames in a second, then " << at_120);
    CHECK(at_120 > 1.6 * at_60);
    CHECK(r.output().find("resized") == std::string::npos);
}

TEST_CASE("compositor: an app that is busy for a while keeps its display, and then gets every move it missed") {
    constexpr int kMoves = 10000;
    Rig r({"busy", kColour});
    REQUIRE(r.until_printed("mapped 320x200"));
    display::PointerMotion m;
    m.y = 50;
    for (int i = 0; i <= kMoves; ++i) {
        pollfd room{r.display, POLLOUT, 0};
        REQUIRE(::poll(&room, 1, int(std::chrono::milliseconds(kQuick).count())) == 1);
        m.x = i % kWidth;
        send_message(r.display, m);
    }
    m.x = 123;
    m.y = 45;
    send_message(r.display, m);
    CHECK(r.until_printed("motion 123.0 45.0"));
    CHECK(r.sup->state(r.h) == State::Running);
}

namespace {

constexpr const char* kVulkanFrames = "90";
constexpr const char* kVulkanFrameMs = "16";
// lavapipe compiles its shaders at start.
constexpr auto kVulkanWait = 60s;
constexpr test::Pixel kCapturedColour{0x99, 0x66, 0x33}; // kColour as XR24 bytes

struct Captured {
    display::Frame frame;
    test::Pixel pixel;
};

// The node's side of the hook in a tree under the compositor: each process's own connection, and what came on it.
struct HookTap {
    int channel;
    std::vector<Fd> connections;
    std::vector<Captured> frames;

    // New connections are taken only while the tree runs: the supervisor closes the shared channel when it ends.
    void pump(bool tree_running) {
        while (tree_running) {
            auto c = hook::accept(channel);
            if (!c) break;
            connections.push_back(std::move(*c));
        }
        for (Fd& c : connections) read(c);
    }

    void read(Fd& connection) {
        std::string error;
        while (connection) {
            auto m = display::receive(connection.get(), &error);
            if (!m) break;
            auto* f = std::get_if<display::ReceivedFrame>(&*m);
            REQUIRE(f);
            frames.push_back({f->frame, test::first_pixel(*f)});
            display::FrameDone done;
            done.sequence = f->frame.sequence;
            ::send(connection.get(), &done, sizeof(done), MSG_NOSIGNAL | MSG_DONTWAIT);
        }
        if (error.empty()) return;
        CHECK(error == display::kClosed);
        connection.reset();
    }
};

} // namespace

TEST_CASE("compositor: a Vulkan app presents through the compositor while the hook sends its frames on their own connection") {
    if (!test::can_export()) return;
    Rig r({kVulkanFrames, kVulkanFrameMs, kColour}, {}, DV_VK_WAYLAND_PROBE,
          [](LaunchSpec& s) { hook::add(s, DV_VKHOOK_MANIFEST); });
    HookTap tap{r.sup->channel(r.h, hook::kChannelName), {}, {}};
    REQUIRE(tap.channel >= 0);
    bool shown = false;
    r.until([&] {
        bool running = r.ended() == nullptr;
        tap.pump(running);
        for (const auto& f : r.frames) shown = shown || (centre_pixel(f) & kColourMask) == kColourValue;
        r.frames.clear();
        return !running;
    }, kVulkanWait);
    INFO(r.output());
    REQUIRE(r.ended());
    CHECK(r.ended()->status == ExitStatus{});
    CHECK(r.printed("presenting 320x200"));
    tap.pump(false); // what was still on the connections when the tree ended

    CHECK(shown);
    CHECK(tap.connections.size() == 1);
    CHECK(tap.frames.size() > display::kMaxFramesInFlight);
    uint64_t last = 0;
    for (const Captured& got : tap.frames) {
        CHECK(got.frame.width == uint32_t(kWidth));
        CHECK(got.frame.height == uint32_t(kHeight));
        CHECK(got.frame.format == display::fourcc('X', 'R', '2', '4'));
        CHECK(got.pixel == kCapturedColour);
        CHECK(got.frame.sequence > last);
        last = got.frame.sequence;
    }
}
