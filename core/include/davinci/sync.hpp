#pragma once
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"

// What the node and the iPads exchange to keep one board consistent. The node is the hub: iPads talk only to it.
namespace dv::sync {

constexpr uint16_t kProtocol = 1;

enum class Msg : uint8_t {
    Hello = 1,      // iPad: protocol, lasting device key, last run id, last step, features
    Welcome,        // node: device number, run id, board id, step, viewer element, resume flag
    TypeDef,        // node: one registry entry, in id order
    StepBegin,      // node: step number; what follows up to StepEnd is that step's changes
    Create,         // element: id, parent, components
    Destroy,        // id
    Parent,         // id, parent
    Set,            // id, type, authority number, bytes
    Remove,         // id, type, authority number
    StepEnd,        // step number
    WriteBegin,     // iPad: write sequence, step on screen
    WriteEnd,       // iPad
    Request,        // request id, requester device, op, target, payload
    Result,         // request id, status, step
    MoveAsk,        // node to owner: id, to device, number
    Release,        // owner to node: id, number
    Live,           // id, type, bytes (latest value only)
    Summary,        // 256 group hashes of what the receiver should hold from the sender
    WantGroup,      // group number
    GroupHashes,    // group, 256 bucket hashes
    WantBuckets,    // bucket numbers
    BucketData,     // bucket, elements (authoritative content of that bucket from the sender)
    Resend,         // id: send me this element as you own it
    Joined,         // node: snapshot done, live from this step
    BlobWant,       // content hash
    Blob,           // content hash, bytes
};

enum class ReqOp : uint8_t { Set, Remove, Destroy, Parent, TakeAuthority };
enum class Status : uint8_t { Applied, Refused, Gone };

// A reliable, ordered byte pipe to one peer. send() returns false once the link is down.
class Link {
public:
    virtual ~Link() = default;
    virtual bool send(const std::byte* p, size_t n) = 0;
    virtual void recv(std::vector<std::byte>& into) = 0;
    virtual bool up() const = 0;
    virtual void close() = 0;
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

// Calls f(kind, Reader&) for each complete frame in buf and drops them; keeps any partial frame.
template <class F> void each_frame(std::vector<std::byte>& buf, F&& f) {
    size_t off = 0;
    while (buf.size() - off >= 5) {
        uint32_t len;
        std::memcpy(&len, buf.data() + off, 4);
        if (len == 0) {
            off += 4;
            continue;
        }
        if (buf.size() - off - 4 < len) break;
        Msg kind = Msg(uint8_t(buf[off + 4]));
        Reader r(buf.data() + off + 5, len - 1);
        off += 4 + len;
        f(kind, r);
    }
    buf.erase(buf.begin(), buf.begin() + long(off));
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

// Calls f(type, data, size) for each synced component of id in board type order, taking override_el's value where it has one.
template <class F> void each_component(World& w, Id id, Id override_el, F&& f) {
    Store& s = w.store();
    Loc* l = s.loc(id);
    if (!l || !l->table) return;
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

void encode_element(World& w, Id id, Id override_el, Writer& out);
uint64_t hash_element(World& w, Id id, Id override_el, Writer& scratch);
// Reads one element as encode_element wrote it and makes the local copy match it exactly. Returns its id.
Id apply_element(World& w, Reader& r);
void skip_element(Reader& r);
// A value in an older layout of its type, converted by field name to the latest; kNoType if it cannot convert.
TypeId upgrade(const Store& s, TypeId t, const void*& data, std::vector<std::byte>& buf);
void write_typedef(const Store& s, TypeId t, Writer& w);
TypeDesc read_typedef(Reader& r, TypeId& id);

} // namespace dv::sync
