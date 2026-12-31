#pragma once
#include <memory>
#include <type_traits>
#include <string>

#include "davinci/lib/order.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/render/device.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/world.hpp"

// What an iPad draws its board with: the app's renderer, on Metal where there is Metal, elsewhere on a device that only keeps what it is given.
namespace big {

class Gpu {
public:
    virtual ~Gpu() = default;
    virtual dv::render::Device& device() = 0;
    // All that is drawn from `begin` to `send` goes to it at once.
    virtual void begin() {}
    virtual void send(std::string&) {}
    // Waits for it, and how long it worked.
    virtual double wait_ms() { return 0; }
    // What it holds, in MB.
    virtual double mb() const = 0;
};
std::unique_ptr<Gpu> open_gpu();

struct Frame {
    double cpu_ms = 0, gpu_ms = 0;
    // Whether the board was drawn, with as much of it as is here.
    bool drawn = false;
    // Why something wasn't drawn, but for what is being read or decoded; empty when all was.
    std::string problem;
};

// Draws as the app's BoardRenderer does: the background, then the board, with the shaders its board entity names.
class Show {
public:
    Show(dv::World& w, const dv::order::Index& order, const dv::input::Picking& places);
    ~Show();
    Show(const Show&) = delete;
    Show& operator=(const Show&) = delete;

    // One frame at this time, in seconds of a steady clock; it waits for the GPU.
    Frame frame(const dv::render::ViewParams& view, double now);
    double gpu_mb() const { return gpu_->mb(); }
    // How much of the atlas is in use up to its end, how many items the scene has, and whether it has any of an entity.
    double atlas_mb() { return double(renderer_.scene().atlas().end()) * sizeof(dv::render::Texel) / 1e6; }
    size_t items() { return renderer_.scene().items_drawn(); }
    bool has(dv::Id id) { return !renderer_.scene().segments_of(id).empty(); }
    // Whether its renderer holds only what is near the view.
    static constexpr bool kFollows = std::is_constructible_v<dv::render::Renderer, dv::World&, dv::render::Device&, const dv::order::Index&, const dv::input::Picking*>;

private:
    void use_scene();

    dv::World& w_;
    std::unique_ptr<Gpu> gpu_;
    dv::render::Renderer renderer_;
    dv::render::DeviceHandle target_ = dv::render::kNoHandle;
    dv::Hash128 cull_, draw_;
};

// Names the scene's shaders on every iPad's board, as a main node does; `folder` has them as the GPU tests hand them on.
void share_scene(dv::World& w, const std::string& folder);

} // namespace big
