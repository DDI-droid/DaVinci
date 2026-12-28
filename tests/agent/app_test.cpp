// The iPad app's first use with the programs the user runs: davinci-node, its code process and davinci-clang, and a machine of kind iPad over QUIC.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/net/limits.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/shader.hpp"
#include "node_support.hpp"
#include "quic/forest.hpp"
#include "red_png.hpp"

using namespace node_run;

namespace {

using dv::Id;
using dv::World;
namespace ink = dv::ink;
namespace input = dv::input;

const std::vector<std::string> kForIPads = {"--all-interfaces"};

// What an iPad reads from the pairing link.
struct Pairing {
    std::string address, key, code;
};

Pairing read_link(const std::string& link) { return {part_of(link, "address"), part_of(link, "key"), part_of(link, "code")}; }

// Where a paired iPad finds the node, as its log says.
Pairing found_in(const std::string& log) { return read_link(said(log, "find it at ")); }

// The same with a new code, for an iPad that may not be paired yet.
Pairing pairing_in(const std::string& log) {
    found_in(log);
    return read_link(new_link());
}

// The iPad: its own world and library, or a world kept from before and its board, joined to the node the link names, with the same key each time.
struct Pad {
    quic_test::Machine machine;
    std::unique_ptr<dv::board::Library> library;

