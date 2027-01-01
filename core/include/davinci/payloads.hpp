#pragma once
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "davinci/steady.hpp"
#include "davinci/world.hpp"

namespace dv {

class BoardReader;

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

// A payload's bytes, which never change: stored once, and freed when the payloads and every share have let go of them.
class alignas(Arena::kAlign) PayloadBytes {
public:
    const std::byte* data() const { return reinterpret_cast<const std::byte*>(this + 1); }
    std::byte* data() { return reinterpret_cast<std::byte*>(this + 1); }
    size_t size() const { return size_; }
    bool empty() const { return !size_; }
    const std::byte* begin() const { return data(); }
    const std::byte* end() const { return data() + size_; }
    const std::byte& operator[](size_t i) const { return data()[i]; }
    friend bool operator==(const PayloadBytes& a, std::span<const std::byte> b) { return std::equal(a.begin(), a.end(), b.begin(), b.end()); }

private:
    friend class Payloads;
    PayloadBytes(Arena* arena, size_t size) : arena_(arena), size_(size) {}
    static const PayloadBytes* make(Arena* arena, const void* data, size_t n);
    static void let_go(const PayloadBytes* b);
    // Takes one holder off; true when none is left, and the bytes are the caller's to free.
    bool was_last() const;

    // Null when they stand on the heap.
    Arena* arena_;
    size_t size_;
    mutable std::atomic<uint32_t> holders_{1};
};

class Loader;

// Heavy data stored once by content hash, refcounted from components' Hash128 fields and from the payloads that name others; a board's stands in its arena, where agents' code reads it.
class Payloads {
public:
    Payloads() = default;
    ~Payloads();
    Payloads(const Payloads&) = delete;
    Payloads& operator=(const Payloads&) = delete;

    // Bytes agents' code puts stay where get finds them only until its turn ends; from then on the board has them, at another place.
    Hash128 put(const void* data, size_t n, uint64_t step = 0);
    struct Drop {
        Payloads* of = nullptr;
        void operator()(PayloadBytes* b) const;
    };
    using NewBytes = std::unique_ptr<PayloadBytes, Drop>;
    // Bytes that come in parts are written where they stay and hashed elsewhere, then put; null when there isn't that much memory.
    NewBytes new_bytes(size_t n);
    void put(Hash128 h, NewBytes bytes, uint64_t step = 0);
    // Hears each put of a payload new here; loads through fetch or held are not puts.
    std::function<void(Hash128, const void* data, size_t n)> on_put;
    const PayloadBytes* get(Hash128 h) const;
    // The bytes get finds, for other threads too, and in agents' code a copy of them; let go of before the world goes.
    std::shared_ptr<const PayloadBytes> share(Hash128 h) const;
    // Like get, but what isn't here is loaded, from this machine's files or else from its peers: here at once if it is read already and this step still has room for it, or else some steps later.
    const PayloadBytes* fetch(Hash128 h, uint64_t step = 0);
    // Like fetch, but never asks a peer.
    const PayloadBytes* held(Hash128 h, uint64_t step = 0);
    // The newest version of h held here, `version` naming it; with ask, h itself is fetched.
    const PayloadBytes* newest_held(Hash128 h, uint64_t step, bool ask, Hash128& version);

    // Reads this machine's files, such as the board's; set before the first step, since the loader calls it from its threads.
    using Source = std::function<bool(Hash128, std::vector<std::byte>&)>;
    Source backing;
    // Reads them beside the steps; without one, fetch and held read them at once.
    std::shared_ptr<Loader> loader;
    // Asks the other machines for bytes this one keeps nowhere.
    std::function<void(Hash128)> ask_peers;
    std::function<void(Hash128)> ask_near_peers, cancel_near_peers;
    // Agents' code and copies: hears what isn't here, and whether peers may be asked, and has the board load it.
    std::function<void(Hash128, bool ask)> on_miss;

    // While one stands, what is looked for is for this entity: loaded by where that is, dropped if that is gone by then, and it wakes it.
    class For {
    public:
        For(Payloads& p, Id id, bool near = false) : p_(p), id_(id), near_(near), outer_(std::exchange(p.asks_, this)) {}
        ~For() { p_.asks_ = outer_; }
        For(const For&) = delete;
        For& operator=(const For&) = delete;
        // Something it looked for isn't here yet.
        bool missed() const { return missed_; }
        // Something it looked for may still be in this machine's files.
        bool reading() const { return reading_; }

    private:
        friend class Payloads;
        Payloads& p_;
        Id id_;
        bool missed_ = false, reading_ = false, near_ = false;
        For* outer_;
    };
    // The entities something came for since the step before that they waited for; from dv.payloads on, for the rest of Publish.
    const std::vector<Id>& reached() const { return reached_; }
    // Has reached() name one that waits for something made of a payload.
    void reach(Id id) { woken_.push_back(id); }
    // Whether the loader is still looking for it in the files.
    bool being_read(Hash128 h) const;
    // Reads it from the files here and now, so never in a step.
    const PayloadBytes* read_now(Hash128 h, uint64_t step = 0);
    // For the loader's threads: the bytes in the files, checked and in the board's memory; null when they have none.
    std::shared_ptr<const PayloadBytes> read_file(Hash128 h) const;
    // Loads the pushed payloads of every entity, such as bindings and hit shapes: a board that opens again has them before the first input.
    void load_pushed();
    // The loader hands in what it read.
    void arrive(Hash128 h, const std::shared_ptr<const PayloadBytes>& bytes, uint64_t step);

