#pragma once
#include <algorithm>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "davinci/steady.hpp"
#include "davinci/world.hpp"

namespace dv {

struct Hash128Hash {
    size_t operator()(const Hash128& h) const { return size_t(h.lo ^ (h.hi * 0x9E3779B97F4A7C15ull)); }
};

Hash128 content_hash(const void* data, size_t n);

// Calls f(hash) for each non-empty Hash128 field of a value of type t.
template <class F> void for_each_hash_in(const TypeInfo& t, const void* value, F&& f) {
    const std::byte* v = static_cast<const std::byte*>(value);
    for (const FieldInfo& fi : t.fields) {
        if (fi.kind != Scalar::Hash128) continue;
        for (uint32_t k = 0; k < fi.count; ++k) {
            Hash128 h;
            std::memcpy(&h, v + fi.offset + k * sizeof(Hash128), sizeof(h));
            if (h) f(h);
        }
    }
}

// Whether a value of this type can name payloads.
inline bool names_payloads(const TypeInfo& t) {
    return std::any_of(t.fields.begin(), t.fields.end(), [](const FieldInfo& f) { return f.kind == Scalar::Hash128; });
}

// Calls f(hash, delivery) for each non-empty Hash128 field of a value of type t.
template <class F> void for_each_payload(const TypeInfo& t, const void* value, F&& f) {
    const std::byte* v = static_cast<const std::byte*>(value);
    for (const FieldInfo& fi : t.fields) {
        if (fi.kind != Scalar::Hash128) continue;
        for (uint32_t k = 0; k < fi.count; ++k) {
            Hash128 h;
            std::memcpy(&h, v + fi.offset + k * sizeof(Hash128), sizeof(h));
            if (h) f(h, fi.delivery);
        }
    }
}

// Calls f(hash) for each non-empty Hash128 field of id's component t.
template <class F> void for_each_hash(const Store& s, Id id, TypeId t, F&& f) {
    if (t >= s.type_count()) return;
    if (const void* v = s.get(id, t)) for_each_hash_in(s.type(t), v, std::forward<F>(f));
}

// Heavy data stored once by content hash, refcounted from components' Hash128 fields.
class Payloads {
public:
    Payloads() = default;
    ~Payloads();
    Payloads(const Payloads&) = delete;
    Payloads& operator=(const Payloads&) = delete;

    Hash128 put(const void* data, size_t n, uint64_t step = 0);
    // Hears each put of a payload new here; loads through fetch or held are not puts.
    std::function<void(Hash128, const void* data, size_t n)> on_put;
    const std::vector<std::byte>* get(Hash128 h) const;
    // The same bytes as get, shareable with other threads; payload bytes never change once stored.
    std::shared_ptr<const std::vector<std::byte>> share(Hash128 h) const;
    // Like get, but loads from `backing` (such as the board's payload files) when the payload is not in memory.
    const std::vector<std::byte>* fetch(Hash128 h, uint64_t step = 0);
    std::function<bool(Hash128, std::vector<std::byte>&)> backing;
    // Like fetch, but only from what this device keeps (`local`), never asking a peer.
    const std::vector<std::byte>* held(Hash128 h, uint64_t step = 0);
    std::function<bool(Hash128, std::vector<std::byte>&)> local;
    // The newest version of h held here, `version` naming it; with ask, h itself is fetched.
    const std::vector<std::byte>* newest_held(Hash128 h, uint64_t step, bool ask, Hash128& version);
    bool has(Hash128 h) const { return get(h) != nullptr; }
    // Keeps a payload in memory as if it was stored in this step; false when it isn't there.
    bool touch(Hash128 h, uint64_t step);
    void pin(Hash128 h, bool on);
    uint32_t refs(Hash128 h) const;
    // The step the payload was first stored here.
    uint64_t born(Hash128 h) const;
    // The payload h replaced in its component, when known, so h can go as an extension of it.
    Hash128 previous(Hash128 h) const;
    size_t count() const { return map_.size(); }
    size_t bytes() const { return bytes_; }
    // Payloads stored here so far; code waiting for one looks again only when this moves.
    uint64_t arrivals() const { return arrivals_; }

    // Counts every reference the world holds now, then keeps the counts in step with its changes.
    void track(World& w);
    // Frees unpinned payloads nothing has referred to for `grace` steps; visits only those without references.
    size_t sweep(uint64_t step, uint64_t grace);
    // Buckets each table's resize moves on per step besides those its changes move.
    static constexpr uint64_t kSettleBuckets = 64;

private:
    struct Entry {
        std::shared_ptr<const std::vector<std::byte>> data;
        uint32_t refs = 0;
        bool pinned = false, stored = false;
        uint64_t touched = 0, born = 0;
    };
    // Stores the bytes unless held already; true if they are new here.
    bool keep(Hash128 h, const void* data, size_t n, uint64_t step);
    void ref(Hash128 h, int delta, uint64_t step);
    void refresh(Store& s, Id id, TypeId t, uint64_t step);
    void observe(World& w, std::span<const Change> changes, std::span<const LoggedOp> ops);
    void settle();

    // Resized a few buckets per change, so no step pays for a whole rehash.
    SteadyMap<Hash128, Entry, Hash128Hash> map_;
    SteadyMap<uint64_t, std::vector<std::pair<TypeId, Hash128>>> held_;
    SteadySet<Hash128, Hash128Hash> unreferenced_;
    SteadyMap<Hash128, Hash128, Hash128Hash> previous_;
    std::vector<uint8_t> has_hash_fields_;
    size_t bytes_ = 0;
    uint64_t arrivals_ = 0;
    World* tracked_ = nullptr;
};

} // namespace dv
