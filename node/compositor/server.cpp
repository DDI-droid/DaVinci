#include "server.hpp"

#include <ctime>

namespace dv::compositor {

namespace {
constexpr int64_t kMillisPerSecond = 1000;
constexpr int64_t kNanosPerMilli = 1000000;
} // namespace

wlr_surface* Server::surface_at(double x, double y, double& sx, double& sy) const {
    wlr_scene_node* node = wlr_scene_node_at(&scene->tree.node, x, y, &sx, &sy);
    if (!node || node->type != WLR_SCENE_NODE_BUFFER) return nullptr;
    wlr_scene_surface* s = wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
    return s ? s->surface : nullptr;
}

bool Server::origin(wlr_surface* surface, double& x, double& y) const {
    wlr_xdg_surface* xdg = surface ? wlr_xdg_surface_try_from_wlr_surface(surface) : nullptr;
    auto* tree = xdg ? static_cast<wlr_scene_tree*>(xdg->data) : nullptr;
    int lx = 0, ly = 0;
    if (!tree || !wlr_scene_node_coords(&tree->node, &lx, &ly)) return false;
    x = lx;
    y = ly;
    return true;
}

uint32_t now_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint32_t(int64_t(now.tv_sec) * kMillisPerSecond + now.tv_nsec / kNanosPerMilli);
}

} // namespace dv::compositor
