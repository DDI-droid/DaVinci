#pragma once
#include <algorithm>
#include <array>
#include <deque>
#include <span>
#include <unordered_map>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

// How a machine's tree and the main node's copy of it are written on the network: frames, whole elements and their hashes.
namespace dv::sync {

enum class Msg : uint8_t {
    Join = 1,    // machine: the board its world belongs to, 0 if none yet, the main node's run its world holds, the last main-node step it applied, its own session, this join's number
    Welcome,     // main: the number of the join it answers and the main node's board, and nothing more if the machine's world is of another board; its run and step, how far it did and saved the machine's steps, the machine's element, whether a snapshot follows, how far it read them, its run's first step
    TypeDef,     // main: one registry entry
    Begin,       // a step's changes: the sender's step, how far it applied the other side's steps, and how far that is saved
    Create,      // a whole element: id, parent, components
    Destroy,     // id
    Parent,      // id, parent
    Set,         // id, wire type, packed value
    Remove,      // id, wire type
    End,         // the step's changes are whole
    Joined,      // main: the snapshot or catch-up is whole, live from its step
    Live,        // sender step, id, count, then wire type and packed value of each
    Summary,     // main: group hashes of the machine's tree
    WantGroup,   // group
    GroupHashes, // group, its bucket hashes
    WantBuckets, // bucket numbers
    BucketData,  // main: a bucket's number, its element count and its whole elements
    PayloadWant, // hash, and a base the asker holds that it may extend
    State,       // main: how far it read the machine's steps, then each entity whose read ends earlier and that step; what follows in the step, if anything, is its state
    Applied,     // machine: the last main-node step its following changes were made with
    PayloadGone, // machine: a hash whose bytes it no longer has
};

// Frames are u32 length, u8 kind, payload.
constexpr size_t kLengthBytes = sizeof(uint32_t);
constexpr size_t kKindBytes = sizeof(uint8_t);
constexpr size_t kHeaderBytes = kLengthBytes + kKindBytes;

class FrameWriter {
public:
    void begin(Msg kind) {
        at_ = w.mark_u32();
        w.u8(uint8_t(kind));
    }
    void end() { w.patch_u32(at_, uint32_t(w.size() - at_ - kLengthBytes)); }
    Writer w;

private:
    size_t at_ = 0;
};

inline uint32_t frame_length(const std::byte* frame) {
    uint32_t len;
    std::memcpy(&len, frame, kLengthBytes);
    return len;
}
inline Msg frame_kind(const std::byte* frame) { return Msg(uint8_t(frame[kLengthBytes])); }

// Calls f(kind, Reader&) for each whole frame of a record.
template <class F> void each_frame(std::span<const std::byte> buf, F&& f) {
    size_t off = 0;
    while (buf.size() - off >= kHeaderBytes) {
        uint32_t len = frame_length(buf.data() + off);
        if (!len || buf.size() - off - kLengthBytes < len) break;
        Reader r(buf.data() + off + kHeaderBytes, len - kKindBytes);
        f(frame_kind(buf.data() + off), r);
        off += kLengthBytes + len;
    }
}

constexpr unsigned kBucketBits = 16;
constexpr uint32_t kBuckets = uint32_t(1) << kBucketBits;
constexpr uint32_t kGroups = 256;
constexpr uint32_t kBucketsPerGroup = kBuckets / kGroups;
// Fibonacci hashing: the id times 2^64 over the golden ratio, top bits.
constexpr uint64_t kGoldenRatio64 = 0x9E3779B97F4A7C15ull;
inline uint32_t bucket_of(Id id) { return uint32_t(id.v * kGoldenRatio64 >> (64 - kBucketBits)); }
inline uint32_t group_of(uint32_t bucket) { return bucket / kBucketsPerGroup; }

// Elements by bucket, deleted ids dropped when a bucket is read.
class BucketIndex {
public:
    BucketIndex() : lists_(kBuckets) {}
    void add(Id id) { lists_[bucket_of(id)].push_back(id); }
    // Live ids of bucket b once each, in id order.
    template <class F> void each(uint32_t b, World& w, F&& f) {
        auto& v = lists_[b];
        std::erase_if(v, [&](Id id) { return !w.alive(id); });
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
        for (Id id : v) f(id);
    }

private:
    std::vector<std::vector<Id>> lists_;
};

// Ids as bits in hashed pages of neighbouring ids, costing memory per member, not per range.
class IdSet {
public:
    bool has(Id id) const {
        size_t i = find(id.v >> kPageShift);
        return i != kNone && (bits_[i][word_of(id)] >> (id.v % kWordBits)) & 1;
    }
    void set(Id id, bool on);
    void clear();
    size_t pages() const { return count_; }

private:
    static constexpr unsigned kPageShift = 9;
    static constexpr uint64_t kEmpty = ~uint64_t(0);
    static constexpr size_t kNone = ~size_t(0);
    static constexpr size_t kFirstSlots = 16;
    static constexpr uint64_t kWordBits = 64;
    using Bits = std::array<uint64_t, (size_t(1) << kPageShift) / kWordBits>;
    static size_t word_of(Id id) { return (id.v & ((uint64_t(1) << kPageShift) - 1)) / kWordBits; }
    static uint64_t mix(uint64_t k) {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdull;
        return k ^ (k >> 33);
    }
    size_t find(uint64_t key) const {
        if (keys_.empty()) return kNone;
        size_t m = keys_.size() - 1;
        for (size_t i = mix(key) & m;; i = (i + 1) & m) {
            if (keys_[i] == key) return i;
            if (keys_[i] == kEmpty) return kNone;
        }
    }
    size_t insert(uint64_t key);
    void erase_at(size_t i);
    void resize(size_t slots);

