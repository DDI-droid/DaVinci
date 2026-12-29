#pragma once
#include <deque>
#include <map>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/sync.hpp"

// The pieces of sync that are the same on a machine and on the main node: values on the wire, what waits to go, hashes, catch-up.
namespace dv::sync {

// Settings of sync, times in steps.
struct Timing {
    // How often this machine steps until that is known, for LiveSync and SyncRate.
    float steps_per_second = 60;
    // Steps between the main node's hash checks of a machine's tree, the backstop that repairs anything the rest missed.
    uint32_t summary_every = 60;
    // Steps the main node remembers deletes for, so a returning machine catches up without a snapshot.
    uint64_t catch_up_steps = 216000;
    // Steps before a payload that hasn't come is late and asked for again; twice as many after each time.
    uint32_t pull_wait = 30;
    // Bytes a step record grows to before the next record of the same step starts.
    size_t record_bytes = size_t(64) << 10;
    // Shortest run of zero bytes left out of a value on the wire.
    size_t zero_run = 8;
    size_t max_payload = size_t(1) << 30;
    // Steps an unreferenced payload is kept before it is freed.
    uint64_t payload_grace = 600;
};

// The step of the newest value held per element and component that gets live values.
class ValueSteps {
public:
    // A live value applies unless older than the one held, then becoming the held step.
    bool live(Id id, TypeId t, uint64_t step);
    // A state value applies unless a newer live value is held.
    bool state(Id id, TypeId t, uint64_t step);
    void forget(Id id) { steps_.erase(id.v); }
    void clear() { steps_.clear(); }

private:
    std::unordered_map<uint64_t, std::vector<std::pair<TypeId, uint64_t>>> steps_;
};

// How many leading bytes of data are base's when base is a prefix of it, else 0.
size_t prefix_of(std::span<const std::byte> base, std::span<const std::byte> data);

// Component values travel with their runs of at least zero_run zero bytes left out.
void pack_value(Writer& w, const void* value, size_t size, size_t zero_run);
// Unpacks a value pack_value wrote, false unless it comes to exactly size bytes.
bool unpack_value(Reader& r, size_t size, std::vector<std::byte>& out);

// Writes a Set frame of id, wire type and packed value, returning its bytes.
size_t write_set_frame(FrameWriter& f, Id id, uint32_t wire, const void* value, size_t size, size_t zero_run);
void write_remove(FrameWriter& f, Id id, uint32_t wire);
void write_destroy(FrameWriter& f, Id id);

// Calls f(offset, length, kind, Reader over the body) for each frame in a body of frames.
template <class F> void each_batch_frame(const std::vector<std::byte>& body, F&& f) {
    size_t off = 0;
    while (body.size() - off >= kHeaderBytes) {
        uint32_t len = frame_length(body.data() + off);
        if (!len || body.size() - off - kLengthBytes < len) break;
        Reader r(body.data() + off + kHeaderBytes, len - kKindBytes);
        f(off, size_t(kLengthBytes + len), frame_kind(body.data() + off), r);
        off += kLengthBytes + len;
    }
}

// A machine step's changes and the last main-node step they were made with; Applied frames inside change it for what follows.
struct StepBody {
    uint64_t applied = 0;
    const std::vector<std::byte>* body = nullptr;
};
// Merged step bodies: structure in order, the last move and value per element and component, changes before a delete kept with it, only the delete of one made and deleted; an Applied frame wherever the main-node step changes.
std::vector<std::byte> merge_batches(const std::vector<StepBody>& steps);
void write_applied(Writer& w, uint64_t applied);
// Lowers every Applied frame of a body to at most cap.
void cap_applied(std::vector<std::byte>& body, uint64_t cap);

// Changes waiting per element, longest-waiting first.
class SendQueue {
public:
    void mark(Id id, TypeId t, uint64_t step);
    void forget(Id id);
    // The element's waiting changes, taken.
    std::vector<TypeId> take(Id id, uint64_t step);
    // The element's waiting changes, left waiting.
    const std::vector<TypeId>* waiting(Id id) const;
    // The entities with waiting changes that were last taken at least gap(id) steps ago, longest-waiting first.
    template <class Gap> std::vector<Id> due(uint64_t step, Gap&& gap);
    // Due elements go within budget, gap(id) steps apart, send(id, types) returning bytes written.
    template <class Gap, class Send> size_t flush(uint64_t step, size_t budget, Gap&& gap, Send&& send);
    // Every change marked up to this step has gone out.
    uint64_t through(uint64_t step) const;
    // Nothing waits to go out.
    bool idle() const { return since_.empty(); }
    void clear();

private:
    struct Entry {
        uint64_t since = 0, last_sent = 0;
        std::vector<TypeId> types;
    };
    void settle(Entry& e);
    std::unordered_map<uint64_t, Entry> entries_;
    std::map<uint64_t, size_t> since_;
};

template <class Gap> std::vector<Id> SendQueue::due(uint64_t step, Gap&& gap) {
    std::vector<std::pair<uint64_t, uint64_t>> found;
    for (auto it = entries_.begin(); it != entries_.end();) {
        Entry& e = it->second;
        bool ready = !e.last_sent || step >= e.last_sent + gap(Id(it->first));
        if (e.types.empty() && ready) {
            it = entries_.erase(it);
            continue;
        }
        if (!e.types.empty() && ready) found.push_back({e.since, it->first});
        ++it;
    }
    std::sort(found.begin(), found.end());
    std::vector<Id> ids;
    ids.reserve(found.size());
    for (const auto& [since, key] : found) ids.push_back(Id(key));
    return ids;
}

template <class Gap, class Send> size_t SendQueue::flush(uint64_t step, size_t budget, Gap&& gap, Send&& send) {
    size_t used = 0;
    for (Id id : due(step, gap)) {
        if (used >= budget) break;
        const std::vector<TypeId> types = take(id, step);
        used += send(id, types);
    }
    return used;
}

// The hash backstop's per-bucket sums of a set of elements, recomputed only where changed.
struct BucketSums {
    std::vector<uint64_t> sums = std::vector<uint64_t>(kBuckets, 0);
    std::vector<uint8_t> dirty = std::vector<uint8_t>(kBuckets, 1);
    void mark(Id id) { dirty[bucket_of(id)] = 1; }
    void mark_all() { std::fill(dirty.begin(), dirty.end(), 1); }
    template <class F> void refresh(F&& bucket_hash) {
        for (uint32_t b = 0; b < kBuckets; ++b)
            if (dirty[b]) {
                sums[b] = bucket_hash(b);
                dirty[b] = 0;
            }
    }
    uint64_t group(uint32_t g) const;
};

// Hash sum of bucket b over the elements keep(id) selects.
template <class Keep> uint64_t bucket_hash(BucketIndex& index, World& w, uint32_t b, Writer& scratch, Keep&& keep) {
    uint64_t sum = 0;
    index.each(b, w, [&](Id id) {
        if (keep(id)) sum += hash_element(w, id, scratch);
    });
    return sum;
}

void write_summary(FrameWriter& f, const BucketSums& s);
// Compares a peer's summary with these sums and asks for each group that differs.
void answer_summary(Reader& r, const BucketSums& s, FrameWriter& f);
void write_group(FrameWriter& f, const BucketSums& s, uint32_t g);
// Asks for each bucket whose hash differs from the peer's group hashes, returning how many.
size_t answer_group(Reader& r, const BucketSums& s, FrameWriter& f);

// The steps between live sends of an element under its policy.
uint64_t live_gap(const LiveSync& ls, float steps_per_second);

// A live frame's sender step, the last of the other side's steps it had applied, its element and its count of values.
struct LiveHeader {
    uint64_t step = 0, applied = 0;
    Id id;
    uint32_t count = 0;
};
LiveHeader read_live(Reader& r);
// A live frame: the element's components at one step, listed ones rounded to the precision.
size_t write_live(FrameWriter& f, const LiveHeader& h, World& w, std::span<const TypeId> types, const std::vector<uint64_t>* listed,
                  float precision, size_t zero_run);
// Whether any of these changed components goes out live under the policy's list.
bool any_live(const Store& s, const std::vector<uint64_t>* listed, std::span<const TypeId> types);

// What a returning machine missed: last change per element, highest per bucket, recent deletes, and which ids those are.
class ChangeIndex {
public:
    ChangeIndex() : bucket_max_(kBuckets, 0) {}
    void changed(Id id, uint64_t step);
    void deleted(Id id, uint64_t step);
    void forget_before(uint64_t step);
    bool covers(uint64_t since) const { return since >= forgotten_; }
    bool was_deleted(Id id) const { return gone_.count(id.v) != 0; }
    template <class F> void changed_since(uint64_t since, BucketIndex& index, World& w, F&& f) {
        for (uint32_t b = 0; b < kBuckets; ++b)
            if (bucket_max_[b] > since)
                index.each(b, w, [&](Id id) {
                    auto it = steps_.find(id.v);
                    if (it != steps_.end() && it->second > since) f(id);
                });
    }
    template <class F> void deleted_since(uint64_t since, F&& f) const {
        for (auto it = deletes_.rbegin(); it != deletes_.rend() && it->first > since; ++it) f(it->second);
    }

private:
    std::unordered_map<uint64_t, uint64_t> steps_;
    std::vector<uint64_t> bucket_max_;
    std::deque<std::pair<uint64_t, Id>> deletes_;
    std::unordered_set<uint64_t> gone_;
    uint64_t forgotten_ = 0;
};

} // namespace dv::sync
