#include <doctest/doctest.h>

#include <algorithm>
#include <fstream>
#include <sstream>

#include "davinci/payloads.hpp"
#include "gpu/gpu_device.hpp"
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
        const auto* msl = w->payloads().get(record->entries[i].msl);
        REQUIRE(msl);
        CHECK(std::string(reinterpret_cast<const char*>(msl->data()), msl->size()) == c->msl[i]);
    }
}

TEST_CASE("shader compiler: the shader for video has the entry points and parameters that an iPad draws it with") {
    // The Metal run draws videos with the one that is handed on here.
    gpu::library_shader(*test_world(0, size_t(1) << 26), "video");
    std::string error;
    const std::optional<Compiled> c = compiler().compile("video", read_shader("../video"), &error);
    REQUIRE_MESSAGE(c, error);
    const EntryPoint *vertex = find_entry(c->shader, "video_vertex"), *fragment = find_entry(c->shader, "video_fragment");
    REQUIRE((vertex && fragment));
    CHECK(find_entry(c->shader, "upright_fragment"));
    CHECK(vertex->stage == Stage::Vertex);
    CHECK(fragment->stage == Stage::Fragment);
    const std::pair<const char*, ParamKind> params[] = {{"video", ParamKind::Uniform},  {"squares", ParamKind::Storage}, {"luma", ParamKind::Texture},
                                                        {"chroma", ParamKind::Texture}, {"alphas", ParamKind::Texture},  {"between", ParamKind::Sampler},
                                                        {"upright", ParamKind::Uniform}};
    CHECK(c->shader.params.size() == std::size(params));
    for (const auto& [name, kind] : params) {
        INFO(name);
        const Param* p = find_param(c->shader, name);
        REQUIRE(p);
        CHECK(p->kind == kind);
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

TEST_CASE("shader compiler: more buffers than Metal's 31 slots are refused") {
    std::string source;
    std::string sum = "float4(0, 0, 0, 0)";
    for (int i = 0; i < 32; ++i) {
        source += "ConstantBuffer<float4> c" + std::to_string(i) + ";\n";
        sum += " + c" + std::to_string(i);
    }
    source += "RWStructuredBuffer<float4> o;\n[shader(\"compute\")] [numthreads(1, 1, 1)] void spread(uint3 id : SV_DispatchThreadID) { o[0] = " +
              sum + "; }\n";
    CHECK(refusal(source) == "the shader binds 33 buffers; Metal has 31");
}

TEST_CASE("shader compiler: what SPIRV-Cross would add behind the record, such as buffer sizes, is refused") {
    CHECK(refusal(R"(
        RWStructuredBuffer<float4> data;
        [shader("compute")] [numthreads(64, 1, 1)]
        void grow(uint3 id : SV_DispatchThreadID) {
            uint n, stride;
            data.GetDimensions(n, stride);
            if (id.x < n) data[id.x] = data[id.x] * 2.0;
        }
    )").find("needs buffer sizes (GetDimensions)") != std::string::npos);
}

TEST_CASE("shader compiler: a texture or sampler inside a constant buffer is refused") {
    CHECK(refusal(R"(
        struct Material { float4 colour; Texture2D image; SamplerState pixels; };
        ConstantBuffer<Material> material;
        struct Varyings { float4 position : SV_Position; };
        [shader("vertex")] Varyings quad_vertex(uint vertex : SV_VertexID) { Varyings o; o.position = float4(float(vertex), 0, 0, 1); return o; }
        [shader("fragment")] float4 quad_fragment(Varyings i) : SV_Target { return material.colour * material.image.Sample(material.pixels, float2(0.5, 0.5)); }
    )").find("material.image is a resource inside a buffer") != std::string::npos);
}

TEST_CASE("shader compiler: a three-wide vector is refused however deep it is nested") {
    std::string source = "struct L17 { float3 bad; float pad; };\n";
    for (int i = 16; i >= 1; --i) source += "struct L" + std::to_string(i) + " { L" + std::to_string(i + 1) + " a; };\n";
    std::string path;
    for (int i = 0; i < 16; ++i) path += ".a";
    source += "StructuredBuffer<L1> b;\nRWStructuredBuffer<float> o;\n[shader(\"compute\")] [numthreads(1, 1, 1)] void deep(uint3 id : SV_DispatchThreadID) { o[0] = b[0]" +
              path + ".bad.y; }\n";
    CHECK(refusal(source).find("is nested more than 16 deep") != std::string::npos);
}

TEST_CASE("shader compiler: the record says which parameters each entry point uses") {
    std::string error;
    std::optional<Compiled> c = compiler().compile("fill", read_shader("fill"), &error);
    REQUIRE_MESSAGE(c, error);
    auto uses = [&](std::string_view entry) {
        std::vector<std::string> names;
        for (uint32_t i : find_entry(c->shader, entry)->params) names.push_back(c->shader.params[i].name);
        std::sort(names.begin(), names.end());
        return names;
    };
    CHECK(uses("bounds_vertex") == std::vector<std::string>{"element", "view"});
    CHECK(uses("solid_fragment") == std::vector<std::string>{"color"});
    CHECK(uses("count_compute") == std::vector<std::string>{"counter"});
}

TEST_CASE("shader compiler: a buffer element's fields are recorded where its layout puts them, std140 for constant buffers") {
    std::string error;
    std::optional<Compiled> c = compiler().compile("pairs", R"(
        struct Pair { float a; float2 b; };
        ConstantBuffer<Pair> pair;
        StructuredBuffer<float4> plain;
        RWStructuredBuffer<float4> output;
        [shader("compute")] [numthreads(1, 1, 1)]
        void spread(uint3 id : SV_DispatchThreadID) { output[0] = float4(pair.a, pair.b, 0) + plain[0]; }
    )", &error);
    REQUIRE_MESSAGE(c, error);
    const Param* pair = find_param(c->shader, "pair");
    REQUIRE(pair);
    REQUIRE(pair->fields.size() == 3);
    CHECK(pair->fields[0].name == "a");
    CHECK(pair->fields[0].offset == 0);
    CHECK(pair->fields[1].name == "b.x");
    CHECK(pair->fields[1].offset == 8);
    CHECK(pair->fields[2].name == "b.y");
    CHECK(pair->fields[2].offset == 12);
    const Param* plain = find_param(c->shader, "plain");
    REQUIRE(plain);
    CHECK(plain->fields.empty());
    CHECK(plain->element == 16);
}

TEST_CASE("shader compiler: groupshared memory next to draw entry points is refused, as Metal would refuse the draws") {
    CHECK(refusal(R"(
        groupshared uint sums[64];
        RWStructuredBuffer<uint> total;
        [shader("compute")] [numthreads(64, 1, 1)]
        void add(uint3 id : SV_GroupThreadID) {
            sums[id.x] = id.x;
            GroupMemoryBarrierWithGroupSync();
            if (id.x == 0) total[0] = sums[63];
        }
        [shader("vertex")]
        float4 corner(uint v : SV_VertexID) : SV_Position { return float4(float(v), 0.0, 0.0, 1.0); }
    )").find("has groupshared memory and draw entry points") != std::string::npos);
}