    std::vector<uint64_t> keys_;
    std::vector<Bits> bits_;
    size_t count_ = 0;
};

inline bool synced(const Store& s, TypeId t) { return !(s.type(t).flags & (kTypeNoSync | kTypeAskedSync)); }

// Calls f(id) for every element, table by table.
template <class F> void each_element(const Store& s, F&& f) {
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r) f(s.tables[ti].ids[r]);
}

// Payload lists decoded once per hash, cached only once their payload is held.
class ListCache {
public:
    const std::vector<uint64_t>* get(World& w, Hash128 h);

private:
    std::unordered_map<Hash128, std::vector<uint64_t>, Hash128Hash> lists_;
};

// Calls f(type, data, size) per synced component of id that the wire numbers, in wire order.
template <class F> void each_component(World& w, Id id, F&& f) {
    Store& s = w.store();
    const auto l = s.loc(id);
    if (!l) return;
    std::vector<TypeId> types(s.tables[l->table].types, s.tables[l->table].types + s.tables[l->table].ntypes);
    if (s.may_have_sparse(id))
        for (size_t pi = 0; pi < s.pools.n; ++pi)
            if (s.pool_get(s.pools[pi], id)) types.push_back(s.pools[pi].type);
    if (s.wire_mapped) std::sort(types.begin(), types.end(), [&](TypeId a, TypeId b) { return s.to_wire(a) < s.to_wire(b); });
    else std::sort(types.begin(), types.end());
    for (TypeId t : types)
        if (synced(s, t) && s.to_wire(t) != kNoType) f(t, s.get(id, t), size_t(s.meta[t].size));
}

void encode_element(World& w, Id id, Writer& out, size_t zero_run);
uint64_t hash_element(World& w, Id id, Writer& scratch);
// Makes the local copy match an encoded element exactly, with make_parent a placeholder parent.
Id apply_element(World& w, Reader& r, bool make_parent = false);
void skip_element(Reader& r);
// Converts a value in an older layout by field name to the latest, or returns kNoType.
TypeId upgrade(const Store& s, TypeId t, const void*& data, std::vector<std::byte>& buf);
// The C++ source of agents' own stays on the main node.
void write_typedef(const Store& s, TypeId t, Writer& w, bool source = true);
TypeDesc read_typedef(Reader& r, TypeId& id);
// Rounds the value's float fields to multiples of precision, for live values.
void round_floats(const TypeInfo& t, std::byte* value, float precision);
// Whether this world's type t goes out live under the policy's list, where none means all.
bool live_type(const Store& s, const std::vector<uint64_t>* types, TypeId t);

} // namespace dv::sync
