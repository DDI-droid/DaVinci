#include "davinci/session.hpp"

#include <algorithm>
#include <cmath>

namespace dv::sync {

namespace {

// A var holds seven bits per byte.
constexpr unsigned kVarBits = 7;

size_t var_len(uint64_t v) {
    size_t n = 1;
    while (v >> kVarBits) {
        v >>= kVarBits;
        ++n;
    }
    return n;
}

// Calls f(literal, length, zeros) per literal run and the long zero run after it.
template <class F> void each_run(const std::byte* v, size_t n, size_t min_zeros, F&& f) {
    size_t i = 0;
    while (i < n) {
        size_t j = i, zero_at = n, zeros = 0;
        while (j < n) {
            if (v[j] != std::byte{0}) {
                ++j;
                continue;
            }
            size_t k = j;
            while (k < n && v[k] == std::byte{0}) ++k;
            if (k - j >= min_zeros || k == n) {
                zero_at = j;
                zeros = k - j;
                break;
            }
            j = k;
        }
        f(v + i, zero_at - i, zeros);
        i = zero_at + zeros;
    }
}

} // namespace

bool ValueSteps::live(Id id, TypeId t, uint64_t step) {
    auto& held = steps_[id.v];
    for (auto& [type, at] : held)
        if (type == t) {
            if (step < at) return false;
            at = step;
            return true;
        }
    held.push_back({t, step});
    return true;
}

bool ValueSteps::state(Id id, TypeId t, uint64_t step) {
    auto it = steps_.find(id.v);
    if (it == steps_.end()) return true;
    for (auto& [type, at] : it->second)
        if (type == t) {
            if (step < at) return false;
            at = step;
        }
    return true;
}

size_t prefix_of(std::span<const std::byte> base, std::span<const std::byte> data) {
    return base.size() <= data.size() && std::equal(base.begin(), base.end(), data.begin()) ? base.size() : 0;
}

void pack_value(Writer& w, const void* value, size_t size, size_t zero_run) {
    const auto* v = static_cast<const std::byte*>(value);
    size_t min_zeros = std::max<size_t>(1, zero_run), len = 0;
    each_run(v, size, min_zeros, [&](const std::byte*, size_t lit, size_t zeros) { len += var_len(lit) + lit + var_len(zeros); });
    w.var(len);
    each_run(v, size, min_zeros, [&](const std::byte* p, size_t lit, size_t zeros) {
        w.var(lit);
        w.raw(p, lit);
        w.var(zeros);
    });
}

bool unpack_value(Reader& r, size_t size, std::vector<std::byte>& out) {
    auto [p, n] = r.bytes();
    out.clear();
    if (r.failed()) return false;
    Reader runs(p, n);
    while (!runs.done() && !runs.failed()) {
        uint64_t lit = runs.var();
        if (runs.failed() || lit > size - out.size()) return false;
        const std::byte* at = runs.raw(size_t(lit));
        if (runs.failed()) return false;
        out.insert(out.end(), at, at + lit);
        uint64_t zeros = runs.var();
        if (runs.failed() || zeros > size - out.size()) return false;
        out.resize(out.size() + size_t(zeros), std::byte{0});
    }
    return !runs.failed() && out.size() == size;
}

size_t write_set_frame(FrameWriter& f, Id id, uint32_t wire, const void* value, size_t size, size_t zero_run) {
    size_t at = f.w.size();
    f.begin(Msg::Set);
    f.w.id(id);
    f.w.u32(wire);
    pack_value(f.w, value, size, zero_run);
    f.end();
    return f.w.size() - at;
}

void write_remove(FrameWriter& f, Id id, uint32_t wire) {
    f.begin(Msg::Remove);
    f.w.id(id);
    f.w.u32(wire);
    f.end();
}

void write_destroy(FrameWriter& f, Id id) {
    f.begin(Msg::Destroy);
    f.w.id(id);
    f.end();
}

void write_applied(Writer& w, uint64_t applied) {
    const size_t at = w.mark_u32();
    w.u8(uint8_t(Msg::Applied));
    w.u64(applied);
    w.patch_u32(at, uint32_t(w.size() - at - kLengthBytes));
}

void cap_applied(std::vector<std::byte>& body, uint64_t cap) {
    each_batch_frame(body, [&](size_t off, size_t len, Msg kind, Reader& r) {
        const uint64_t applied = r.u64();
        if (kind != Msg::Applied || r.failed() || applied <= cap || len < kHeaderBytes + sizeof(uint64_t)) return;
        std::memcpy(body.data() + off + kHeaderBytes, &cap, sizeof(cap));
    });
}

// Each change keeps the main-node step it was made with, so the main node judges a merged step as it would each; the other side may already hold an element made before these steps, so its delete always goes, with the changes before it.
std::vector<std::byte> merge_batches(const std::vector<StepBody>& steps) {
    struct Frame {
        size_t body, off, len;
        Msg kind;
        Id id;
        TypeId type;
        uint64_t applied;
    };
    struct Element {
        bool made = false, destroyed = false;
        size_t last_parent = 0, last_destroy = 0;
    };
    std::vector<Frame> frames;
    std::unordered_map<uint64_t, Element> elements;
    std::map<std::pair<uint64_t, TypeId>, size_t> last_value;
    for (size_t b = 0; b < steps.size(); ++b) {
        uint64_t applied = steps[b].applied;
        each_batch_frame(*steps[b].body, [&](size_t off, size_t len, Msg kind, Reader& r) {
            if (kind == Msg::Applied) {
                applied = r.u64();
                return;
            }
            Frame f{b, off, len, kind, r.id(), kNoType, applied};
            if (kind == Msg::Set || kind == Msg::Remove) f.type = r.u32();
            const size_t at = frames.size();
            Element& e = elements[f.id.v];
            if (kind == Msg::Create) e.made = true;
            if (kind == Msg::Destroy) {
                e.destroyed = true;
                e.last_destroy = at;
            }
            if (kind == Msg::Parent) e.last_parent = at;
            if (kind == Msg::Set || kind == Msg::Remove) last_value[{f.id.v, f.type}] = at;
            frames.push_back(f);
        });
    }
    std::vector<std::byte> out;
    Writer w;
    uint64_t current = steps.empty() ? 0 : steps.front().applied;
    for (size_t i = 0; i < frames.size(); ++i) {
        const Frame& f = frames[i];
        const Element& e = elements[f.id.v];
        bool keep = true;
        if (e.destroyed && e.made) keep = i == e.last_destroy;
        else if (f.kind == Msg::Destroy) keep = i == e.last_destroy;
        else if (f.kind == Msg::Parent) keep = i == e.last_parent;
        else if (f.kind == Msg::Set || f.kind == Msg::Remove) keep = last_value[{f.id.v, f.type}] == i;
        if (!keep) continue;
        if (f.applied != current) {
            w.clear();
            write_applied(w, f.applied);
            out.insert(out.end(), w.buf().begin(), w.buf().end());
            current = f.applied;
        }
        const std::byte* p = steps[f.body].body->data() + f.off;
        out.insert(out.end(), p, p + f.len);
    }
    return out;
}

void SendQueue::mark(Id id, TypeId t, uint64_t step) {
    Entry& e = entries_[id.v];
    if (e.types.empty()) {
        e.since = step;
        ++since_[step];
    }
    if (std::find(e.types.begin(), e.types.end(), t) == e.types.end()) e.types.push_back(t);
}

void SendQueue::forget(Id id) {
    auto it = entries_.find(id.v);
    if (it == entries_.end()) return;
    if (!it->second.types.empty()) settle(it->second);
    entries_.erase(it);
}

std::vector<TypeId> SendQueue::take(Id id, uint64_t step) {
    std::vector<TypeId> types;
    auto it = entries_.find(id.v);
    if (it == entries_.end() || it->second.types.empty()) return types;
    types.swap(it->second.types);
    settle(it->second);
    it->second.last_sent = step;
    return types;
}

const std::vector<TypeId>* SendQueue::waiting(Id id) const {
    auto it = entries_.find(id.v);
    return it == entries_.end() || it->second.types.empty() ? nullptr : &it->second.types;
}

void SendQueue::settle(Entry& e) {
    auto it = since_.find(e.since);
    if (it != since_.end() && --it->second == 0) since_.erase(it);
}

uint64_t SendQueue::through(uint64_t step) const { return since_.empty() ? step : since_.begin()->first - 1; }

void SendQueue::clear() {
    entries_.clear();
    since_.clear();
}

uint64_t BucketSums::group(uint32_t g) const {
    uint64_t sum = 0;
    for (uint32_t k = 0; k < kBucketsPerGroup; ++k) sum += sums[g * kBucketsPerGroup + k];
    return sum;
}

void write_summary(FrameWriter& f, const BucketSums& s) {
    f.begin(Msg::Summary);
    for (uint32_t g = 0; g < kGroups; ++g) f.w.u64(s.group(g));
    f.end();
}

void answer_summary(Reader& r, const BucketSums& s, FrameWriter& f) {
    for (uint32_t g = 0; g < kGroups && !r.failed(); ++g) {
        uint64_t theirs = r.u64();
        if (r.failed() || theirs == s.group(g)) continue;
        f.begin(Msg::WantGroup);
        f.w.u32(g);
        f.end();
    }
}

void write_group(FrameWriter& f, const BucketSums& s, uint32_t g) {
    f.begin(Msg::GroupHashes);
    f.w.u32(g);
    for (uint32_t k = 0; k < kBucketsPerGroup; ++k) f.w.u64(s.sums[g * kBucketsPerGroup + k]);
    f.end();
}

size_t answer_group(Reader& r, const BucketSums& s, FrameWriter& f) {
    uint32_t g = r.u32();
    if (r.failed() || g >= kGroups) return 0;
    std::vector<uint32_t> want;
    for (uint32_t k = 0; k < kBucketsPerGroup; ++k) {
        uint32_t b = g * kBucketsPerGroup + k;
        uint64_t theirs = r.u64();
        if (!r.failed() && theirs != s.sums[b]) want.push_back(b);
    }
    if (want.empty()) return 0;
    f.begin(Msg::WantBuckets);
    f.w.u32(uint32_t(want.size()));
    for (uint32_t b : want) f.w.u32(b);
    f.end();
    return want.size();
}

uint64_t live_gap(const LiveSync& ls, float steps_per_second) {
    float hz = ls.rate_hz > 0 ? ls.rate_hz : steps_per_second;
    return std::max<uint64_t>(1, uint64_t(std::lround(steps_per_second / hz)));
}

LiveHeader read_live(Reader& r) {
    LiveHeader h;
    h.step = r.u64();
    h.applied = r.u64();
    h.id = r.id();
    h.count = r.u32();
    return h;
}

size_t write_live(FrameWriter& f, const LiveHeader& h, World& w, std::span<const TypeId> types, const std::vector<uint64_t>* listed,
                  float precision, size_t zero_run) {
    const Store& s = w.store();
    size_t at = f.w.size();
    f.begin(Msg::Live);
    f.w.u64(h.step);
    f.w.u64(h.applied);
    f.w.id(h.id);
    size_t count_at = f.w.size();
    f.w.u32(0);
    uint32_t n = 0;
    std::vector<std::byte> rounded;
    for (TypeId t : types) {
        const void* v = s.get(h.id, t);
        if (!v) continue;
        size_t size = s.meta[t].size;
        if (precision > 0 && size && live_type(s, listed, t)) {
            rounded.assign(static_cast<const std::byte*>(v), static_cast<const std::byte*>(v) + size);
            round_floats(s.type(t), rounded.data(), precision);
            v = rounded.data();
        }
        f.w.u32(s.to_wire(t));
        pack_value(f.w, v, size, zero_run);
        ++n;
    }
    f.w.patch_u32(count_at, n);
    f.end();
    return f.w.size() - at;
}

bool any_live(const Store& s, const std::vector<uint64_t>* listed, std::span<const TypeId> types) {
    return std::any_of(types.begin(), types.end(), [&](TypeId t) { return live_type(s, listed, t); });
}

void ChangeIndex::changed(Id id, uint64_t step) {
    steps_[id.v] = step;
    uint64_t& m = bucket_max_[bucket_of(id)];
    m = std::max(m, step);
}

void ChangeIndex::deleted(Id id, uint64_t step) {
    steps_.erase(id.v);
    if (gone_.insert(id.v).second) deletes_.push_back({step, id});
}

void ChangeIndex::forget_before(uint64_t step) {
    while (!deletes_.empty() && deletes_.front().first < step) {
        forgotten_ = std::max(forgotten_, deletes_.front().first);
        gone_.erase(deletes_.front().second.v);
        deletes_.pop_front();
    }
}

} // namespace dv::sync
