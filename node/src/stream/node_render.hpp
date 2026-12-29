#pragma once
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "davinci/lib/tree_systems.hpp"
#include "davinci/net/streams.hpp"
#include "gpu.hpp"
#include "pictures.hpp"
#include "program_pictures.hpp"

// dv.render on the main node: draws the entities RenderOn puts there, and sends each picture into the stream that code wired it to; so it has programs' pictures sent.
namespace dv::stream {

class NodeRender {
public:
    // `shaders` is the folder with surface.slang; the scene's shaders are the ones the iPads draw with. No GPU is opened before RenderOn first names this node.
    NodeRender(World& w, const order::Index& order, streams::Streams& streams, std::string shaders, Hash128 scene_cull, Hash128 scene_draw,
               ProgramPictures* programs = nullptr);
    ~NodeRender();
    NodeRender(const NodeRender&) = delete;
    NodeRender& operator=(const NodeRender&) = delete;

    uint64_t drawings() const { return pictures_ ? pictures_->drawings() : 0; }

private:
    void step();
    void begin();
    std::unique_ptr<Records> into(Id stream);
    void follow_programs();
    std::string undrawn(Id id) const;
    std::string unshown(Id id, bool hook) const;
    void tell(const std::vector<Id>& here);

    World& w_;
    const order::Index& order_;
    streams::Streams& streams_;
    std::string shaders_;
    Hash128 scene_cull_, scene_draw_;
    // Opened on a thread of its own, so no step waits for it.
    std::future<Gpu> opening_;
    bool asked_ = false;
    std::optional<Gpu> gpu_;
    std::unique_ptr<Pictures> pictures_;
    ProgramPictures* programs_;
    MissedSteps missed_;
    // Why entities get no picture, as it stands on them, by the entity.
    std::unordered_map<uint64_t, std::string> told_;
};

} // namespace dv::stream
