// A board process that starts has the scene's shaders from the build, and never opens the compiler.
#include <doctest/doctest.h>

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "davinci/payloads.hpp"
#include "davinci/render/description.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "node_support.hpp"
#include "pad.hpp"
#include "render/slang_compiler.hpp"

using namespace node_run;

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
