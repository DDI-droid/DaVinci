#include "davinci/framework.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "measure.hpp"
#include "show.hpp"

namespace big {

namespace {

constexpr uint32_t kIPadMethods = 1u << uint32_t(dv::RenderMethod::IPadNative);

// The scene brought up to date and cut into draws, as the renderer has it before it records a frame.
class CpuShow final : public Show {
public:
    CpuShow(dv::World& w, const dv::order::Index& order) : scene_(w, order) {
        dv::render::add_ready_made_makers(scene_);
        // Asks for an image's file as the renderer does, which would then decode it.
        scene_.image_here = [&w](dv::Id id) {
            const auto* image = w.get<dv::image::Image>(id);
            return image && w.payloads().fetch(image->encoded, w.step_number());
        };
    }

    Frame frame(const dv::render::ViewParams&, double now) override {
        const Clock::time_point began = Clock::now();
        scene_.show_at(now);
        scene_.update(kIPadMethods);
        scene_.segments({});
        scene_.take_items_written();
        scene_.take_elements_written();
        scene_.take_order_changed();
        return {ms_since(began), 0, {}};
    }
    double gpu_mb() const override { return 0; }

private:
    dv::render::GpuScene scene_;
};

} // namespace

std::unique_ptr<Show> open_show(dv::World& w, const dv::order::Index& order, const std::string&) { return std::make_unique<CpuShow>(w, order); }

} // namespace big
