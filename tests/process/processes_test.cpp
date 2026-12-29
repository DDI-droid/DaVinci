// Programs as entities, with real process trees and real input devices: run in a delegated cgroup, as the supervisor's tests.
#include <doctest/doctest.h>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "board_rig.hpp"
#include "davinci/framework.hpp"
#include "davinci/hid.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"

using namespace dv;
using namespace dv::process;
using namespace dv::process::test;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

constexpr const char* kBeats = "while :; do echo beat; sleep 0.01; done";
constexpr const char* kStaysUp = "echo started; exec sleep 1000";
// Far under the second the launch takes, and far over a step.
constexpr auto kLongestStep = 100ms;

} // namespace

TEST_CASE("programs: one runs, pauses, runs on and stops as its entity asks, and its state follows") {
    BoardRig b;
    const LaunchSpec beats = b.shell(kBeats, "beats.log");
    const Id program = b.program(beats);
    REQUIRE(b.reaches(program, Doing::Running));
    CHECK(b.grows(beats.log));

    b.want(program, Wanted::Paused);
    REQUIRE(b.reaches(program, Doing::Paused));
    CHECK_FALSE(b.grows(beats.log, kQuietTime));

    b.want(program, Wanted::Running);
    REQUIRE(b.reaches(program, Doing::Running));
    CHECK(b.grows(beats.log));

    b.want(program, Wanted::Stopped);
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK(b.state(program)->signal == SIGTERM);
    CHECK_FALSE(b.grows(beats.log, kQuietTime));
}

TEST_CASE("programs: one that ends by itself says its code or its signal, and stays ended until code asks again") {
    BoardRig b;
    const LaunchSpec spec = b.shell("echo started; exit 7", "ends.log");
    const Id program = b.program(spec);
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK(b.state(program)->exit_code == 7);
    CHECK(b.state(program)->signal == 0);
    CHECK(std::string(b.state(program)->why).empty());
    CHECK(b.wanted(program) == Wanted::Stopped);
    b.run_for(kQuietTime);
    CHECK(slurp(spec.log) == "started\n");

    b.want(program, Wanted::Running);
    CHECK(b.until([&] { return slurp(spec.log) == "started\nstarted\n"; }));

    const Id killed = b.program(b.shell("kill -KILL $$", "killed.log"));
    REQUIRE(b.reaches(killed, Doing::Ended));
    CHECK(b.state(killed)->signal == SIGKILL);
}

TEST_CASE("programs: one that can't start says why") {
    BoardRig b;
    LaunchSpec none;
    none.argv = {"/nonexistent/dv-no-such-program"};
    const Id program = b.program(none);
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK(std::string(b.state(program)->why).find("No such file") != std::string::npos);
    CHECK(b.wanted(program) == Wanted::Stopped);

    const Id without = b.world->create(b.root);
    b.world->set(without, DaVinciProcess{{}, Wanted::Running});
    REQUIRE(b.reaches(without, Doing::Ended));
    CHECK_FALSE(std::string(b.state(without)->why).empty());
}

TEST_CASE("programs: another way to launch a running program stops it and starts it the new way") {
    BoardRig b;
    const LaunchSpec first = b.shell("echo $$; exec sleep 1000", "first.log"), second = b.shell(kStaysUp, "second.log");
    const Id program = b.program(first);
    REQUIRE(b.until([&] { return slurp(first.log).find('\n') != std::string::npos; }));
    const pid_t pid = std::stoi(slurp(first.log));
    CHECK(exists(pid));

    b.world->set(program, DaVinciProcess{store(*b.world, second), Wanted::Running});
    REQUIRE(b.until([&] { return slurp(second.log) == "started\n"; }));
    CHECK_FALSE(exists(pid));
    CHECK(b.reaches(program, Doing::Running));
    CHECK(b.wanted(program) == Wanted::Running);
}

