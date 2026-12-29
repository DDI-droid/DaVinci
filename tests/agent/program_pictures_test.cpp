// Programs with a window whose pictures agents' code wires to iPads: the real programs and compositor, with the main node's parts in this process, whose frames a test can count.
#include <doctest/doctest.h>
#include <sys/socket.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include "davinci/process/hook.hpp"
#include "process/vk_frames.hpp"
#include "program_rig.hpp"

using namespace std::chrono_literals;
using namespace program_rig;

TEST_CASE("program pictures: a window is a unit for each pixel in its own colours, comes also when wired long after it was drawn, and goes with its wire") {
    Rig r;
    const Id program = r.start(r.window(kShow)), stream = r.stream_of(program), window = r.show(r.pad());
    r.says(window, "has no StreamSink");
    REQUIRE(r.until([&] { return r.pictures.came() > 0; }));
    r.run_for(500ms);
    CHECK(r.pictures.taken() == 0);

    r.w.set(window, dv::StreamSink{stream});
    REQUIRE_MESSAGE(r.until([&] { return r.pad().shown() > 0; }), r.why(window));
    const auto& shown = r.pad().pixels.shown.back();
    const surface::Surface& s = shown.head.surface;
    CHECK((s.width == kWidth && s.height == kHeight));
    CHECK((s.min.x == 0 && s.min.y == 0 && s.max.x == kWidth && s.max.y == kHeight));
    CHECK(s.colours == surface::Colours::Srgb);
    CHECK(colour(shown) == kColour);
    CHECK(r.told(window) == "");

    r.w.remove<dv::StreamSink>(window);
    r.says(window, "has no StreamSink");
    CHECK(r.runs(program));
}

TEST_CASE("program pictures: without a wire nothing is sent and the program draws on at its own rate; one wire brings the pictures, and they end with it") {
    Rig r;
    const Id program = r.start(r.window(kAnimate)), stream = r.stream_of(program);
    REQUIRE(r.until([&] { return r.pictures.came() > 0; }));
    uint64_t came = r.pictures.came();
    r.run_for(2s);
    MESSAGE((r.pictures.came() - came) << " frames in two seconds without a wire");
    CHECK(r.pictures.came() - came > 90);
    CHECK(r.pictures.taken() == 0);

    const Id window = r.show(r.pad(), stream);
    REQUIRE_MESSAGE(r.until([&] { return r.pad().shown() > 10; }), r.why(window));
    r.w.remove<dv::StreamSource>(stream);
    r.says(window, "names no entity with a StreamSource");
    r.run_for(200ms);
    const size_t shown = r.pad().shown();
    const uint64_t taken = r.pictures.taken();
    came = r.pictures.came();
    r.run_for(1s);
    CHECK(r.pad().shown() == shown);
    CHECK(r.pictures.taken() == taken);
    CHECK(r.pictures.came() - came > 45);
}

TEST_CASE("program pictures: two iPads that show one stream cost one picture for each frame") {
    Rig r(2);
    const Id stream = r.stream_of(r.start(r.window(kAnimate)));
    const Id first = r.show(r.pad(0), stream);
    r.show(r.pad(1), stream);
    REQUIRE_MESSAGE(r.until([&] { return r.pad(0).shown() > 0 && r.pad(1).shown() > 0; }), r.why(first));
    const size_t one = r.pad(0).shown(), other = r.pad(1).shown();
    const uint64_t taken = r.pictures.taken(), came = r.pictures.came();
    r.run_for(2s);
    MESSAGE((r.pictures.came() - came) << " frames, " << (r.pictures.taken() - taken) << " pictures; the iPads showed " << (r.pad(0).shown() - one) << " and "
                                     << (r.pad(1).shown() - other));
    CHECK(r.pad(0).shown() > one + 10);
    CHECK(r.pad(1).shown() > other + 10);
    CHECK(r.pictures.taken() - taken <= r.pictures.came() - came + 1);
}

TEST_CASE("program pictures: another entity that comes to show a stream changes nothing of its picture") {
    Rig r(2);
    const Id stream = r.stream_of(r.start(r.window(kAnimate)));
    const Id other = r.show(r.pad(1)), first = r.show(r.pad(0), stream);
    REQUIRE(other.v < first.v);
    r.w.set(other, dv::Bounds{{0, 0, 0}, {2.0f * kWidth, 2.0f * kHeight, 0}});
    REQUIRE_MESSAGE(r.until([&] { return r.pad(0).shown() > 0; }), r.why(first));
    const uint32_t before = r.pad(0).pixels.shown.back().head.surface.number;

    r.w.set(other, dv::StreamSink{stream});
    REQUIRE_MESSAGE(r.until([&] { return r.pad(1).shown() > 10; }), r.why(other));
    const surface::Surface& s = r.pad(0).pixels.shown.back().head.surface;
    CHECK(s.number == before);
    CHECK((s.max.x == kWidth && s.max.y == kHeight));
}