    explicit Pad(const Pairing& pairing, std::unique_ptr<World> world = {}, uint64_t board = 0, const std::string& name = "n7-app-pad") {
        dv::net::NetworkConfig network;
        network.kind = dv::MachineKind::IPad;
        network.commit = "n7-pad";
        network.main_endpoint = pairing.address + "#" + pairing.key;
        network.code = pairing.code;
        quic_test::Start options;
        options.listen = "0.0.0.0:0";
        options.tune = [](dv::net::QuicConfig& config) { config.limits = dv::net::default_limits(); };
        options.world = std::move(world);
        options.sync.board = board;
        machine = quic_test::start(name, network, std::move(options));
        library = std::make_unique<dv::board::Library>(w());
        library->open();
    }
    World& w() { return *machine.world; }
    Id board() { return dv::machines::own_board(w()); }
    template <class Predicate> bool until(Predicate&& done) {
        const int patience = int(std::chrono::duration_cast<std::chrono::milliseconds>(kPatience).count());
        return quic_test::wait_until(
            [&] {
                w().step();
                return done();
            },
            patience);
    }
    void run(int steps) {
        for (int i = 0; i < steps; ++i) {
            w().step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    // Draws a line with the Pencil, a sample a step.
    Id draw() {
        const Id stroke = ink::begin(w(), ink::Brush{}, ink::Pen{}, dv::Placement{}, board());
        for (int i = 0; i < 60; ++i) {
            const ink::Sample s{float(i) * 4, float(i % 20), 0.5f, float(i) * 4};
            ink::add(w(), stroke, std::span<const ink::Sample>(&s, 1));
            run(1);
        }
        ink::end(w(), stroke);
        return stroke;
    }
    // The elements under the board with the component.
    template <class T> std::vector<Id> on_board() {
        std::vector<Id> out;
        const Id under = board();
        w().query<const T>().each([&](Id id, const T&) {
            if (w().parent(id) == under) out.push_back(id);
        });
        return out;
    }
};

// The id of the board this node made, as it prints it.
uint64_t new_board(const std::string& log) { return std::stoull(said(log, "new board "), nullptr, 16); }

// Agent code that puts a line of ink, a text and an image on the one iPad's board.
std::string make_elements(const std::string& font, const std::string& picture) {
    return R"cpp(
#include <fstream>
#include <iterator>
#include <vector>
#include "agent/api.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
std::vector<char> bytes(const char* path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
dv::code_process::once([](dv::World& w) {
    dv::Id board;
    w.query<const dv::machines::Board>().each([&](dv::Id id, const dv::machines::Board&) { board = id; });
    std::vector<dv::ink::Sample> line;
    for (int i = 0; i <= 30; ++i) line.push_back({float(i) * 3, 0, 0.5f, float(i) * 4});
    dv::ink::create(w, line, dv::ink::Brush{}, dv::ink::Pen{}, dv::Placement{}, board);
    const std::vector<char> font = bytes(")cpp" + font + R"cpp(");
    dv::text::create(w, "hello iPad", dv::text::add_font(w, font.data(), font.size()), dv::text::Style{}, dv::Placement{}, board);
    const std::vector<char> picture = bytes(")cpp" + picture + R"cpp(");
    dv::image::create(w, picture.data(), picture.size(), dv::Placement{}, board);
});
)cpp";
}

// What the code below prints for a stroke that is whole.
std::string line_of(Id stroke, Id board) { return "stroke " + std::to_string(stroke.v) + " complete under " + std::to_string(board.v) + "\n"; }

// Agent code that prints every stroke on the main node, a line each.
constexpr const char* kPrintStrokes = R"cpp(
#include <string>
#include "agent/api.hpp"
#include "davinci/lib/ink.hpp"
dv::code_process::once([](dv::World& w) {
    w.query<const dv::ink::Stroke>().each([&](dv::Id id, const dv::ink::Stroke& s) {
        dv::code_process::print("stroke " + std::to_string(id.v) + (s.complete ? " complete" : " unfinished") + " under " + std::to_string(w.parent(id).v) + "\n");
    });
});
)cpp";

// What agent code keeps of a button's taps in the case with two iPads.
struct Tapped {
    Id by;
    int64_t times = 0;
};

// Agent code that puts a button wired to the main node on an iPad's board, and an image that is only that iPad's.
std::string make_shared_button(const std::string& picture, Id board) {
    return R"cpp(
#include <fstream>
#include <iterator>
#include <vector>
#include "agent/api.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/lib/wires.hpp"
dv::code_process::once([](dv::World& w) {
    const dv::Id board()cpp" + std::to_string(board.v) + R"cpp();
    std::ifstream in(")cpp" + picture + R"cpp(", std::ios::binary);
    const std::vector<char> picture((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const dv::Id button = dv::image::create(w, picture.data(), picture.size(), dv::Placement{}, board);
    w.set(button, dv::input::Gestures{dv::input::gesture_bit(dv::input::GestureKind::Tap)});
    w.set(button, dv::SendTo<dv::input::Tap>{dv::kMainMachine});
    dv::Placement beside;
    beside.pos.x = 100;
    dv::share::keep_own(w, dv::image::create(w, picture.data(), picture.size(), beside, board));
});
)cpp";
}

// Agent code that keeps who tapped the button it made, and how often.
std::string hear_taps(Id button) {
    return R"cpp(
#include "agent/api.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/routing.hpp"
struct Tapped {
    dv::Id by;
    int64_t times = 0;
};
dv::code_process::on<dv::input::Tap>(dv::Id()cpp" + std::to_string(button.v) + R"cpp(), "tapped", [](dv::World& w, dv::Id button, const dv::input::Tap& tap) {
    const Tapped* had = w.get<Tapped>(button);
    w.set(button, Tapped{dv::machines::machine_of(w, tap.viewer), had ? had->times + 1 : 1});
});
)cpp";
}

// Agent code that prints how many images there are with every iPad's copies, and without.
constexpr const char* kCountImages = R"cpp(
#include <string>
#include "agent/api.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/share.hpp"
dv::code_process::once([](dv::World& w) {
    int all = 0, once = 0;
    w.query<const dv::image::Image>().each([&](dv::Id, const dv::image::Image&) { ++all; });
    w.query<const dv::image::Image>().without<dv::share::Copy>().each([&](dv::Id, const dv::image::Image&) { ++once; });
    dv::code_process::print(std::to_string(all) + " images, " + std::to_string(once) + " without copies\n");
});
)cpp";

// What agent code raises and keeps in the case below, as the iPad reads both by name.
struct Cheer {
    int32_t loud = 0;
};
struct Game {
    int32_t started = 0;
};

// Agent code that makes a button on the one iPad's board and wires its taps, and an event of its own, to the main node, where it hears both.
std::string make_button(const std::string& picture) {
    return R"cpp(
#include <fstream>
#include <iterator>
#include <vector>
#include "agent/api.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/wires.hpp"
struct Cheer {
    int32_t loud = 0;
};
struct Game {
    int32_t started = 0;
};
dv::code_process::once([](dv::World& w) {
    dv::Id board;
    w.query<const dv::machines::Board>().each([&](dv::Id id, const dv::machines::Board&) { board = id; });
    std::ifstream in(")cpp" + picture + R"cpp(", std::ios::binary);
    const std::vector<char> picture((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const dv::Id button = dv::image::create(w, picture.data(), picture.size(), dv::Placement{}, board);
    w.set(button, dv::input::Gestures{dv::input::gesture_bit(dv::input::GestureKind::Tap)});
    w.set(button, dv::SendTo<dv::input::Tap>{dv::kMainMachine});
    w.set(button, dv::SendTo<Cheer>{dv::kMainMachine});
});
dv::code_process::on<dv::input::Tap>("start_game", [](dv::World& w, dv::Id button, const dv::input::Tap&) {
    const Game* game = w.get<Game>(button);
    w.set(button, Game{game ? game->started + 1 : 1});
});
dv::code_process::on<Cheer>("cheer", [](dv::World& w, dv::Id button, const Cheer& cheer) { w.set(button, cheer); });
)cpp";
}

// Agent code that sets how often state goes to and from the one iPad, or as often as it changes again.
std::string pace_state(const std::string& change) {
    return R"cpp(
#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/lib/machines.hpp"
dv::code_process::once([](dv::World& w) {
    dv::Id board;
    w.query<const dv::machines::Board>().each([&](dv::Id id, const dv::machines::Board&) { board = id; });
    )cpp" + change + R"cpp(
});
)cpp";
}

// Agent code that makes an event type and an entity on the one iPad's board, and sends that iPad an event at once.
constexpr const char* kCheerAtOnce = R"cpp(
#include "agent/api.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/wires.hpp"
struct Cheer {
    int32_t loud = 0;
};
dv::code_process::once([](dv::World& w) {
    dv::Id board;
    w.query<const dv::machines::Board>().each([&](dv::Id id, const dv::machines::Board&) { board = id; });
    const dv::Id band = w.create(board);
    w.set(band, dv::SendTo<Cheer>{dv::machines::machine_of(w, board)});
    w.send(band, Cheer{3});
});
)cpp";

