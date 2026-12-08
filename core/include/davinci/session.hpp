#pragma once
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "davinci/sync.hpp"

// The reliable session between the node and one iPad, the same on both ends.
namespace dv::sync {

// Traffic classes in the order a link sends them, so a large payload never delays input or a step.
enum class Lane : uint8_t { Input, Messages, Live, Bulk };

constexpr size_t kChunk = 64 * 1024;

// One link's outgoing frames by lane. Live keeps only the newest frame per element; bulk sends payloads in chunks.
class Lanes {
public:
    FrameWriter input, out;
    void live(Id id, const std::byte* frame, size_t n);
    void drop_live(Id id);
    // Sends a payload in chunks from offset; with a base, only the bytes after the base's.
    void transfer(Hash128 h, std::shared_ptr<const std::vector<std::byte>> data, Hash128 base, size_t skip, uint64_t offset);
    bool sending(Hash128 h) const;
    // Input, messages and live go in full, then payload chunks up to bulk_budget bytes; false once the link is down.
    bool flush(Link& link, size_t bulk_budget);
    void clear();
    uint64_t bytes_sent() const { return sent_; }

private:
    struct Transfer {
        Hash128 hash, base;
        std::shared_ptr<const std::vector<std::byte>> data;
        size_t skip = 0;
        uint64_t offset = 0;
    };
    std::vector<std::vector<std::byte>> live_;
    std::unordered_map<uint64_t, size_t> live_at_;
    std::deque<Transfer> bulk_;
    std::vector<std::byte> buf_;
    uint64_t sent_ = 0;
};

// Payload chunks being put back together; a finished payload is checked against its hash before it is kept.
class Assembly {
public:
    // Takes one BlobChunk body; true when it completes a payload, which is then in store.
    bool add(Reader& r, Payloads& store, uint64_t step, Hash128& done);
    // Bytes received so far and the base they extend, to resume after a reconnect.
    uint64_t have(Hash128 h, Hash128& base) const;
    bool receiving(Hash128 h) const { return parts_.count(h) != 0; }
    void forget(Hash128 h) { parts_.erase(h); }

private:
    struct Part {
        Hash128 base;
        uint64_t size = 0;
        std::vector<std::byte> bytes;
    };
    std::unordered_map<Hash128, Part, Hash128Hash> parts_;
};

void write_want(FrameWriter& f, Hash128 h, Hash128 base, uint64_t offset);

// Component values travel with their runs of zero bytes left out, so unused array slots cost nothing.
void pack_value(Writer& w, const void* value, size_t size);
// Unpacks a value pack_value wrote; false unless it comes to exactly size bytes.
bool unpack_value(Reader& r, size_t size, std::vector<std::byte>& out);

// A numbered message: the receiver applies it once, however often it arrives.
void write_reliable(FrameWriter& f, uint64_t epoch, uint64_t seq, Msg kind, const std::byte* body, size_t n);

// Messages kept until the other side acknowledges them; a resend carries the same number.
class MessageLog {
public:
    uint64_t add(Msg kind, const std::byte* body, size_t n);
    void ack(uint64_t upto);
    template <class F> void each(F&& f) const {
        for (const Entry& e : log_) f(e.seq, e.kind, e.body);
    }
    bool empty() const { return log_.empty(); }
    size_t size() const { return log_.size(); }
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

// Write batches the node has not acknowledged; each is numbered when it first goes out.
class Batches {
public:
    struct Batch {
        uint64_t seq = 0;
        std::vector<std::byte> body;
    };
    void add(std::vector<std::byte> body);
    void ack(uint64_t upto);
    // Batches the node has not applied, and any never sent, become one holding the latest of what they changed.
    void merge_after(uint64_t applied);
    uint64_t number(Batch& b) {
        if (!b.seq) b.seq = ++last_;
        return b.seq;
    }
    std::deque<Batch>& list() { return list_; }
    bool empty() const { return list_.empty(); }
    size_t size() const { return list_.size(); }
    uint64_t last() const { return last_; }
    void resume(uint64_t last) { last_ = std::max(last_, last); }
    void save(Writer& w) const;
    bool load(Reader& r);

private:
    std::deque<Batch> list_;
    uint64_t last_ = 0;
};

// The batch bodies as one: per element, structure in order, the last value per component, a create then delete gone.
std::vector<std::byte> merge_batches(const std::vector<const std::vector<std::byte>*>& bodies);

// Changes waiting per element: each goes whole when its rate allows, longest-waiting first, within a byte budget.
class SendQueue {
public:
    void mark(Id id, TypeId t, uint64_t step);
    void forget(Id id);
    bool waiting(Id id) const;
    // The element's waiting changes, now, ahead of its rate.
    std::vector<TypeId> take(Id id, uint64_t step);
    // send(id, types) returns bytes written; gap(id) is the steps an element waits between sends.
    template <class Gap, class Send> void flush(uint64_t step, size_t budget, Gap&& gap, Send&& send);
    // Every change marked up to this step has gone out.
    uint64_t through(uint64_t step) const;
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

template <class Gap, class Send> void SendQueue::flush(uint64_t step, size_t budget, Gap&& gap, Send&& send) {
    std::vector<std::pair<uint64_t, uint64_t>> due;
    for (auto it = entries_.begin(); it != entries_.end();) {
        Entry& e = it->second;
        uint64_t wait = gap(Id(it->first));
        bool ready = !e.last_sent || step >= e.last_sent + wait;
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
        if (used >= budget && used) break;
        Entry& e = entries_[key];
        std::vector<TypeId> types;
        types.swap(e.types);
        settle(e);
        e.last_sent = step;
        used += send(Id(key), types);
    }
}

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

} // namespace dv::sync
