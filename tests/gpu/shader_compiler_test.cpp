#include <doctest/doctest.h>

#include <fstream>
#include <sstream>

#include "davinci/payloads.hpp"
#include "render/slang_compiler.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

namespace {

std::string read_shader(const std::string& name) {
    std::ifstream f(std::string(DV_SHADERS_DIR) + "/test/" + name + ".slang");
    std::stringstream src;
    src << f.rdbuf();
    return src.str();
}

SlangCompiler& compiler() {
    static SlangCompiler c({DV_SHADERS_DIR});
    return c;
}

std::string refusal(const std::string& source) {
    std::string error;
    std::optional<Compiled> c = compiler().compile("refused", source, &error);
    CHECK_FALSE(c);
    return error;
}

} // namespace

TEST_CASE("shader compiler: each entry point gets Metal source from the validated SPIR-V, at the record's indices") {
    std::string error;
    std::optional<Compiled> c = compiler().compile("fill", read_shader("fill"), &error);
    REQUIRE_MESSAGE(c, error);
    REQUIRE(c->msl.size() == c->shader.entries.size());
    for (size_t i = 0; i < c->msl.size(); ++i) {
        INFO(c->shader.entries[i].name);
        CHECK(c->msl[i].find("#include <metal_stdlib>") != std::string::npos);
        CHECK(c->msl[i].find(c->shader.entries[i].name) != std::string::npos);
    }
    const Param* color = find_param(c->shader, "color");
    REQUIRE(color);
    size_t fragment = size_t(find_entry(c->shader, "solid_fragment") - c->shader.entries.data());
    CHECK(c->msl[fragment].find("[[buffer(" + std::to_string(color->metal_index) + ")]]") != std::string::npos);
    CHECK(c->shader.compilers == compiler().versions());
    CHECK(c->shader.compilers.find("slang ") == 0);
    CHECK(c->shader.compilers.find("spirv-cross vulkan-sdk-1.4.363.0") != std::string::npos);
}

TEST_CASE("shader compiler: the stored record names the SPIR-V and each entry point's Metal source") {
    auto w = test_world(0, size_t(1) << 30);
    std::string error;
    std::optional<Compiled> c = compiler().compile("image", read_shader("image"), &error);
    REQUIRE_MESSAGE(c, error);
    std::optional<Shader> record = get_shader(*w, store(*w, *c));
    REQUIRE(record);
    REQUIRE(w->payloads().get(record->spirv));
    for (size_t i = 0; i < record->entries.size(); ++i) {
        const std::vector<std::byte>* msl = w->payloads().get(record->entries[i].msl);
        REQUIRE(msl);
        CHECK(std::string(reinterpret_cast<const char*>(msl->data()), msl->size()) == c->msl[i]);
    }
}

TEST_CASE("shader compiler: buffers holding three-wide vectors or matrices are refused, as Metal lays them out differently") {
    CHECK(refusal(R"(
        StructuredBuffer<float3> points;
        RWStructuredBuffer<float4> output;
        [shader("compute")] [numthreads(1, 1, 1)]
        void spread(uint3 id : SV_DispatchThreadID) { output[id.x] = float4(points[id.x], 1); }
    )").find("points is a three-wide vector") != std::string::npos);
    CHECK(refusal(R"(
        struct Settings { float4 colour; float3 normal; };
        ConstantBuffer<Settings> settings;
        RWStructuredBuffer<float4> output;
        [shader("compute")] [numthreads(1, 1, 1)]
        void spread(uint3 id : SV_DispatchThreadID) { output[id.x] = settings.colour + float4(settings.normal, 0); }
    )").find("settings.normal is a three-wide vector") != std::string::npos);
    CHECK(refusal(R"(
        StructuredBuffer<float3x3> turns;
        RWStructuredBuffer<float4> output;
        [shader("compute")] [numthreads(1, 1, 1)]
        void spread(uint3 id : SV_DispatchThreadID) { output[id.x] = float4(mul(turns[id.x], float3(1, 0, 0)), 1); }
    )").find("is a matrix three wide") != std::string::npos);
}

TEST_CASE("shader compiler: an entry point whose name Metal reserves is refused, so both devices call it the same") {
    CHECK(refusal(R"(
        RWStructuredBuffer<uint> output;
        [shader("compute")] [numthreads(1, 1, 1)]
        void main(uint3 id : SV_DispatchThreadID) { output[id.x] = id.x; }
    )").find("reserved name in Metal") != std::string::npos);
}