// A value of a type only the board's registry knows here, read by the type's name; nothing while the entity has none.
template <class T> std::optional<T> value_of(World& w, Id id, const std::string& type) {
    const dv::TypeId t = w.store().find_type(type);
    if (t == dv::kNoType || !w.alive(id) || w.store().type(t).size != sizeof(T)) return {};
    const void* bytes = w.store().get(id, t);
    if (!bytes) return {};
    T value;
    std::memcpy(&value, bytes, sizeof(T));
    return value;
}

// One finger on the iPad's screen, which shows the board one to one, and what follows its touches, as in the app.
struct Finger {
    explicit Finger(Pad& pad) : w(pad.w()), holds(w) {
        const Id machine = pad.machine.network->machine();
        const Id view = w.create(machine);
        w.set(view, dv::ViewState{});
        source = w.create(machine);
        w.add<dv::InputSource>(source);
        w.set(source, dv::InputCategory{input::Source::Finger});
        w.set(source, dv::InputBinding{{}, dv::InputBindingTarget::UnderPointer});
        router = std::make_unique<input::Router>(w, pad.library->picking(), view);
        input::install(*router, holds);
    }
    void tap(dv::Vec2d at) {
        for (input::Phase phase : {input::Phase::Down, input::Phase::Up}) {
            router->on_screen(w.board_step(), 1);
            input::Input in;
            in.phase = phase;
            in.pointer = 1;
            in.source = source;
            in.at = at;
            in.screen = {float(at.x), float(at.y)};
            router->feed(in);
            w.dispatch();
        }
    }
    World& w;
    input::LocalHolds holds;
    std::unique_ptr<input::Router> router;
    Id source;
};

