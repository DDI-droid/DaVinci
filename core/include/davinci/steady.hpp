#pragma once
#include <sys/mman.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "davinci/base.hpp"

namespace dv {

DV_INLINE uint64_t steady_mix(uint64_t x) {
    x ^= x >> 32;
    x *= 0xd6e8feb86659fd93ull;
    x ^= x >> 32;
    return x;
}

// Linear probing at most half full, resized a few buckets per change; E's zero bytes mean empty, S makes and drops tables.
template <class E> struct SteadyCore {
    using Key = typename E::Key;
    // Old buckets moved per change while growing.
    static constexpr uint64_t kMove = 8;
    static constexpr uint64_t kMinCap = 64;
    // A resize leaves the table a quarter full; it shrinks below an eighth, at most 16x per resize.
    static constexpr uint64_t kSpread = 4, kShrinkBelow = 8, kMaxShrink = 16;
    // A shrink moves buckets this many times faster, up to kMostPerChange, so it rarely outlasts the changes.
    static constexpr uint64_t kShrinkPace = 4, kMostPerChange = 32;
    // The next size is readied this many bytes per change, a page touched at a time, starting just early enough to finish.
    static constexpr uint64_t kTouchPerChange = 256, kTouchStep = 4096;

    E* tab = nullptr;
    // The table being drained into `tab`; a moved or erased entry there stays gone, so probe chains hold.
    E* old = nullptr;
    // The table that `tab` grows into next, made ahead of time.
    E* next = nullptr;
    uint64_t cap = 0, used = 0, live = 0, old_cap = 0, moved = 0, next_cap = 0, touched = 0;
    // The next table was dropped earlier and is being cleared, not just touched.
    bool next_reused = false;
    // Inserts and erases so far.
    uint64_t changes = 0;

    DV_INLINE E* entry(const Key& k) const {
        if (uint64_t i = locate(tab, cap, k); i < cap) return &tab[i];
        if (uint64_t i = locate(old, old_cap, k); i < old_cap) return &old[i];
        return nullptr;
    }
    // Adds k, which must be absent; moving buckets only fills empty ones, so the entry stays put until the next change.
    template <class S, class... A> E& insert(S&& s, const Key& k, A&&... a) {
        ++changes;
        if (!old && (used + 1) * 2 > cap) resize(s, pow2_at_least(live * kSpread));
        E& e = put(tab, cap, k);
        e.make(k, std::forward<A>(a)...);
        ++used;
        ++live;
        advance(s);
        return e;
    }
    template <class S> bool erase(S&& s, const Key& k) {
        if (uint64_t i = locate(tab, cap, k); i < cap) {
            remove_at(tab, cap, i);
            --used;
        } else if (uint64_t j = locate(old, old_cap, k); j < old_cap) {
            E::bury(old[j]);
        } else {
            return false;
        }
        ++changes;
        --live;
        if (oversized()) shrink(s);
        advance(s);
        return true;
    }
    // Moves a resize on, or starts a shrink that is due, by up to `buckets`; returns the buckets left.
    template <class S> uint64_t settle(S&& s, uint64_t buckets) {
        while (buckets && (old || oversized())) {
            if (!old) shrink(s);
            uint64_t n = std::min(old_cap - moved, buckets);
            buckets -= n;
            move(s, n);
        }
        return buckets;
    }
    bool resizing() const { return old || oversized(); }
    template <class F> void each(F&& f) const {
        for (uint64_t i = 0; i < cap; ++i)
            if (E::full(tab[i])) f(tab[i]);
        for (uint64_t i = moved; i < old_cap; ++i)
            if (E::full(old[i])) f(old[i]);
    }
    // Drops every table; only items with a destructor are visited.
    template <class S> void clear(S&& s) {
        if constexpr (!E::kPlain) each([](E& e) { E::destroy(e); });
        s.drop(tab, cap);
        s.drop(old, old_cap);
        s.drop(next, next_cap);
        tab = old = next = nullptr;
        cap = used = live = old_cap = moved = next_cap = touched = 0;
        next_reused = false;
    }
    size_t bytes() const { return size_t(cap + old_cap + next_cap) * sizeof(E); }

private:
    static uint64_t pow2_at_least(uint64_t n) {
        uint64_t c = kMinCap;
        while (c < n) c *= 2;
        return c;
    }
    // The bucket holding k, or n when it has none; gone buckets are passed over.
    static DV_INLINE uint64_t locate(const E* t, uint64_t n, const Key& k) {
        if (!n) return n;
        for (uint64_t m = n - 1, i = E::hash(k) & m;; i = (i + 1) & m) {
            if (E::empty(t[i])) return n;
            if (E::full(t[i]) && E::key_of(t[i]) == k) return i;
        }
    }
    static E& put(E* t, uint64_t n, const Key& k) {
        uint64_t m = n - 1, i = E::hash(k) & m;
        while (!E::empty(t[i])) i = (i + 1) & m;
        return t[i];
    }
    // Backward-shift deletion keeps every probe chain unbroken without tombstones.
    static void remove_at(E* t, uint64_t n, uint64_t i) {
        uint64_t m = n - 1;
        E::destroy(t[i]);
        for (uint64_t j = i;;) {
            j = (j + 1) & m;
            if (E::empty(t[j])) return;
            uint64_t home = E::hash(E::key_of(t[j])) & m;
            bool stays = i <= j ? (i < home && home <= j) : (i < home || home <= j);
            if (stays) continue;
            E::shift(t[i], t[j]);
            i = j;
        }
    }
    bool oversized() const { return !old && cap > kMinCap && live * kShrinkBelow < cap; }
    template <class S> void shrink(S& s) { resize(s, std::max(pow2_at_least(live * kSpread), cap / kMaxShrink)); }
    template <class S> void resize(S& s, uint64_t ncap) {
        old = cap ? tab : nullptr;
        old_cap = cap;
        moved = 0;
        if (next && next_cap == ncap) {
            uint64_t bytes = ncap * sizeof(E);
            if (next_reused && touched < bytes) std::memset(reinterpret_cast<std::byte*>(next) + touched, 0, bytes - touched);
            tab = next;
        } else {
            s.drop(next, next_cap);
            tab = s.make(ncap);
        }
        next = nullptr;
        next_cap = touched = 0;
        next_reused = false;
        cap = ncap;
        used = 0;
    }
    // Moves enough old buckets per change that the old table is empty before the new one is half full, or a shrink is due.
    template <class S> void advance(S& s) {
        if (!old) return prepare(s);
        uint64_t pace = std::max(kMove, old_cap * kSpread / cap);
        move(s, old_cap > cap ? std::min(pace * kShrinkPace, kMostPerChange) : pace);
    }
    // Moves up to `buckets` old buckets; an emptied old table is dropped, and a shrink then due starts at once.
    template <class S> void move(S& s, uint64_t buckets) {
        for (uint64_t end = std::min(moved + buckets, old_cap); moved < end; ++moved) {
            E& from = old[moved];
            if (!E::full(from)) continue;
            E::transfer(put(tab, cap, E::key_of(from)), from);
            E::bury(from);
            ++used;
        }
        if (moved < old_cap) return;
        s.drop(old, old_cap);
        old = nullptr;
        old_cap = 0;
        if (oversized()) shrink(s);
    }
    // The next table is readied at a fixed rate before the switch: touched when new, cleared when a dropped one is reused.
    template <class S> void prepare(S& s) {
        if (!next) {
            uint64_t bytes = cap * 2 * sizeof(E);
            if (!cap || used + bytes / kTouchPerChange < cap / 2) return;
            next_cap = cap * 2;
            next = s.reuse(next_cap);
            next_reused = next != nullptr;
            if (!next) next = s.make(next_cap);
            touched = 0;
        }
        uint64_t end = std::min<uint64_t>(next_cap * sizeof(E), touched + kTouchPerChange);
        auto* p = reinterpret_cast<std::byte*>(next);
        if (next_reused) std::memset(p + touched, 0, end - touched);
        else
            for (uint64_t at = align_up(touched, kTouchStep); at < end; at += kTouchStep) reinterpret_cast<volatile char*>(p)[at] = 0;
        touched = end;
    }
};

// Heap tables: large ones are mapped so their pages come zeroed when first touched, and a dropped one goes back a slice per change.
struct HeapTables {
    // Tables of this size or more are mapped from the system.
    static constexpr size_t kMapAt = size_t(256) << 10;
    // A dropped mapped table goes back this many bytes per change.
    static constexpr size_t kReleasePerChange = size_t(64) << 10;

