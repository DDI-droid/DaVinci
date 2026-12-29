#include "davinci/render/model_look.hpp"

namespace dv::render {

Description model_description(Hash128) { return {}; }
Hash128 model_look(World&, Id) { return {}; }
std::vector<std::byte> pack_model_pictures(std::span<ModelPicture>) { return {}; }
bool model_pictures_view(std::span<const std::byte>, GpuData&, std::string&) { return false; }

} // namespace dv::render