#if DV_NODE_SCENE
// The iPad builds the scene's description from the shaders its board element names, and holds every byte it needs to draw with them.
void check_scene(Pad& pad) {
    World& w = pad.w();
    REQUIRE(pad.until([&] { return w.get<dv::render::SceneShaders>(pad.board()) != nullptr; }));
    const dv::render::SceneShaders scene = *w.get<dv::render::SceneShaders>(pad.board());
    std::optional<dv::render::Shader> cull, draw;
    REQUIRE(pad.until([&] {
        cull = dv::render::get_shader(w, scene.cull);
        draw = dv::render::get_shader(w, scene.draw);
        return cull && draw;
    }));
    const dv::render::Description d = dv::render::scene_description(
        scene.cull, scene.draw, {dv::Reflect<dv::text::Text>::name, dv::Reflect<ink::Stroke>::name, dv::Reflect<dv::image::Image>::name});
    CHECK(dv::render::validate(d).empty());
    for (uint32_t i = 0; i < d.pipelines.size(); ++i) CHECK(dv::render::check_use(d, i, d.pipelines[i].shader == scene.cull ? *cull : *draw) == "");
    for (const dv::render::Shader* shader : {&*cull, &*draw})
        for (const dv::render::EntryPoint& entry : shader->entries) {
            CAPTURE(entry.name);
            CHECK(std::find(std::begin(scene.msl), std::end(scene.msl), entry.msl) != std::end(scene.msl));
            CHECK(pad.until([&] { return w.payloads().fetch(entry.msl, w.step_number()) != nullptr; }));
        }
}
#endif

} // namespace

TEST_CASE("app: agent code sent through the Clang CLI puts ink, text and an image on an iPad's board, and a stroke drawn there is still on the board after the main node starts again") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", picture = dir.path + "/red.png";
    std::ofstream(picture, std::ios::binary).write(reinterpret_cast<const char*>(kRedPng), sizeof(kRedPng));
    Id pad_board, drawn;
    std::string drawn_line;
    {
        const std::string log = dir.path + "/first.log";
        Node node(board, log, kCompileMs, kForIPads);
        REQUIRE_MESSAGE(attached(board), text_of(log));
        Pad pad(pairing_in(log));
        World& w = pad.w();
        REQUIRE_MESSAGE(pad.until([&] { return pad.board() != Id{}; }), text_of(log));
        pad_board = pad.board();
#if DV_NODE_SCENE
        check_scene(pad);
#endif

        const Run made = clang(board, "", make_elements(std::string(DV_ASSETS_DIR) + "/fonts/InterVariable.ttf", picture));
        REQUIRE_MESSAGE(made.code == 0, made.output);
        REQUIRE_MESSAGE(pad.until([&] {
            return pad.on_board<ink::Stroke>().size() == 1 && pad.on_board<dv::text::Text>().size() == 1 && pad.on_board<dv::image::Image>().size() == 1;
        }), text_of(log));
        const Id line = pad.on_board<ink::Stroke>().front(), words = pad.on_board<dv::text::Text>().front(), shown = pad.on_board<dv::image::Image>().front();
        CHECK(pad.until([&] { return ink::outline(w, line).size() == w.get<ink::Stroke>(line)->noutline; }));
        CHECK(w.get<ink::Stroke>(line)->noutline > 0);
        // Agent code gives the text no layout; the iPad, whose tree holds it, lays it out.
        CHECK(pad.until([&] { return dv::text::glyph_runs(w, words).glyphs.size() == std::string("hello iPad").size(); }));
        CHECK(pad.until([&] {
            const auto* bytes = w.payloads().fetch(w.get<dv::image::Image>(shown)->encoded, w.step_number());
            return bytes && bytes->size() == sizeof(kRedPng);
        }));

        drawn = pad.draw();
        drawn_line = line_of(drawn, pad_board);
        std::string strokes;
        const auto until = std::chrono::steady_clock::now() + kPatience;
        while (strokes.find(drawn_line) == std::string::npos && std::chrono::steady_clock::now() < until) {
            pad.run(50);
            strokes = clang(board, "", kPrintStrokes).output;
        }
        REQUIRE_MESSAGE(strokes.find(drawn_line) != std::string::npos, strokes);
        pad.library.reset();
        pad.machine.stop();
        const pid_t its_board = board_process(node.pid), code_process = code_process_pid(board);
        CHECK_MESSAGE(its_board > 0, "the node process has no board process");
        CHECK(code_process > 0);
        const int status = node.stop();
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
        CHECK(ended(its_board));
        CHECK(ended(code_process));
    }

    // No iPad is there yet, so what the main node has is what it saved.
    const std::string log = dir.path + "/second.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    const Run kept = clang(board, "", kPrintStrokes);
    CHECK_MESSAGE(kept.output.find(drawn_line) != std::string::npos, kept.output);
    Pad again(pairing_in(log));
    REQUIRE_MESSAGE(again.until([&] {
        return again.board() == pad_board && again.on_board<ink::Stroke>().size() == 2 && again.on_board<dv::text::Text>().size() == 1 &&
               again.on_board<dv::image::Image>().size() == 1;
    }), text_of(log));
    CHECK(again.until([&] { return !ink::outline(again.w(), drawn).empty(); }));
}

