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

// What the node and the iPads exchange to keep one board consistent. The node is the hub: iPads talk only to it.
namespace dv::sync {

constexpr uint16_t kProtocol = 6;

// Why the node turns a device away.
enum class Refusal : uint8_t { OtherBoard = 1 };

// Ids the node gives writes that arrived under an old authority number; their answers come back as WriteResult events.
constexpr uint64_t kStaleWrite = uint64_t(1) << 63;

enum class Msg : uint8_t {
    Hello = 1,      // iPad: protocol, key, last run, step it has every change through, snapshot base and next bucket, capabilities, node messages applied and saved, registry entries held
    Welcome,        // node: device number, run id, board id, step, viewer element, next counter, session epoch, batches and messages applied, then on disk
    TypeDef,        // node: one registry entry, in id order
    StepBegin,      // node: step number, this device's batches applied; what follows up to StepEnd is that step's changes
    Create,         // element: id, parent, components
    Destroy,        // id
    Parent,         // id, parent
    Set,            // id, type, authority number, packed value
    Remove,         // id, type, authority number
    StepEnd,        // step number, step through which every change has gone out, snapshot base and next bucket while joining
    WriteBegin,     // iPad: session epoch, write sequence, step on screen
    WriteEnd,       // iPad
    Request,        // request id, requester, requester's number, op, target, type, parent, authority number seen, device, bytes
    Result,         // first and last request id, status, step; from the node also target, type, op; from an owner also requester, number, content digest
    MoveAsk,        // node to owner: id, to device, number
    Release,        // owner to node: id, number, the owner's write sequence that holds its last writes
    Live,           // session epoch, step or write sequence it reflects, id, authority number, components (latest values only)
    Summary,        // 256 group hashes of what the receiver should hold from the sender
    WantGroup,      // group number
    GroupHashes,    // group, 256 bucket hashes
    WantBuckets,    // bucket numbers
    BucketData,     // first and end bucket, whether the receiver's own elements come whole, count, then each: 0 element, 1 placement, 2 receiver's own id
    Joined,         // node: snapshot or catch-up done, live from this step
    BlobWant,       // content hash, a base the asker holds, offset to resume from
    BlobChunk,      // content hash, base, part size, offset, bytes
    Hide,           // node: keep flag, element with only its placement; the receiver drops it, or keeps it to place its own children
    Reliable,       // session epoch, number, kind, body: a message applied once however often it arrives
    Ack,            // write batches and messages applied through (on the node: once on disk)
    Refused,        // node: why this device may not join, and the board the node serves
};

// A reliable, ordered byte pipe to one peer. send() returns false once the link is down.
class Link {
public:
    virtual ~Link() = default;
    virtual bool send(const std::byte* p, size_t n) = 0;
    virtual void recv(std::vector<std::byte>& into) = 0;
    // At most `most` bytes where the transport can leave the rest waiting; in-process links take all.
    virtual void recv_upto(std::vector<std::byte>& into, size_t) { recv(into); }
    virtual bool up() const = 0;
    virtual void close() = 0;
    // A descriptor that polls readable when data arrives, or -1 for a link that calls on_arrival instead.
    virtual int fd() const { return -1; }
    // Called after data arrives, on the sending side's thread; only for links without a descriptor.
    virtual void on_arrival(std::function<void()>) {}
    // Bytes accepted by send that have not reached the network yet.
    virtual size_t unsent() const { return 0; }
    // A link left with more than this unsent closes; the session sets it.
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

// Calls f(frame, size) for each complete frame at the front of buf, drops them, keeps a partial one.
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

// Calls f(kind, Reader&) for each complete frame in buf and drops them; keeps any partial frame.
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

// Elements by bucket. Deleted ids are dropped lazily when a bucket is read.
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

// A set of ids, one bit each, in pages of neighbouring ids found by hash: it costs memory per member, never per counter range.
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

// Elements whose structure changed this step, with their parents; their values (and their children's) travel with the structure.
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

// Payload lists decoded once per hash; a list whose payload is not held yet is not cached.
class ListCache {
public:
    const std::vector<uint64_t>* get(World& w, Hash128 h);

private:
    std::unordered_map<Hash128, std::vector<uint64_t>, Hash128Hash> lists_;
};

// Calls f(type, data, size) for each synced component of id in board type order, taking override_el's value where it has one.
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
// The element with only its placement, for a hidden ancestor a device needs to place its own elements.
void encode_placement(World& w, Id id, Writer& out, size_t zero_run);
uint64_t hash_element(World& w, Id id, Id override_el, Writer& scratch);
// Reads one element as encode_element wrote it and makes the local copy match it exactly. Returns its id.
// With make_parent, a parent not here yet is made as an empty placeholder that its own frame fills later.
Id apply_element(World& w, Reader& r, bool make_parent = false);
void skip_element(Reader& r);
// The value of component t in an encoded element, read without applying it; false when the element lacks it.
bool encoded_component(const Store& s, Reader r, TypeId t, std::vector<std::byte>& out);
// A value in an older layout of its type, converted by field name to the latest; kNoType if it cannot convert.
TypeId upgrade(const Store& s, TypeId t, const void*& data, std::vector<std::byte>& buf);
void write_typedef(const Store& s, TypeId t, Writer& w);
TypeDesc read_typedef(Reader& r, TypeId& id);
// Rounds the value's float fields to multiples of precision, for live messages.
void round_floats(const TypeInfo& t, std::byte* value, float precision);
// Whether a live change of type t (this world's number) goes out live; types is the policy's list, none for all.
bool live_type(const Store& s, const std::vector<uint64_t>* types, TypeId t);

} // namespace dv::sync
