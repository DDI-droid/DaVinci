// The real davinci-node draws what RenderOn puts there, and sends it to the iPads that agents' code has wired to it.
#include <doctest/doctest.h>

#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "davinci/lib/wires.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/render/description.hpp"
#include "pad.hpp"
#include "slow_files.hpp"
#include "src/stream/node_render.hpp"
#include "src/stream/nvenc.hpp"
#include "stream/memory_picture.hpp"

using namespace node_run;

namespace {

using dv::Id;
using dv::World;
using streamtest::MemoryPicture;
namespace ink = dv::ink;
namespace stream = dv::stream;
namespace surface = dv::surface;

// The test process draws too, to compare; without a GPU there is nothing to see here, which CI must not take for a pass.
dv::render::VulkanDevice* device() {
    static const std::unique_ptr<dv::render::VulkanDevice> opened = [] {
        std::string why;
        auto d = dv::render::VulkanDevice::open({}, &why);
        if (!d && std::getenv("DV_REQUIRE_GPU")) FAIL("DV_REQUIRE_GPU is set but no GPU opens: " << why);
        return d;
    }();
    return opened.get();
}

dv::render::Compiled compiled(const std::string& name) {
    std::string why;
    auto shader = dv::render::SlangCompiler({DV_SHADERS_DIR, DV_HARFBUZZ_DIR}).compile(name, text_of(std::string(DV_SHADERS_DIR) + "/" + name + ".slang"), &why);
    REQUIRE_MESSAGE(shader, why);
    return std::move(*shader);
}

// An iPad that shows what the node draws, in memory.
struct Viewer {
    struct Shown {
        dv::streams::Consumer records;
        MemoryPicture pixels;
        surface::Follower follower{pixels};
        size_t taken = 0;
    };

    Viewer(const std::string& log, const std::string& name) : pad(pairing_in(log), {}, 0, name) {
        REQUIRE_MESSAGE(pad.until([&] { return pad.board() != Id{}; }), text_of(log));
        const Id machine = w().parent(pad.board());
        view = w().create(machine);
        look_at({});
        display = w().create(machine);
        show_on({256, 192});
        w().set(display, dv::ScreenView{view});
    }
    World& w() { return pad.w(); }
    void show_on(dv::Vec2 size) {
        dv::Screen screen;
        screen.size = size;
        w().set(display, screen);
    }
    std::string told(Id id) {
        const dv::RenderFailure* f = w().get<dv::RenderFailure>(id);
        return f ? std::string(f->why) : std::string();
    }
    void look_at(dv::Vec3d camera) {
        dv::ViewState v;
        v.camera = camera;
        w().set(view, v);
    }
    // What this iPad shows of the entity from now on.
    Shown& show(Id id) {
        std::unique_ptr<Shown>& s = shown[id.v];
        if (!s) {
            s = std::make_unique<Shown>();
            s->records = streams.consumer(id);
        }
        return *s;
    }
    void take() {
        for (auto& [id, s] : shown)
            while (const auto record = s->records.next()) {
                ++s->taken;
                if (!s->follower.take(record->bytes->bytes())) s->records.begin_again();
            }
    }
    template <class Predicate> bool until(Predicate&& done) {
        return pad.until([&] {
            take();
            return done();
        });
    }
    void run(int steps) {
        for (int i = 0; i < steps; ++i) {
            pad.run(1);
            take();
        }
    }