    HeapTables() = default;
    HeapTables(const HeapTables&) = delete;
    HeapTables& operator=(const HeapTables&) = delete;
    ~HeapTables() {
        for (const Retiring& r : retiring_) munmap(r.p, r.left);
    }
    void* make(size_t bytes) {
        if (bytes < kMapAt) {
            void* z = std::calloc(1, bytes);
            DV_CHECK(z, "steady: cannot allocate a table of %zu bytes", bytes);
            return z;
        }
        void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        DV_CHECK(p != MAP_FAILED, "steady: cannot map a table of %zu bytes", bytes);
        return p;
    }
    void drop(void* p, size_t bytes) {
        if (!p) return;
        if (bytes < kMapAt) std::free(p);
        else retiring_.push_back({static_cast<std::byte*>(p), bytes});
    }
    // Gives back the top slice of the oldest dropped table; called once per change.
    void tick() {
        if (retiring_.empty()) return;
        Retiring& r = retiring_.front();
        size_t n = std::min(kReleasePerChange, r.left);
        r.left -= n;
        munmap(r.p + r.left, n);
        if (!r.left) retiring_.pop_front();
    }
    size_t retiring_bytes() const {
        size_t b = 0;
        for (const Retiring& r : retiring_) b += r.left;
        return b;
    }

private:
    struct Retiring {
        std::byte* p;
        size_t left;
    };
    std::deque<Retiring> retiring_;
};

// An entry of a steady map or set: the item in place, and whether the bucket is empty (0), full (1) or gone (2).
template <class Item, class K, class KeyOf, class Hash> struct SteadyEntry {
    using Key = K;
    static constexpr bool kPlain = std::is_trivially_destructible_v<Item>;
    alignas(Item) unsigned char raw[sizeof(Item)];
    uint8_t state;

    Item& item() { return *std::launder(reinterpret_cast<Item*>(raw)); }
    const Item& item() const { return *std::launder(reinterpret_cast<const Item*>(raw)); }
    static bool empty(const SteadyEntry& e) { return e.state == 0; }
    static bool full(const SteadyEntry& e) { return e.state == 1; }
    static const K& key_of(const SteadyEntry& e) { return KeyOf{}(e.item()); }
    static uint64_t hash(const K& k) { return steady_mix(uint64_t(Hash{}(k))); }
    template <class... A> void make(const K& k, A&&... a) {
        if constexpr (std::is_same_v<Item, K>) new (raw) Item(k);
        else new (raw) Item(std::piecewise_construct, std::forward_as_tuple(k), std::forward_as_tuple(std::forward<A>(a)...));
        state = 1;
    }
    static void transfer(SteadyEntry& to, SteadyEntry& from) {
        new (to.raw) Item(std::move(from.item()));
        to.state = 1;
    }
    static void bury(SteadyEntry& e) {
        e.item().~Item();
        e.state = 2;
    }
    static void destroy(SteadyEntry& e) {
        e.item().~Item();
        e.state = 0;
    }
    static void shift(SteadyEntry& to, SteadyEntry& from) {
        transfer(to, from);
        destroy(from);
    }
};

// SteadyCore's tables from the heap, for entries of type E.
template <class E> struct SteadyHeap {
    HeapTables& tables;
    E* make(uint64_t n) { return static_cast<E*>(tables.make(n * sizeof(E))); }
    E* reuse(uint64_t) { return nullptr; }
    void drop(E* t, uint64_t n) { tables.drop(t, n * sizeof(E)); }
};

struct SteadyFirst {
    template <class P> const auto& operator()(const P& p) const { return p.first; }
};
struct SteadySelf {
    template <class K> const K& operator()(const K& k) const { return k; }
};

// A hash map resized a few buckets per change, so no change pays for a whole rehash; a value moves when the map changes.
template <class K, class V, class Hash = std::hash<K>> class SteadyMap {
public:
    SteadyMap() = default;
    SteadyMap(const SteadyMap&) = delete;
    SteadyMap& operator=(const SteadyMap&) = delete;
    ~SteadyMap() { clear(); }

    V* find(const K& k) {
        Entry* e = core_.entry(k);
        return e ? &e->item().second : nullptr;
    }
    const V* find(const K& k) const {
        const Entry* e = core_.entry(k);
        return e ? &e->item().second : nullptr;
    }
    bool contains(const K& k) const { return core_.entry(k) != nullptr; }
    // The value for k, made from args if k is new; true when it was.
    template <class... A> std::pair<V*, bool> try_emplace(const K& k, A&&... a) {
        if (Entry* e = core_.entry(k)) return {&e->item().second, false};
        changed();
        return {&core_.insert(heap(), k, std::forward<A>(a)...).item().second, true};
    }
    V& operator[](const K& k) { return *try_emplace(k).first; }
    bool erase(const K& k) {
        if (!core_.erase(heap(), k)) return false;
        changed();
        return true;
    }
    size_t size() const { return core_.live; }
    bool empty() const { return !core_.live; }
    void clear() { core_.clear(heap()); }
    // Calls f(key, value) for every entry; f must not change the map.
    template <class F> void for_each(F&& f) {
        core_.each([&](Entry& e) { f(static_cast<const K&>(e.item().first), e.item().second); });
    }
    template <class F> void for_each(F&& f) const {
        core_.each([&](const Entry& e) { f(e.item().first, static_cast<const V&>(e.item().second)); });
    }
    // Erases every entry pred(key, value) accepts; returns how many.
    template <class P> size_t erase_if(P&& pred) {
        std::vector<K> doomed;
        for_each([&](const K& k, V& v) {
            if (pred(k, v)) doomed.push_back(k);
        });
        for (const K& k : doomed) erase(k);
        return doomed.size();
    }
    // For a caller with time to spare: moves a resize on by up to `buckets` and gives back a slice; returns the buckets left.
    uint64_t settle(uint64_t buckets) {
        tables_.tick();
        return core_.settle(heap(), buckets);
    }
    // A resize is under way, or a dropped table is still going back.
    bool settling() const { return core_.resizing() || tables_.retiring_bytes(); }
    // Bytes of the tables in use, and of dropped ones still going back.
    size_t bytes() const { return core_.bytes() + tables_.retiring_bytes(); }

private:
    using Entry = SteadyEntry<std::pair<K, V>, K, SteadyFirst, Hash>;
    SteadyHeap<Entry> heap() { return {tables_}; }
    void changed() { tables_.tick(); }
    HeapTables tables_;
    SteadyCore<Entry> core_;
};

// A hash set that grows and shrinks a few buckets per change, so no change pays for a whole rehash.
template <class K, class Hash = std::hash<K>> class SteadySet {
public:
    SteadySet() = default;
    SteadySet(const SteadySet&) = delete;
    SteadySet& operator=(const SteadySet&) = delete;
    ~SteadySet() { clear(); }

    bool contains(const K& k) const { return core_.entry(k) != nullptr; }
    size_t count(const K& k) const { return contains(k); }
    // True when k was not there before.
    bool insert(const K& k) {
        if (core_.entry(k)) return false;
        tables_.tick();
        core_.insert(heap(), k);
        return true;
    }
    bool erase(const K& k) {
        if (!core_.erase(heap(), k)) return false;
        tables_.tick();
        return true;
    }
    size_t size() const { return core_.live; }
    bool empty() const { return !core_.live; }
    void clear() { core_.clear(heap()); }
    // Calls f(key) for every key; f must not change the set.
    template <class F> void for_each(F&& f) const {
        core_.each([&](const Entry& e) { f(e.item()); });
    }
    template <class P> size_t erase_if(P&& pred) {
        std::vector<K> doomed;
        for_each([&](const K& k) {
            if (pred(k)) doomed.push_back(k);
        });
        for (const K& k : doomed) erase(k);
        return doomed.size();
    }
    uint64_t settle(uint64_t buckets) {
        tables_.tick();
        return core_.settle(heap(), buckets);
    }
    bool settling() const { return core_.resizing() || tables_.retiring_bytes(); }
    size_t bytes() const { return core_.bytes() + tables_.retiring_bytes(); }

private:
    using Entry = SteadyEntry<K, K, SteadySelf, Hash>;
    SteadyHeap<Entry> heap() { return {tables_}; }
    HeapTables tables_;
    SteadyCore<Entry> core_;
};

} // namespace dv