TEST_CASE("programs: another launch written while what the program left behind is still ending is started") {
    BoardRig b;
    LaunchSpec first = b.shell("trap '' TERM; sleep 1000 & echo done", "first.log");
    first.stop_grace_ms = 2000;
    const LaunchSpec second = b.shell(kStaysUp, "second.log");
    const Id program = b.program(first);
    REQUIRE(b.until([&] { return slurp(first.log) == "done\n"; }));
    // Its main process ends now, and its child ignores SIGTERM until the grace is over.
    b.run_for(kQuietTime);

    b.world->set(program, DaVinciProcess{store(*b.world, second), Wanted::Running});
    CHECK(b.until([&] { return slurp(second.log) == "started\n"; }));
    CHECK(b.reaches(program, Doing::Running));
    CHECK(b.wanted(program) == Wanted::Running);
}

TEST_CASE("programs: an entity that isn't a program of this machine any more is stopped, and says nothing of one") {
    BoardRig b;
    const LaunchSpec one = b.shell("echo $$; exec sleep 1000", "one.log"), two = b.shell("echo $$; exec sleep 1000", "two.log");
    const Id no_program = b.program(one), moved = b.program(two), machine(uint16_t(7), 1);
    REQUIRE(b.reaches(no_program, Doing::Running));
    REQUIRE(b.reaches(moved, Doing::Running));
    REQUIRE(b.until([&] { return !slurp(one.log).empty() && !slurp(two.log).empty(); }));
    const pid_t first = std::stoi(slurp(one.log)), second = std::stoi(slurp(two.log));

    b.world->remove<DaVinciProcess>(no_program);
    REQUIRE(b.world->create_with_id(machine));
    REQUIRE(b.world->set(machine, MachineKey{}));
    REQUIRE(b.world->set_parent(moved, machine));
    CHECK(b.until([&] { return !exists(first) && !exists(second); }));
    b.run_for(kQuietTime);
    CHECK_FALSE(b.state(no_program));
    CHECK_FALSE(b.state(moved));
}

TEST_CASE("programs: when the board closes, one that saves on SIGTERM has the time to, and one that ignores it is gone after its grace") {
    ScratchDir kept;
    constexpr auto kGrace = 500ms;
    pid_t ignores = 0;
    Clock::time_point closing;
    {
        BoardRig b;
        const LaunchSpec saves = b.shell("trap 'echo kept > " + kept.path + "/file; exit 0' TERM; echo up; while :; do sleep 0.01; done", "saves.log");
        LaunchSpec stays = b.shell("trap '' TERM; echo $$; while :; do sleep 0.01; done", "stays.log");
        stays.stop_grace_ms = uint32_t(kGrace.count());
        b.program(saves);
        b.program(stays);
        REQUIRE(b.until([&] { return !slurp(saves.log).empty() && !slurp(stays.log).empty(); }));
        ignores = std::stoi(slurp(stays.log));
        closing = Clock::now();
    }
    CHECK(slurp(kept.path + "/file") == "kept\n");
    CHECK_FALSE(exists(ignores));
    CHECK(Clock::now() - closing >= kGrace);
}

TEST_CASE("programs: deleting the entity stops every process of the program") {
    BoardRig b;
    const LaunchSpec tree = b.shell("sleep 1000 & echo $!; echo $$; echo all; wait", "tree.log");
    const Id program = b.program(tree);
    REQUIRE(b.until([&] { return slurp(tree.log).find("all\n") != std::string::npos; }));
    std::istringstream pids(slurp(tree.log));
    pid_t child = 0, main = 0;
    pids >> child >> main;
    REQUIRE(exists(child));
    REQUIRE(exists(main));

    b.world->destroy(program);
    CHECK(b.until([&] { return !exists(child) && !exists(main); }));
}