    Pad pad;
    dv::wires::Wires wires{pad.w(), *pad.machine.network};
    dv::streams::Streams streams{pad.w(), *pad.machine.network};
    Id view, display;
    std::map<uint64_t, std::unique_ptr<Shown>> shown;
};

// The entity as this process draws it from that iPad's own world, with no network between.
MemoryPicture::Shown drawn_here(Viewer& v, Id id) {
    struct Kept final : stream::Records {
        explicit Kept(std::vector<std::vector<std::byte>>& to) : records(to) {}
        bool put(std::vector<std::byte> record, uint64_t, bool) override {
            records.push_back(std::move(record));
            return true;
        }
        bool ready() const override { return true; }
        bool beginning_wanted() const override { return false; }
        std::vector<uint64_t> lost() override { return {}; }
        std::vector<std::vector<std::byte>>& records;
    };
    dv::render::Compiled cull = compiled("scene_cull"), draw = compiled("scene");
    std::vector<std::vector<std::byte>> records;
    stream::PicturesConfig config;
    config.device = device();
    std::string why;
    config.passes = stream::Passes::make(*device(), compiled("surface"), &why);
    REQUIRE_MESSAGE(config.passes, why);
    config.scene_cull = dv::render::store(v.w(), cull);
    config.scene_draw = dv::render::store(v.w(), draw);
    config.open_stream = [&](World&, Id) { return std::make_unique<Kept>(records); };
    const auto pictures = std::make_unique<stream::Pictures>(v.w(), v.pad.library->order(), std::move(config));
    // The main node's stream isn't in an iPad's world, so between two of its steps the entity names one of its own.
    const dv::StreamSink wired = *v.w().get<dv::StreamSink>(id);
    const Id own = v.w().create(v.w().parent(v.pad.board()), dv::StreamSource{});
    v.w().set(id, dv::StreamSink{own});
    const bool drawn = within(kPatience, [&] {
        // Its shaders are compiled beside the steps, and here are none.
        if (!nothing_loads(v.w())) {
            v.w().payloads().loader->step();
            pictures->look_again();
        }
        pictures->render();
        const stream::Picture* p = pictures->picture(id);
        return p && within(kPatience, [&] { return p->idle(); }) && !records.empty();
    });
    v.w().set(id, wired);
    v.w().destroy(own);
    REQUIRE(drawn);
    MemoryPicture pixels;
    surface::Follower follower(pixels);
    for (const std::vector<std::byte>& record : records) REQUIRE(follower.take(record));
    REQUIRE_FALSE(pixels.shown.empty());
    return pixels.shown.back();
}

bool same(const MemoryPicture::Shown& a, const MemoryPicture::Shown& b) {
    const surface::Surface &s = a.head.surface, &t = b.head.surface;
    return s.width == t.width && s.height == t.height && s.min.x == t.min.x && s.min.y == t.min.y && s.max.x == t.max.x && s.max.y == t.max.y && a.rgba == b.rgba;
}

// Whether something was drawn at all: ink covers some pixels wholly, and leaves the corners of its box empty.
bool has_ink(const MemoryPicture::Shown& shown) {
    size_t opaque = 0, empty = 0;
    for (size_t i = 3; i < shown.rgba.size(); i += surface::kPixelBytes) {
        opaque += shown.rgba[i] == 255;
        empty += shown.rgba[i] == 0;
    }
    return opaque > 100 && empty > 100;
}

std::string id_of(Id id) { return "dv::Id(" + std::to_string(id.v) + "ull)"; }

// Agents' code that does this once, as a snippet of the Clang CLI; from the agent with this number, if any.
Run agent(const std::string& board, const std::string& body, int number = 0) {
    const Run r = clang(board, number ? "--agent " + std::to_string(number) : "", "#include <string>\n#include \"agent/api.hpp\"\n#include \"davinci/framework.hpp\"\n#include \"davinci/lib/ink.hpp\"\n"
                                   "#include \"davinci/lib/surface_stream.hpp\"\n#include \"davinci/net/streams.hpp\"\n#include \"davinci/payloads.hpp\"\n#include \"davinci/render/description.hpp\"\n"
                                   "dv::code_process::once([](dv::World& w) {\n" + body + "\n});\n");
    REQUIRE_MESSAGE(r.code == 0, r.output);
    return r;
}

std::string draw_on(Id id, const std::string& method) { return "w.set(" + id_of(id) + ", dv::RenderOn{dv::RenderMethod::" + method + "});"; }
// The wire, which only code makes: a stream under the main node, and what shows it.
std::string wire(Id id) {
    return "{ const dv::Id stream = w.create(dv::kMainMachine); w.set(stream, dv::StreamSource{}); w.set(" + id_of(id) + ", dv::StreamSink{stream}); }";
}
std::string paint(Id id, const std::string& colour) {
    return "w.write<dv::ink::Stroke>(" + id_of(id) + ")->brush.color = {" + colour + ", 1};";
}

size_t times(const std::string& in, const std::string& what) {
    size_t n = 0;
    for (size_t at = in.find(what); at != std::string::npos; at = in.find(what, at + what.size())) ++n;
    return n;
}

// How many iPads the main node has a link to.
constexpr const char* kCountLinks = R"cpp(
    int up = 0;
    w.query<const dv::ConnectionState>().each([&](dv::Id id, const dv::ConnectionState& link) {
        up += w.parent(id) == dv::kMainMachine && link.status == dv::ConnectionStatus::Up;
    });
    dv::code_process::print(std::to_string(up) + " linked\n");
)cpp";

// How many streams the main node has, and to how many machines they go.
constexpr const char* kCountStreams = R"cpp(
    int sources = 0, ends = 0, sinks = 0;
    w.query<const dv::StreamSource>().each([&](dv::Id, const dv::StreamSource&) { ++sources; });
    w.query<const dv::StreamEnd>().each([&](dv::Id, const dv::StreamEnd& end) { ends += !end.receives; });
    w.query<const dv::StreamSink>().each([&](dv::Id, const dv::StreamSink&) { ++sinks; });
    dv::code_process::print(std::to_string(sources) + " streams to " + std::to_string(ends) + " machines, " + std::to_string(sinks) + " shown\n");
)cpp";

