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
// The library's description for models, as the iPads' board entities name it.
Hash128 models_look(World& w);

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

// Finds each a place, all of them smaller where they are too large together, and gives the payload that holds them; what isn't a picture gets no width.
std::vector<std::byte> pack_model_pictures(std::span<ModelPicture> pictures);
// The payload views: a mesh as it is, once it is seen to be whole, and the pictures decoded onto one texture, where one that can't be is white.
bool model_mesh_view(std::span<const std::byte> payload, GpuData& out, std::string& error);
bool model_pictures_view(std::span<const std::byte> payload, GpuData& out, std::string& error);
// The bytes of that texture, before it is made.
uint64_t model_pictures_bytes(std::span<const std::byte> payload);

} // namespace dv::render