TEST_CASE("app: the board process crashes under an iPad; the node process starts it again from its save, and the iPad connects again by itself, with everything saved and what it drew meanwhile") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    Pad pad(pairing_in(log));
    REQUIRE_MESSAGE(pad.until([&] { return pad.board() != Id{}; }), text_of(log));
    const Id before = pad.draw();
    REQUIRE_MESSAGE(pad.until([&] { return pad.machine.sync->outbox() == 0; }), text_of(log));
    const uint64_t run = pad.machine.sync->run();

    const pid_t crashing = board_process(node.pid);
    REQUIRE_MESSAGE(crashing > 0, "the node process has no board process");
    const auto crashed = std::chrono::steady_clock::now();
    kill(crashing, SIGSEGV);
    const Id meanwhile = pad.draw();
    REQUIRE_MESSAGE(pad.until([&] { return pad.machine.sync->run() != run && pad.machine.sync->joined(); }), text_of(log));
    std::printf("app: the iPad is connected again %.0f ms after the board process crashed\n",
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - crashed).count());
    REQUIRE_MESSAGE(pad.until([&] { return pad.machine.sync->outbox() == 0; }), text_of(log));

    REQUIRE_MESSAGE(attached(board), text_of(log));
    const std::string on_main = clang(board, "", kPrintStrokes).output;
    const std::vector<Id> on_pad = pad.on_board<ink::Stroke>();
    CHECK(on_pad.size() == 2);
    for (Id stroke : {before, meanwhile}) {
        CHECK(std::count(on_pad.begin(), on_pad.end(), stroke) == 1);
        CHECK_MESSAGE(on_main.find(line_of(stroke, pad.board())) != std::string::npos, on_main);
    }
    const std::string said = text_of(log), link = "davinci://join";
    CHECK_MESSAGE(said.find(link) == said.rfind(link), "the link is shown once, however often the board process starts: " << said);
}

TEST_CASE("app: an iPad paired once reaches every board of the main node with the same key: it learns each board's id, and its world of one board is turned away by another") {
    ScratchDir dir;
    Pairing paired;
    std::unique_ptr<World> world;
    uint64_t board = 0;
    {
        const std::string log = dir.path + "/first.log";
        Node node(dir.path + "/first", log, kCompileMs, kForIPads);
        paired = pairing_in(log);
        Pad pad(paired);
        REQUIRE_MESSAGE(pad.until([&] { return pad.machine.sync->joined(); }), text_of(log));
        board = pad.machine.sync->board();
        CHECK(board == new_board(log));
        pad.library.reset();
        world = pad.machine.leave();
        node.stop();
    }
    const std::string log = dir.path + "/second.log";
    Node node(dir.path + "/second", log, kCompileMs, kForIPads);
    const Pairing now = found_in(log);
    REQUIRE(now.key == paired.key);
    const Pairing same_pairing{now.address, paired.key, {}};
    {
        Pad pad(same_pairing, std::move(world), board);
        REQUIRE_MESSAGE(pad.until([&] { return pad.machine.sync->other_board() || pad.machine.sync->joined(); }), text_of(log));
        CHECK(pad.machine.sync->other_board() == new_board(log));
        CHECK_FALSE(pad.machine.sync->joined());
    }
    // The app then opens that board, here with no world of it yet.
    Pad pad(same_pairing);
    REQUIRE_MESSAGE(pad.until([&] { return pad.machine.sync->joined(); }), text_of(log));
    CHECK(pad.machine.sync->board() == new_board(log));
}

