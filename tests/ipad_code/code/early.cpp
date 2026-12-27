#include "agent/api.hpp"
#include "davinci/framework.hpp"

struct Early {
    int32_t n = 0;
};
DV_FIELDS(Early, n)

// Runs as the code loads, before anyone knows whether it will be added.
const bool moved = [] {
    dv::World& w = dv::the_world();
    const dv::Id root = dv::root(w);
    w.create(root);
    w.write<dv::Placement>(root)->pos.x = 5;
    return true;
}();

dv::code_process::system("early", [](dv::World& w) {
    if (moved) w.add<Early>(dv::root(w));
});