    bool has(Hash128 h) const { return get(h) != nullptr; }
    // Keeps a payload in memory as if it was stored in this step; false when it isn't there.
    bool touch(Hash128 h, uint64_t step);
    void pin(Hash128 h, bool on);
    // Only an iPad's sync may confirm that a photo file can be fetched again.
    std::function<bool(Hash128)> may_discard_image;
    void image_scene(const void* scene, bool whole);
    void remove_image_scene(const void* scene);
    void near_images(const void* scene, std::span<const std::pair<Id, Hash128>> images, bool allow, uint64_t step);
    uint32_t refs(Hash128 h) const;
    void received_from_main(Hash128 h, uint64_t run);
    bool came_from_main(Hash128 h, uint64_t run) const;
    // The step the payload was first stored here.
    uint64_t born(Hash128 h) const;
    // The payload h replaced in its component, when known, so h can go as an extension of it.
    Hash128 previous(Hash128 h) const;
    size_t count() const;
    size_t bytes() const;
    // Payloads stored here so far; code waiting for one looks again only when this moves.
    uint64_t arrivals() const;
    // Finds bytes in a board's table from beside its steps, null when they aren't there; false once a step began.
    static bool find_beside(const BoardReader& board, const void* table, Hash128 h, const std::byte*& at, size_t& size);

    // Counts every reference the world holds now, then keeps the counts in step with its changes.
    void track(World& w);
    // Unpinned payloads that nothing referred to for `grace` steps go, some now and some each step after; returns how many went now.
    size_t sweep(uint64_t step, uint64_t grace, uint64_t image_grace = ~uint64_t(0));
    // What a step frees, counting kFreeCharge for each payload besides its bytes; as much again for every kBehindSteps it stays behind.
    static constexpr size_t kFreeBytes = Arena::kHuge, kFreeCharge = 4096;
    static constexpr uint64_t kBehindSteps = 60;
    // Buckets each table's resize moves on per step besides those its changes move.
    static constexpr uint64_t kSettleBuckets = 64;

private:
    struct Entry;
    struct Table;
    Table& own_table();
    // The board's, as agents' code finds it; null anywhere else.
    Table* board_table() const;
    Entry* find(Hash128 h) const;
    const PayloadBytes* bring(Hash128 h, uint64_t step, bool ask);
    // Stores the bytes unless held already, and counts what they name; true if they are new here.
    bool keep(Hash128 h, const void* data, size_t n, uint64_t step);
    template <class Make> bool keep(Hash128 h, uint64_t step, Make&& make);
    void store(Table& t, Hash128 h, const PayloadBytes* bytes, uint64_t step);
    // Whoever waits for h looks again; true if any of them is still alive.
    bool wake(Hash128 h);
    void ref(Hash128 h, int delta, uint64_t step, bool image = false);
    // For a sweep to come to, unless it waits for one already.
    void list(Hash128 h, Entry& e);
    size_t free_due();
    bool names_payloads(const Store& s, TypeId t);
    void refresh(Store& s, Id id, TypeId t, uint64_t step);
    void observe(World& w, std::span<const Change> changes, std::span<const LoggedOp> ops);
    void settle();

    // Resized a few buckets per change, as the one below, so no step pays for a whole rehash.
    Table* table_ = nullptr;
    SteadyMap<uint64_t, std::vector<std::pair<TypeId, Hash128>>> held_;
    // Payloads nothing referred to when they were listed, and the step they were last touched then.
    std::deque<std::pair<Hash128, uint64_t>> unreferenced_;
    std::deque<std::pair<Hash128, uint64_t>> images_;
    uint64_t image_ticket_ = 0;
    std::unordered_set<const void*> image_scenes_, whole_image_scenes_;
    std::unordered_map<Hash128, std::unordered_set<const void*>, Hash128Hash> near_images_;
    std::unordered_map<Hash128, uint64_t, Hash128Hash> image_sources_;
    // The last sweep frees those touched no later than step `due_`, among the first `to_visit_` listed.
    uint64_t due_ = 0;
    size_t to_visit_ = 0;
    // Steps in a row that ended with something left to free.
    uint64_t behind_ = 0;
    std::vector<uint8_t> has_hash_fields_;
    struct Wait {
        Hash128 payload;
        uint64_t entity = 0;
        bool operator<(const Wait& o) const { return std::tie(payload.hi, payload.lo, entity) < std::tie(o.payload.hi, o.payload.lo, o.entity); }
    };
    std::set<Wait> waits_;
    For* asks_ = nullptr;
    // Those reached since dv.payloads last ran, and what reached() names.
    std::vector<Id> woken_, reached_;
    World* tracked_ = nullptr;
    // The deferred world of agents' code, when these are its payloads.
    World* agents_ = nullptr;
};

} // namespace dv
