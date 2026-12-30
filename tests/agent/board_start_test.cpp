// What a board process does without when it starts: it has the scene's shaders from the build and never opens the compiler.
#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "davinci/lib/ink.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/description.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "node_support.hpp"
#include "pad.hpp"
#include "render/slang_compiler.hpp"

using namespace node_run;

namespace {

// Agent code that puts a thousand lines of ink on the one iPad's board.
constexpr const char* kThousandStrokes = R"cpp(
#include <vector>
#include "agent/api.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
dv::code_process::once([](dv::World& w) {
    dv::Id board;
    w.query<const dv::machines::Board>().each([&](dv::Id id, const dv::machines::Board&) { board = id; });
    const std::vector<dv::ink::Sample> line{{0, 0, 0.5f, 0}, {30, 10, 0.5f, 8}, {60, 0, 0.5f, 16}};
    for (int n = 0; n < 1000; ++n) {
        dv::Placement at;
        at.pos.x = n;
        dv::ink::create(w, line, dv::ink::Brush{}, dv::ink::Pen{}, at, board);
    }
});
)cpp";

// How often a process has taken a page of memory from the kernel.
long pages_taken(pid_t pid) {
    const std::string stat = text_of("/proc/" + std::to_string(pid) + "/stat");
    std::istringstream after_name(stat.substr(stat.rfind(')') + 1));
    std::vector<std::string> fields(std::istream_iterator<std::string>(after_name), {});
    return std::stol(fields.at(7));
}

} // namespace

TEST_CASE("boards: one that runs sends itself to an iPad from memory it already has" * doctest::skip(kSanitized)) {
    const ScratchDir dir;
    const std::string log = dir.path + "/node.log", board = dir.path + "/board";
    const Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    const Pairing pairing = pairing_in(log);
    const auto open = [&](size_t strokes) {
        Pad pad(pairing);
        REQUIRE(pad.until([&] { return pad.board() && pad.on_board<dv::ink::Stroke>().size() == strokes; }));
    };
    constexpr size_t kStrokes = 10000;
    open(0);
    for (size_t made = 0; made < kStrokes; made += 1000) {
        const Run run = clang(board, "", kThousandStrokes);
        REQUIRE_MESSAGE(run.code == 0, run.output);
    }
    for (int i = 0; i < 3; ++i) open(kStrokes);
    // A busy machine can make one opening take more; without the memory it keeps, each does.
    long least = std::numeric_limits<long>::max();
    for (int i = 0; i < 3; ++i) {
        const long before = pages_taken(board_process(node.pid));
        open(kStrokes);
        const long taken = pages_taken(board_process(node.pid)) - before;
        MESSAGE("the board process took " << taken << " pages from the kernel");
        least = std::min(least, taken);
    }
    CHECK(least < 200);
}

TEST_CASE("boards: one that starts compiles no shader") {
    const ScratchDir dir;
    const std::string log = dir.path + "/node.log", loads = dir.path + "/loads";
    // Each process writes what it loads; Slang loads its SPIR-V tools with the first shader that a compiler is given.
    const Variable debug{"LD_DEBUG", "files"}, to{"LD_DEBUG_OUTPUT", loads};
    const Node node(dir.path + "/board", log, kCompileMs, kForIPads);
    Asking asking(pairing_in(log));
    REQUIRE_MESSAGE(!asking.open_last().empty(), text_of(log));
    const std::string loaded = text_of(loads + "." + std::to_string(board_process(node.pid)));
    REQUIRE(count_of(loaded, "libc.so") > 0);
    CHECK(count_of(loaded, "slang-glslang") == 0);
}

TEST_CASE("boards: a shader whose files are cut off is refused, and the reason names them") {
    namespace fs = std::filesystem;
    const ScratchDir dir;
    const std::string shaders = dir.path + "/shaders", scene = shaders + "/scene";
    fs::copy(fs::path(node_program()).parent_path() / "shaders", shaders);
    std::string why;
    const std::optional<dv::render::Compiled> whole = dv::render::read_compiled(scene, &why);
    REQUIRE_MESSAGE(whole, why);

    const std::string metal = scene + "." + whole->shader.entries.at(0).name + ".metal";
    fs::resize_file(metal, fs::file_size(metal) / 2);
    CHECK_FALSE(dv::render::read_compiled(scene, &why));
    CHECK(why == scene + ": its files are not of one build");

    fs::resize_file(scene + ".record", 2);
    CHECK_FALSE(dv::render::read_compiled(scene, &why));
    CHECK(why == scene + ".record: not a shader");
}

TEST_CASE("boards: the scene that an iPad gets is byte for byte what the compiler makes of the shaders in the tree") {
    const ScratchDir dir;
    const std::string log = dir.path + "/node.log";
    const Node node(dir.path + "/board", log, kCompileMs, kForIPads);
    Pad pad(pairing_in(log));
    dv::World& w = pad.w();
    REQUIRE_MESSAGE(pad.until([&] { return pad.board() && w.get<dv::render::SceneShaders>(pad.board()); }), text_of(log));
    const dv::render::SceneShaders scene = *w.get<dv::render::SceneShaders>(pad.board());
    std::optional<dv::render::Description> models;
    REQUIRE(pad.until([&] { return (models = dv::render::get(w, scene.models)).has_value(); }));

    dv::render::SlangCompiler compiler({DV_SHADERS_DIR, DV_HARFBUZZ_DIR});
    for (const auto& [name, record] : {std::pair{"scene_cull", scene.cull}, std::pair{"scene", scene.draw}, std::pair{"video", scene.video},
                                       std::pair{"model", models->pipelines.at(0).shader}}) {
        CAPTURE(name);
        std::string why;
        std::optional<dv::render::Compiled> compiled = compiler.compile(name, text_of(std::string(DV_SHADERS_DIR) + "/" + name + ".slang"), &why);
        REQUIRE_MESSAGE(compiled, why);
        const auto payloads = dv::render::payloads_of(*compiled);
        CHECK(record == dv::content_hash(payloads.back().data(), payloads.back().size()));
        for (const std::vector<std::byte>& bytes : payloads) {
            const dv::Hash128 hash = dv::content_hash(bytes.data(), bytes.size());
            REQUIRE(pad.until([&] { return w.payloads().fetch(hash, w.step_number()) != nullptr; }));
            CHECK((*w.payloads().get(hash) == std::span<const std::byte>(bytes)));
        }
    }
}
