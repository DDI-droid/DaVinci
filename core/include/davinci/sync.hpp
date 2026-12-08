#pragma once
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

constexpr uint16_t kProtocol = 4;

// Ids the node gives writes that arrived under an old authority number; their answers come back as WriteResult events.
constexpr uint64_t kStaleWrite = uint64_t(1) << 63;

enum class Msg : uint8_t {
    Hello = 1,      // iPad: protocol, key, last run, step it has every change through, snapshot base and next bucket, capabilities, node messages applied and saved, registry entries held
    Welcome,        // node: device number, run id, board id, step, viewer element, catch-up flag, next counter, session epoch, batches and messages applied, then on disk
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
};

// A reliable, ordered byte pipe to one peer. send() returns false once the link is down.
class Link {
public:
    virtual ~Link() = default;
    virtual bool send(const std::byte* p, size_t n) = 0;
    virtual void recv(std::vector<std::byte>& into) = 0;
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
class FrameWriter {
public:
    void begin(Msg kind) {
        at_ = w.mark_u32();
        w.u8(uint8_t(kind));
    }
    void end() { w.patch_u32(at_, uint32_t(w.size() - at_ - 4)); }
    Writer w;

private:
    size_t at_ = 0;
};

// Calls f(frame, size) for each complete frame (length, kind, body) at the front of buf, drops them, keeps a partial one.
template <class F> void each_raw_frame(std::vector<std::byte>& buf, F&& f) {
    size_t off = 0;
    while (buf.size() - off >= 4) {
        uint32_t len;
        std::memcpy(&len, buf.data() + off, 4);
        if (buf.size() - off - 4 < len) break;
        if (len) f(buf.data() + off, size_t(4 + len));
        off += 4 + len;
    }
    buf.erase(buf.begin(), buf.begin() + long(off));
}

// Calls f(kind, Reader&) for each complete frame in buf and drops them; keeps any partial frame.
template <class F> void each_frame(std::vector<std::byte>& buf, F&& f) {
    each_raw_frame(buf, [&](const std::byte* p, size_t n) {
        Reader r(p + 5, n - 5);
        f(Msg(uint8_t(p[4])), r);
    });
}

constexpr uint32_t kBuckets = 65536;
constexpr uint32_t kGroups = 256;
inline uint32_t bucket_of(Id id) {
    uint64_t x = id.v * 0x9E3779B97F4A7C15ull;
    return uint32_t(x >> 48);
}
inline uint32_t group_of(uint32_t bucket) { return bucket >> 8; }

// Elements by bucket. Deleted ids are dropped lazily when a bucket is read.
class BucketIndex {
public:
    BucketIndex() : lists_(kBuckets) {}
    void add(Id id) { lists_[bucket_of(id)].push_back(id); }
    template <class F> void each(uint32_t b, World& w, F&& f) {
        auto& v = lists_[b];
        size_t k = 0;
        for (size_t i = 0; i < v.size(); ++i) {
            if (!w.alive(v[i])) continue;
            bool dup = false;
            for (size_t j = 0; j < k && !dup; ++j) dup = v[j] == v[i];
            if (dup) continue;
            v[k++] = v[i];
        }
        v.resize(k);
        for (Id id : v) f(id);
    }

private:
    std::vector<std::vector<Id>> lists_;
};

// A set of ids, one bit each, paged by device and counter.
class IdSet {
public:
    bool has(Id id) const {
        uint16_t d = id.device();
        uint64_t c = id.counter(), page = c >> 15;
        if (d >= pages_.size() || page >= pages_[d].size() || pages_[d][page].empty()) return false;
        return (pages_[d][page][(c & 0x7FFF) >> 6] >> (c & 63)) & 1;
    }
    void set(Id id, bool on) {
        uint16_t d = id.device();
        uint64_t c = id.counter(), page = c >> 15;
        if (d >= pages_.size()) pages_.resize(size_t(d) + 1);
        if (page >= pages_[d].size()) pages_[d].resize(page + 1);
        auto& p = pages_[d][page];
        if (p.empty()) {
            if (!on) return;
            p.assign(512, 0);
        }
        uint64_t m = uint64_t(1) << (c & 63);
        if (on) p[(c & 0x7FFF) >> 6] |= m;
        else p[(c & 0x7FFF) >> 6] &= ~m;
    }
    void clear() { pages_.clear(); }

private:
    std::vector<std::vector<std::vector<uint64_t>>> pages_;
};

inline bool synced(const Store& s, TypeId t) { return !(s.type(t).flags & kTypeNoSync); }

// Elements whose structure changed this step, with their parents; their values (and their children's) travel with the structure.
class StructureMarks {
public:
    void clear() { marks_.clear(); }
    void add(const Store& s, const StructOp& op) {
        marks_.set(op.id, true);
        if (op.other) marks_.set(op.other, true);
        if (Id p = s.parent(op.id)) marks_.set(p, true);
    }
    bool covers(const Store& s, Id id) const { return marks_.has(id) || marks_.has(s.parent(id)); }

private:
    IdSet marks_;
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
    for (TypeId t : types) {
        if (!synced(s, t) || s.to_wire(t) == kNoType) continue;
        const void* v = override_el ? s.get(override_el, t) : nullptr;
        if (!v) v = s.get(id, t);
        f(t, v, size_t(s.meta[t].size));
    }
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
