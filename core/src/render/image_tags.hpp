#pragma once
#include <span>

#include "davinci/render/colour.hpp"

// The colour primaries an encoded image says it is in, from a PNG's cICP chunk or an ICC profile in a PNG or JPEG.
namespace dv::render {

// sRGB when the image says nothing, or nothing this reader knows: untagged images are read as sRGB.
Primaries image_primaries(std::span<const std::byte> encoded);
// The pixel size a PNG's header declares, read without decoding; false when the bytes do not start as a PNG.
bool png_size(std::span<const std::byte> encoded, uint32_t& width, uint32_t& height);

} // namespace dv::render
