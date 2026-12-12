#pragma once
#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

// What the node and iPads exchange to keep one board consistent, with the node as the only hub.
namespace dv::sync {

constexpr uint16_t kProtocol = 9;
constexpr size_t kInputBatchMax = size_t(64) << 10; // Bounds each input frame and decode allocation.

// Why the node turns a device away.
enum class Refusal : uint8_t { OtherBoard = 1 };

// Ids the node gives stale writes, whose drops come back as WriteDropped notices.
constexpr uint64_t kStaleWrite = uint64_t(1) << 63;

enum class Msg : uint8_t {
    Hello = 1,      // iPad: protocol, key, run, through, resume, caps, counts, types, seal, board, node-input applied
    Welcome,        // node: device, run, board, step, viewer, counter, epoch, counts, newer ids, device-input applied
    TypeDef,        // node: one registry entry, in id order
    StepBegin,      // node: step and batches applied, then that step's changes up to StepEnd
    Create,         // element: id, parent, components
    Destroy,        // id, and from an iPad its authority number
    Parent,         // id, parent
    Set,            // id, type, authority number, packed value
    Remove,         // id, type, authority number
    StepEnd,        // step, step every change went out through, resume point while joining
    WriteBegin,     // iPad: session epoch, batch number, its seal, the saved world's seal
    WriteEnd,       // iPad
    Request,        // id, requester, its number, op, target, type, parent, number, device, sender's step, value
    Result,         // ids, status, step, target, type, op, or an owner's requester, number, digest
    MoveAsk,        // node to old owner: to device, count, then id and number of each element it hands over
    Release,        // owner to node: id, number, the batch that holds its last writes
    Live,           // session epoch, step, id, authority number, latest component values
    Summary,        // group hashes of what the receiver should hold from the sender
    WantGroup,      // group number
    GroupHashes,    // group, its bucket hashes
    WantBuckets,    // bucket numbers
    BucketData,     // first and end bucket, own elements whole, count, then BucketEntry each
    Joined,         // node: snapshot or catch-up done, live from this step
    BlobWant,       // content hash, a base the asker holds, offset to resume from
    BlobChunk,      // content hash, base, part size, offset, bytes
    Hide,           // node: keep flag, element with only its placement, dropped or kept there
    Reliable,       // session epoch, number, kind, body: applied once however often it arrives
    Ack,            // write batches and messages applied through, on the node once on disk
    Refused,        // node: why this device may not join, and the board the node serves
    Revert,         // node to owner: its element as the node holds it, taken over a write Access refused
    InputBatch,     // ordered input records on the input lane
    InputAck,       // highest input sequence applied in the opposite direction
};

// A reliable, ordered byte pipe to one peer, whose send() fails once the link is down.
class Link {
public:
    virtual ~Link() = default;
    virtual bool send(const std::byte* p, size_t n) = 0;
    virtual void recv(std::vector<std::byte>& into) = 0;
    // At most `most` bytes, where the transport can leave the rest waiting.
    virtual void recv_upto(std::vector<std::byte>& into, size_t) { recv(into); }
    virtual bool up() const = 0;
    virtual void close() = 0;
    // A descriptor that polls readable on arrival, or -1 for a link that calls on_arrival.
    virtual int fd() const { return -1; }
    // Called on the sending side's thread after data arrives, for links without a descriptor.
    virtual void on_arrival(std::function<void()>) {}
    // Bytes accepted by send that have not reached the network yet.
    virtual size_t unsent() const { return 0; }
    // The session's cap on unsent bytes, past which the link closes.
    virtual void limit(size_t) {}
};

// Two connected in-process links, for tests and for an iPad simulator on the node.
std::pair<std::unique_ptr<Link>, std::unique_ptr<Link>> loop_pair();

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

// Calls f(frame, size) for each whole frame at the front of buf, drops them, keeps a partial one.
template <class F> void each_raw_frame(std::vector<std::byte>& buf, F&& f) {
    size_t off = 0;
    while (buf.size() - off >= kLengthBytes) {
        uint32_t len = frame_length(buf.data() + off);
        if (buf.size() - off - kLengthBytes < len) break;
        if (len) f(buf.data() + off, size_t(kLengthBytes + len));
        off += kLengthBytes + len;
    }
    buf.erase(buf.begin(), buf.begin() + long(off));
}

// Calls f(kind, Reader&) for each whole frame in buf, drops them and keeps a partial one.
template <class F> void each_frame(std::vector<std::byte>& buf, F&& f) {
    each_raw_frame(buf, [&](const std::byte* p, size_t n) {
        Reader r(p + kHeaderBytes, n - kHeaderBytes);
        f(frame_kind(p), r);
    });
}

constexpr unsigned kBucketBits = 16;
constexpr uint32_t kBuckets = uint32_t(1) << kBucketBits;
constexpr uint32_t kGroups = 256;
constexpr uint32_t kBucketsPerGroup = kBuckets / kGroups;
// Fibonacci hashing: the id times 2^64 over the golden ratio, top bits.
constexpr uint64_t kGoldenRatio64 = 0x9E3779B97F4A7C15ull;
inline uint32_t bucket_of(Id id) { return uint32_t(id.v * kGoldenRatio64 >> (64 - kBucketBits)); }
inline uint32_t group_of(uint32_t bucket) { return bucket / kBucketsPerGroup; }

// What a BucketData entry carries: a whole element, only its placement, or the receiver's own id.
enum class BucketEntry : uint8_t { Element, Placement, OwnId };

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

inline bool synced(const Store& s, TypeId t) { return !(s.type(t).flags & kTypeNoSync); }

// Calls f(id) for every element, table by table.
template <class F> void each_element(const Store& s, F&& f) {
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r) f(s.tables[ti].ids[r]);
}

