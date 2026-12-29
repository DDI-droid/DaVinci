#pragma once
#include "davinci/render/renderer.hpp"
#include "slow_files.hpp"

// A rendering with all it draws with there, as pictures are decoded and shaders compiled beside the steps.
inline dv::render::RenderResult render_whole(dv::World& w, dv::render::Renderer& r, const dv::render::ViewParams& view, dv::render::DeviceHandle target, uint32_t width,
                                             uint32_t height, const dv::render::RenderOptions& options = {}) {
    dv::render::RenderResult result = r.render(view, target, width, height, options);
    while (!nothing_loads(w)) {
        load_all(w);
        result = r.render(view, target, width, height, options);
    }
    return result;
}
