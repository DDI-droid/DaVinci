#pragma once
#include <span>

#include "davinci/render/colour.hpp"

// The colour primaries an encoded image says it is in, from a PNG's cICP chunk or an ICC profile in a PNG or JPEG.
namespace dv::render {

// sRGB when the image says nothing, or nothing this reader knows: untagged images are read as sRGB.
Primaries image_primaries(std::span<const std::byte> encoded);

} // namespace dv::render