// Component t of id as a viewer sees it: override_el's value where it has one.
inline const void* value_of(const Store& s, Id id, Id override_el, TypeId t) {
    const void* v = override_el ? s.get(override_el, t) : nullptr;
    return v ? v : s.get(id, t);
}

// Structure changed this step: values of these elements and their children go with it.
class StructureMarks {
public:
    void clear() {
        for (Id id : marked_) marks_.set(id, false);
        marked_.clear();
    }
    void add(const Store& s, const StructOp& op) {
        mark(op.id);
        mark(op.other);
        mark(s.parent(op.id));
    }
    bool covers(const Store& s, Id id) const { return marks_.has(id) || marks_.has(s.parent(id)); }

private:
    void mark(Id id) {
        if (!id || marks_.has(id)) return;
        marks_.set(id, true);
        marked_.push_back(id);
    }
    IdSet marks_;
    std::vector<Id> marked_;
};

// Payload lists decoded once per hash, cached only once their payload is held.
class ListCache {
public:
    const std::vector<uint64_t>* get(World& w, Hash128 h);

private:
    std::unordered_map<Hash128, std::vector<uint64_t>, Hash128Hash> lists_;
};

// Calls f(type, data, size) per synced component of id, in board type order, as value_of gives it.
template <class F> void each_component(World& w, Id id, Id override_el, F&& f) {
    Store& s = w.store();
    Loc* l = s.loc(id);
    if (!l) return;
    std::vector<TypeId> types(s.tables[l->table].types, s.tables[l->table].types + s.tables[l->table].ntypes);
    if (s.link(id)->nsparse)
        for (size_t pi = 0; pi < s.pools.n; ++pi)
            if (s.pool_get(s.pools[pi], id)) types.push_back(s.pools[pi].type);
    if (s.wire_mapped) std::sort(types.begin(), types.end(), [&](TypeId a, TypeId b) { return s.to_wire(a) < s.to_wire(b); });
    else std::sort(types.begin(), types.end());
    for (TypeId t : types)
        if (synced(s, t) && s.to_wire(t) != kNoType) f(t, value_of(s, id, override_el, t), size_t(s.meta[t].size));
}

void encode_element(World& w, Id id, Id override_el, Writer& out, size_t zero_run);
// The element with only its placement, for a hidden ancestor of a device's own elements.
void encode_placement(World& w, Id id, Writer& out, size_t zero_run);
uint64_t hash_element(World& w, Id id, Id override_el, Writer& scratch);
// Makes the local copy match an encoded element exactly, with make_parent a placeholder parent.
Id apply_element(World& w, Reader& r, bool make_parent = false);
void skip_element(Reader& r);
// The value of component t in an encoded element, read without applying it, false if absent.
bool encoded_component(const Store& s, Reader r, TypeId t, std::vector<std::byte>& out);
// Converts a value in an older layout by field name to the latest, or returns kNoType.
TypeId upgrade(const Store& s, TypeId t, const void*& data, std::vector<std::byte>& buf);
void write_typedef(const Store& s, TypeId t, Writer& w);
TypeDesc read_typedef(Reader& r, TypeId& id);
// A routed write or event as its writer sends it to the node, its type as the wire numbers it.
void write_request(Writer& w, const Request& q, uint16_t from, TypeId wire_type);
// Rounds the value's float fields to multiples of precision, for live messages.
void round_floats(const TypeInfo& t, std::byte* value, float precision);
// Whether this world's type t goes out live under the policy's list, where none means all.
bool live_type(const Store& s, const std::vector<uint64_t>* types, TypeId t);

} // namespace dv::sync
