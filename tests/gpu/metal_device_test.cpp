#include <doctest/doctest.h>

#include "gpu/gpu_device.hpp"

using namespace dv::render;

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
