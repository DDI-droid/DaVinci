#pragma once
#include <functional>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/framework.hpp"

// Element order: siblings by fractional index, then id; draw order is the layer, then tree order.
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

// Whether code may write an element's Placement; by default any element's may change.
using MayChange = std::function<bool(World&, Id)>;
bool any_may_change(World& w, Id id);

// Each parent's children in order, and ranks in tree order, kept from Placement and parent changes on this device.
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
    // Numbers in tree order, with room between them, so that an entity keeps its own while others come and go; one the index does not hold ranks last.
    uint64_t rank(Id id) const;
    // f(Id) for each entity that got a rank since `seen`, which moves on; false when that is too long ago to know them.
    bool follow_ranks(uint64_t& seen, const std::function<void(Id)>& f) const;
    // How many wait for a rank until somebody asks for one, each for all under it too.
    size_t unranked() const { return moved_.size(); }

private:
    // Neighbours in tree order, 0 for none: the last under an entity, the one before it, the one after all under it, and the next.
    uint64_t last_under(uint64_t id) const;
    uint64_t before(uint64_t id) const;
    uint64_t after(uint64_t id) const;
    uint64_t next(uint64_t id) const;
    void leave_siblings(uint64_t id);
    void with_all_under(uint64_t id, std::vector<uint64_t>& out) const;
    uint64_t without_rank(uint64_t id, std::vector<uint64_t>& out) const;
    uint64_t rank_by_key(uint64_t id, uint64_t under, uint64_t rank) const;
    void rank_new() const;
    void rank_anew(uint64_t any) const;

    std::unordered_map<uint64_t, std::set<Entry>> children_;
    std::unordered_map<uint64_t, std::pair<uint64_t, Key>> at_;
    // The parents of some that the index doesn't hold itself, in their order.
    std::set<uint64_t> tops_;
    mutable std::unordered_map<uint64_t, uint64_t> ranks_;
    // Whose rank, and that of all under them, is no longer right.
    mutable std::unordered_set<uint64_t> moved_;
    // Who got a rank last, and how many did before those.
    mutable std::vector<uint64_t> ranked_;
    mutable uint64_t ranked_before_ = 0;
};

// A key above the last of the parent's children, jittered by the element's id.
Key after_last(const Index& index, Id parent, Id id);
// A key strictly between lo and hi, jittered by id; nothing when they are adjacent.
std::optional<Key> between(Key lo, Key hi, Id id);

// Moves id above its sibling `below` (none: bottom), spreading only keys this device may change; false for id itself.
bool place_above(World& w, Index& index, Id id, Id below, const MayChange& may_change = any_may_change);
bool to_front(World& w, Index& index, Id id, const MayChange& may_change = any_may_change);
bool to_back(World& w, Index& index, Id id, const MayChange& may_change = any_may_change);

// The same without the index, from the siblings' Placements: what agents' code calls, where the main node does it at the turn's end.
bool to_front(World& w, Id id);
bool to_back(World& w, Id id);
// False, and reported, for one without a Placement, or two that aren't siblings.
bool place_above(World& w, Id id, Id below);
// f(Id) for each of a parent's children that have a Placement, in their order.
void children(World& w, Id parent, const std::function<void(Id)>& f);

// Keys, once, for unkeyed elements this device may change (older boards): in id order, under keyed siblings.
void key_unkeyed(World& w, Index& index, const MayChange& may_change = any_may_change);

} // namespace dv::order