TEST_CASE("app: a new iPad gets in with the code davinci-node pair gives, once; then it needs none, not after the main node starts again either, until davinci-node unpair takes it off") {
    ScratchDir dir;
    const Variable data("XDG_DATA_HOME", dir.path + "/data");
    const std::string board = dir.path + "/board", first_log = dir.path + "/first.log", list = dir.path + "/data/davinci/paired";
    const auto joined = [](Pad& pad) { return pad.until([&] { return pad.machine.sync->joined() && pad.board() != Id{}; }); };
    // Turned away, it is told why and has nothing of the board.
    const auto turned_away = [](Pad& pad) {
        return pad.until([&] { return pad.machine.network->not_paired(); }) && !pad.machine.network->machine() && pad.machine.sync->board() == 0;
    };
    std::string code, key;
    {
        Node node(board, first_log, kCompileMs, kForIPads);
        Pad stranger(found_in(first_log), {}, 0, "app-stranger");
        CHECK_MESSAGE(turned_away(stranger), text_of(first_log));
        const Pairing pairing = pairing_in(first_log);
        code = pairing.code;
        Pad pad(pairing);
        REQUIRE_MESSAGE(joined(pad), text_of(first_log));
        key = pad.machine.stack->key();
        CHECK(text_of(list).find(key + " iPad ") == 0);
        CHECK(only_its_owner_reads(list));
        CHECK(text_of(first_log).find("paired: iPad " + key.substr(0, 12)) != std::string::npos);
        Pad second(pairing, {}, 0, "app-second");
        CHECK_MESSAGE(turned_away(second), text_of(first_log));
        CHECK(text_of(list).find('\n') == text_of(list).size() - 1);
        pad.library.reset();
        pad.machine.stop();
        node.stop();
    }
    const std::string log = dir.path + "/second.log";
    Node node(board, log, kCompileMs, kForIPads);
    const Pairing known = found_in(log);
    {
        Pad pad(known);
        REQUIRE_MESSAGE(joined(pad), text_of(log));
        const Run off = node_command("unpair " + key.substr(0, 12));
        CHECK_MESSAGE(off.code == 0, off.output);
        CHECK_MESSAGE(pad.until([&] { return pad.machine.network->not_paired(); }), text_of(log));
    }
    {
        Pad back(known);
        CHECK_MESSAGE(turned_away(back), text_of(log));
    }
    {
        Pad again(pairing_in(log));
        CHECK_MESSAGE(joined(again), text_of(log));
    }

    // Neither the code nor its bytes are in anything the node wrote.
    std::string bytes;
    for (size_t i = 0; i < code.size(); i += 2) bytes += char(std::stoul(code.substr(i, 2), nullptr, 16));
    REQUIRE(bytes.size() == 16);
    for (const auto& file : std::filesystem::recursive_directory_iterator(dir.path)) {
        if (!file.is_regular_file()) continue;
        CAPTURE(file.path().string());
        const std::string text = text_of(file.path().string());
        CHECK(text.find(code) == std::string::npos);
        CHECK(text.find(bytes) == std::string::npos);
    }
}

TEST_CASE("app: on a board that two iPads share, a finger's tap on either reaches the code of the agent that made the button, once, with the iPad it came from; what is one iPad's own is not on the other") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", picture = dir.path + "/red.png", log = dir.path + "/node.log";
    std::ofstream(picture, std::ios::binary).write(reinterpret_cast<const char*>(kRedPng), sizeof(kRedPng));
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    Pad first(pairing_in(log));
    REQUIRE_MESSAGE(first.until([&] { return first.board() != Id{}; }), text_of(log));
    Pad second(pairing_in(log), {}, 0, "n7-app-pad-2");
    REQUIRE_MESSAGE(second.until([&] { return second.board() != Id{}; }), text_of(log));
    const dv::wires::Wires first_wires(first.w(), *first.machine.network), second_wires(second.w(), *second.machine.network);

    const Run made = clang(board, "", make_shared_button(picture, first.board()));
    REQUIRE_MESSAGE(made.code == 0, made.output);
    const auto button_on = [&](Pad& pad) {
        Id button;
        REQUIRE_MESSAGE(pad.until([&] {
            for (const Id id : pad.on_board<dv::SendTo<input::Tap>>())
                if (pad.w().has<input::Gestures>(id) && pad.w().has<dv::Bounds>(id)) button = id;
            return button != Id{};
        }), text_of(log));
        pad.run(20);
        return button;
    };
    const Id button = button_on(first), copy = button_on(second);
    CHECK(first.on_board<dv::image::Image>().size() == 2);
    CHECK(second.on_board<dv::image::Image>() == std::vector<Id>{copy});

    const Run heard = clang(board, "", hear_taps(button));
    REQUIRE_MESSAGE(heard.code == 0, heard.output);
    const auto tap = [&](Pad& pad, Id there, int64_t times) {
        Finger finger(pad);
        pad.run(1);
        REQUIRE_MESSAGE(pad.until([&] { return pad.machine.sync->outbox() == 0; }), text_of(log));
        finger.tap({2, 1.5});
        const auto told = [&] { return value_of<Tapped>(pad.w(), there, "Tapped").value_or(Tapped{}); };
        CHECK_MESSAGE(pad.until([&] { return told().times == times; }), text_of(log));
        pad.run(50);
        CHECK(told().times == times);
        CHECK(told().by == pad.machine.network->machine());
    };
    tap(first, button, 1);
    tap(second, copy, 2);

    const Run counted = clang(board, "", kCountImages);
    CHECK_MESSAGE(counted.output.find("3 images, 2 without copies\n") != std::string::npos, counted.output);
}

