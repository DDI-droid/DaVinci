#pragma once
#include <memory>

#include "davinci/render/video_player.hpp"
#include "surface_textures.hpp"

namespace dv::render {

// Decodes one of the board's videos with VideoToolbox into textures of the renderer's GPU, for the VideoPlayer.
std::unique_ptr<PictureDecoder> video_pictures(std::shared_ptr<SurfaceGpu> gpu);

} // namespace dv::render
