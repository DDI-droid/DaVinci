#include "davinci/lib/tree_systems.hpp"

namespace dv {

namespace tree_systems {

std::vector<std::string> davincis(MachineKind kind) {
    std::vector<std::string> names = {"dv.order.made",   "dv.order",     "dv.parent_gone", "dv.lifetime", "dv.text.layout",
                                      "dv.text.changed", "dv.ink.shape", "dv.video.clock", "dv.derive"};
    // An iPad has a screen, a Pencil and fingers.
    if (kind == MachineKind::IPad) names.insert(names.end(), {"dv.held", "dv.ink.cut.apply", "dv.scene", "dv.render"});
    return names;
}

void install(World&) {}
void open(World&) {}
Follower::Follower(World& w) : w_(w) {}
void Follower::follow() {}

} // namespace tree_systems

bool World::system(Machine, const std::string&) { return false; }
void World::set_how_often(Machine, const std::string&, HowOften) {}
void World::enable_system(Machine, const std::string&, bool) {}
void World::remove_system(Machine, const std::string&) {}
std::vector<World::SystemInfo> World::systems(Machine) { return {}; }

} // namespace dv