TEST_CASE("app: a finger taps a button agent code made on the iPad's board and wired to the main node, and agent code on the main node starts its game, once a tap") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", picture = dir.path + "/red.png", log = dir.path + "/node.log";
    std::ofstream(picture, std::ios::binary).write(reinterpret_cast<const char*>(kRedPng), sizeof(kRedPng));
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    Pad pad(pairing_in(log));
    World& w = pad.w();
    const dv::wires::Wires wires(w, *pad.machine.network);
    REQUIRE_MESSAGE(pad.until([&] { return pad.board() != Id{}; }), text_of(log));

    const Run made = clang(board, "", make_button(picture));
    REQUIRE_MESSAGE(made.code == 0, made.output);
    REQUIRE_MESSAGE(pad.until([&] { return pad.on_board<dv::image::Image>().size() == 1; }), text_of(log));
    const Id button = pad.on_board<dv::image::Image>().front();
    REQUIRE_MESSAGE(pad.until([&] {
        return w.has<dv::SendTo<input::Tap>>(button) && value_of<Id>(w, button, "dv::SendTo<Cheer>") && w.has<input::Gestures>(button) && w.has<dv::Bounds>(button);
    }), text_of(log));
    pad.run(1);

    Finger finger(pad);
    for (int32_t taps = 1; taps <= 2; ++taps) {
        finger.tap({2, 1.5});
        CHECK_MESSAGE(pad.until([&] { return value_of<Game>(w, button, "Game").value_or(Game{}).started == taps; }), text_of(log));
        pad.run(50);
        CHECK(value_of<Game>(w, button, "Game").value_or(Game{}).started == taps);
    }

    const Cheer cheer{3};
    w.emit_raw(w.store().find_type("Cheer"), button, &cheer, sizeof(cheer));
    CHECK_MESSAGE(pad.until([&] { return value_of<Cheer>(w, button, "Cheer").value_or(Cheer{}).loud == 3; }), text_of(log));
}

TEST_CASE("app: agent code makes an event and an entity on the iPad's board and sends the event at once, and the iPad hears it though it comes before both") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    Pad pad(pairing_in(log));
    World& w = pad.w();
    const dv::wires::Wires wires(w, *pad.machine.network);
    REQUIRE_MESSAGE(pad.until([&] { return pad.board() != Id{}; }), text_of(log));
    std::vector<int32_t> heard;
    w.system(World::Phase::Publish, "heard", [&](World& w) {
        w.step_events([&](const dv::RaisedEvent& e) {
            if (e.type != w.store().find_type("Cheer") || !w.alive(e.id)) return;
            Cheer cheer;
            std::memcpy(&cheer, e.bytes.data(), sizeof(cheer));
            heard.push_back(cheer.loud);
        });
    });

    for (const std::string& code : {pace_state("w.set(w.parent(board), dv::SyncRate{0.01f});"), std::string(kCheerAtOnce)}) {
        const Run made = clang(board, "", code);
        REQUIRE_MESSAGE(made.code == 0, made.output);
    }
    pad.run(200);
    CHECK(heard.empty());
    const Run paced = clang(board, "", pace_state("w.remove<dv::SyncRate>(w.parent(board));"));
    REQUIRE_MESSAGE(paced.code == 0, paced.output);
    CHECK_MESSAGE(pad.until([&] { return !heard.empty(); }), text_of(log));
    pad.run(50);
    CHECK(heard == std::vector<int32_t>{3});
}
