#pragma once
#include <memory>
#include <string>

#include "davinci/lib/order.hpp"
#include "davinci/render/world_data.hpp"
#include "davinci/world.hpp"

// What an iPad draws its board with: the renderer on Metal where there is Metal, elsewhere the CPU's half of it.
namespace big {

struct Frame {
    double cpu_ms = 0, gpu_ms = 0;
    // Why something wasn't drawn; empty when all was.
    std::string problem;
};

class Show {
public:
    virtual ~Show() = default;
    // Draws one frame at this time, in seconds of a steady clock, and waits for the GPU.
    virtual Frame frame(const dv::render::ViewParams& view, double now) = 0;
    // What the GPU holds, in MB.
    virtual double gpu_mb() const = 0;
};

// `shaders` is a folder with the scene's shaders as the GPU tests hand them on; only Metal needs it.
std::unique_ptr<Show> open_show(dv::World& w, const dv::order::Index& order, const std::string& shaders);

} // namespace big
