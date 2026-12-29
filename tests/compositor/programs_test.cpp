// Programs with a window, as agents' code starts them: dv.processes gives each a compositor of its own.
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <string>

#include "../process/board_rig.hpp"

using namespace dv;
using namespace dv::process;
using namespace dv::process::test;
using namespace std::chrono_literals;

namespace {

constexpr DisplaySize kSize{640, 360};
constexpr const char* kMapped = "mapped 640x360\n";
constexpr const char* kPreloaded = "dv-preload-probe loaded\n";
const std::string kClient = DV_TEST_CLIENT;
const std::string kShow = kClient + " show 336699";

SupervisorSettings with_compositor(const std::string& compositor = DV_COMPOSITOR) {
    SupervisorSettings settings = Rig::settings();
    settings.compositor = compositor;
    return settings;
}

// A compositor that takes a second longer, as on a machine that loads its graphics driver from a cold disk.
SupervisorSettings with_slow_driver(const ScratchDir& scripts) {
    SupervisorSettings settings = with_compositor(scripts.path + "/slow-compositor");
    std::ofstream(settings.compositor) << "#!/bin/sh\nsleep 1\nexec " << DV_COMPOSITOR << " \"$@\"\n";
    std::filesystem::permissions(settings.compositor, std::filesystem::perms::owner_all);
    return settings;
}

struct WindowRig : BoardRig {
    explicit WindowRig(SupervisorSettings settings = with_compositor()) : BoardRig(test_world(0, size_t(1) << 30), std::move(settings)) {}

    LaunchSpec window(const std::string& script, const std::string& log) const {
        LaunchSpec spec = shell(script, log);
        spec.display = kSize;
        return spec;
    }
    bool says(const LaunchSpec& spec, const std::string& text) {
        const bool said = until([&] { return slurp(spec.log).find(text) != std::string::npos; });
        if (!said) MESSAGE("it said: " << slurp(spec.log));
        return said;
    }
};

// The process ids a script printed first: its compositor's and its own.
struct Pids {
    pid_t compositor = 0, program = 0;
    explicit Pids(const LaunchSpec& spec) { std::istringstream(slurp(spec.log)) >> compositor >> program; }
};

} // namespace

TEST_CASE("programs: one with a display's size finds a display of that size, and one without starts directly, with none") {
    WindowRig b;
    const LaunchSpec with = b.window("exec " + kShow, "with.log");
    LaunchSpec without = b.shell("echo $PPID ${WAYLAND_DISPLAY-none}", "without.log");
    without.env = {"WAYLAND_DISPLAY"};
    const Id program = b.program(with);
    b.program(without);
    CHECK(b.says(without, std::to_string(::getpid()) + " none\n"));
    REQUIRE(b.says(with, kMapped));
    CHECK(b.reaches(program, Doing::Running));
}

TEST_CASE("programs: an X11 program finds its display too") {
    WindowRig b;
    const LaunchSpec spec = b.window(std::string("exec ") + DV_TEST_X11_CLIENT + " show 336699", "x11.log");
    b.program(spec);
    CHECK(b.says(spec, "configured 640x360\n"));
}

TEST_CASE("programs: one with a window ends with its own code or signal, and its compositor ends with it") {
    WindowRig b;
    const LaunchSpec spec = b.window("echo $PPID $$; exec " + kClient + " exit 336699 7", "code.log");
    const Id program = b.program(spec);
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK(b.state(program)->exit_code == 7);
    CHECK(slurp(spec.log).find(kMapped) != std::string::npos);

    const LaunchSpec shown = b.window("echo $PPID $$; exec " + kShow, "killed.log");
    const Id killed = b.program(shown);
    REQUIRE(b.says(shown, kMapped));
    const Pids pids(shown);
    ::kill(pids.program, SIGKILL);
    REQUIRE(b.reaches(killed, Doing::Ended));
    CHECK(b.state(killed)->signal == SIGKILL);
    CHECK_FALSE(exists(pids.compositor));
}

TEST_CASE("programs: one with a window ends when its compositor does") {
    WindowRig b;
    const LaunchSpec spec = b.window("echo $PPID $$; exec " + kShow, "compositor.log");
    const Id program = b.program(spec);
    REQUIRE(b.says(spec, kMapped));
    const Pids pids(spec);
    ::kill(pids.compositor, SIGKILL);
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK(b.state(program)->signal == SIGKILL);
    CHECK(b.until([&] { return !exists(pids.program); }));
}

TEST_CASE("programs: one stopped while its window is open keeps its display while it saves") {
    WindowRig b;
    const LaunchSpec spec = b.window("exec " + kClient + " save 336699", "save.log");
    const Id program = b.program(spec);
    REQUIRE(b.says(spec, kMapped));
    b.want(program, Wanted::Stopped);
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK(slurp(spec.log).find("saved\n") != std::string::npos);
    CHECK(b.state(program)->exit_code == 0);
}

TEST_CASE("programs: what a launcher left running keeps its display when the launch spec lets it stay") {
    WindowRig b;
    LaunchSpec spec = b.window("(sleep 0.3; exec " + kClient + " exit 336699 0) &", "launcher.log");
    spec.outlives_main = true;
    const Id program = b.program(spec);
    CHECK(b.says(spec, kMapped));
    CHECK(b.reaches(program, Doing::Ended));
}