// Whether the board process has the machine's Vulkan loaded.
bool has_vulkan(const Node& node) { return text_of("/proc/" + std::to_string(board_process(node.pid)) + "/maps").find("libvulkan") != std::string::npos; }

// The milliseconds of processor time the thread that steps the board has used.
double stepping_ms(const Node& node) {
    const std::string pid = std::to_string(board_process(node.pid));
    return std::stod(text_of("/proc/" + pid + "/task/" + pid + "/schedstat")) / 1e6;
}

// A davinci-node with a board for iPads.
struct Board {
    ScratchDir dir;
    std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node{board, log, kCompileMs, kForIPads};

    Board() { REQUIRE_MESSAGE(attached(board), text_of(log)); }
    Run run(const std::string& body) const { return agent(board, body); }
};

} // namespace

TEST_CASE("node draws: a wired iPad shows the node's picture bit by bit, also changed and resized; a move sends nothing, and nothing comes once the iPad draws it again") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw();
    v.run(60);
    CHECK_FALSE(has_vulkan(b.node));

    b.run(draw_on(line, "NodeEncode") + wire(line));
    Viewer::Shown& shown = v.show(line);
    REQUIRE_MESSAGE(v.until([&] { return !shown.pixels.shown.empty(); }), text_of(b.log));
    CHECK(has_ink(shown.pixels.shown.back()));
    CHECK(same(shown.pixels.shown.back(), drawn_here(v, line)));
    CHECK(has_vulkan(b.node));
    v.run(200);
    const size_t still = shown.taken;
    CHECK(b.run(kCountStreams).output.find("1 streams to 1 machines, 1 shown") != std::string::npos);
    if (std::string no_encoder; !stream::open_nvenc(device()->uuid(), &no_encoder)) CHECK_MESSAGE(times(text_of(b.log), no_encoder) == 1, text_of(b.log));

    dv::Placement moved = *v.w().get<dv::Placement>(line);
    moved.pos.x += 5;
    v.w().set(line, moved);
    v.run(200);
    CHECK(shown.taken == still);

    b.run(paint(line, "1, 0, 0"));
    REQUIRE_MESSAGE(v.until([&] { return shown.taken > still; }), text_of(b.log));
    v.run(100);
    CHECK(same(shown.pixels.shown.back(), drawn_here(v, line)));

    const uint32_t width = shown.pixels.shown.back().head.surface.width;
    moved.scale = {0.5f, 0.5f, 1};
    v.w().set(line, moved);
    REQUIRE_MESSAGE(v.until([&] { return shown.pixels.shown.back().head.surface.width < width; }), text_of(b.log));
    v.run(100);
    CHECK(same(shown.pixels.shown.back(), drawn_here(v, line)));

    b.run(draw_on(line, "IPadNative"));
    v.run(100);
    const size_t back = shown.taken;
    b.run(paint(line, "0, 1, 0"));
    v.run(200);
    CHECK(shown.taken == back);
    // What code wired stays until code takes it away.
    CHECK(b.run(kCountStreams).output.find("1 streams to 1 machines, 1 shown") != std::string::npos);
}

TEST_CASE("node draws: a node that starts to draw has its shaders from the build and compiles none") {
    if (!device()) return;
    const ScratchDir dir;
    const std::string loads = dir.path + "/loads";
    // Each process writes what it loads; Slang loads its SPIR-V tools with the first shader that a compiler is given.
    const Variable debug{"LD_DEBUG", "files"}, to{"LD_DEBUG_OUTPUT", loads};
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw();
    b.run(draw_on(line, "NodeEncode") + wire(line));
    Viewer::Shown& shown = v.show(line);
    REQUIRE_MESSAGE(v.until([&] { return !shown.pixels.shown.empty(); }), text_of(b.log));
    const std::string loaded = text_of(loads + "." + std::to_string(board_process(b.node.pid)));
    REQUIRE(count_of(loaded, "libvulkan") > 0);
    CHECK(count_of(loaded, "slang-glslang") == 0);
}

