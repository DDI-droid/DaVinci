#pragma once
#include "davinci/render/gpu_scene.hpp"

namespace dv::render {

// Draws the lasso's loop and the frame around what is selected over the board, for the views in this machine's own tree.
void draw_lasso(World& w, GpuScene& scene, double zoom);

} // namespace dv::render
