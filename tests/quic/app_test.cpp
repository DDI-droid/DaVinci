// The iPad app's first use over real stacks: the board element pairing makes for an iPad, and what the iPad's own input does to it.
#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/shader.hpp"
#include "davinci/save.hpp"
#include "forest.hpp"
#include "scratch_dir.hpp"

namespace quic_test {
namespace {

using dv::Id;
using dv::Vec2;
using dv::World;
using dv::input::Input;
using dv::input::PointerId;
using dv::input::Phase;
namespace ink = dv::ink;
namespace input = dv::input;

constexpr Vec2 kScreen{800, 600};

// The machine's child elements a Pencil draws on.
std::vector<Id> boards(World& w, Id machine) {
    std::vector<Id> out;
    if (w.alive(machine))
        w.children(machine, [&](dv::Handle kid) {
            if (w.has<input::Inkable>(kid.id)) out.push_back(kid.id);
        });
    return out;
}

Id board_of(World& w, Id machine) {
    const std::vector<Id> found = boards(w, machine);
    return found.size() == 1 ? found.front() : Id{};
}

size_t roots(World& w) {
    size_t n = 0;
    w.query<const dv::Root>().each([&](Id, const dv::Root&) { ++n; });
    return n;
}

std::vector<Id> strokes(World& w) {
    std::vector<Id> out;
    w.query<const ink::Stroke>().each([&](Id id, const ink::Stroke&) { out.push_back(id); });
    return out;
}

// A shader record as the node's compiler stores one: its SPIR-V and its entry point's Metal source are payloads it names.
dv::Hash128 stored_shader(World& w, const std::string& entry) {
    using namespace dv::render;
    const std::string spirv = "spirv of " + entry, metal = "metal source of " + entry;
    Shader s;
    s.entries = {{entry, Stage::Compute, {64, 1, 1}, w.payloads().put(metal.data(), metal.size(), w.step_number())}};
    s.params = {{"view", ParamKind::Uniform, 0, 0, 0}};
    s.spirv = w.payloads().put(spirv.data(), spirv.size(), w.step_number());
    s.compilers = "slang and spirv-cross";
    return put(w, s);
}

std::string text_of(const dv::PayloadBytes* bytes) {
    return bytes ? std::string(reinterpret_cast<const char*>(bytes->data()), bytes->size()) : std::string();
}

// The iPad's board entity names the scene, and its records and their Metal source come when the iPad asks.
void check_scene(Forest& forest, World& pad, Id machine, dv::Hash128 cull, dv::Hash128 draw, dv::Hash128 video) {
    const auto named = [&] {
        const Id board = board_of(pad, machine);
        return board ? pad.get<dv::render::SceneShaders>(board) : nullptr;
    };
    REQUIRE(forest.until([&] { return named() != nullptr; }));
    CHECK(named()->cull == cull);
    CHECK(named()->draw == draw);
    REQUIRE(named()->video == video);
    for (const dv::Hash128 record : {cull, draw, video}) {
        std::optional<dv::render::Shader> shader;
        REQUIRE(forest.until([&] {
            shader = dv::render::get_shader(pad, record);
            return shader.has_value();
        }));
        REQUIRE(shader->entries.size() == 1);
        const dv::render::EntryPoint& entry = shader->entries.front();
        REQUIRE(forest.until([&] { return pad.payloads().fetch(entry.msl, pad.step_number()) != nullptr; }));
        CHECK(text_of(pad.payloads().get(entry.msl)) == "metal source of " + entry.name);
    }
}

// Both sides run with the queue limits the core keeps for every machine.
Start with_core_limits() {
    Start options;
    options.tune = [](QuicConfig& config) { config.limits = default_limits(); };
    return options;
}

// Pen samples along a straight line, 90 across.
std::vector<ink::Sample> straight() {
    std::vector<ink::Sample> out;
    for (int i = 0; i <= 30; ++i) out.push_back({float(i) * 3, 0, 0.5f, float(i) * 1000.f / 240.f});
    return out;
}

// The iPad's own parts under its machine element, as the app makes them, and its router with every built-in recognizer.
struct Hands {
    World& w;
    Id screen, finger, pencil, view;
    input::LocalHolds holds{w};
    std::unique_ptr<input::Router> router;
    uint64_t now_ns = 0;

