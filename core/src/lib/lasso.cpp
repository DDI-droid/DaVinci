#include "davinci/lib/lasso.hpp"

namespace dv::input {

Box2 selection_frame(World&, Id, double, const PlaceOf&) { return {}; }

bool moves_selection(Router&, const Input&) { return false; }

void register_lasso(World& w) {
    w.component<Lasso>(Storage::Sparse);
    w.component<Selected>(Storage::Sparse, kTypeNoSave | kTypeNoCopy);
    w.component<LassoLoop>(Storage::Sparse, kTypeNoSync | kTypeNoSave | kTypeNoCopy);
    w.component<SelectionDrag>(Storage::Sparse, kTypeNoSync | kTypeNoSave | kTypeNoCopy);
}

void install_lasso(Router&) {}

} // namespace dv::input