TEST_CASE("node draws: RenderOn alone sends nothing and says on the entity that it has no StreamSink, until code has wired it to a stream of the main node") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw();
    const auto told = [&] { return v.told(line); };
    b.run(draw_on(line, "NodeEncode"));
    REQUIRE_MESSAGE(v.until([&] { return !told().empty(); }), text_of(b.log));
    CHECK_MESSAGE(told().find("has no StreamSink") != std::string::npos, told());
    v.run(200);
    CHECK_FALSE(v.w().has<dv::StreamSink>(line));
    CHECK(b.run(kCountStreams).output.find("0 streams to 0 machines, 0 shown") != std::string::npos);

    b.run("const dv::Id stream = w.create(" + id_of(line) + "); w.set(stream, dv::StreamSource{}); w.set(" + id_of(line) + ", dv::StreamSink{stream});");
    CHECK_MESSAGE(v.until([&] { return told().find("another machine's tree") != std::string::npos; }), told());

    Viewer::Shown& shown = v.show(line);
    b.run(wire(line));
    REQUIRE_MESSAGE(v.until([&] { return !shown.pixels.shown.empty() && told().empty(); }), text_of(b.log));
    CHECK(same(shown.pixels.shown.back(), drawn_here(v, line)));
}

TEST_CASE("node draws: agents hear once of each entity without a wire, and once that a description fails, also when it had no wire before") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw(), plain = v.pad.draw();
    v.run(60);
    std::string heard;
    const auto listen = [&] { heard += clang(b.board, "--status").output; };
    const auto hears = [&](const std::string& what) {
        return v.until([&] {
            listen();
            return heard.find(what) != std::string::npos;
        });
    };
    const std::string no_wire = "has no StreamSink", fails = "can't be drawn by its description";
    b.run("const std::string broken = \"no description\"; w.set(" + id_of(line) +
          ", dv::RenderDescription{w.payloads().put(broken.data(), broken.size(), w.step_number())});" + draw_on(line, "NodeEncode") + draw_on(plain, "NodeEncode"));
    REQUIRE_MESSAGE(hears(no_wire), heard);
    v.run(200);
    listen();
    CHECK_MESSAGE(times(heard, no_wire) == 2, heard);
    CHECK_MESSAGE(times(heard, "entity " + std::to_string(plain.v)) == 1, heard);
    CHECK_MESSAGE(times(heard, fails) == 0, heard);

    b.run(wire(line));
    REQUIRE_MESSAGE(hears(fails), heard);
    v.run(200);
    listen();
    CHECK_MESSAGE(times(heard, fails) == 1, heard);
    CHECK_MESSAGE(times(heard, no_wire) == 2, heard);
    CHECK_FALSE(v.told(line).empty());
    CHECK(v.told(line).find(no_wire) == std::string::npos);
}

TEST_CASE("node draws: the agent that put an entity on the node hears why it gets no picture, and no other does") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id first = v.pad.draw(), second = v.pad.draw();
    v.run(60);
    agent(b.board, draw_on(first, "NodeEncode"), 7);
    agent(b.board, draw_on(second, "NodeEncode"), 8);
    std::string heard;
    const auto told = [&](Id id, int number) { return times(heard, "for agent " + std::to_string(number) + ": entity " + std::to_string(id.v) + " gets no picture"); };
    CHECK(v.until([&] {
        heard += clang(b.board, "--status").output;
        return times(heard, "gets no picture") >= 2;
    }));
    v.run(100);
    heard += clang(b.board, "--status").output;
    CHECK_MESSAGE((told(first, 7) == 1 && told(second, 8) == 1 && times(heard, "gets no picture") == 2), heard);

    // One that takes it over hears it too.
    heard.clear();
    agent(b.board, draw_on(first, "None"), 8);
    agent(b.board, draw_on(first, "NodeEncode"), 8);
    CHECK_MESSAGE(v.until([&] {
        heard += clang(b.board, "--status").output;
        return told(first, 8) == 1;
    }), heard);
    CHECK_MESSAGE(times(heard, "gets no picture") == 1, heard);
}

TEST_CASE("node draws: an entity whose stream is gone or is no program's says so, until code wires it again") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw(), program = v.pad.draw(), hook = v.pad.draw();
    b.run(draw_on(line, "NodeEncode") + wire(line) + draw_on(program, "Process") + wire(program) + draw_on(hook, "VulkanHook") + wire(hook));
    Viewer::Shown& shown = v.show(line);
    REQUIRE_MESSAGE(v.until([&] { return !shown.pixels.shown.empty() && v.w().has<dv::StreamSink>(hook); }), text_of(b.log));
    v.run(100);
    CHECK(v.told(line) == "");
    const auto no_program = [&](Id id) { return v.told(id).find("its StreamSource has to be on a child of the program") != std::string::npos; };
    CHECK_MESSAGE(v.until([&] { return no_program(program) && no_program(hook); }), v.told(program));
    const auto stream_of = [](Id id) { return "w.get<dv::StreamSink>(" + id_of(id) + ")->stream"; };
    b.run("w.remove<dv::StreamSource>(" + stream_of(line) + "); w.destroy(" + stream_of(program) + "); w.remove<dv::StreamSource>(" + stream_of(hook) + ");");
    for (const Id id : {line, program, hook})
        CHECK_MESSAGE(v.until([&] { return v.told(id).find("names no entity with a StreamSource") != std::string::npos; }), v.told(id));
    b.run(wire(line) + wire(program) + wire(hook));
    CHECK_MESSAGE(v.until([&] { return v.told(line).empty() && no_program(program) && no_program(hook); }), v.told(line));
}

