// The iPad app's first use with the programs the user runs: davinci-node, its board process and davinci-clang, and a machine of kind iPad over QUIC.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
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

const std::vector<std::string> kForIPads = {"--all-interfaces"};

// What an iPad reads from the pairing link.
struct Pairing {
    std::string address, key;
};

Pairing pairing_in(const std::string& log) {
    const std::string start = "davinci://join?address=", middle = "&key=";
    const auto until = std::chrono::steady_clock::now() + kPatience;
    std::string said;
    while (std::chrono::steady_clock::now() < until) {
        said = text_of(log);
        const size_t at = said.find(start), key = said.find(middle, at), end = said.find('\n', key);
        if (at != std::string::npos && key != std::string::npos && end != std::string::npos)
            return {said.substr(at + start.size(), key - at - start.size()), said.substr(key + middle.size(), end - key - middle.size())};
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    FAIL("the node printed no pairing link: " << said);
    return {};
}

// The iPad: its own world and library, or a world kept from before and its board, joined to the node the link names, with the same key each time.
struct Pad {
    quic_test::Machine machine;
    std::unique_ptr<dv::board::Library> library;

    explicit Pad(const Pairing& pairing, std::unique_ptr<World> world = {}, uint64_t board = 0) {
        dv::net::NetworkConfig network;
        network.kind = dv::MachineKind::IPad;
        network.commit = "n7-pad";
        network.main_endpoint = pairing.address + "#" + pairing.key;
        quic_test::Start options;
        options.listen = "0.0.0.0:0";
        options.tune = [](dv::net::QuicConfig& config) { config.limits = dv::net::default_limits(); };
        options.world = std::move(world);
        options.sync.board = board;
        machine = quic_test::start("n7-app-pad", network, std::move(options));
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
dv::board_process::once([](dv::World& w) {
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

// Agent code that prints every stroke on the main node, a line each.
constexpr const char* kPrintStrokes = R"cpp(
#include <string>
#include "agent/api.hpp"
#include "davinci/lib/ink.hpp"
dv::board_process::once([](dv::World& w) {
    w.query<const dv::ink::Stroke>().each([&](dv::Id id, const dv::ink::Stroke& s) {
        dv::board_process::print("stroke " + std::to_string(id.v) + (s.complete ? " complete" : " unfinished") + " under " + std::to_string(w.parent(id).v) + "\n");
    });
});
)cpp";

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
            const std::vector<std::byte>* bytes = w.payloads().fetch(w.get<dv::image::Image>(shown)->encoded, w.step_number());
            return bytes && bytes->size() == sizeof(kRedPng);
        }));

        drawn = ink::begin(w, ink::Brush{}, ink::Pen{}, dv::Placement{}, pad_board);
        for (int i = 0; i < 60; ++i) {
            const ink::Sample s{float(i) * 4, float(i % 20), 0.5f, float(i) * 4};
            ink::add(w, drawn, std::span<const ink::Sample>(&s, 1));
            pad.run(1);
        }
        ink::end(w, drawn);
        drawn_line = "stroke " + std::to_string(drawn.v) + " complete under " + std::to_string(pad_board.v);
        std::string strokes;
        const auto until = std::chrono::steady_clock::now() + kPatience;
        while (strokes.find(drawn_line) == std::string::npos && std::chrono::steady_clock::now() < until) {
            pad.run(50);
            strokes = clang(board, "", kPrintStrokes).output;
        }
        REQUIRE_MESSAGE(strokes.find(drawn_line) != std::string::npos, strokes);
        pad.library.reset();
        pad.machine.stop();
        const int status = node.stop();
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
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
    const Pairing now = pairing_in(log);
    REQUIRE(now.key == paired.key);
    const Pairing same_pairing{now.address, paired.key};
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
