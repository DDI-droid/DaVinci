#include "node_render.hpp"

#include <utility>

namespace dv::stream {

NodeRender::NodeRender(World& w, const order::Index& order, streams::Streams& streams, std::string shaders, Hash128 scene_cull, Hash128 scene_draw)
    : w_(w), order_(order), streams_(streams), shaders_(std::move(shaders)), scene_cull_(scene_cull), scene_draw_(scene_draw) {}

NodeRender::~NodeRender() = default;

} // namespace dv::stream
