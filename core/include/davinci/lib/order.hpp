#pragma once
#include <functional>
#include <optional>
#include <set>
#include <unordered_map>

#include "davinci/framework.hpp"

// The order of elements: siblings under one parent by a fractional index, equal keys by element id. Draw order is the
// layer, then tree order: a parent before its children, siblings in key order.
namespace dv::order {

// A key's 16 bytes are one unsigned number, most significant byte first, so comparing bytes compares numbers.
__extension__ typedef unsigned __int128 Key;

// Room a new element leaves above its last sibling, so later ones keep short keys.
constexpr Key kStep = Key(1) << 64;
// Where the first of a parent's children starts, with as much room below as above.
constexpr Key kMiddle = Key(1) << 127;
// Bits under kStep that jitter a new key, so two iPads creating at once rarely pick the same one.
constexpr int kJitterBits = 40;
constexpr Key kMaxKey = ~Key(0);

Key key_of(const Placement& p);
void set_key(Placement& p, Key k);

// Element ids order equal keys.
struct Entry {
    Key key = 0;
    Id id;
    bool operator<(const Entry& o) const { return key != o.key ? key < o.key : id < o.id; }
};

// Whether this device may write an element's Placement; until Access exists, its owner may.
using MayChange = std::function<bool(World&, Id)>;
bool owner_may_change(World& w, Id id);

// Each parent's children in order, and dense ranks in tree order, kept from Placement and parent changes on this device.
class Index {
public:
    // An element whose Placement or parent this step added, changed or removed.
    void update(World& w, Id id);
    void erase(Id id);
    void rebuild(World& w);

    // A parent's children in order; a parent of none holds the elements that have none.
    const std::set<Entry>* children(Id parent) const;
    // The parent and key the index holds for an element.
    std::optional<std::pair<Id, Entry>> find(Id id) const;
    // Dense ranks in tree order from 0; an element the index does not hold ranks last.
    uint32_t rank(Id id) const;
    // Bumped whenever any element's parent or key changes, so ranks are worked out again only then.
    uint64_t version() const { return version_; }

private:
    void rank_all() const;

    std::unordered_map<uint64_t, std::set<Entry>> children_;
    std::unordered_map<uint64_t, std::pair<uint64_t, Key>> at_;
    uint64_t version_ = 0;
    mutable uint64_t ranked_ = ~uint64_t(0);
    mutable std::unordered_map<uint64_t, uint32_t> ranks_;
};

// A key above the last of the parent's children, jittered by the element's id.
Key after_last(const Index& index, Id parent, Id id);
// A key strictly between lo and hi, jittered by id; nothing when they are adjacent.
std::optional<Key> between(Key lo, Key hi, Id id);

// Moves id directly above its sibling `below` (none: to the bottom of its siblings). Without room there, siblings
// this device may change get spread keys; one it may not change is never written, and id goes to the nearest place
// that can be made, above first. False when id itself may not be changed.
bool place_above(World& w, Index& index, Id id, Id below, const MayChange& may_change = owner_may_change);
bool to_front(World& w, Index& index, Id id, const MayChange& may_change = owner_may_change);
bool to_back(World& w, Index& index, Id id, const MayChange& may_change = owner_may_change);

// Keys, once, for elements this device may change that have none (boards from before order keys): in id order,
// under their keyed siblings.
void key_unkeyed(World& w, Index& index, const MayChange& may_change = owner_may_change);

} // namespace dv::order
