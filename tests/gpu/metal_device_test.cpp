#include <doctest/doctest.h>

#include <cstring>

#include "davinci/render/colour.hpp"
#include "gpu/gpu_device.hpp"

using namespace dv::render;

namespace {

// A triangle covering the target, and two ways to show a texture: sampled, and read by texel.
constexpr const char* kTextureSource = R"(#include <metal_stdlib>
using namespace metal;
struct Covered { float4 position [[position]]; float2 uv; };
vertex Covered cover_vertex(uint id [[vertex_id]]) {
    float2 corner = float2((id << 1) & 2, id & 2);
    Covered c;
    c.position = float4(corner * 2.0 - 1.0, 0.0, 1.0);
    c.uv = corner;
    return c;
}
fragment float4 sampled_fragment(Covered in [[stage_in]], texture2d<float> image [[texture(1)]], sampler pixels [[sampler(2)]]) {
    return image.sample(pixels, in.uv);
}
fragment float4 read_fragment(Covered in [[stage_in]], texture2d<float> image [[texture(1)]]) {
    return image.read(uint2(0, 0));
}
)";

} // namespace

TEST_CASE("metal: the device takes Metal source, its clip-space y grows upward, and it reports what it can draw") {
    Device* d = gpu::device();
    if (!d) return;
    CHECK(d->code() == Code::Msl);
    CHECK_FALSE(d->clip_y_down());
    uint32_t always = kFeatureCompute | kFeatureIndirect | kFeatureDepth | kFeaturePersistent;
    CHECK((d->features() & always) == always);
    CHECK((d->features() & kFeatureTextureSource) == 0);
}

TEST_CASE("metal: a stage whose Metal source does not compile, or lacks its entry point, is refused with the reason") {
    Device* d = gpu::device();
    if (!d) return;
    Shader shader;
    shader.entries = {{"main_vertex", Stage::Vertex, {1, 1, 1}, {}}, {"main_fragment", Stage::Fragment, {1, 1, 1}, {}}};
    Pipeline state;
    state.vertex = "main_vertex";
    state.fragment = "main_fragment";
    auto info = [&](const std::string& source) {
        PipelineInfo i;
        i.shader = &shader;
        i.state = &state;
        i.colors = {kWorkingFormat};
        i.stages = {{Stage::Vertex, "main_vertex", std::as_bytes(std::span(source))}, {Stage::Fragment, "main_fragment", std::as_bytes(std::span(source))}};
        return i;
    };
    const std::string broken = "this is not Metal";
    const std::string elsewhere = "#include <metal_stdlib>\nusing namespace metal;\nvertex float4 another_vertex() { return float4(0); }\n";
    std::string error;
    CHECK(d->create_pipeline(info(broken), &error) == kNoHandle);
    CHECK(error.find("the Metal source of main_vertex did not compile") == 0);
    CHECK(d->create_pipeline(info(elsewhere), &error) == kNoHandle);
    CHECK(error == "the Metal source has no function main_vertex");
}

TEST_CASE("metal: a fragment stage shows a texture the CPU wrote, through the texture and sampler at their Metal indices") {
    Device* d = gpu::device();
    if (!d) return;
    constexpr uint32_t kSide = 4;
    const uint16_t texel[4] = {to_half(0.25f), to_half(0.5f), to_half(0.75f), to_half(1)};
    DeviceHandle image = d->create_texture({1, 1, kWorkingFormat, kUseSampled});
    d->write_texture(image, std::as_bytes(std::span(texel)));
    DeviceHandle pixels = d->create_sampler({Filter::Nearest, Address::Clamp});
    Shader shader;
    shader.entries = {{"cover_vertex", Stage::Vertex, {1, 1, 1}, {}}, {"sampled_fragment", Stage::Fragment, {1, 1, 1}, {}},
                      {"read_fragment", Stage::Fragment, {1, 1, 1}, {}}};
    shader.params = {{"image", ParamKind::Texture, 0, 0, 1}, {"pixels", ParamKind::Sampler, 0, 1, 2}};
    const std::string source = kTextureSource;
    std::span<const std::byte> code = std::as_bytes(std::span(source));
    for (const char* fragment : {"sampled_fragment", "read_fragment"}) {
        INFO(std::string(fragment));
        Pipeline state;
        state.vertex = "cover_vertex";
        state.fragment = fragment;
        state.blend = Blend::Replace;
        std::string error;
        DeviceHandle pipe = d->create_pipeline({&shader, {{Stage::Vertex, "cover_vertex", code}, {Stage::Fragment, fragment, code}}, &state, {kWorkingFormat}, false}, &error);
        REQUIRE_MESSAGE(pipe, error);
        DeviceHandle target = d->create_texture({kSide, kSide, kWorkingFormat, kUseAttachment});
        RenderPassInfo pass;
        pass.colors = {{target, Load::Clear, {}}};
        pass.uses = {{target, Access::Color}, {image, Access::Sampled}};
        pass.width = pass.height = kSide;
        Call cover;
        cover.pipeline = pipe;
        cover.bindings = {{&shader.params[0], image, 0, 0}, {&shader.params[1], pixels, 0, 0}};
        cover.counts[0] = 3;
        d->begin_render_pass(pass);
        d->execute(cover);
        d->end_render_pass();
        CHECK(d->submit(nullptr));
        std::vector<std::byte> got;
        REQUIRE(d->read_texture(target, got));
        for (size_t at = 0; at < got.size(); at += sizeof(texel)) {
            uint16_t px[4];
            std::memcpy(px, got.data() + at, sizeof(px));
            INFO("pixel " << at / sizeof(texel) << " is " << from_half(px[0]) << " " << from_half(px[1]) << " " << from_half(px[2]) << " " << from_half(px[3]));
            CHECK(std::memcmp(px, texel, sizeof(px)) == 0);
        }
        d->destroy(target);
        d->destroy(pipe);
    }
    d->destroy(image);
    d->destroy(pixels);
    CHECK(gpu::problems().empty());
}