#ifdef DV_TEST_CLIENT
TEST_CASE("node draws: agents' code starts a program with a window and wires its picture by hand; the iPad shows it until the wire goes, and the program runs on") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Run made = clang(b.board, "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/net/streams.hpp"
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {")cpp" DV_TEST_CLIENT R"cpp(", "animate", "336600"};
    spec.display = {320, 200};
    const dv::Id program = w.create(dv::root(w)), stream = w.create(program), window = w.create()cpp" + id_of(v.pad.board()) + R"cpp();
    w.set(program, dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
    w.set(stream, dv::StreamSource{});
    w.set(window, dv::Placement{});
    w.set(window, dv::StreamSink{stream});
    w.set(window, dv::RenderOn{dv::RenderMethod::Process});
});
)cpp");
    REQUIRE_MESSAGE(made.code == 0, made.output);
    REQUIRE_MESSAGE(v.until([&] { return !v.pad.on_board<dv::StreamSink>().empty(); }), text_of(b.log));
    const Id window = v.pad.on_board<dv::StreamSink>().front(), wired = v.w().get<dv::StreamSink>(window)->stream;
    Viewer::Shown& shown = v.show(window);
    REQUIRE_MESSAGE(v.until([&] { return shown.pixels.shown.size() > 2 || v.told(window).find("cgroup") != std::string::npos; }), (v.told(window) + text_of(b.log)));
    if (shown.pixels.shown.empty()) {
        REQUIRE_FALSE_MESSAGE(std::getenv("DV_REQUIRE_PROGRAMS"), v.told(window));
        MESSAGE("programs can't start on this machine: " << v.told(window));
        return;
    }
    const MemoryPicture::Shown& picture = shown.pixels.shown.back();
    const surface::Surface& s = picture.head.surface;
    CHECK((s.width == 320 && s.height == 200 && s.max.x == 320 && s.max.y == 200));
    CHECK((picture.rgba[0] == 0x33 && picture.rgba[1] >= 0x66 && picture.rgba[3] == 255));

    b.run("w.remove<dv::StreamSink>(" + id_of(window) + ");");
    REQUIRE_MESSAGE(v.until([&] { return v.told(window).find("has no StreamSink") != std::string::npos; }), v.told(window));
    v.run(200);
    const size_t last = shown.taken;
    v.run(500);
    CHECK(shown.taken == last);

    b.run("w.set(" + id_of(window) + ", dv::StreamSink{" + id_of(wired) + "});");
    CHECK_MESSAGE(v.until([&] { return shown.taken > last && v.told(window).empty(); }), v.told(window));
}

TEST_CASE("node draws: a finger reaches a program's window though agents' code has crashed") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "touch-pad");
    const std::string log = b.dir.path + "/program.log";
    const Run made = clang(b.board, "", R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/input.hpp"
#include "davinci/lib/process.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/render/description.hpp"
dv::code_process::once([](dv::World& w) {
    dv::process::LaunchSpec spec;
    spec.argv = {")cpp" DV_TEST_CLIENT R"cpp(", "show", "336699"};
    spec.log = ")cpp" + log + R"cpp(";
    spec.display = {320, 200};
    const dv::Id program = w.create(dv::root(w)), stream = w.create(program), window = w.create()cpp" + id_of(v.pad.board()) + R"cpp();
    w.set(program, dv::process::DaVinciProcess{dv::process::store(w, spec), dv::process::Wanted::Running});
    w.set(stream, dv::StreamSource{});
    w.set(window, dv::Placement{});
    w.set(window, dv::RenderDescription{{}, {320, 200}});
    w.set(window, dv::StreamSink{stream});
    w.set(window, dv::RenderOn{dv::RenderMethod::Process});
    w.set(window, dv::SendTo<dv::input::Input>{dv::kMainMachine});
});
)cpp");
    REQUIRE_MESSAGE(made.code == 0, made.output);
    REQUIRE_MESSAGE(v.until([&] { return !v.pad.on_board<dv::StreamSink>().empty(); }), text_of(b.log));
    const Id window = v.pad.on_board<dv::StreamSink>().front();
    Viewer::Shown& shown = v.show(window);
    REQUIRE_MESSAGE(v.until([&] { return !shown.pixels.shown.empty() || v.told(window).find("cgroup") != std::string::npos; }), (v.told(window) + text_of(b.log)));
    if (shown.pixels.shown.empty()) {
        REQUIRE_FALSE_MESSAGE(std::getenv("DV_REQUIRE_PROGRAMS"), v.told(window));
        return;
    }

    const pid_t code = code_process_pid(b.board);
    REQUIRE(code > 0);
    kill(code, SIGKILL);
    REQUIRE(within(kPatience, [&] { return ended(code); }));
    dv::input::Input finger;
    finger.pointer = 1;
    finger.at = {40, 50};
    v.w().emit(window, finger);
    CHECK_MESSAGE(v.until([&] { return text_of(log).find("touch-down 1 40.0 50.0") != std::string::npos; }), text_of(log));
}
#endif

