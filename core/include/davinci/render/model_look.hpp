#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "davinci/lib/media.hpp"
#include "davinci/render/description.hpp"
#include "davinci/render/payload_view.hpp"

// How the library draws a model: one description for all of them, and their pictures on one texture each.
namespace dv::render {

// Draws a model through `shader` (model.slang): solid parts, then see-through ones, with a depth texture of its own.
Description model_description(Hash128 shader);
// The library's description for a model whose file has been read, as the iPads' board entities name it; empty for any other entity.
Hash128 model_look(World& w, Id id);

// A mesh is bound as it is, as bytes are, but copied beside the frames, as it may be large.
constexpr const char* kModelMeshView = "dv.model.mesh";
constexpr const char* kModelPicturesView = "dv.model.pictures";

// A picture of a model's file, and its place on the model's texture; its halves, quarters and so on lie to its right.
struct ModelPicture {
    // As the file has it, a PNG or a JPEG.
    std::span<const std::byte> encoded;
    // Whether it holds colours; else it holds plain numbers, such as roughness.
    bool colours = true;
    uint32_t x = 0, y = 0, width = 0, height = 0;
};

// Finds each a place, all of them smaller where they are too large together, and gives the payload that holds them; one that isn't a picture gets no width.
std::vector<std::byte> pack_model_pictures(std::span<ModelPicture> pictures);
// The payload view: the pictures decoded onto one texture.
bool model_pictures_view(std::span<const std::byte> payload, GpuData& out, std::string& error);

} // namespace dv::render