TEST_CASE("programs: a board saved with a running program loads with it stopped, until code asks again") {
    ScratchDir saved;
    LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", kStaysUp};
    spec.log = saved.path + "/program.log";
    Id program;
    {
        BoardRig b;
        save::Saver saver(*b.world, saved.path + "/board", 1);
        program = b.program(spec);
        REQUIRE(b.reaches(program, Doing::Running));
        b.world->step();
        saver.flush();
    }
    save::Loaded loaded = save::load(saved.path + "/board", size_t(1) << 30);
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    REQUIRE(loaded.world->get<DaVinciProcess>(program));
    CHECK(loaded.world->get<DaVinciProcess>(program)->wanted == Wanted::Running);
    loaded.world->payloads().backing = save::payload_reader(saved.path + "/board");

    BoardRig b(std::move(loaded.world));
    CHECK(b.wanted(program) == Wanted::Stopped);
    CHECK(b.state(program)->doing == Doing::Ended);
    b.run_for(kQuietTime);
    CHECK(slurp(spec.log) == "started\n");

    b.want(program, Wanted::Running);
    CHECK(b.until([&] { return slurp(spec.log) == "started\nstarted\n"; }));
}

TEST_CASE("programs: when the board process crashes, the next one ends its program and doesn't start it again") {
    ScratchDir saved;
    const std::string board = saved.path + "/board";
    LaunchSpec spec;
    spec.argv = {"/bin/sh", "-c", "echo $$; exec sleep 1000"};
    spec.log = saved.path + "/program.log";
    const pid_t crashing = ::fork();
    if (crashing == 0) {
        BoardRig b;
        save::Saver saver(*b.world, board, 1);
        const Id program = b.program(spec);
        if (!b.reaches(program, Doing::Running) || !b.until([&] { return !slurp(spec.log).empty(); })) ::_exit(1);
        b.world->step();
        saver.flush();
        ::raise(SIGKILL);
    }
    int status = 0;
    REQUIRE(::waitpid(crashing, &status, 0) == crashing);
    REQUIRE(WIFSIGNALED(status));
    const std::string started = slurp(spec.log);
    const pid_t pid = pid_t(std::atoi(started.c_str()));
    REQUIRE(pid > 0);
    CHECK(exists(pid));

    save::Loaded loaded = save::load(board, size_t(1) << 30);
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    BoardRig b(std::move(loaded.world));
    CHECK(b.until([&] { return !exists(pid); }));
    size_t programs = 0;
    b.world->query<const DaVinciProcess, const ProcessState>().each([&](Id, const DaVinciProcess& asked, const ProcessState& state) {
        ++programs;
        CHECK(asked.wanted == Wanted::Stopped);
        CHECK(state.doing == Doing::Ended);
        CHECK(std::string(state.why) == "its board was opened again, which stops every program");
    });
    CHECK(programs == 1);
    b.run_for(kQuietTime);
    CHECK(slurp(spec.log) == started);
}

TEST_CASE("programs: one in another machine's tree isn't started here") {
    BoardRig b;
    const Id machine(uint16_t(7), 1);
    REQUIRE(b.world->create_with_id(machine));
    REQUIRE(b.world->set(machine, MachineKey{}));
    const LaunchSpec spec = b.shell("echo started", "theirs.log");
    const Id theirs = b.program(spec, Wanted::Running, machine), ours = b.program(b.shell("exit 0", "ours.log"));
    REQUIRE(b.reaches(ours, Doing::Ended));
    b.run_for(kQuietTime);
    CHECK_FALSE(b.state(theirs));
    CHECK(b.wanted(theirs) == Wanted::Running);
    CHECK_FALSE(std::filesystem::exists(spec.log));
}

TEST_CASE("programs: a launch that takes a second holds up no step") {
    ScratchDir scripts;
    SupervisorSettings settings = Rig::settings();
    settings.launcher = scripts.path + "/slow-launch";
    std::ofstream(settings.launcher) << "#!/bin/sh\nsleep 1\nexec " << DV_PROCESS_LAUNCHER << " \"$@\"\n";
    std::filesystem::permissions(settings.launcher, std::filesystem::perms::owner_all);
    BoardRig b(test_world(0, size_t(1) << 30), settings);

    const auto asked = Clock::now();
    const Id program = b.program(b.shell(kStaysUp, "slow.log"));
    REQUIRE(b.reaches(program, Doing::Running));
    CHECK(Clock::now() - asked >= 1s);
    const double longest = std::chrono::duration<double, std::milli>(b.longest_step).count();
    MESSAGE("the longest step took " << longest << " ms");
    CHECK(b.longest_step < kLongestStep);
}