TEST_CASE("programs: an X11 launcher's display ends with the window that it left open, though Xwayland still runs") {
    constexpr auto kSoon = 5s;
    WindowRig b;
    LaunchSpec spec = b.window(std::string("exec ") + DV_TEST_X11_CLIENT + " launcher 336699", "x11-launcher.log");
    spec.outlives_main = true;
    const Id program = b.program(spec);
    REQUIRE(b.says(spec, "configured 640x360\n"));
    CHECK(b.until([&] { return b.state(program) && b.state(program)->doing == Doing::Ended; }, kSoon));
}

TEST_CASE("programs: one with a window that can't start says why") {
    LaunchSpec spec;
    spec.argv = {"/nonexistent/dv-no-such-program"};
    spec.display = kSize;
    struct Case {
        const char* compositor;
        const char* why;
    };
    for (const Case& c : {Case{DV_COMPOSITOR, "cannot run /nonexistent/dv-no-such-program: No such file"},
                          Case{"/nonexistent/dv-no-compositor", "cannot run /nonexistent/dv-no-compositor: No such file"},
                          Case{"/bin/false", "cannot start its display, which needs the machine's libEGL.so.1"}}) {
        WindowRig b(with_compositor(c.compositor));
        const Id program = b.program(spec);
        REQUIRE(b.reaches(program, Doing::Ended));
        const std::string why = b.state(program)->why;
        CHECK_MESSAGE(why.find(c.why) != std::string::npos, why);
    }
}

TEST_CASE("programs: a graphics driver that loads slowly doesn't end a launch, as the wait for a display is one of its own") {
    ScratchDir scripts;
    SupervisorSettings settings = with_slow_driver(scripts);
    settings.launch_wait = 200ms;
    WindowRig b(settings);
    const LaunchSpec spec = b.window("exec " + kShow, "slow.log");
    const Id program = b.program(spec);
    CHECK(b.says(spec, kMapped));
    REQUIRE(b.reaches(program, Doing::Running));
}

TEST_CASE("programs: one whose display doesn't start in time says so") {
    ScratchDir scripts;
    SupervisorSettings settings = with_slow_driver(scripts);
    settings.display_wait = 200ms;
    WindowRig b(settings);
    const Id program = b.program(b.window("exec " + kShow, "late.log"));
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK(std::string(b.state(program)->why) == "its display did not start in time");
}

TEST_CASE("programs: channels, preloads and limits reach a program with a window, and its compositor gets no preload") {
    Rig r;
    r.sup.reset();
    std::string error;
    r.sup = Supervisor::open(with_compositor(), &error);
    REQUIRE_MESSAGE(r.sup, error);
    LaunchSpec spec = r.probe({"echo", "DV_CTL_FD"});
    spec.display = kSize;
    spec.channels = {{"more", "DV_MORE_FD"}, {"ctl", "DV_CTL_FD"}};
    spec.preload = {{PreloadKind::Library, DV_PRELOAD_PROBE, ""}};
    spec.log = r.log_path("reach.log");
    const auto h = r.launch(spec);
    const int fd = r.sup->channel(h, "ctl");
    REQUIRE(::send(fd, "hi", 2, MSG_NOSIGNAL) == 2);
    REQUIRE(readable_within(fd, kWait));
    char said[16] = {};
    CHECK(std::string(said, size_t(::recv(fd, said, sizeof(said), 0))) == "echo:hi");
    CHECK(r.wait(h, Event::Kind::Ended).status.code == 0);
    const std::string log = slurp(spec.log);
    CHECK(log.find(kPreloaded) != std::string::npos);
    CHECK(log.find(kPreloaded) == log.rfind(kPreloaded));

    LaunchSpec limited = r.probe({});
    limited.argv = {"/bin/sh", "-c", "echo $WAYLAND_DISPLAY; cat /sys/fs/cgroup/pids.max"};
    limited.display = kSize;
    limited.limits.pids_max = 77;
    limited.log = r.log_path("limited.log");
    r.wait(r.launch(limited), Event::Kind::Ended);
    CHECK(slurp(limited.log) == "wayland-0\n77\n");
}

#ifdef DV_VK_WAYLAND_PROBE
TEST_CASE("programs: one with a window draws at its own rate while nobody looks at its picture") {
    constexpr int kFrames = 120; // two seconds at the display's 60 a second
    constexpr auto kNoticed = 6s;
    WindowRig b;
    const LaunchSpec spec = b.window("exec " DV_VK_WAYLAND_PROBE " " + std::to_string(kFrames) + " 0 336699", "rate.log");
    const Id program = b.program(spec);
    REQUIRE(b.says(spec, "presenting 640x360\n"));
    const auto first = std::chrono::steady_clock::now();
    REQUIRE(b.until([&] { return b.state(program) && b.state(program)->doing == Doing::Ended; }, 60s));
    const std::chrono::duration<double> took = std::chrono::steady_clock::now() - first;
    MESSAGE(kFrames << " frames took " << took.count() << " s");
    CHECK(b.state(program)->exit_code == 0);
    CHECK(took < kNoticed);
}
#endif
