#include "gpu.hpp"

#include <fstream>
#include <iterator>
#include <optional>
#include <utility>

#include "davinci/render/description.hpp"
#include "nvenc.hpp"

namespace dv::stream {

Gpu open_gpu(const std::string& shaders) {
    Gpu gpu;
    gpu.device = render::VulkanDevice::open({}, &gpu.why);
    if (gpu.device) {
        std::ifstream file(shaders + "/surface.slang");
        const std::string source{std::istreambuf_iterator<char>(file), {}};
        std::optional<render::Compiled> surface = render::SlangCompiler({shaders}).compile("surface", source, &gpu.why);
        if (surface) gpu.passes = Passes::make(*gpu.device, std::move(*surface), &gpu.why);
    }
    if (!gpu.passes) {
        gpu.why.insert(0, kDrawsNothing);
        return gpu;
    }
    gpu.encoders = open_nvenc(gpu.device->uuid(), &gpu.no_video);
    if (!gpu.encoders) gpu.no_video.insert(0, "the main node sends its pictures exactly and never as video: ");
    return gpu;
}

} // namespace dv::stream