TEST_CASE("node draws: an entity the GPU has no memory for says so, until it is smaller") {
    if (!device()) return;
    constexpr float kHuge = 8192;
    if (device()->limits().storage_range >= uint64_t(kHuge * kHuge) * surface::kPixelBytes) {
        MESSAGE("not tried: this GPU has room for the largest");
        return;
    }
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw();
    v.show_on({kHuge, kHuge});
    dv::Placement at = *v.w().get<dv::Placement>(line);
    at.scale = {34, 400, 1};
    v.w().set(line, at);
    v.run(60);
    b.run(draw_on(line, "NodeEncode") + wire(line));
    CHECK_MESSAGE(v.until([&] { return v.told(line).find("no memory") != std::string::npos; }), text_of(b.log));
    at.scale = {1, 1, 1};
    v.w().set(line, at);
    Viewer::Shown& shown = v.show(line);
    CHECK_MESSAGE(v.until([&] { return !shown.pixels.shown.empty() && v.told(line).empty(); }), v.told(line));
}

TEST_CASE("node draws: two iPads that show one stream get one picture, and each shows it while the other looks elsewhere") {
    if (!device()) return;
    Board b;
    Viewer first(b.log, "draws-pad"), second(b.log, "draws-pad-2");
    const Id line = first.pad.draw();
    Id copy;
    REQUIRE_MESSAGE(second.until([&] {
        first.run(1);
        const std::vector<Id> there = second.pad.on_board<ink::Stroke>();
        if (!there.empty()) copy = there.front();
        return copy != Id{};
    }), text_of(b.log));
    b.run(draw_on(line, "NodeEncode") + wire(line));
    Viewer::Shown &one = first.show(line), &other = second.show(copy);
    const auto both = [&](auto&& done) {
        return first.until([&] {
            second.run(1);
            return done();
        });
    };
    REQUIRE_MESSAGE(both([&] { return !one.pixels.shown.empty() && !other.pixels.shown.empty(); }), text_of(b.log));
    CHECK(same(one.pixels.shown.back(), drawn_here(first, line)));
    CHECK(same(other.pixels.shown.back(), one.pixels.shown.back()));
    CHECK(b.run(kCountStreams).output.find("1 streams to 2 machines, 2 shown") != std::string::npos);

    first.look_at({5000, 0, 0});
    both([n = 0]() mutable { return ++n == 100; });
    const size_t before = other.taken;
    b.run(paint(line, "0, 0, 1"));
    REQUIRE_MESSAGE(both([&] { return other.taken > before; }), text_of(b.log));
    both([n = 0]() mutable { return ++n == 100; });
    CHECK(same(other.pixels.shown.back(), drawn_here(second, copy)));
}

TEST_CASE("node draws: nothing is drawn for the last view of an iPad that is gone") {
    if (!device()) return;
    Board b;
    Viewer first(b.log, "draws-pad");
    auto second = std::make_unique<Viewer>(b.log, "draws-pad-2");
    const Id line = first.pad.draw();
    REQUIRE_MESSAGE(second->until([&] {
        first.run(1);
        return !second->pad.on_board<ink::Stroke>().empty();
    }), text_of(b.log));
    b.run(draw_on(line, "NodeEncode") + wire(line));
    Viewer::Shown& shown = first.show(line);
    REQUIRE_MESSAGE(first.until([&] {
        second->run(1);
        return !shown.pixels.shown.empty();
    }), text_of(b.log));
    first.look_at({5000, 0, 0});
    first.run(100);
    second.reset();
    REQUIRE_MESSAGE(first.until([&] { return b.run(kCountLinks).output.find("1 linked") != std::string::npos; }), text_of(b.log));
    first.run(100);
    const size_t before = shown.taken;
    b.run(paint(line, "1, 0, 0"));
    first.run(500);
    CHECK(shown.taken == before);
    first.look_at({});
    CHECK_MESSAGE(first.until([&] { return shown.taken > before; }), text_of(b.log));
}