TEST_CASE("programs: a launch spec reads back from its payload as it was") {
    auto w = test_world(0, size_t(1) << 30);
    LaunchSpec spec;
    spec.argv = {"blender", "--background", ""};
    spec.env = {"A=1", "GONE"};
    spec.cwd = "/tmp";
    spec.log = "/tmp/blender.log";
    spec.preload = {{PreloadKind::VulkanLayer, "/x/layer.json", "VK_LAYER_x"}};
    spec.channels = {{"display", "DISPLAY_FD", ChannelKind::Stream}};
    spec.limits = {uint64_t(1) << 40, 7, 1.5, 200, 64};
    spec.display = {1280, 720};
    spec.outlives_main = true;
    spec.stop_grace_ms = 5;
    const PayloadBytes* payload = w->payloads().get(store(*w, spec));
    REQUIRE(payload);
    CHECK(launch_spec(*payload) == spec);
    CHECK_FALSE(launch_spec(std::span(*payload).first(payload->size() - 1)));
}

#ifdef DV_PAD_PROBE
namespace {

constexpr uint32_t kLedPage = 0x08, kIndicator = 0x4B;
constexpr const char* kPadName = "DaVinci test pad";
constexpr const char* kOtherName = "DaVinci other pad";

// CI sets DV_REQUIRE_UHID, so there a missing /dev/uhid fails instead of skipping.
bool has_uhid() {
    if (::access("/dev/uhid", R_OK | W_OK) == 0) return true;
    REQUIRE_FALSE(std::getenv("DV_REQUIRE_UHID"));
    MESSAGE("no usable /dev/uhid: device tests skipped");
    return false;
}

// A gamepad with a light its program can switch.
std::vector<uint8_t> pad_with_light() {
    std::vector<uint8_t> pad = hid::gamepad({.buttons = 16, .hat = true, .sticks = 2, .triggers = 2});
    pad.pop_back(); // Its end of collection comes after the light.
    hid::Builder light;
    light.usage_page(kLedPage).usage(kIndicator).logical_min(0).logical_max(1).report_size(1).report_count(1).output(hid::kVariable);
    light.report_size(7).report_count(1).output(hid::kConstant).end_collection();
    pad.insert(pad.end(), light.bytes().begin(), light.bytes().end());
    return pad;
}

Id plug_in(BoardRig& b, Id program) {
    const Id device = input::create_device(*b.world, program, kPadName, 0x1209, 0x0001, pad_with_light());
    REQUIRE(b.world->alive(device));
    return device;
}

LaunchSpec pad_probe(const BoardRig& b, const char* mode, const std::string& log) {
    LaunchSpec spec;
    spec.argv = {DV_PAD_PROBE, mode};
    spec.log = b.dir.path + "/" + log;
    spec.env = {"ASAN_OPTIONS=detect_leaks=0"};
    return spec;
}

bool says(const std::string& log, const std::string& line) { return slurp(log).find(line + "\n") != std::string::npos; }

// Whether this machine has an input device of that name.
bool on_this_machine(const std::string& name) {
    std::error_code gone;
    for (const auto& device : std::filesystem::directory_iterator("/sys/class/input", gone))
        if (slurp(device.path().string() + "/name") == name + "\n") return true;
    return false;
}

// A controller connected to this machine, whose binding brings what it does to the device.
struct Controller {
    BoardRig& b;
    Id source;
    input::Router router{*b.world, b.library.picking(), b.root};

    Controller(BoardRig& board, Id device) : b(board), source(board.world->create(board.root)) {
        b.world->add<InputSource>(source);
        b.world->set(source, InputCategory{input::Source::Gamepad});
        b.world->set(source, InputBinding{device, InputBindingTarget::Element});
    }
    void press(uint16_t button) {
        input::Input in;
        in.kind = input::Kind::Key;
        in.source = source;
        in.code = hid::usage(hid::kButtonPage, button);
        in.phase = input::Phase::Down;
        router.feed(in);
    }
};

} // namespace

