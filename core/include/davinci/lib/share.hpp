#pragma once
#include <span>

#include "davinci/world.hpp"

// Several iPads on one board: what is under one iPad's board entity is kept the same under the others' by dv.share, on the main node.
namespace dv::share {

// On an entity dv.share made, on the main node: the one it was copied from, which every copy of it names.
struct Copy {
    Id of;
};

// On an entity under an iPad's board: what is that iPad's own from now on, the listed components (board type numbers), or with none the entity and everything under it.
struct NotShared {
    Hash128 types;
};

// Keeps these components of an entity that iPad's own, or with none named the entity and everything under it.
void keep_own(World& w, Id entity, std::span<const TypeId> types = {});

// The same entity in that machine's tree; null if it has none there.
Id in_tree(World& w, Id entity, Id machine);

} // namespace dv::share

DV_FIELDS(dv::share::Copy, of)
DV_FIELDS(dv::share::NotShared, types)
DV_DELIVERY(dv::share::NotShared, ::dv::Delivery::Pushed, types)
DV_SPARSE(dv::share::NotShared)

namespace dv {
template <> struct ComponentTraits<share::Copy> {
    static constexpr Storage storage = Storage::Sparse;
    static constexpr uint32_t flags = kTypeNoSync | kTypeNoCopy;
};
} // namespace dv