TEST_CASE("node draws: an entity out of view is not drawn until a view comes to it") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw();
    v.look_at({5000, 0, 0});
    v.run(60);
    b.run(draw_on(line, "NodeEncode") + wire(line));
    Viewer::Shown& shown = v.show(line);
    REQUIRE_MESSAGE(v.until([&] { return v.w().has<dv::StreamSink>(line); }), text_of(b.log));
    v.run(300);
    CHECK(shown.taken == 0);
    v.look_at({});
    REQUIRE_MESSAGE(v.until([&] { return !shown.pixels.shown.empty(); }), text_of(b.log));
    CHECK(same(shown.pixels.shown.back(), drawn_here(v, line)));
}

TEST_CASE("node draws: after the board process starts again the picture goes on in the stream code made; dv.render can be switched off and on") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw();
    b.run(draw_on(line, "NodeEncode") + wire(line));
    Viewer::Shown& shown = v.show(line);
    REQUIRE_MESSAGE(v.until([&] { return !shown.pixels.shown.empty() && v.pad.machine.sync->outbox() == 0; }), text_of(b.log));

    const uint64_t run = v.pad.machine.sync->run();
    kill(board_process(b.node.pid), SIGSEGV);
    REQUIRE_MESSAGE(v.until([&] { return v.pad.machine.sync->run() != run && v.pad.machine.sync->joined(); }), text_of(b.log));
    REQUIRE_MESSAGE(attached(b.board), text_of(b.log));
    size_t before = shown.taken;
    b.run(paint(line, "1, 0, 0"));
    REQUIRE_MESSAGE(v.until([&] { return shown.taken > before; }), text_of(b.log));
    v.run(200);
    CHECK(same(shown.pixels.shown.back(), drawn_here(v, line)));
    CHECK(b.run(kCountStreams).output.find("1 streams to 1 machines, 1 shown") != std::string::npos);

    b.run("w.stop_system(\"dv.render\");");
    v.run(60);
    before = shown.taken;
    b.run(paint(line, "0, 1, 0"));
    v.run(200);
    CHECK(shown.taken == before);
    b.run("w.system(\"dv.render\");");
    REQUIRE_MESSAGE(v.until([&] { return shown.taken > before; }), text_of(b.log));
    v.run(100);
    CHECK(same(shown.pixels.shown.back(), drawn_here(v, line)));
}

TEST_CASE("node draws: a node without Vulkan says why, once to all agents and on each entity; the reason goes when the iPad draws it again") {
    const Variable nothing("VK_DRIVER_FILES", "/nonexistent.json");
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw(), second = v.pad.draw();
    v.run(60);
    agent(b.board, draw_on(line, "NodeEncode") + draw_on(second, "NodeEncode") + wire(line) + wire(second), 7);
    REQUIRE_MESSAGE(v.until([&] { return v.w().has<dv::RenderFailure>(line) && v.w().has<dv::RenderFailure>(second); }), text_of(b.log));
    const std::string why = v.w().get<dv::RenderFailure>(line)->why;
    CHECK_MESSAGE(why.find("no driver for Vulkan") != std::string::npos, why);
    v.run(100);
    const std::string log = text_of(b.log);
    CHECK_MESSAGE((log.find(why) != std::string::npos && log.find(why) == log.rfind(why)), log);
    const std::string heard = clang(b.board, "--status").output;
    CHECK_MESSAGE((times(heard, "no driver for Vulkan") == 1 && times(heard, "gets no picture") == 0), heard);

    b.run(draw_on(line, "IPadNative"));
    CHECK_MESSAGE(v.until([&] { return !v.w().has<dv::RenderFailure>(line); }), text_of(b.log));
    CHECK(v.w().has<dv::RenderFailure>(second));
}

