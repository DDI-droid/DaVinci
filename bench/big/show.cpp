#include "show.hpp"

#include <fstream>
#include <optional>
#include <stdexcept>
#include <vector>

#include "board.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/shader.hpp"
#include "measure.hpp"

namespace big {

namespace {

using namespace dv::render;

constexpr uint32_t kIPadMethods = 1u << uint32_t(dv::RenderMethod::IPadNative);
constexpr uint32_t kWidth = uint32_t(kScreen.x * kScreenScale), kHeight = uint32_t(kScreen.y * kScreenScale);

// A shader in a file: each part as its 64-bit length, then its bytes; the record first, then what it names.
dv::Hash128 read_shader(dv::World& w, const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<std::vector<std::byte>> parts;
    for (uint64_t size = 0; file.read(reinterpret_cast<char*>(&size), sizeof(size));) {
        parts.emplace_back(size);
        file.read(reinterpret_cast<char*>(parts.back().data()), std::streamsize(size));
    }
    const std::optional<Shader> record = parts.empty() ? std::nullopt : decode_shader(parts[0]);
    if (!record) throw std::runtime_error("no shader in " + path);
    for (size_t i = 1; i < parts.size(); ++i) w.payloads().put(parts[i].data(), parts[i].size(), w.step_number());
    return put(w, *record);
}

// Follows the view where this DaVinci's renderer does.
template <class R> R renderer_for(dv::World& w, Device& d, const dv::order::Index& order, const dv::input::Picking& places) {
    if constexpr (Show::kFollows) return R(w, d, order, &places);
    else return R(w, d, order);
}

} // namespace

void share_scene(dv::World& w, const std::string& folder) {
    const auto shader = [&](const char* name) { return read_shader(w, folder + "/" + name + ".shader"); };
    // Nothing here shows a node's video, so another shader of its size stands in for that one.
    const std::string problem = dv::render::share_scene(w, shader("scene_cull"), shader("scene"), shader("image"), shader("model"));
    if (!problem.empty()) throw std::runtime_error(problem);
}

Show::Show(dv::World& w, const dv::order::Index& order, const dv::input::Picking& places) : w_(w), gpu_(open_gpu()), renderer_(renderer_for<Renderer>(w, gpu_->device(), order, places)) {
    target_ = gpu_->device().create_texture({kWidth, kHeight, kWorkingFormat, kUseAttachment});
}

Show::~Show() { gpu_->device().destroy(target_); }

void Show::use_scene() {
    SceneShaders named;
    w_.query<const SceneShaders>().each([&](dv::Id, const SceneShaders& s) { named = s; });
    if (!named.cull || (named.cull == cull_ && named.draw == draw_)) return;
    cull_ = named.cull;
    draw_ = named.draw;
    const dv::Hash128 scene = put(w_, scene_description(cull_, draw_, renderer_.scene().kinds()));
    w_.payloads().pin(scene, true);
    renderer_.set_scene(scene);
}

Frame Show::frame(const ViewParams& view, double now) {
    const Clock::time_point began = Clock::now();
    use_scene();
    gpu_->begin();
    RenderPassInfo under;
    under.colors = {{target_, Load::Clear, {1, 1, 1, 1}}};
    under.uses = {{target_, Access::Color}};
    under.width = kWidth;
    under.height = kHeight;
    gpu_->device().begin_render_pass(under);
    gpu_->device().end_render_pass();
    RenderOptions options;
    options.clear = false;
    options.methods = kIPadMethods;
    options.shown_at = now;
    const RenderResult drawn = renderer_.render(view, target_, kWidth, kHeight, options);
    Frame out;
    out.drawn = drawn.scene_items > 0;
    out.problem = drawn.failed;
    for (const Refusal& r : drawn.refused)
        if (!r.loading) out.problem = r.reason;
    gpu_->send(out.problem);
    out.cpu_ms = ms_since(began);
    out.gpu_ms = gpu_->wait_ms();
    return out;
}

} // namespace big
