#pragma once
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>

#include "davinci/framework.hpp"

// The order of elements within a layer: each Placement carries a fractional index, and equal keys order by element id.
namespace dv::order {

// A key's 16 bytes are one unsigned number, most significant byte first, so comparing bytes compares numbers.
__extension__ typedef unsigned __int128 Key;

// Room a new element leaves above the layer's last, so later ones keep short keys.
constexpr Key kStep = Key(1) << 64;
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

// The elements of each layer in order, kept from Placement changes on this device.
class Index {
public:
    // Elements whose Placement this step added, changed or removed.
    void update(World& w, Id id);
    void erase(Id id);
    void rebuild(World& w);

    const std::set<Entry>* layer(int32_t layer) const;
    // The layer and key the index holds for an element.
    std::optional<std::pair<int32_t, Entry>> find(Id id) const;
    // Dense ranks from 0 within each layer, in drawing order.
    std::unordered_map<uint64_t, uint32_t> ranks() const;
    // Bumped whenever any element's layer or key changes, so ranks can be cached.
    uint64_t version() const { return version_; }

private:
    std::map<int32_t, std::set<Entry>> layers_;
    std::unordered_map<uint64_t, std::pair<int32_t, Key>> at_;
    uint64_t version_ = 0;
};

// A key above the layer's last, jittered by the element's id.
Key after_last(const Index& index, int32_t layer, Id id);
// A key strictly between lo and hi, jittered by id; nothing when they are adjacent.
std::optional<Key> between(Key lo, Key hi, Id id);

// Moves id directly above `below` (none: to the bottom of its layer). When the gap has no room, keys of the
// neighbours this device may change are spread out; a neighbour it may not change is never written, and id goes to
// the nearest gap that can be made. False when id itself may not be changed.
bool place_above(World& w, Index& index, Id id, Id below, const MayChange& may_change = owner_may_change);
bool to_front(World& w, Index& index, Id id, const MayChange& may_change = owner_may_change);
bool to_back(World& w, Index& index, Id id, const MayChange& may_change = owner_may_change);

} // namespace dv::order
