#pragma once
#include <memory>
#include <string>

#include "encoder.hpp"
#include "passes.hpp"

namespace dv::stream {

// What making pictures needs of the machine.
struct Gpu {
    std::unique_ptr<render::VulkanDevice> device;
    std::unique_ptr<Encoders> encoders;
    // Null when it can make none, and then why, as it is told on the entities.
    std::unique_ptr<Passes> passes;
    std::string why;
    // Why it has no video encoder, or nothing.
    std::string no_video;
};

// Takes long, so on a thread of its own. `shaders` is the build's folder of compiled shaders.
Gpu open_gpu(const std::string& shaders);

} // namespace dv::stream
