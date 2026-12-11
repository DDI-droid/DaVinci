// Who may change an element: the nearest Access up the board tree rules, unless an enforced one above it does.
#pragma once
#include <initializer_list>
#include <span>
#include <unordered_map>

#include "davinci/framework.hpp"

namespace dv {

// What Access grants; the node, as the board's home, holds every right.
enum class Right : uint8_t { Change, AddChild, Remove, Move, ChangeAccess };
constexpr size_t kRights = 5;
// Who holds a right, in any mix: the element's owner, the iPads Access lists, every iPad.
enum : uint8_t { kToOwner = 1, kToListed = 2, kToEveryone = 4 };

struct Access {
    uint8_t grants[kRights] = {kToOwner, kToOwner, kToOwner, kToOwner, kToOwner};
    // Rules every element below, whose own Access cannot override it.
    uint8_t enforced = 0;
    uint8_t pad[2] = {};
    // Device numbers on the board, a sorted list payload.
    Hash128 listed;
};

// On this iPad: it may change the element. Local, never synced or saved.
struct Changeable {};

// The board element's default: an element's owner may do everything to it, and every iPad may add child elements.
Access default_access();
// The default plus these rights for every iPad, such as where the agent's elements go.
Access open_access(std::initializer_list<Right> rights);
// A sorted list of device numbers, for Access::listed.
Hash128 device_list(World& w, std::span<const uint16_t> devices);
// The element whose Access rules id: the highest enforced one on it or above, else the nearest; parentless
// elements sit under the board's root. None means the default.
Id access_source(World& w, Id id);
Access effective_access(World& w, Id id);
// Whether the device holds the right over id; the node always does.
bool may(World& w, Id id, Right right, uint16_t device);
// Whether the device may add a child to the parent, or to the board's root for a parentless element.
bool may_add_child(World& w, Id parent, uint16_t device);
// Whether Access lets the device make the write: change, or change Access for the Access component; remove for a
// delete; for a reparent, change and add-child on the new parent; add-child for a new element; move for a move of
// ownership. Every edit path asks this.
bool access_allows(World& w, ReqOp op, Id target, TypeId t, Id parent, uint16_t device);

// Keeps Changeable on exactly the elements this iPad may change, recomputed where an Access, a parent or an owner changed.
class AccessTags {
public:
    explicit AccessTags(World& w);
    void note(std::span<const Change> changes, std::span<const LoggedOp> ops);
    // Every element, as when this device's number or the root's Access changes.
    void mark_all() { all_ = true; }
    // Recomputes what was noted; never while a query iterates.
    void refresh();

private:
    void bind();
    void mark(Id id, bool subtree);
    void retag(Id id);
    World& w_;
    std::unordered_map<uint64_t, bool> marked_;
    bool all_ = true;
    TypeId t_access_ = kNoType, t_auth_ = kNoType, t_tag_ = kNoType;
};

template <> struct ComponentTraits<Changeable> {
    static constexpr Storage storage = Storage::Table;
    static constexpr uint32_t flags = kTypeNoSync | kTypeNoSave;
};

} // namespace dv

DV_FIELDS(dv::Access, grants, enforced, pad, listed)
DV_DELIVERY(dv::Access, ::dv::Delivery::Pushed, listed)
DV_SPARSE(dv::Access)
DV_TAG(dv::Changeable)