TEST_CASE("program pictures: what the Vulkan hook takes is shown once the launch spec has it, and until then the entity says that it hasn't") {
    if (!process::test::can_export()) return;
    Rig r;
    process::LaunchSpec spec = r.window("exec " DV_VK_PRESENT_PROBE " 6000 16 336699");
    spec.display = {};
    const Id without = r.stream_of(r.start(spec));
    process::hook::add(spec, DV_VKHOOK_MANIFEST);
    const Id with = r.stream_of(r.start(spec));
    const Id window = r.show(r.pad(), without);
    r.w.set(window, dv::RenderOn{dv::RenderMethod::VulkanHook});
    r.says(window, "has no Vulkan hook");

    r.w.set(window, dv::StreamSink{with});
    REQUIRE_MESSAGE(r.until([&] { return r.pad().shown() > 0; }), r.why(window));
    CHECK(colour(r.pad().pixels.shown.back()) == kColour);
    CHECK(r.told(window) == "");
}

TEST_CASE("program pictures: a program that ends, is killed or never had a window says so on the entity that shows it") {
    Rig r;
    const Id ends = r.show(r.pad(), r.stream_of(r.start(r.window("exec " DV_TEST_CLIENT " exit 336699 7"))));
    r.says(ends, "ended with exit code 7");
    const Id killed = r.show(r.pad(), r.stream_of(r.start(r.window(DV_TEST_CLIENT " show 336699 & sleep 1; kill -KILL $$"))));
    r.says(killed, "ended by signal 9");
    process::LaunchSpec plain = r.window("sleep 60");
    plain.display = {};
    r.says(r.show(r.pad(), r.stream_of(r.start(plain))), "has no display");
    r.says(r.show(r.pad(), r.stream_of(r.root)), "is under none");
}

TEST_CASE("program pictures: a broken message ends that picture and says why; the program and the board go on") {
    ScratchDir scripts;
    const std::string broken = scripts.path + "/compositor";
    std::ofstream(broken) << "#!/bin/bash\nprintf broken >&\"$DAVINCI_DISPLAY_FD\"\nexec " DV_COMPOSITOR " \"$@\"\n";
    std::filesystem::permissions(broken, std::filesystem::perms::owner_all);
    Rig r(1, settings(broken));
    const Id program = r.start(r.window(kAnimate)), window = r.show(r.pad(), r.stream_of(program));
    r.says(window, "message shorter than its header");
    const uint64_t came = r.pictures.came();
    r.run_for(1s);
    CHECK(r.pictures.came() - came > 45);
    CHECK(r.pictures.taken() == 0);
    CHECK(r.runs(program));
}

TEST_CASE("program pictures: steps of 200 ms hold up no frame") {
    constexpr auto kSlow = 200ms;
    Rig r;
    const Id window = r.show(r.pad(), r.stream_of(r.start(r.window(kAnimate))));
    REQUIRE_MESSAGE(r.until([&] { return r.pad().shown() > 10; }), r.why(window));
    const uint64_t taken = r.pictures.taken(), came = r.pictures.came();
    const size_t shown = r.pad().shown();
    constexpr size_t kSteps = 15;
    for (size_t i = 0; i < kSteps; ++i) {
        r.w.step();
        for (const auto next = std::chrono::steady_clock::now() + kSlow; std::chrono::steady_clock::now() < next; std::this_thread::sleep_for(2ms)) {
            r.pad().w().step();
            r.pad().take();
        }
    }
    MESSAGE(kSteps << " steps: " << (r.pictures.came() - came) << " frames came, " << (r.pictures.taken() - taken) << " were taken, " << (r.pad().shown() - shown) << " shown");
    CHECK(r.pictures.came() - came > 10 * kSteps);
    CHECK(2 * (r.pictures.taken() - taken) > r.pictures.came() - came);
    CHECK(r.pad().shown() - shown > 4 * kSteps);
}

// Mesa's software GPU hands the compositor dmabufs through udmabuf, as a GPU's driver does. The compositor would pass this program's own shared memory straight on, so it has to draw.
TEST_CASE("program pictures: a window that a GPU draws is read where it lies") {
    if (!process::test::can_export()) return;
    std::mutex mu;
    process::Fd sent;
    Rig r(1, settings(), [&](process::Windows& windows) {
        windows.frames = [&](Id, bool, process::Fd channel) {
            const std::lock_guard lock(mu);
            sent = std::move(channel);
        };
    });
    process::LaunchSpec spec = r.window(kShow);
    spec.env = {"WLR_RENDERER=gles2", "WLR_RENDERER_FORCE_SOFTWARE=1", "WLR_SCENE_DISABLE_DIRECT_SCANOUT=1"};
    const Id program = r.start(spec), window = r.show(r.pad(), r.stream_of(program));

    // Its first frame, only looked at, so the media thread still reads it.
    process::display::Frame first;
    REQUIRE_MESSAGE(r.until([&] {
        const std::lock_guard lock(mu);
        return sent && ::recv(sent.get(), &first, sizeof(first), MSG_PEEK | MSG_DONTWAIT) == ssize_t(sizeof(first)) && first.header.kind == process::display::Kind::Frame;
    }), r.why(window));
    CHECK(first.shared_memory == 0);
    r.pictures.read({program, false}, std::move(sent));
    REQUIRE_MESSAGE(r.until([&] { return r.pad().shown() > 0; }), r.why(window));
    CHECK(colour(r.pad().pixels.shown.back()) == kColour);
}