    Hands(World& world, dv::board::Library& library, Id machine) : w(world) {
        view = w.create(machine);
        w.set(view, dv::ViewState{});
        screen = w.create(machine);
        w.add<dv::OutputPort>(screen);
        dv::Screen shown;
        shown.size = kScreen;
        w.set(screen, shown);
        w.set(screen, dv::ScreenView{view});
        finger = source(machine, input::Source::Finger);
        pencil = source(machine, input::Source::Pencil);
        router = std::make_unique<input::Router>(w, library.picking(), view);
        input::install(*router, holds);
        dv::ink_input::install(*router, holds);
    }
    Id source(Id machine, input::Source category) {
        const Id part = w.create(machine);
        w.add<dv::InputSource>(part);
        w.set(part, dv::InputCategory{category});
        w.set(part, dv::InputBinding{{}, dv::InputBindingTarget::UnderPointer});
        return part;
    }
    // One record at a point of the screen, read as the app reads it: the board point under it through the view.
    void feed(Id from, PointerId pointer, Phase phase, Vec2 at) {
        const dv::ViewState& shown = *w.get<dv::ViewState>(view);
        router->on_screen(w.board_step(), shown.zoom);
        Input in;
        in.phase = phase;
        in.pointer = pointer;
        in.source = from;
        in.screen = at;
        in.at = input::board_point(shown, *w.get<dv::Screen>(screen), at);
        in.pressure = 0.5f;
        in.time_ns = now_ns += 4'000'000;
        router->feed(in);
        w.dispatch();
    }
    // A tool element of this iPad's, in use from now on.
    template <class Tool> void use(Id machine) {
        const Id tool = w.create(machine);
        w.set(tool, Tool{});
        w.set(view, input::ActiveTool{tool});
    }
};

// The main node with its board open, and an iPad joined with its library open and its hands on the board.
struct App {
    Machine main = main_node("n7-main", with_core_limits());
    dv::board::Library library{*main.world};
    Id root = library.open();
    Machine pad = joining("n7-pad", dv::MachineKind::IPad, main, with_core_limits());
    dv::board::Library pad_library{*pad.world};
    Id no_root = pad_library.open();
    Forest forest{main, {&pad}};
    Id machine = join(forest, pad);
    Hands hands{*pad.world, pad_library, machine};
    World& w() { return *main.world; }
    World& pw() { return *pad.world; }
    Id board() { return board_of(pw(), machine); }
};

TEST_CASE("app: pairing makes one board element under an iPad's machine element, Inkable and placed, reaches the iPad, and is found again when the iPad or the main node starts again") {
    ScratchDir dir;
    std::string address;
    Id machine, board;
    {
        Machine main = main_node("n7-main");
        World& w = *main.world;
        dv::board::Library library(w);
        const Id root = library.open();
        address = address_of(*main.stack);
        dv::save::Saver saver(w, dir.path, 7);
        Machine pad = joining("n7-pad", dv::MachineKind::IPad, main);
        Machine node = joining("n7-node", dv::MachineKind::Node, main);
        Forest forest{main, {&pad, &node}};
        machine = join(forest, pad);
        const Id other = join(forest, node);
        board = board_of(w, machine);
        REQUIRE(board);
        CHECK(w.has<dv::Placement>(board));
        CHECK(boards(w, other).empty());
        REQUIRE(forest.until([&] { return board_of(*pad.world, machine) == board; }));
        CHECK(pad.world->has<dv::Placement>(board));
        // The board element of an iPad is not the main node's root, on either side.
        CHECK(roots(w) == 1);
        CHECK(dv::root(w) == root);
        CHECK(roots(*pad.world) == 0);

        // Code may stop drawing on the board; the element stays the iPad's board.
        w.remove<input::Inkable>(board);
        forest.run(5);
        pad.stop();
        Machine again = joining("n7-pad", dv::MachineKind::IPad, main);
        Forest back{main, {&again, &node}};
        CHECK(join(back, again) == machine);
        back.run(5);
        CHECK(boards(w, machine).empty());
        w.add<input::Inkable>(board);
        REQUIRE(back.until([&] { return board_of(*again.world, machine) == board; }));
        CHECK(boards(w, machine).size() == 1);
        saver.flush();
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    loaded.world->payloads().backing = dv::save::payload_reader(dir.path);
    Start again;
    again.listen = address;
    again.world = std::move(loaded.world);
    Machine main = main_node("n7-main", std::move(again));
    Machine pad = joining("n7-pad", dv::MachineKind::IPad, main);
    Forest forest{main, {&pad}};
    CHECK(join(forest, pad) == machine);
    REQUIRE(forest.until([&] { return board_of(*pad.world, machine) == board; }));
    CHECK(boards(*main.world, machine).size() == 1);
}

TEST_CASE("app: the scene shaders the main node shares are named on every iPad's board element, now and when pairing makes one, and an iPad fetches them and their code by hash") {
    Machine main = main_node("n7-main", with_core_limits());
    World& w = *main.world;
    dv::board::Library library(w);
    library.open();
    Machine early = joining("n7-pad", dv::MachineKind::IPad, main, with_core_limits());
    Machine late = joining("n7-late", dv::MachineKind::IPad, main, with_core_limits());
    Forest first{main, {&early}};
    const Id early_element = join(first, early);
    const dv::Hash128 cull = stored_shader(w, "scene_cull"), draw = stored_shader(w, "scene_draw"), video = stored_shader(w, "video"), model = stored_shader(w, "model");
    REQUIRE(dv::render::share_scene(w, cull, draw, video, model) == "");
    // The SPIR-V is named by no component, and stays all the same.
    w.payloads().sweep(w.step_number(), 0);

    Forest all{main, {&early, &late}};
    const Id late_element = join(all, late);
    check_scene(all, *early.world, early_element, cull, draw, video);
    check_scene(all, *late.world, late_element, cull, draw, video);
    CHECK(w.payloads().get(dv::render::get_shader(w, draw)->spirv) != nullptr);
    // A scene compiled again takes the old one's place.
    const dv::Hash128 newer = stored_shader(w, "scene_draw_again");
    REQUIRE(dv::render::share_scene(w, cull, newer, video, model) == "");
    CHECK(all.until([&] {
        const dv::render::SceneShaders* s = early.world->get<dv::render::SceneShaders>(board_of(*early.world, early_element));
        return s && s->draw == newer;
    }));
}

TEST_CASE("app: an iPad keeps the scene's shaders and their Metal code with its saved board, so it has them after starting again with no main node") {
    ScratchDir dir;
    {
        Machine main = main_node("n7-main", with_core_limits());
        World& w = *main.world;
        dv::board::Library library(w);
        library.open();
        const dv::Hash128 cull = stored_shader(w, "scene_cull"), draw = stored_shader(w, "scene_draw"), video = stored_shader(w, "video"), model = stored_shader(w, "model");
        REQUIRE(dv::render::share_scene(w, cull, draw, video, model) == "");
        Machine pad = joining("n7-pad", dv::MachineKind::IPad, main, with_core_limits());
        World& pw = *pad.world;
        dv::board::Library pad_library(pw);
        pad_library.open();
        dv::save::Saver saver(pw, dir.path, 7);
        Forest forest{main, {&pad}};
        const Id machine = join(forest, pad);
        check_scene(forest, pw, machine, cull, draw, video);
        // Memory comes back while the iPad runs, so only what a component names stays.
        pw.payloads().sweep(pw.step_number(), 0);
        forest.run(5);
        saver.flush();
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    World& w = *loaded.world;
    w.payloads().backing = dv::save::payload_reader(dir.path);
    std::vector<dv::render::SceneShaders> scenes;
    w.query<const dv::render::SceneShaders>().each([&](Id, const dv::render::SceneShaders& s) { scenes.push_back(s); });
    REQUIRE(scenes.size() == 1);
    for (const dv::Hash128 record : {scenes[0].cull, scenes[0].draw, scenes[0].video}) {
        const std::optional<dv::render::Shader> shader = dv::render::get_shader(w, record);
        REQUIRE(shader.has_value());
        for (const dv::render::EntryPoint& entry : shader->entries) CHECK(text_of(w.payloads().fetch(entry.msl, w.step_number())) == "metal source of " + entry.name);
    }
}

TEST_CASE("app: a scene with more entry points than its component names is refused") {
    const auto w = test_world(dv::kNodeDevice);
    dv::register_framework(*w);
    dv::render::Shader many = *dv::render::get_shader(*w, stored_shader(*w, "scene_draw"));
    many.entries.resize(dv::render::kSceneEntries, many.entries.front());
    for (size_t i = 0; i < many.entries.size(); ++i) many.entries[i].name += std::to_string(i);
    CHECK(dv::render::share_scene(*w, stored_shader(*w, "scene_cull"), dv::render::put(*w, many), stored_shader(*w, "video"), stored_shader(*w, "model")).find("entry points") != std::string::npos);
}

TEST_CASE("app: a Pencil stroke on empty space goes under the iPad's board element and reaches the main node as it is drawn and finished") {
    App app;
    REQUIRE(app.forest.until([&] { return app.board() != Id{}; }));
    const Id board = app.board();
    app.hands.feed(app.hands.pencil, 1, Phase::Down, {200, 300});
    REQUIRE(strokes(app.pw()).size() == 1);
    const Id stroke = strokes(app.pw()).front();
    CHECK(app.pw().parent(stroke) == board);
    CHECK(app.pw().get<dv::Placement>(stroke)->pos.x == -200);
    CHECK(app.pw().get<dv::Placement>(stroke)->pos.y == 0);
    for (int i = 1; i <= 60; ++i) {
        app.hands.feed(app.hands.pencil, 1, Phase::Move, {200 + float(i) * 4, 300 + float(i % 20)});
        app.forest.run(1);
    }
    REQUIRE(app.forest.until([&] { return app.w().alive(stroke) && app.w().get<ink::Stroke>(stroke)->noutline > 0; }));
    CHECK(app.w().has<ink::Unfinished>(stroke));
    CHECK(app.w().parent(stroke) == board);
    app.hands.feed(app.hands.pencil, 1, Phase::Up, {440, 300});
    REQUIRE(app.forest.until([&] {
        const ink::Stroke* there = app.w().get<ink::Stroke>(stroke);
        const ink::Stroke* here = app.pw().get<ink::Stroke>(stroke);
        return there->complete && here->complete && there->outline == here->outline && app.w().payloads().get(there->outline);
    }));
    CHECK(strokes(app.w()).size() == 1);
}

TEST_CASE("app: on an iPad one finger pans on empty space and on an element that handles no finger, and two zoom about the point under them") {
    App app;
    REQUIRE(app.forest.until([&] { return app.board() != Id{}; }));
    Hands& hands = app.hands;
    const auto view = [&] { return *app.pw().get<dv::ViewState>(hands.view); };
    hands.feed(hands.finger, 1, Phase::Down, {400, 300});
    hands.feed(hands.finger, 1, Phase::Move, {450, 300});
    hands.feed(hands.finger, 1, Phase::Up, {450, 300});
    CHECK(view().camera.x == doctest::Approx(-50));
    CHECK(strokes(app.pw()).empty());
    // The board element carries the board's background, which the iPad draws under everything.
    app.w().set(app.board(), dv::board::Background{{0.25f, 0.5f, 0.75f, 1}});
    CHECK(app.forest.until([&] { return dv::board::background(app.pw()).x == 0.25f; }));

    // A stroke the main node made under the board element handles no finger, so its touch goes up to the board.
    dv::Placement at;
    at.pos = {-45, 0, 0};
    const Id line = ink::create(app.w(), straight(), ink::Brush{}, ink::Pen{}, at, app.board());
    REQUIRE(app.forest.until([&] { return app.pw().alive(line) && !ink::outline(app.pw(), line).empty(); }));
    app.forest.run(3);
    hands.feed(hands.finger, 2, Phase::Down, {450, 300});
    CHECK(hands.router->targets(2) == std::vector<Id>{line});
    hands.feed(hands.finger, 2, Phase::Move, {400, 300});
    hands.feed(hands.finger, 2, Phase::Up, {400, 300});
    CHECK(view().camera.x == doctest::Approx(0));

    const dv::Screen& screen = *app.pw().get<dv::Screen>(hands.screen);
    const dv::Vec2d under = input::board_point(view(), screen, {400, 300});
    hands.feed(hands.finger, 3, Phase::Down, {300, 300});
    hands.feed(hands.finger, 4, Phase::Down, {500, 300});
    hands.feed(hands.finger, 3, Phase::Move, {200, 300});
    hands.feed(hands.finger, 4, Phase::Move, {600, 300});
    hands.feed(hands.finger, 3, Phase::Up, {200, 300});
    hands.feed(hands.finger, 4, Phase::Up, {600, 300});
    CHECK(view().zoom == doctest::Approx(2));
    const dv::Vec2d still = input::board_point(view(), screen, {400, 300});
    CHECK(still.x == doctest::Approx(under.x));
    CHECK(still.y == doctest::Approx(under.y));
    // The view is the iPad's own part, so the main node sees where the iPad looks.
    CHECK(app.forest.until([&] {
        const dv::ViewState* there = app.w().alive(hands.view) ? app.w().get<dv::ViewState>(hands.view) : nullptr;
        return there && there->zoom == view().zoom;
    }));
}

TEST_CASE("app: on an iPad the object eraser deletes the strokes on its path and the partial eraser cuts them, on both sides") {
    App app;
    REQUIRE(app.forest.until([&] { return app.board() != Id{}; }));
    const std::vector<ink::Sample> line = straight();
    dv::Placement low;
    low.pos = {-45, 100, 0};
    // One stroke the main node made and one the iPad made.
    const Id cut = ink::create(app.w(), line, ink::Brush{}, ink::Pen{}, low, app.board());
    dv::Placement high;
    high.pos = {-45, -100, 0};
    const Id gone = ink::create(app.pw(), line, ink::Brush{}, ink::Pen{}, high, app.board());
    REQUIRE(app.forest.until([&] { return app.w().alive(gone) && app.pw().alive(cut) && !ink::outline(app.pw(), cut).empty(); }));
    app.forest.run(3);

    Hands& hands = app.hands;
    hands.use<input::ObjectEraser>(app.machine);
    hands.feed(hands.pencil, 1, Phase::Down, {400, 180});
    hands.feed(hands.pencil, 1, Phase::Move, {400, 220});
    hands.feed(hands.pencil, 1, Phase::Up, {400, 220});
    CHECK_FALSE(app.pw().alive(gone));
    CHECK(app.pw().alive(cut));
    REQUIRE(app.forest.until([&] { return !app.w().alive(gone); }));

    REQUIRE(app.forest.until([&] { return ink::samples(app.pw(), cut).size() == line.size(); }));
    hands.use<dv::ink_input::PartialEraser>(app.machine);
    hands.feed(hands.pencil, 2, Phase::Down, {400, 380});
    hands.feed(hands.pencil, 2, Phase::Move, {400, 420});
    hands.feed(hands.pencil, 2, Phase::Up, {400, 420});
    REQUIRE(app.forest.until([&] { return strokes(app.pw()).size() == 2 && strokes(app.w()).size() == 2; }));
    for (const Id piece : strokes(app.w())) CHECK(app.w().parent(piece) == app.board());
}

} // namespace
} // namespace quic_test
