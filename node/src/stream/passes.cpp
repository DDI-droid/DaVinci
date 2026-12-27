#include "passes.hpp"

#include <map>

namespace dv::stream {

using namespace render;

namespace {

constexpr const char* kTake = "take_drawing";
constexpr const char* kCopy = "copy_squares";
// Pixels a side of one workgroup.
constexpr uint32_t kGroup = 8;

Access access_of(ParamKind kind) {
    if (kind == ParamKind::Uniform) return Access::Uniform;
    if (kind == ParamKind::Texture) return Access::Sampled;
    return kind == ParamKind::Storage ? Access::StorageRead : Access::StorageWrite;
}

} // namespace

std::unique_ptr<Passes> Passes::make(VulkanDevice& device, Compiled shader, std::string* why) {
    std::unique_ptr<Passes> p(new Passes(device));
    p->shader_ = std::move(shader);
    p->take_ = p->make_pipeline(kTake, why);
    p->copy_ = p->take_ ? p->make_pipeline(kCopy, why) : kNoHandle;
    if (!p->copy_) return nullptr;
    return p;
}

Passes::~Passes() {
    device_.destroy(take_);
    device_.destroy(copy_);
}

DeviceHandle Passes::make_pipeline(const std::string& entry, std::string* why) {
    if (!find_entry(shader_.shader, entry)) {
        *why = "the surface shader has no " + entry;
        return kNoHandle;
    }
    Pipeline state;
    state.compute = entry;
    PipelineInfo info;
    info.shader = &shader_.shader;
    info.stages = {{Stage::Compute, entry, shader_.spirv}};
    info.state = &state;
    return device_.create_pipeline(info, why);
}

void Passes::run(DeviceHandle pipeline, const std::string& entry, const Layout& layout, DeviceHandle drawn, const Buffers& b) const {
    const std::map<std::string, Binding> resources{
        {"surface", {nullptr, b.asks, 0, sizeof(Layout)}}, {"drawn", {nullptr, drawn, 0, 0}},     {"pixels", {nullptr, b.pixels, 0, 0}},
        {"found", {nullptr, b.found, 0, 0}},              {"asked", {nullptr, b.asks, kAsksAt, 0}}, {"copied", {nullptr, b.copied, 0, 0}}};
    Call call;
    call.action = Action::Dispatch;
    call.pipeline = pipeline;
    call.counts[0] = (layout.width + kGroup - 1) / kGroup;
    call.counts[1] = (layout.height + kGroup - 1) / kGroup;
    for (uint32_t i : find_entry(shader_.shader, entry)->params) {
        const Param& p = shader_.shader.params[i];
        Binding binding = resources.at(p.name);
        binding.param = &p;
        call.bindings.push_back(binding);
        call.uses.push_back({binding.resource, access_of(p.kind)});
    }
    device_.execute(call);
}

void Passes::take_drawing(const Layout& layout, DeviceHandle drawn, const Buffers& b) const {
    device_.zero_buffer(b.found);
    run(take_, kTake, layout, drawn, b);
}

void Passes::copy_squares(const Layout& layout, const Buffers& b) const { run(copy_, kCopy, layout, kNoHandle, b); }

} // namespace dv::stream
