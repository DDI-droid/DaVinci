#pragma once
#include <doctest/doctest.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/process/processes.hpp"
#include "davinci/render/description.hpp"
#include "node_support.hpp"
#include "quic/forest.hpp"
#include "scratch_dir.hpp"
#include "src/stream/node_render.hpp"
#include "stream/memory_picture.hpp"

// The real programs and compositor, with the main node's parts in this process, and iPads over real connections.
namespace program_rig {

using dv::Id;
using dv::World;
namespace process = dv::process;
namespace stream = dv::stream;
namespace surface = dv::surface;

constexpr uint32_t kWidth = 320, kHeight = 200;
// A GPU is opened before the first picture.
constexpr int kPatienceMs = 60000;
constexpr uint32_t kColour = 0x336699;
inline const std::string kShow = "exec " DV_TEST_CLIENT " show 336699";
// A new colour with every frame, as often as its display shows one.
inline const std::string kAnimate = "exec " DV_TEST_CLIENT " animate 336600";

// An iPad that shows what is wired to it, in memory.
struct IPad {
    quic_test::Machine machine;
    dv::board::Library library{w()};
    dv::streams::Streams streams{w(), *machine.network};
    dv::wires::Wires wires{w(), *machine.network};
    Id here, view, display;
    dv::streams::Consumer records;
    streamtest::MemoryPicture pixels;
    surface::Follower follower{pixels};

    IPad(const std::string& name, const quic_test::Machine& main, quic_test::Start how = {}) : machine(quic_test::joining(name, dv::MachineKind::IPad, main, std::move(how))) {
        library.open();
    }
    World& w() { return *machine.world; }
    void take() {
        while (const auto record = records.next())
            if (!follower.take(record->bytes->bytes())) records.begin_again();
    }
    size_t shown() const { return pixels.shown.size(); }
    void show_at(float refresh_hz) {
        dv::Screen screen;
        screen.size = {256, 192};
        screen.refresh_hz = refresh_hz;
        w().set(display, screen);
    }
};

// The one colour of all of a picture's pixels; none when they differ or can be seen through.
inline std::optional<uint32_t> colour(const streamtest::MemoryPicture::Shown& shown) {
    const std::vector<uint8_t>& p = shown.rgba;
    for (size_t i = 0; i < p.size(); i += surface::kPixelBytes)
        if (std::memcmp(&p[i], p.data(), surface::kPixelBytes) != 0 || p[i + 3] != 255) return std::nullopt;
    return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2];
}

inline std::string slurp(const std::string& path) {
    std::ostringstream text;
    text << std::ifstream(path).rdbuf();
    return text.str();
}

inline process::SupervisorSettings settings(const std::string& compositor = DV_COMPOSITOR) {
    process::SupervisorSettings s;
    s.launcher = DV_PROCESS_LAUNCHER;
    s.compositor = compositor;
    return s;
}

struct Rig {
    ScratchDir dir;
    quic_test::Machine main = quic_test::main_node("programs-main");
    World& w = *main.world;
    dv::board::Library library{w};
    Id root = library.open();
    dv::streams::Streams streams{w, *main.network};
    dv::wires::Wires wires{w, *main.network};
    stream::ProgramPictures pictures{node_run::node_shaders()};
    process::Processes processes;
    stream::NodeRender render{w, library.order(), streams, node_run::node_shaders(), {}, {}, pictures};
    quic_test::Forest forest{main, {}};
    std::vector<std::unique_ptr<IPad>> pads;

    // The windows are as the media thread has them, but for what a test puts in its place.
    explicit Rig(int ipads = 1, process::SupervisorSettings with = settings(), const std::function<void(process::Windows&)>& instead = {})
        : processes(w, std::move(with), nullptr, windows(instead)) {
        for (int i = 0; i < ipads; ++i) join(std::make_unique<IPad>("programs-pad-" + std::to_string(i), main));
    }
    void join(std::unique_ptr<IPad> joins) {
        IPad& pad = *pads.emplace_back(std::move(joins));
        forest.machines.push_back(&pad.machine);
        pad.here = quic_test::join(forest, pad.machine);
        pad.view = pad.w().create(pad.here);
        pad.w().set(pad.view, dv::ViewState{});
        pad.display = pad.w().create(pad.here);
        pad.show_at(60);
        pad.w().set(pad.display, dv::ScreenView{pad.view});
    }
    process::Windows windows(const std::function<void(process::Windows&)>& instead) {
        process::Windows all = pictures.windows();
        if (instead) instead(all);
        return all;
    }
    IPad& pad(size_t i = 0) { return *pads[i]; }

    process::LaunchSpec window(const std::string& script, const std::string& log = "program.log") const {
        process::LaunchSpec spec;
        spec.argv = {"/bin/sh", "-c", script};
        spec.log = dir.path + "/" + log;
        spec.display = {kWidth, kHeight};
        return spec;
    }
    Id start(const process::LaunchSpec& spec) {
        const Id program = w.create(root);
        w.set(program, process::DaVinciProcess{process::store(w, spec), process::Wanted::Running});
        return program;
    }
    Id stream_of(Id program) {
        const Id stream = w.create(program);
        w.set(stream, dv::StreamSource{});
        return stream;
    }
    // The entity that shows a program's window on an iPad; its picture comes once code names a stream on it.
    Id show(IPad& on) {
        const Id window = w.create(dv::machines::board_of(w, on.here));
        w.set(window, dv::Placement{});
        w.set(window, dv::RenderOn{dv::RenderMethod::Process});
        w.set(window, dv::PictureStream{.exact_rate = 60});
        on.records = on.streams.consumer(window);
        return window;
    }
    Id show(IPad& on, Id stream) {
        const Id window = show(on);
        w.set(window, dv::StreamSink{stream});
        return window;
    }
    bool until(const std::function<bool()>& done, int patience_ms = kPatienceMs) {
        return forest.until([&] {
            for (auto& pad : pads) pad->take();
            return done();
        }, patience_ms);
    }
    void run_for(std::chrono::milliseconds time) {
        const auto end = std::chrono::steady_clock::now() + time;
        until([&] { return std::chrono::steady_clock::now() >= end; });
    }
    // Why the entity has no picture, as it stands on it.
    std::string told(Id window) {
        const dv::RenderFailure* f = w.get<dv::RenderFailure>(window);
        return f ? f->why : "";
    }
    bool says(Id window, const std::string& what) {
        const bool said = until([&] { return told(window).find(what) != std::string::npos; });
        CHECK_MESSAGE(said, told(window));
        return said;
    }
    bool runs(Id program) {
        const auto* state = w.get<process::ProcessState>(program);
        return state && state->doing == process::Doing::Running;
    }
    // Everything there is to know when a picture doesn't come.
    std::string why(Id window) {
        const auto* state = w.get<process::ProcessState>(w.parent(w.get<dv::StreamSink>(window)->stream));
        return told(window) + "; the program: " + (state ? state->why : "not started") + "; " + std::to_string(pictures.came()) + " frames came, " + std::to_string(pictures.taken()) + " taken";
    }
};

} // namespace program_rig