TEST_CASE("node draws: the thread that steps the board spends little on a picture that changes with every step") {
    if (!device()) return;
    Board b;
    Viewer v(b.log, "draws-pad");
    const Id line = v.pad.draw();
    v.run(60);
    const Run made = clang(b.board, "", "#include \"agent/api.hpp\"\n#include \"davinci/lib/ink.hpp\"\n#include \"davinci/lib/surface_stream.hpp\"\n"
                                        "dv::code_process::system(\"glow\", [](dv::World& w) { w.write<dv::ink::Stroke>(" + id_of(line) +
                                        ")->brush.color.x = float(w.step_number() % 60) / 60; });\n");
    REQUIRE_MESSAGE(made.code == 0, made.output);
    const auto a_step = [&] {
        v.run(100);
        const uint64_t step = v.w().board_step();
        const double before = stepping_ms(b.node);
        v.run(1500);
        const uint64_t steps = v.w().board_step() - step;
        REQUIRE(steps > 30);
        return (stepping_ms(b.node) - before) / double(steps);
    };
    const double without = a_step();
    b.run(draw_on(line, "NodeEncode") + wire(line) + "w.set(" + id_of(line) + ", dv::PictureStream{.exact_rate = 60});");
    Viewer::Shown& shown = v.show(line);
    const double start = stepping_ms(b.node);
    REQUIRE_MESSAGE(v.until([&] { return !shown.pixels.shown.empty(); }), text_of(b.log));
    const double first = stepping_ms(b.node) - start;
    const size_t taken = shown.taken;
    const double with = a_step();
    MESSAGE("the stepping thread's own time: " << without << " ms a step without a picture, " << with << " ms with one, " << shown.taken - taken
                                               << " records meanwhile; " << first << " ms until the first picture was here");
    CHECK(shown.taken > taken + 10);
    // A first picture costs 4 to 15 ms, by whether the driver has its compiled shaders on disk; with the compiling in the step it was 22 to 37.
    CHECK(first < 20);
    // As the iPad's own test for the steps beside a video has it.
    CHECK(with < without + 1);
}

// The main node's own parts in this process, whose drawings a test can count.
TEST_CASE("node draws: one change is one drawing, though the machines go on writing their states on the entity") {
    if (!device()) return;
    using namespace std::chrono_literals;
    quic_test::Machine main = quic_test::main_node("draws-main");
    World& w = *main.world;
    dv::board::Library library(w);
    library.open();
    dv::streams::Streams streams(w, *main.network);
    dv::render::Compiled cull = compiled("scene_cull"), draw = compiled("scene");
    const dv::Hash128 scene_cull = dv::render::store(w, cull), scene_draw = dv::render::store(w, draw);
    stream::ProgramPictures programs(node_shaders());
    stream::NodeRender render(w, library.order(), streams, node_shaders(), scene_cull, scene_draw, programs);

    quic_test::Machine pad = quic_test::joining("draws-pad", dv::MachineKind::IPad, main);
    World& there = *pad.world;
    dv::board::Library pad_library(there);
    pad_library.open();
    dv::streams::Streams pad_streams(there, *pad.network);
    quic_test::Forest forest{main, {&pad}};
    const Id machine = quic_test::join(forest, pad), view = there.create(machine), display = there.create(machine);
    there.set(view, dv::ViewState{});
    dv::Screen screen;
    screen.size = {256, 192};
    there.set(display, screen);
    there.set(display, dv::ScreenView{view});

    std::vector<ink::Sample> path;
    for (int i = 0; i < 60; ++i) path.push_back({float(i), float(i % 20), 0.5f, float(i) * 4});
    const Id line = ink::create(w, path, ink::Brush{}, {}, {}, dv::machines::board_of(w, machine)), wired = w.create(dv::kMainMachine);
    w.set(wired, dv::StreamSource{});
    w.set(line, dv::StreamSink{wired});
    w.set(line, dv::RenderOn{dv::RenderMethod::NodeEncode});
    dv::streams::Consumer shown = pad_streams.consumer(line);
    size_t taken = 0;
    const auto run_for = [&](std::chrono::steady_clock::duration time) {
        const auto start = std::chrono::steady_clock::now();
        for (int written = 0; std::chrono::steady_clock::now() - start < time;) {
            forest.run(1);
            while (shown.next()) ++taken;
            if (std::chrono::steady_clock::now() - start < written * 500ms) continue;
            dv::PictureState state;
            state.pictures_per_second = float(++written);
            if (there.alive(line)) there.set(line, state);
        }
    };
    REQUIRE(forest.until([&] {
        run_for(10ms);
        return taken > 0;
    }));
    run_for(2s);
    const uint64_t before = render.drawings();
    w.write<ink::Stroke>(line)->brush.color = {1, 0, 0, 1};
    run_for(3s);
    CHECK(render.drawings() == before + 1);
    CHECK(w.has<dv::StreamState>(line));
    CHECK(w.has<dv::PictureState>(line));
}

TEST_CASE("node draws: dv.render is in DaVinci's library for as long as the node draws, also while it is stopped") {
    quic_test::Machine main = quic_test::main_node("draws-main");
    World& w = *main.world;
    dv::board::Library library(w);
    library.open();
    dv::streams::Streams streams(w, *main.network);
    stream::ProgramPictures programs("");
    auto render = std::make_unique<stream::NodeRender>(w, library.order(), streams, "", dv::Hash128{}, dv::Hash128{}, programs);
    REQUIRE(w.in_library("dv.render"));
    w.stop_system("dv.render");
    render.reset();
    CHECK_FALSE(w.in_library("dv.render"));
}
