#include "node_render.hpp"

#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <utility>

#include "davinci/render/description.hpp"
#include "nvenc.hpp"

namespace dv::stream {

namespace {

constexpr const char* kSystem = "dv.render";

// The way into one of this node's streams.
class ToStream final : public Records {
public:
    explicit ToStream(streams::Producer to) : to_(std::move(to)) {}

    bool put(std::vector<std::byte> record, uint64_t step, bool begins) override {
        const auto bytes = std::make_shared<const std::vector<std::byte>>(std::move(record));
        return to_.put({std::make_shared<const net::Buffer>(bytes, *bytes), step, begins, true});
    }
    bool ready() const override { return to_.ready(); }
    bool beginning_wanted() const override { return to_.beginning_wanted(); }
    // A reader that loses a record of an Ordered stream waits for a beginning, so none is missed for good.
    std::vector<uint64_t> lost() override { return {}; }

private:
    streams::Producer to_;
};

RenderFailure no_picture(const std::string& why) {
    RenderFailure f;
    std::strncpy(f.why, why.c_str(), sizeof(f.why) - 1);
    return f;
}

} // namespace

NodeRender::NodeRender(World& w, const order::Index& order, streams::Streams& streams, std::string shaders, Hash128 scene_cull, Hash128 scene_draw, ProgramPictures*)
    : w_(w), order_(order), streams_(streams), shaders_(std::move(shaders)), scene_cull_(scene_cull), scene_draw_(scene_draw), missed_(w) {
    library_system(w_, kSystem, [this](World&) { step(); });
}

NodeRender::~NodeRender() { w_.remove_system(kSystem); }

NodeRender::Gpu NodeRender::open(const std::string& shaders) {
    Gpu gpu;
    gpu.device = render::VulkanDevice::open({}, &gpu.why);
    if (!gpu.device) return gpu;
    std::ifstream file(shaders + "/surface.slang");
    const std::string source{std::istreambuf_iterator<char>(file), {}};
    std::optional<render::Compiled> surface = render::SlangCompiler({shaders}).compile("surface", source, &gpu.why);
    if (surface) gpu.passes = Passes::make(*gpu.device, std::move(*surface), &gpu.why);
    gpu.encoders = open_nvenc(gpu.device->uuid(), &gpu.no_video);
    return gpu;
}

void NodeRender::step() {
    const std::vector<Id> here = drawn_on_node(w_);
    if (!here.empty() && !std::exchange(asked_, true)) opening_ = std::async(std::launch::async, open, shaders_);
    if (opening_.valid() && opening_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) begin();
    tell(here);
    if (missed_(w_) && pictures_) pictures_->look_again();
    if (pictures_) pictures_->render();
}

void NodeRender::begin() {
    gpu_ = opening_.get();
    if (gpu_->passes) {
        PicturesConfig config;
        config.device = gpu_->device.get();
        config.encoders = gpu_->encoders.get();
        config.passes = std::move(gpu_->passes);
        config.scene_cull = scene_cull_;
        config.scene_draw = scene_draw_;
        config.open_stream = [this](World& w, Id id) { return std::make_unique<ToStream>(streams_.producer(w.get<StreamSink>(id)->stream)); };
        pictures_ = std::make_unique<Pictures>(w_, order_, std::move(config));
    }
    if (!pictures_) {
        gpu_->why.insert(0, kDrawsNothing);
        w_.report("%s", gpu_->why.c_str());
    } else if (!gpu_->encoders) w_.report("the main node sends its pictures exactly and never as video: %s", gpu_->no_video.c_str());
}

// Why an entity that this node is to draw has no picture, or nothing; without a GPU no wire helps.
std::string NodeRender::undrawn(Id id) const {
    if (gpu_ && !pictures_) return gpu_->why;
    if (pictures_ && !pictures_->stopped().empty()) return pictures_->stopped();
    if (const char* why = unwired(w_, id)) return why;
    return pictures_ ? pictures_->failure(id) : std::string();
}

// Why an entity gets no picture is said on it once, and taken off when that no longer holds; why its description failed stays.
void NodeRender::tell(const std::vector<Id>& here) {
    std::unordered_map<uint64_t, std::string> now;
    for (const Id id : here)
        if (std::string why = undrawn(id); !why.empty()) now[id.v] = std::move(why);
    w_.query<const RenderOn, const StreamSink>().each([&](Id id, const RenderOn& on, const StreamSink& sink) {
        const bool by_code = on.method == RenderMethod::Process || on.method == RenderMethod::VulkanHook;
        if (by_code && !w_.has<StreamSource>(sink.stream)) now[id.v] = kNoSource;
    });
    for (const auto& [id, why] : told_) {
        const RenderFailure* stands = now.contains(id) || !w_.alive(Id(id)) ? nullptr : w_.get<RenderFailure>(Id(id));
        if (stands && !stands->description) w_.remove<RenderFailure>(Id(id));
    }
    for (const auto& [id, why] : now)
        if (const auto told = told_.find(id); told == told_.end() || told->second != why) w_.set(Id(id), no_picture(why));
    told_ = std::move(now);
}

} // namespace dv::stream