TEST_CASE("programs: a gamepad made before its program starts is there when it starts, and a press its binding brings reaches the program") {
    if (!has_uhid()) return;
    BoardRig b;
    const LaunchSpec spec = pad_probe(b, "press", "press.log");
    const Id program = b.program(spec, Wanted::Stopped), pad = plug_in(b, program);
    Controller controller(b, pad);
    b.world->step();
    b.want(program, Wanted::Running);
    REQUIRE_MESSAGE(b.until([&] { return says(spec.log, "ready"); }), slurp(spec.log));
    controller.press(1);
    REQUIRE(b.reaches(program, Doing::Ended));
    CHECK_MESSAGE(says(spec.log, "pressed"), slurp(spec.log));
    CHECK(b.state(program)->exit_code == 0);
}

TEST_CASE("programs: a gamepad made while its program runs appears for that program alone; a new description replaces it, and deleting it unplugs it") {
    if (!has_uhid()) return;
    BoardRig b;
    const LaunchSpec first = pad_probe(b, "watch", "first.log"), second = pad_probe(b, "watch", "second.log");
    const Id program = b.program(first), other = b.program(second);
    REQUIRE_MESSAGE(b.until([&] { return says(first.log, "ready") && says(second.log, "ready"); }), slurp(first.log));

    const Id pad = plug_in(b, program);
    REQUIRE_MESSAGE(b.until([&] { return says(first.log, "connected DaVinci test pad 1209 0001"); }), slurp(first.log));

    input::HidDescription changed = *b.world->get<input::HidDescription>(pad);
    std::snprintf(changed.name, sizeof(changed.name), "%s", kOtherName);
    b.world->set(pad, changed);
    REQUIRE_MESSAGE(b.until([&] { return says(first.log, "connected DaVinci other pad 1209 0001"); }), slurp(first.log));
    CHECK(says(first.log, "disconnected DaVinci test pad 1209 0001"));

    b.world->destroy(pad);
    REQUIRE_MESSAGE(b.until([&] { return says(first.log, "disconnected DaVinci other pad 1209 0001"); }), slurp(first.log));
    CHECK(b.until([] { return !on_this_machine(kOtherName); }));
    CHECK(slurp(second.log) == "initial 0 udev 0\nready\n");
    CHECK(b.state(program)->doing == Doing::Running);
    CHECK(b.state(other)->doing == Doing::Running);
}

TEST_CASE("programs: a report the program sends its gamepad is an event on the gamepad's entity") {
    if (!has_uhid()) return;
    BoardRig b;
    std::vector<std::pair<Id, input::OutputReport>> heard;
    b.world->on<input::OutputReport>([&](World&, Id device, const input::OutputReport& report) { heard.push_back({device, report}); });
    const LaunchSpec spec = pad_probe(b, "light", "light.log");
    const Id program = b.program(spec, Wanted::Stopped), pad = plug_in(b, program);
    b.want(program, Wanted::Running);
    REQUIRE_MESSAGE(b.until([&] { return !heard.empty(); }), slurp(spec.log));
    CHECK(heard[0].first == pad);
    CHECK(heard[0].second.size == 1);
    CHECK(heard[0].second.bytes[0] == 1);
}

TEST_CASE("programs: deleting a program's entity takes its gamepad with it") {
    if (!has_uhid()) return;
    BoardRig b;
    const LaunchSpec spec = pad_probe(b, "hold", "hold.log");
    const Id program = b.program(spec, Wanted::Stopped);
    plug_in(b, program);
    b.want(program, Wanted::Running);
    REQUIRE_MESSAGE(b.until([&] { return says(spec.log, "sdl 1"); }), slurp(spec.log));
    CHECK(on_this_machine(kPadName));
    b.world->destroy(program);
    CHECK(b.until([] { return !on_this_machine(kPadName); }));
}
#endif
