#pragma once
#include <deque>
#include <map>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#include "davinci/sync.hpp"

// The reliable session between the node and one iPad, the same on both ends.
namespace dv::sync {

// Ids a device's counter skips at each crash restart; matches the saver's gap.
constexpr uint64_t kCrashIdGap = uint64_t(1) << 24;
// Crash restarts the new-id window leaves room for.
constexpr uint64_t kWindowCrashes = uint64_t(1) << 12;

// Settings of a session; sizes are bytes, times are steps.
struct Timing {
    // The step rate until the root's StepRate is known; LiveSync rates are relative to the board's rate.
    float steps_per_second = 60;
    // Steps an element waits between exact sends of its changes.
    uint32_t state_ticks = 12;
    // State intervals between hash summaries, the backstop that repairs anything the rest missed.
    uint32_t summary_every = 4;
    // Element structure and values one peer is sent per step; elements left over wait and rise in order.
    size_t frame_budget = size_t(1) << 20;
    size_t input_budget = size_t(64) << 10;
    size_t message_budget = size_t(4) << 20;
    size_t live_budget = size_t(256) << 10;
    size_t bulk_budget = size_t(256) << 10;
    // The least state and payload data a link keeps queued, however slowly it drains.
    size_t pace_min = size_t(16) << 10;
    // Bytes a link may hold unsent across lanes, kernel buffers included; messages, live and payloads fill only this.
    size_t link_backlog = size_t(1) << 20;
    // A link left with more unsent than this is closed; nothing the session sends ever reaches it.
    size_t max_unsent = size_t(64) << 20;
    // Incoming bytes the node applies per step; a link over its share waits for the next step.
    size_t apply_budget = size_t(8) << 20;
    // Received bytes one link may have waiting to apply; past this the node stops reading it, so TCP slows the sender.
    size_t receive_backlog = size_t(32) << 20;
    // Steps the node remembers deletes for, so a returning iPad catches up instead of taking a snapshot.
    uint64_t catch_up_steps = 216000;
    // Steps before a payload asked for, or announced and not arrived, is asked for again.
    uint32_t pull_wait = 30;
    // Times that wait doubles while a payload asked for stays away.
    uint32_t ask_backoff = 5;
    // Steps a held element waits with nothing it needs arriving before it takes its changes without them.
    uint64_t hold_limit = 180;
    // A payload chunk, and the most of a lane that goes as one unit; a longer frame goes alone.
    size_t chunk_bytes = size_t(64) << 10;
    // Size a snapshot range frame grows to before the next range starts.
    size_t range_bytes = size_t(64) << 10;
    // Shortest run of zero bytes left out of a value on the wire.
    size_t zero_run = 8;
    size_t max_payload = size_t(1) << 30;
    // Steps an unfinished incoming payload is kept without progress.
    uint64_t upload_expiry = 3600;
    // How far past a device's highest known id a new one may be.
    uint64_t id_window = kWindowCrashes * kCrashIdGap;
    // Steps an unreferenced payload is kept before it is freed.
    uint64_t payload_grace = 600;
    // Steps an owner's answer waits for its request after the node restarted between them.
    uint64_t decision_keep = 216000;
};

// Traffic classes in the order a link sends them, so a large payload never delays input or a step.
enum class Lane : uint8_t { Input, Messages };

// One link's outgoing traffic by lane; live and payload chunks use only drained room no message is waiting for.
class Lanes {
public:
    FrameWriter& lane(Lane l) { return l == Lane::Input ? input_.open : messages_.open; }
    void live(Id id, const std::byte* frame, size_t n);
    void drop_live(Id id);
    // Sends a payload in chunks from offset; with a base, only the bytes after the base's.
    void transfer(Hash128 h, std::shared_ptr<const std::vector<std::byte>> data, Hash128 base, size_t skip, uint64_t offset);
    // False once the link is down.
    bool flush(Link& link, const Timing& t);
    void clear();
    uint64_t bytes_sent() const { return sent_; }
    // Bytes waiting in the input and message lanes.
    size_t queued() const;
    // How much state and payload data the link should hold queued, from what it drains a step.
    size_t ahead(const Timing& t) const;

private:
    struct Queue {
        FrameWriter open;
        std::deque<std::vector<std::byte>> units;
    };
    struct Transfer {
        Hash128 hash, base;
        std::shared_ptr<const std::vector<std::byte>> data;
        size_t skip = 0;
        uint64_t offset = 0;
    };
    void seal(Queue& q, size_t max);
    size_t drain(Queue& q, size_t budget, bool at_least_one);
    size_t chunk(Transfer& t, size_t max);
    void send_live(size_t room);
    void send_bulk(size_t room, size_t chunk_bytes);
    Queue input_, messages_;
    std::vector<std::vector<std::byte>> live_;
    std::unordered_map<uint64_t, size_t> live_at_;
    std::deque<Transfer> bulk_;
    std::vector<std::byte> buf_;
    uint64_t sent_ = 0;
    // Unsent right after the last flush, and how much of it the link drained since.
    size_t after_ = 0, drained_ = 0;
};

// Bytes of state or payloads a link can take this step and stay paced, counting what its lanes still hold.
size_t link_room(const Link& link, const Lanes& lanes, const Timing& t);

// The step of the newest value held per element and component, kept for components that get live values.
class ValueSteps {
public:
    // A live value applies unless older than the one held; it is then the held step.
    bool live(Id id, TypeId t, uint64_t step);
    // A state value applies unless a newer live value is held.
    bool state(Id id, TypeId t, uint64_t step);
    void forget(Id id) { steps_.erase(id.v); }

private:
    std::unordered_map<uint64_t, std::vector<std::pair<TypeId, uint64_t>>> steps_;
};

// Payload chunks being put back together; a finished payload is checked against its hash before it is kept.
class Assembly {
public:
    // Takes one BlobChunk body; true when it completes a payload, which is then in store.
    bool add(Reader& r, Payloads& store, uint64_t step, const Timing& t, Hash128& done);
    // Bytes received so far and the base they extend, to resume after a reconnect.
    uint64_t have(Hash128 h, Hash128& base) const;
    // The step bytes of h last arrived, or 0.
    uint64_t touched(Hash128 h) const;
    // Drops transfers that made no progress for `after` steps.
    void expire(uint64_t now, uint64_t after);
    size_t size() const { return parts_.size(); }

private:
    struct Part {
        Hash128 base;
        uint64_t size = 0, touched = 0;
        std::vector<std::byte> bytes;
    };
    std::unordered_map<Hash128, Part, Hash128Hash> parts_;
};

// Steps an element waits between exact sends of its changes.
uint64_t state_gap(const Timing& t);
// Whether a count of steps is due the hash summary and payload upkeep.
bool summary_due(uint64_t steps, const Timing& t);
// Frees payloads unreferenced past their grace and drops incoming transfers that stalled.
void sweep_payloads(Payloads& store, uint64_t step, const Timing& t, std::span<Assembly* const> transfers);
// Neither held nor named any more, so what is known of the payload can go.
bool payload_gone(const Payloads& store, Hash128 h);

// How many leading bytes of data are base's when base is a prefix of it, else 0.
size_t prefix_of(const std::vector<std::byte>* base, const std::vector<std::byte>& data);
// Queues payload h from offset, as the part after base when base is a prefix of it; false if h is not held.
bool serve_payload(Lanes& lanes, Payloads& store, Hash128 h, Hash128 base, uint64_t offset, uint64_t step);
// Asks for payload h, resuming an unfinished transfer, or as the extension of one held.
void ask_payload(FrameWriter& f, const Assembly& a, const Payloads& store, Hash128 h);

// Component values travel with their runs of at least zero_run zero bytes left out.
void pack_value(Writer& w, const void* value, size_t size, size_t zero_run);
// Unpacks a value pack_value wrote; false unless it comes to exactly size bytes.
bool unpack_value(Reader& r, size_t size, std::vector<std::byte>& out);

// A Set frame: id, wire type, authority number, packed value; returns its bytes.
size_t write_set_frame(FrameWriter& f, Id id, uint32_t wire, uint32_t number, const void* value, size_t size, size_t zero_run);
void write_remove(FrameWriter& f, Id id, uint32_t wire, uint32_t number);
// A Destroy frame; an owner's names the authority number it deleted under.
void write_destroy(FrameWriter& f, Id id);
void write_destroy(FrameWriter& f, Id id, uint32_t number);

// Bits of a write step that count live frames sent since the batch it follows.
constexpr unsigned kLiveCountBits = 20;
// The step an iPad's write carries: its batch, then the live frames since, so both order per component.
inline uint64_t write_step(uint64_t batch, uint64_t live_count = 0) {
    return batch << kLiveCountBits | std::min(live_count, (uint64_t(1) << kLiveCountBits) - 1);
}

// A numbered message: the receiver applies it once, however often it arrives.
void write_reliable(FrameWriter& f, uint64_t epoch, uint64_t seq, Msg kind, const std::byte* body, size_t n);

// Messages kept until the other side acknowledges them; each is numbered when it first goes out, and a resend keeps it.
class MessageLog {
public:
    void add(Msg kind, const std::byte* body, size_t n);
    // Numbers every message not yet numbered, after what the other side has applied; returns the last number.
    uint64_t number_new();
    void ack(uint64_t upto);
    // A message that no longer applies is not resent.
    void cancel(uint64_t seq);
    template <class F> void each(F&& f) const {
        for (const Entry& e : log_) f(e.seq, e.kind, e.body);
    }
    size_t size() const { return log_.size(); }
    uint64_t last() const { return next_ - 1; }
    // Numbers continue after what the other side has already applied.
    void resume(uint64_t last) { next_ = std::max(next_, last + 1); }
    void save(Writer& w) const;
    bool load(Reader& r);

private:
    struct Entry {
        uint64_t seq;
        Msg kind;
        std::vector<std::byte> body;
    };
    std::deque<Entry> log_;
    uint64_t next_ = 1;
};

// Calls f(offset, length, kind, Reader over the body) for each frame in a batch body.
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

// Write batches the node has not acknowledged; each is numbered when it first goes out.
class Batches {
public:
    struct Batch {
        uint64_t seq = 0;
        // Counts sealed batches on this device, so its saved world can say which ones it holds.
        uint64_t seal = 0;
        std::vector<std::byte> body;
    };
    void add(std::vector<std::byte> body, uint64_t seal);
    void ack(uint64_t upto);
    // Batches the node has not applied, and any never sent, become one holding the latest of what they changed.
    void merge_after(uint64_t applied);
    uint64_t number(Batch& b) {
        if (!b.seq) b.seq = ++last_;
        return b.seq;
    }
    std::deque<Batch>& list() { return list_; }
    size_t size() const { return list_.size(); }
    uint64_t last() const { return last_; }
    void resume(uint64_t last) { last_ = std::max(last_, last); }
    void save(Writer& w) const;
    bool load(Reader& r);
    // Calls f(kind, id) for each frame in the held batches after the given one.
    template <class F> void each_structure(uint64_t after, F&& f) const {
        for (const Batch& b : list_)
            if (!b.seq || b.seq > after) each_structure_in(b.body, f);
    }
    template <class F> static void each_structure_in(const std::vector<std::byte>& body, F&& f) {
        each_batch_frame(body, [&](size_t, size_t, Msg kind, Reader& r) { f(kind, r.id()); });
    }

private:
    std::deque<Batch> list_;
    uint64_t last_ = 0;
};

// Batch bodies as one: structure in order and the last value per component; a deleted element keeps only its delete.
std::vector<std::byte> merge_batches(const std::vector<const std::vector<std::byte>*>& bodies);

// Changes waiting per element: each goes whole when its rate allows, longest-waiting first, within a byte budget.
class SendQueue {
public:
    void mark(Id id, TypeId t, uint64_t step);
    void forget(Id id);
    // The element's waiting changes, now, ahead of its rate.
    std::vector<TypeId> take(Id id, uint64_t step);
    // send(id, types) returns bytes written; gap(id) is the steps an element waits between sends.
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

template <class Gap, class Send> size_t SendQueue::flush(uint64_t step, size_t budget, Gap&& gap, Send&& send) {
    std::vector<std::pair<uint64_t, uint64_t>> due;
    for (auto it = entries_.begin(); it != entries_.end();) {
        Entry& e = it->second;
        bool ready = !e.last_sent || step >= e.last_sent + gap(Id(it->first));
        if (e.types.empty() && ready) {
            it = entries_.erase(it);
            continue;
        }
        if (!e.types.empty() && ready) due.push_back({e.since, it->first});
        ++it;
    }
    std::sort(due.begin(), due.end());
    size_t used = 0;
    for (auto [since, key] : due) {
        if (used >= budget) break;
        Entry& e = entries_[key];
        std::vector<TypeId> types;
        types.swap(e.types);
        settle(e);
        e.last_sent = step;
        used += send(Id(key), types);
    }
    return used;
}

// Per-bucket hash sums of a set of elements, recomputed only where they changed: the hash backstop's state.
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

// Hash sum of bucket b over the elements keep(id) selects, each as override_of(id) shows it.
template <class Keep, class Override>
uint64_t bucket_hash(BucketIndex& index, World& w, uint32_t b, Writer& scratch, Keep&& keep, Override&& override_of) {
    uint64_t sum = 0;
    index.each(b, w, [&](Id id) {
        if (keep(id)) sum += hash_element(w, id, override_of(id), scratch);
    });
    return sum;
}
template <class Keep> uint64_t bucket_hash(BucketIndex& index, World& w, uint32_t b, Writer& scratch, Keep&& keep) {
    return bucket_hash(index, w, b, scratch, keep, [](Id) { return Id{}; });
}

void write_summary(FrameWriter& f, const BucketSums& s);
// Compares a peer's summary with these sums and asks for each group that differs.
void answer_summary(Reader& r, const BucketSums& s, FrameWriter& f);
void write_group(FrameWriter& f, const BucketSums& s, uint32_t g);
// Compares a peer's group hashes with these sums, asks for each bucket that differs and returns how many.
size_t answer_group(Reader& r, const BucketSums& s, FrameWriter& f);

// The steps between live sends of an element under its policy.
uint64_t live_gap(const LiveSync& ls, float steps_per_second);

struct LiveHeader {
    uint64_t epoch = 0, step = 0;
    Id id;
    uint32_t number = 0, count = 0;
};
LiveHeader read_live(Reader& r);
// A live frame: the element's components at one step, those the policy lists rounded to its precision.
size_t write_live(FrameWriter& f, const LiveHeader& h, World& w, std::span<const TypeId> types, const std::vector<uint64_t>* listed,
                  float precision, size_t zero_run, Id override_el = {});
// Whether any of these changed components goes out live under the policy's list.
bool any_live(const Store& s, const std::vector<uint64_t>* listed, std::span<const TypeId> types);
// Puts the element's live frame on the lanes, replacing one not sent yet; returns its bytes.
size_t queue_live(Lanes& lanes, const LiveHeader& h, World& w, std::span<const TypeId> types, const std::vector<uint64_t>* listed,
                  float precision, size_t zero_run, Id override_el = {});

// What a returning viewer missed since a step: last change per element, highest per bucket, and recent deletes.
class ChangeIndex {
public:
    ChangeIndex() : bucket_max_(kBuckets, 0) {}
    void changed(Id id, uint64_t step);
    void deleted(Id id, uint64_t step);
    void forget_before(uint64_t step);
    bool covers(uint64_t since) const { return since >= forgotten_; }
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
    uint64_t forgotten_ = 0;
};

// A real counter within window of the device's known ids (0: any); deletes are the caller's tombstones, not inferred here.
bool acceptable_new_id(const Store& s, Id id, uint64_t window);

} // namespace dv::sync
