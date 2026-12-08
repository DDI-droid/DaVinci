// Id lookup under ink-like churn. Every candidate maps a permanent id to its element's record; each frame runs every
// workload on every candidate in rotating order, so a noisy machine affects them alike. Prints medians over frames.
//   bench_ids [--n 1000000] [--frames 30] [--reps 3] [--sustain 36000000] [--check]
#include <sys/mman.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#if defined(__x86_64__)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace {

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;

constexpr u64 kCounterMask = (u64(1) << 48) - 1;
constexpr u32 kNone = ~0u;
constexpr u32 kDevices = 4;
constexpr u32 kInkIds = 9;      // ids issued per stroke that survives: the stroke and its chunks
constexpr u32 kStepIds = 10000; // ids created per step
constexpr u32 kChunkLife = 60;  // steps a chunk lives before its stroke finishes

volatile u64 g_sink;

struct Rng {
    u64 s;
    explicit Rng(u64 seed) : s(seed) {}
    u64 next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 2685821657736338717ull;
    }
    u32 below(u32 n) { return u32(((next() >> 32) * u64(n)) >> 32); }
};

struct Timer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    double us() const { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); }
};

// Memory from the OS, zero on first touch, as the arena's large blocks are.
void* os_reserve(size_t n) {
    void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        std::perror("mmap");
        std::abort();
    }
    return p;
}
void os_release(void* p, size_t n) {
    if (p) munmap(p, n);
}
void os_discard(void* p, size_t n) { madvise(p, n, MADV_DONTNEED); }
u64 pages(u64 bytes) { return (bytes + 4095) & ~u64(4095); }

struct Loc {
    u32 table = 0, row = 0;
};
// Today's record tail, parent by id.
struct Link {
    u64 parent = 0;
    u32 idx = 0, kids = 0, nsparse = 0, pad = 0;
};
// The same record tail with slots.
struct SLink {
    u32 parent = 0, idx = 0, kids = 0, nsparse = 0;
};

u64 mix(u64 x) {
    x ^= x >> 32;
    x *= 0xd6e8feb86659fd93ull;
    x ^= x >> 32;
    return x;
}
// Keeps one device's ids next to each other in the table; devices start far apart.
u64 near(u64 x) { return (x & kCounterMask) + (x >> 48) * 0x9E3779B97F4A7C15ull; }
struct Mix {
    static u64 h(u64 x) { return mix(x); }
    static constexpr const char* name = "mix";
};
struct Near {
    static u64 h(u64 x) { return near(x); }
    static constexpr const char* name = "near";
};

// ---- Today's node index: per device, records by counter in segments that never move ----

constexpr int kSegBits = 12, kMaxSegs = 37;
constexpr u64 kRange = u64(1) << kSegBits;
u32 seg_of(u64 c, u64& off) {
    u64 x = c + kRange;
    u32 k = u32(63 - __builtin_clzll(x)) - kSegBits;
    off = x - (u64(1) << (k + kSegBits));
    return k;
}

struct Dense {
    using Ref = u64;
    struct Dir {
        Loc* loc[kMaxSegs] = {};
        Link* link[kMaxSegs] = {};
        u32* live[kMaxSegs] = {};
        u32* pool[kMaxSegs] = {};
        u64 cap = 0, pool_cap = 0, next = 1;
        u32 nsegs = 0, pool_segs = 0;
    };
    Dir dirs[kDevices];
    u64 reserved_ = 0, discarded = 0;

    ~Dense() {
        for (Dir& d : dirs)
            for (u32 k = 0; k < d.nsegs; ++k) {
                u64 n = kRange << k;
                os_release(d.loc[k], n * sizeof(Loc));
                os_release(d.link[k], n * sizeof(Link));
                os_release(d.live[k], pages(n / kRange * 4));
                if (k < d.pool_segs) os_release(d.pool[k], n * 4);
            }
    }
    static std::string name() { return "dense per device (node today)"; }
    Loc* loc(u64 id) {
        Dir& d = dirs[id >> 48];
        u64 c = id & kCounterMask, off;
        if (c >= d.cap) return nullptr;
        u32 k = seg_of(c, off);
        return d.loc[k] + off;
    }
    Link* link(u64 id) {
        Dir& d = dirs[id >> 48];
        u64 c = id & kCounterMask, off;
        if (c >= d.cap) return nullptr;
        u32 k = seg_of(c, off);
        return d.link[k] + off;
    }
    Loc* by_id(u64 id) {
        Loc* l = loc(id);
        return l && l->table ? l : nullptr;
    }
    Loc* by_ref(u64 id) { return loc(id); }
    Link* link_by_ref(u64 id) { return link(id); }
    u64 id_of(u64 r) { return r; }
    u64 ref_of(u64 id) { return by_id(id) ? id : 0; }
    u64 insert(u64 id, Loc l) {
        Dir& d = dirs[id >> 48];
        u64 c = id & kCounterMask, off;
        while (d.cap <= c) {
            u32 k = d.nsegs++;
            u64 n = kRange << k;
            d.loc[k] = static_cast<Loc*>(os_reserve(n * sizeof(Loc)));
            d.link[k] = static_cast<Link*>(os_reserve(n * sizeof(Link)));
            d.live[k] = static_cast<u32*>(os_reserve(pages(n / kRange * 4)));
            reserved_ += n * (sizeof(Loc) + sizeof(Link)) + pages(n / kRange * 4);
            d.cap = ((u64(1) << d.nsegs) - 1) << kSegBits;
        }
        if (c >= d.next) d.next = c + 1;
        u32 k = seg_of(c, off);
        d.loc[k][off] = l;
        d.link[k][off] = {};
        ++d.live[k][off >> kSegBits];
        return id;
    }
    void erase(u64 id) {
        Dir& d = dirs[id >> 48];
        u64 c = id & kCounterMask, off;
        u32 k = seg_of(c, off);
        d.loc[k][off] = {};
        d.link[k][off] = {};
        if (--d.live[k][off >> kSegBits] == 0 && ((c >> kSegBits) + 1) * kRange <= d.next) {
            u64 at = off & ~(kRange - 1);
            os_discard(d.loc[k] + at, kRange * sizeof(Loc));
            os_discard(d.link[k] + at, kRange * sizeof(Link));
            if (k < d.pool_segs) os_discard(d.pool[k] + at, kRange * 4);
            discarded += kRange * (sizeof(Loc) + sizeof(Link) + (k < d.pool_segs ? 4 : 0));
        }
    }
    u32* pool_slot(u64, u64 id, bool create) {
        Dir& d = dirs[id >> 48];
        u64 c = id & kCounterMask, off;
        if (c >= d.pool_cap) {
            if (!create) return nullptr;
            while (d.pool_cap <= c) {
                u32 k = d.pool_segs++;
                d.pool[k] = static_cast<u32*>(os_reserve((kRange << k) * 4));
                reserved_ += (kRange << k) * 4;
                d.pool_cap = ((u64(1) << d.pool_segs) - 1) << kSegBits;
            }
        }
        u32 k = seg_of(c, off);
        return d.pool[k] + off;
    }
    void pool_drop(u64 r, u64 id) { *pool_slot(r, id, false) = 0; }
    // Touched pages: every id ever issued, less the ranges given back.
    u64 resident() const {
        u64 b = 0;
        for (const Dir& d : dirs) b += (d.next - 1) * (sizeof(Loc) + sizeof(Link)) + (d.pool_cap ? (d.next - 1) * 4 : 0);
        return b - std::min(b, discarded);
    }
    u64 reserved() const { return reserved_; }
};

// ---- Today's iPad index: one open-addressing table of whole records, at most half full ----

template <class E> struct IdTable {
    E* tab = nullptr;
    u64 cap = 0, count = 0;
    void free() { os_release(tab, cap * sizeof(E)); }
    E* find(u64 key) const {
        if (!cap) return nullptr;
        for (u64 m = cap - 1, i = mix(key) & m;; i = (i + 1) & m) {
            if (tab[i].key == key) return tab + i;
            if (!tab[i].key) return nullptr;
        }
    }
    E* insert(u64 key) {
        if ((count + 1) * 2 > cap) rehash(cap ? cap * 2 : 64);
        u64 m = cap - 1, i = mix(key) & m;
        while (tab[i].key) i = (i + 1) & m;
        tab[i] = E{};
        tab[i].key = key;
        ++count;
        return tab + i;
    }
    void erase(E* e) {
        u64 m = cap - 1, i = u64(e - tab), j = i;
        for (;;) {
            j = (j + 1) & m;
            if (!tab[j].key) break;
            u64 k = mix(tab[j].key) & m;
            bool stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
            if (stays) continue;
            tab[i] = tab[j];
            i = j;
        }
        tab[i].key = 0;
        --count;
        if (cap > 64 && count * 8 < cap) rehash(cap / 2);
    }
    void rehash(u64 ncap) {
        E* old = tab;
        u64 ocap = cap;
        tab = static_cast<E*>(os_reserve(ncap * sizeof(E)));
        cap = ncap;
        u64 m = ncap - 1;
        for (u64 i = 0; i < ocap; ++i) {
            if (!old[i].key) continue;
            u64 k = mix(old[i].key) & m;
            while (tab[k].key) k = (k + 1) & m;
            tab[k] = old[i];
        }
        os_release(old, ocap * sizeof(E));
    }
};

struct RecEntry {
    u64 key = 0;
    Loc loc;
    Link link;
};
struct SlotEntry {
    u64 key = 0;
    u32 slot = 0, pad = 0;
};

struct Hashed {
    using Ref = u64;
    IdTable<RecEntry> rec;
    IdTable<SlotEntry> pool;
    ~Hashed() {
        rec.free();
        pool.free();
    }
    static std::string name() { return "hash of records (iPad today)"; }
    Loc* by_id(u64 id) {
        RecEntry* e = rec.find(id);
        return e ? &e->loc : nullptr;
    }
    Loc* by_ref(u64 id) { return by_id(id); }
    Link* link_by_ref(u64 id) { return &rec.find(id)->link; }
    u64 id_of(u64 r) { return r; }
    u64 ref_of(u64 id) { return rec.find(id) ? id : 0; }
    u64 insert(u64 id, Loc l) {
        rec.insert(id)->loc = l;
        return id;
    }
    void erase(u64 id) { rec.erase(rec.find(id)); }
    u32* pool_slot(u64, u64 id, bool create) {
        SlotEntry* e = pool.find(id);
        if (!e && create) e = pool.insert(id);
        return e ? &e->slot : nullptr;
    }
    void pool_drop(u64, u64 id) { pool.erase(pool.find(id)); }
    u64 resident() const { return rec.cap * sizeof(RecEntry) + pool.cap * sizeof(SlotEntry); }
    u64 reserved() const { return resident(); }
};

// ---- Id-to-slot maps: 16-byte entries ----

struct KV {
    u64 key;
    u32 slot, dist;
};

// Linear probing, backward-shift deletion, at most half full.
template <class H> struct Linear {
    static std::string name() { return std::string("linear/") + H::name; }
    KV* tab = nullptr;
    u64 cap = 0, count = 0;
    void init(u64 c) {
        cap = c;
        tab = static_cast<KV*>(os_reserve(cap * sizeof(KV)));
    }
    void free() { os_release(tab, cap * sizeof(KV)); }
    u64 bytes() const { return cap * sizeof(KV); }
    bool full() const { return (count + 1) * 2 > cap; }
    u32* find(u64 key) const {
        if (!cap) return nullptr;
        for (u64 m = cap - 1, i = H::h(key) & m;; i = (i + 1) & m) {
            if (tab[i].key == key) return &tab[i].slot;
            if (!tab[i].key) return nullptr;
        }
    }
    void raw_insert(u64 key, u32 slot) {
        u64 m = cap - 1, i = H::h(key) & m;
        while (tab[i].key) i = (i + 1) & m;
        tab[i] = {key, slot, 0};
        ++count;
    }
    void insert(u64 key, u32 slot) {
        if (!cap) init(64);
        else if (full()) grow(cap * 2);
        raw_insert(key, slot);
    }
    bool erase(u64 key) {
        if (!cap) return false;
        u64 m = cap - 1, i = H::h(key) & m;
        while (tab[i].key != key) {
            if (!tab[i].key) return false;
            i = (i + 1) & m;
        }
        for (u64 j = i;;) {
            j = (j + 1) & m;
            if (!tab[j].key) break;
            u64 k = H::h(tab[j].key) & m;
            bool stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
            if (stays) continue;
            tab[i] = tab[j];
            i = j;
        }
        tab[i].key = 0;
        --count;
        return true;
    }
    template <class F> void bucket(u64 i, F&& f) const {
        if (tab[i].key) f(tab[i].key, tab[i].slot);
    }
    void grow(u64 ncap) {
        Linear n;
        n.init(ncap);
        for (u64 i = 0; i < cap; ++i)
            if (tab[i].key) n.raw_insert(tab[i].key, tab[i].slot);
        free();
        *this = n;
    }
};

// Robin Hood: entries closer to home give way; lookups stop once they are further than the entry they meet.
template <class H> struct Robin {
    static std::string name() { return std::string("robin hood/") + H::name; }
    KV* tab = nullptr;
    u64 cap = 0, count = 0;
    void init(u64 c) {
        cap = c;
        tab = static_cast<KV*>(os_reserve(cap * sizeof(KV)));
    }
    void free() { os_release(tab, cap * sizeof(KV)); }
    u64 bytes() const { return cap * sizeof(KV); }
    bool full() const { return (count + 1) * 16 > cap * 13; }
    u32* find(u64 key) const {
        if (!cap) return nullptr;
        u64 m = cap - 1, i = H::h(key) & m;
        for (u32 d = 1;; ++d, i = (i + 1) & m) {
            const KV& e = tab[i];
            if (e.key == key) return const_cast<u32*>(&e.slot);
            if (!e.key || e.dist < d) return nullptr;
        }
    }
    void raw_insert(u64 key, u32 slot) {
        u64 m = cap - 1, i = H::h(key) & m;
        KV cur{key, slot, 1};
        for (;; i = (i + 1) & m, ++cur.dist) {
            if (!tab[i].key) {
                tab[i] = cur;
                break;
            }
            if (tab[i].dist < cur.dist) std::swap(tab[i], cur);
        }
        ++count;
    }
    void insert(u64 key, u32 slot) {
        if (!cap) init(64);
        else if (full()) grow(cap * 2);
        raw_insert(key, slot);
    }
    bool erase(u64 key) {
        if (!cap) return false;
        u64 m = cap - 1, i = H::h(key) & m;
        for (u32 d = 1;; ++d, i = (i + 1) & m) {
            if (tab[i].key == key) break;
            if (!tab[i].key || tab[i].dist < d) return false;
        }
        for (u64 j = (i + 1) & m; tab[j].key && tab[j].dist > 1; i = j, j = (j + 1) & m) {
            tab[i] = tab[j];
            --tab[i].dist;
        }
        tab[i].key = 0;
        --count;
        return true;
    }
    template <class F> void bucket(u64 i, F&& f) const {
        if (tab[i].key) f(tab[i].key, tab[i].slot);
    }
    void grow(u64 ncap) {
        Robin n;
        n.init(ncap);
        for (u64 i = 0; i < cap; ++i)
            if (tab[i].key) n.raw_insert(tab[i].key, tab[i].slot);
        free();
        *this = n;
    }
};

// Swiss-table style: a control byte per entry, 16 compared at once; aligned groups probed triangularly.
struct Group {
#if defined(__x86_64__)
    static constexpr int kShift = 0;
    __m128i v;
    explicit Group(const u8* p) : v(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p))) {}
    u64 match(u8 b) const { return u32(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8(char(b))))); }
    u64 empty() const { return match(0x80); }
    u64 free() const { return u32(_mm_movemask_epi8(v)); }
#elif defined(__aarch64__)
    static constexpr int kShift = 2;
    uint8x16_t v;
    explicit Group(const u8* p) : v(vld1q_u8(p)) {}
    static u64 narrow(uint8x16_t m) {
        return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0) & 0x8888888888888888ull;
    }
    u64 match(u8 b) const { return narrow(vceqq_u8(v, vdupq_n_u8(b))); }
    u64 empty() const { return match(0x80); }
    u64 free() const { return narrow(vtstq_u8(v, vdupq_n_u8(0x80))); }
#else
    static constexpr int kShift = 0;
    u8 c[16];
    explicit Group(const u8* p) { std::memcpy(c, p, 16); }
    u64 match(u8 b) const {
        u64 m = 0;
        for (int i = 0; i < 16; ++i) m |= u64(c[i] == b) << i;
        return m;
    }
    u64 empty() const { return match(0x80); }
    u64 free() const {
        u64 m = 0;
        for (int i = 0; i < 16; ++i) m |= u64(c[i] >> 7) << i;
        return m;
    }
#endif
    static u32 first(u64 m) { return u32(__builtin_ctzll(m)) >> kShift; }
};

struct Swiss {
    static std::string name() { return "swiss/mix"; }
    static constexpr u8 kEmpty = 0x80, kDeleted = 0xFE;
    u8* ctrl = nullptr;
    KV* ent = nullptr;
    u64 cap = 0, count = 0, left = 0;
    void init(u64 c) {
        cap = c;
        ctrl = static_cast<u8*>(os_reserve(cap));
        std::memset(ctrl, kEmpty, cap);
        ent = static_cast<KV*>(os_reserve(cap * sizeof(KV)));
        left = cap * 7 / 8;
    }
    void free() {
        os_release(ctrl, cap);
        os_release(ent, cap * sizeof(KV));
    }
    u64 bytes() const { return cap * (1 + sizeof(KV)); }
    bool full() const { return left == 0; }
    u64 locate(u64 key) const {
        u64 h = mix(key), gm = cap / 16 - 1;
        u8 h2 = u8(h & 0x7F);
        for (u64 g = (h >> 7) & gm, step = 0;; g = (g + ++step) & gm) {
            Group grp(ctrl + g * 16);
            for (u64 m = grp.match(h2); m; m &= m - 1) {
                u64 i = g * 16 + Group::first(m);
                if (ent[i].key == key) return i;
            }
            if (grp.empty()) return ~u64(0);
        }
    }
    u32* find(u64 key) const {
        if (!cap) return nullptr;
        u64 i = locate(key);
        return i == ~u64(0) ? nullptr : &ent[i].slot;
    }
    void raw_insert(u64 key, u32 slot) {
        u64 h = mix(key), gm = cap / 16 - 1;
        for (u64 g = (h >> 7) & gm, step = 0;; g = (g + ++step) & gm) {
            u64 f = Group(ctrl + g * 16).free();
            if (!f) continue;
            u64 i = g * 16 + Group::first(f);
            if (ctrl[i] == kEmpty) --left;
            ctrl[i] = u8(h & 0x7F);
            ent[i] = {key, slot, 0};
            ++count;
            return;
        }
    }
    void insert(u64 key, u32 slot) {
        if (!cap) init(64);
        else if (full()) grow(count * 16 < cap * 7 ? cap : cap * 2);
        raw_insert(key, slot);
    }
    // A group that still has an empty entry never overflowed, so no probe passes it and the entry can be empty again.
    bool erase(u64 key) {
        if (!cap) return false;
        u64 i = locate(key);
        if (i == ~u64(0)) return false;
        bool never_full = Group(ctrl + (i & ~u64(15))).empty() != 0;
        ctrl[i] = never_full ? kEmpty : kDeleted;
        if (never_full) ++left;
        --count;
        return true;
    }
    template <class F> void bucket(u64 i, F&& f) const {
        if (!(ctrl[i] & 0x80)) f(ent[i].key, ent[i].slot);
    }
    void grow(u64 ncap) {
        Swiss n;
        n.init(ncap);
        for (u64 i = 0; i < cap; ++i)
            if (!(ctrl[i] & 0x80)) n.raw_insert(ent[i].key, ent[i].slot);
        free();
        *this = n;
    }
};

// Grows without a pause: the new table fills while the old one is still read, a few old buckets moved per change.
template <class M> struct Incremental {
    static std::string name() { return M::name() + " incremental"; }
    static constexpr u32 kDead = kNone - 1;
    static constexpr u64 kMove = 8;
    M cur, old;
    u64 cursor = 0;
    bool moving = false;
    void free() {
        cur.free();
        if (moving) old.free();
    }
    u64 bytes() const { return cur.bytes() + (moving ? old.bytes() : 0); }
    u32* find(u64 key) const {
        if (u32* s = cur.find(key)) return s;
        if (moving)
            if (u32* s = old.find(key); s && *s != kDead) return s;
        return nullptr;
    }
    void insert(u64 key, u32 slot) {
        if (!cur.cap) cur.init(64);
        else if (!moving && cur.full()) {
            old = cur;
            cur = M{};
            cur.init(old.count * 16 < old.cap * 7 ? old.cap : old.cap * 2);
            moving = true;
            cursor = 0;
        }
        cur.raw_insert(key, slot);
        advance();
    }
    bool erase(u64 key) {
        bool hit = cur.erase(key);
        if (moving)
            if (u32* s = old.find(key); s && *s != kDead) {
                *s = kDead;
                hit = true;
            }
        advance();
        return hit;
    }
    void advance() {
        if (!moving) return;
        for (u64 end = std::min(cursor + kMove, old.cap); cursor < end; ++cursor)
            old.bucket(cursor, [&](u64 k, u32 s) {
                if (s != kDead) cur.raw_insert(k, s);
            });
        if (cursor == old.cap) {
            old.free();
            old = M{};
            moving = false;
        }
    }
};

// ---- Records by local slot: recycled, bounded by the live count ----

// Fixed 4096-slot pages that never move, found through a directory (Flat: one reserved range, no directory hop).
template <bool Flat> struct SlotStore {
    static constexpr u32 kBits = 12, kPage = 1u << kBits;
    static constexpr u64 kMaxSlots = u64(1) << 26;
    struct Page {
        u64 id[kPage];
        Loc loc[kPage];
        SLink link[kPage];
        u32 pool[kPage];
    };
    std::vector<Page*> dir;
    u64* ids = nullptr;
    Loc* locs = nullptr;
    SLink* links = nullptr;
    u32* pools = nullptr;
    std::vector<u32> free_slots;
    u32 next = 0;
    SlotStore() {
        if constexpr (Flat) {
            ids = static_cast<u64*>(os_reserve(kMaxSlots * 8));
            locs = static_cast<Loc*>(os_reserve(kMaxSlots * sizeof(Loc)));
            links = static_cast<SLink*>(os_reserve(kMaxSlots * sizeof(SLink)));
            pools = static_cast<u32*>(os_reserve(kMaxSlots * 4));
        }
    }
    ~SlotStore() {
        if constexpr (Flat) {
            os_release(ids, kMaxSlots * 8);
            os_release(locs, kMaxSlots * sizeof(Loc));
            os_release(links, kMaxSlots * sizeof(SLink));
            os_release(pools, kMaxSlots * 4);
        }
        for (Page* p : dir) os_release(p, sizeof(Page));
    }
    u64& id(u32 s) {
        if constexpr (Flat) return ids[s];
        else return dir[s >> kBits]->id[s & (kPage - 1)];
    }
    Loc& loc(u32 s) {
        if constexpr (Flat) return locs[s];
        else return dir[s >> kBits]->loc[s & (kPage - 1)];
    }
    SLink& link(u32 s) {
        if constexpr (Flat) return links[s];
        else return dir[s >> kBits]->link[s & (kPage - 1)];
    }
    u32& pool(u32 s) {
        if constexpr (Flat) return pools[s];
        else return dir[s >> kBits]->pool[s & (kPage - 1)];
    }
    u32 alloc() {
        if (!free_slots.empty()) {
            u32 s = free_slots.back();
            free_slots.pop_back();
            return s;
        }
        if (!Flat && (next & (kPage - 1)) == 0) dir.push_back(static_cast<Page*>(os_reserve(sizeof(Page))));
        return next++;
    }
    void release(u32 s) { free_slots.push_back(s); }
    u64 bytes() const {
        u64 per = 8 + sizeof(Loc) + sizeof(SLink) + 4;
        return (Flat ? pages(u64(next) * per) : dir.size() * sizeof(Page)) + free_slots.capacity() * 4 + dir.capacity() * 8;
    }
    u64 reserved() const { return Flat ? kMaxSlots * (8 + sizeof(Loc) + sizeof(SLink) + 4) : bytes(); }
};

template <class Map, bool Flat = false> struct Slots {
    using Ref = u32;
    Map map;
    SlotStore<Flat> st;
    ~Slots() { map.free(); }
    static std::string name() { return "slots + " + Map::name() + (Flat ? ", flat records" : ""); }
    Loc* by_id(u64 id) {
        u32* s = map.find(id);
        return s ? &st.loc(*s) : nullptr;
    }
    Loc* by_ref(u32 r) { return &st.loc(r); }
    SLink* link_by_ref(u32 r) { return &st.link(r); }
    u64 id_of(u32 r) { return st.id(r); }
    // A handle's slot is trusted only when that slot still holds the same permanent id; ids are never reused.
    Loc* by_hint(u64 id, u32 r) { return st.id(r) == id ? &st.loc(r) : by_id(id); }
    u32 ref_of(u64 id) {
        u32* s = map.find(id);
        return s ? *s : kNone;
    }
    u32 insert(u64 id, Loc l) {
        u32 s = st.alloc();
        st.id(s) = id;
        st.loc(s) = l;
        st.link(s) = {};
        st.pool(s) = 0;
        map.insert(id, s);
        return s;
    }
    void erase(u32 s) {
        map.erase(st.id(s));
        st.id(s) = 0;
        st.loc(s) = {};
        st.release(s);
    }
    u32* pool_slot(u32 r, u64, bool) { return &st.pool(r); }
    void pool_drop(u32 r, u64) { st.pool(r) = 0; }
    u64 resident() const { return map.bytes() + st.bytes(); }
    u64 reserved() const { return map.bytes() + st.reserved(); }
};

template <class C> constexpr bool kHasHint = requires(C c) { c.by_hint(u64(0), u32(0)); };

// ---- The board every candidate holds ----

struct Xf {
    float x, y, c, s;
};
Xf compose(const Xf& p, const Xf& l) { return {p.x + p.c * l.x - p.s * l.y, p.y + p.s * l.x + p.c * l.y, p.c * l.c - p.s * l.s, p.s * l.c + p.c * l.s}; }

struct IdGen {
    u64 next[kDevices] = {1, 1, 1, 1};
    u64 make(u32 d) { return (u64(d) << 48) | next[d]++; }
};

struct Board {
    u32 n = 0;
    bool ink = true;
    std::vector<u64> surv;        // survivors in creation order; row = index
    std::vector<Xf> local, world; // the survivors' table columns
    std::vector<u32> cold, warm, pick, unpick, dirty, views;
    std::vector<u32> roots, kid_off, kids; // a forest over survivor indices; list i belongs to node i
    std::vector<u32> list_of;              // survivor index -> kid list, 0 = none
};

constexpr u32 kTree = 100000, kTreeDepth = 10, kView = 3000;

void make_board(Board& b, u32 n, bool ink) {
    b.n = n;
    b.ink = ink;
    b.surv.assign(n, 0);
    b.local.resize(n);
    b.world.resize(n);
    Rng r(42);
    for (Xf& x : b.local) {
        float a = float(r.below(6283)) / 1000.f;
        x = {float(r.below(1000)), float(r.below(1000)), std::cos(a), std::sin(a)};
    }
    for (u32 i = 0; i < 100000; ++i) b.cold.push_back(r.below(n));
    std::vector<u32> hot(2000);
    for (u32& h : hot) h = r.below(n);
    for (u32 i = 0; i < 100000; ++i) b.warm.push_back(hot[i % hot.size()]);
    for (u32 i = 0; i < 10000; ++i) b.pick.push_back(r.below(n));
    std::sort(b.pick.begin(), b.pick.end());
    b.pick.erase(std::unique(b.pick.begin(), b.pick.end()), b.pick.end());
    b.unpick = b.pick;
    for (size_t i = b.unpick.size(); i > 1; --i) std::swap(b.unpick[i - 1], b.unpick[r.below(u32(i))]);
    for (u32 i = 0; i < 10000; ++i) b.dirty.push_back(r.below(n));
    std::sort(b.dirty.begin(), b.dirty.end());
    b.dirty.erase(std::unique(b.dirty.begin(), b.dirty.end()), b.dirty.end());
    for (u32 i = 0; i < 64; ++i) b.views.push_back(r.below(n - kView));
    // Forest: 1000 trees of 100, ten levels deep, members anywhere on the board.
    u32 tree = std::min(kTree, n / 2);
    std::vector<u32> members;
    std::vector<u8> used(n, 0);
    while (members.size() < tree) {
        u32 m = r.below(n);
        if (!used[m]) used[m] = 1, members.push_back(m);
    }
    const u32 level_size[kTreeDepth] = {1, 2, 4, 8, 16, 16, 16, 16, 10, 11};
    std::vector<std::vector<u32>> kids_of(n);
    for (u32 at = 0; at + 100 <= members.size();) {
        std::vector<u32> prev;
        for (u32 lv = 0; lv < kTreeDepth; ++lv) {
            std::vector<u32> cur(members.begin() + at, members.begin() + at + level_size[lv]);
            at += level_size[lv];
            if (lv == 0) b.roots.push_back(cur[0]);
            else
                for (u32 c : cur) kids_of[prev[r.below(u32(prev.size()))]].push_back(c);
            prev = cur;
        }
    }
    b.list_of.assign(n, 0);
    b.kid_off = {0, 0};
    for (u32 m : members)
        if (!kids_of[m].empty()) {
            b.list_of[m] = u32(b.kid_off.size() - 1);
            b.kids.insert(b.kids.end(), kids_of[m].begin(), kids_of[m].end());
            b.kid_off.push_back(u32(b.kids.size()));
        }
}

enum Work { kCold, kWarm, kHintCold, kViewport, kTreeWalk, kAttach, kCollect, kChurn, kWorkCount };
const char* kWorkName[kWorkCount] = {"read 100k by id, cold", "read 100k by id, warm", "read 100k by handle hint", "viewport 64 x 3000",
                                     "transforms, 10-deep tree", "attach+detach 10k sparse", "collect 10k changes", "create+delete 10k"};
const u32 kWorkOps[kWorkCount] = {100000, 100000, 100000, 64 * kView, kTree, 0, 0, 2 * kStepIds};

struct Runner {
    virtual ~Runner() = default;
    virtual std::string name() const = 0;
    virtual bool hint() const = 0;
    // False when the budget ran out first: the candidate is too slow to measure further.
    virtual bool build(Board& b, std::vector<double>& steps, double budget_s) = 0;
    virtual double run(Work w, Board& b) = 0;
    virtual u64 sustain(u64 ids, double budget_s) = 0;
    virtual u64 resident() const = 0;
    virtual u64 reserved() const = 0;
    virtual u64 live() const = 0;
    virtual std::string check(Board& b) = 0;
};

template <class C> struct RunnerT final : Runner {
    using Ref = typename C::Ref;
    std::unique_ptr<C> c = std::make_unique<C>();
    std::vector<Ref> ref, kidref, rows, pool_owner, roots;
    std::vector<u64> last; // ids created by the previous churn step
    std::vector<u32> pool_data;
    IdGen gen;
    u64 nlive = 0;
    u64 out_bytes = 0;

    std::string name() const override { return C::name(); }
    bool hint() const override { return kHasHint<C>; }
    u64 resident() const override { return c->resident(); }
    u64 reserved() const override { return c->reserved(); }
    u64 live() const override { return nlive; }

    Ref add(u64 id, u32 table, u32 row) {
        ++nlive;
        return c->insert(id, {table, row});
    }
    // Deleting from the churn table: the last row moves into the hole, so its record is updated.
    void drop(u64 id) {
        Ref r = c->ref_of(id);
        u32 row = c->by_ref(r)->row;
        Ref moved = rows.back();
        rows[row] = moved;
        c->by_ref(moved)->row = row;
        rows.pop_back();
        c->erase(r);
        --nlive;
    }

    bool build(Board& b, std::vector<double>& steps, double budget_s) override {
        Timer total;
        ref.assign(b.n, Ref{});
        std::vector<std::vector<u64>> pending(kChunkLife + 1);
        u32 made = 0;
        size_t waiting = 0;
        for (u32 step = 0; made < b.n || waiting; ++step) {
            Timer t;
            auto& mine = pending[step % (kChunkLife + 1)];
            for (u32 j = 0; j < (b.ink ? kStepIds / kInkIds : kStepIds) && made < b.n; ++j, ++made) {
                u32 d = (made / 50) % kDevices;
                u64 id = gen.make(d);
                if (!b.surv[made]) b.surv[made] = id;
                ref[made] = add(id, 1, made);
                for (u32 k = 1; b.ink && k < kInkIds; ++k) {
                    u64 cid = gen.make(d);
                    rows.push_back(add(cid, 2, u32(rows.size())));
                    mine.push_back(cid);
                    ++waiting;
                }
            }
            if (step >= kChunkLife) {
                auto& due = pending[(step - kChunkLife) % (kChunkLife + 1)];
                for (u64 id : due) drop(id);
                waiting -= due.size();
                due.clear();
            }
            steps.push_back(t.us());
            if (total.us() > budget_s * 1e6) return false;
        }
        roots.clear();
        for (u32 m : b.roots) roots.push_back(ref[m]);
        kidref.resize(b.kids.size());
        for (size_t j = 0; j < b.kids.size(); ++j) kidref[j] = ref[b.kids[j]];
        for (u32 m = 0; m < b.n; ++m)
            if (b.list_of[m]) c->link_by_ref(ref[m])->kids = b.list_of[m];
        return true;
    }

    double run(Work w, Board& b) override {
        Timer t;
        switch (w) {
        case kCold:
        case kWarm: {
            const std::vector<u32>& set = w == kCold ? b.cold : b.warm;
            float s = 0;
            for (u32 i : set) s += b.local[c->by_id(b.surv[i])->row].x;
            g_sink = u64(s);
            break;
        }
        case kHintCold: {
            if constexpr (kHasHint<C>) {
                float s = 0;
                for (u32 i : b.cold) s += b.local[c->by_hint(b.surv[i], ref[i])->row].x;
                g_sink = u64(s);
            }
            break;
        }
        case kViewport: {
            float s = 0;
            for (u32 v : b.views)
                for (u32 i = v; i < v + kView; ++i) s += b.local[c->by_id(b.surv[i])->row].x;
            g_sink = u64(s);
            break;
        }
        case kTreeWalk: {
            struct Fr {
                Ref r;
                Xf w;
            };
            std::vector<Fr> stack;
            stack.reserve(256);
            u64 visited = 0;
            for (Ref root : roots) {
                u32 row = c->by_ref(root)->row;
                b.world[row] = b.local[row];
                stack.push_back({root, b.local[row]});
                while (!stack.empty()) {
                    Fr f = stack.back();
                    stack.pop_back();
                    ++visited;
                    u32 li = c->link_by_ref(f.r)->kids;
                    for (u32 j = b.kid_off[li]; j < b.kid_off[li + 1]; ++j) {
                        Ref k = kidref[j];
                        u32 kr = c->by_ref(k)->row;
                        Xf kw = compose(f.w, b.local[kr]);
                        b.world[kr] = kw;
                        stack.push_back({k, kw});
                    }
                }
            }
            g_sink = visited;
            break;
        }
        case kAttach: {
            for (u32 i : b.pick) {
                u64 id = b.surv[i];
                Ref r = c->ref_of(id);
                *c->pool_slot(r, id, true) = u32(pool_owner.size()) + 1;
                pool_owner.push_back(r);
                pool_data.push_back(i);
            }
            for (u32 i : b.unpick) {
                u64 id = b.surv[i];
                Ref r = c->ref_of(id);
                u32 m = *c->pool_slot(r, id, false) - 1;
                Ref moved = pool_owner.back();
                pool_owner[m] = moved;
                pool_data[m] = pool_data.back();
                *c->pool_slot(moved, c->id_of(moved), false) = m + 1;
                pool_owner.pop_back();
                pool_data.pop_back();
                c->pool_drop(r, id);
            }
            break;
        }
        case kCollect: {
            std::vector<std::byte> out;
            out.reserve(b.dirty.size() * (8 + sizeof(Xf)));
            for (u32 row : b.dirty) {
                u64 id = c->id_of(ref[row]);
                size_t at = out.size();
                out.resize(at + 8 + sizeof(Xf));
                std::memcpy(out.data() + at, &id, 8);
                std::memcpy(out.data() + at + 8, &b.local[row], sizeof(Xf));
            }
            out_bytes = out.size();
            break;
        }
        case kChurn: churn_step(); break;
        default: break;
        }
        return t.us();
    }

    // One step of churn: a step's worth of new ids, and the previous step's deleted.
    void churn_step() {
        std::vector<u64> made;
        made.reserve(kStepIds);
        for (u32 j = 0; j < kStepIds; ++j) {
            u64 id = gen.make((j / (50 * kInkIds)) % kDevices);
            rows.push_back(add(id, 2, u32(rows.size())));
            made.push_back(id);
        }
        for (u64 id : last) drop(id);
        last.swap(made);
    }

    u64 sustain(u64 ids, double budget_s) override {
        Timer t;
        u64 done = 0;
        for (; done < ids && t.us() < budget_s * 1e6; done += kStepIds) churn_step();
        return done;
    }

    std::string check(Board& b) override {
        for (u32 i = 0; i < b.n; ++i) {
            Loc* l = c->by_id(b.surv[i]);
            if (!l || l->row != i || l->table != 1) return "survivor " + std::to_string(i) + " not found at its row";
            if (c->id_of(ref[i]) != b.surv[i]) return "ref does not map back to its id";
            if constexpr (kHasHint<C>)
                if (c->by_hint(b.surv[i], ref[i]) != l) return "hint path disagrees";
        }
        for (u32 r = 0; r < rows.size(); ++r)
            if (c->by_ref(rows[r])->row != r || c->by_ref(rows[r])->table != 2) return "churn row " + std::to_string(r) + " misplaced";
        std::vector<u64> alive(b.surv);
        for (Ref rr : rows) alive.push_back(c->id_of(rr));
        std::sort(alive.begin(), alive.end());
        if (alive.size() != nlive) return "live count drifted";
        for (u32 d = 0; d < kDevices; ++d)
            for (u64 k = 1; k < gen.next[d]; ++k) {
                u64 id = (u64(d) << 48) | k;
                if (!std::binary_search(alive.begin(), alive.end(), id) && c->by_id(id)) return "deleted id still found";
            }
        u64 visited = (run(kTreeWalk, b), g_sink);
        u64 expect_nodes = 0;
        for (u32 i = 0; i < b.roots.size(); ++i) expect_nodes += 100;
        if (visited != expect_nodes) return "tree walk visited " + std::to_string(visited) + " of " + std::to_string(expect_nodes);
        run(kAttach, b);
        if (!pool_owner.empty()) return "pool not empty after detach";
        for (u32 i : b.pick)
            if (u32* p = c->pool_slot(ref[i], b.surv[i], false); p && *p) return "pool index left behind";
        run(kCollect, b);
        if (out_bytes != b.dirty.size() * (8 + sizeof(Xf))) return "collect wrote the wrong size";
        return {};
    }
};

using Factory = std::function<std::unique_ptr<Runner>()>;
template <class C> Factory make() {
    return [] { return std::unique_ptr<Runner>(new RunnerT<C>()); };
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size())))];
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    Timer clock;
    auto progress = [&](const char* what) { std::fprintf(stderr, "[%6.0f s] %s\n", clock.us() / 1e6, what); };
    constexpr double kBuildBudget = 90, kSustainBudget = 120;
    u32 n = 1000000, frames = 30, reps = 3;
    u64 sustain = 36000000;
    bool check = false, all = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto val = [&] { return std::strtoull(argv[++i], nullptr, 10); };
        if (a == "--n") n = u32(val());
        else if (a == "--frames") frames = u32(val());
        else if (a == "--reps") reps = u32(val());
        else if (a == "--sustain") sustain = val();
        else if (a == "--check") check = true;
        else if (a == "--all") all = true;
    }
    std::vector<Factory> cands = {
        make<Dense>(),
        make<Hashed>(),
        make<Slots<Linear<Mix>>>(),
        make<Slots<Robin<Mix>>>(),
        make<Slots<Swiss>>(),
        make<Slots<Incremental<Linear<Mix>>>>(),
        make<Slots<Incremental<Robin<Mix>>>>(),
        make<Slots<Incremental<Swiss>>>(),
        make<Slots<Robin<Mix>, true>>(),
    };
    // Locality hashes go quadratic once a device's counters wrap the table (measured 2026-12-08); only with --all.
    if (all || check) {
        cands.push_back(make<Slots<Linear<Near>>>());
        cands.push_back(make<Slots<Robin<Near>>>());
    }

    for (bool ink : {true, false}) {
        Board b;
        make_board(b, n, ink);
        std::printf("\n== %s: %u live elements%s ==\n", ink ? "ink churn" : "no churn", n,
                    ink ? ", 9 ids issued per survivor, chunks deleted 60 steps after creation" : ", every id alive");
        std::vector<std::unique_ptr<Runner>> rs;
        for (auto& f : cands) rs.push_back(f());

        if (check) {
            for (auto& r : rs) {
                std::vector<double> steps;
                r->build(b, steps, 1e9);
                std::string err = r->check(b);
                for (int k = 0; k < 3; ++k) r->run(kChurn, b);
                if (err.empty()) err = r->check(b);
                std::printf("%-44s %s\n", r->name().c_str(), err.empty() ? "ok" : err.c_str());
                if (!err.empty()) return 1;
            }
            continue;
        }

        // Growth: the worst single step while the board fills, fresh instances, several repetitions.
        std::vector<char> on(cands.size(), 1);
        std::printf("%-44s %14s %14s %12s\n", "growth from empty (ms)", "worst step", "p99 step", "median step");
        for (size_t ci = 0; ci < cands.size(); ++ci) {
            std::vector<double> worst, p99, mid;
            for (u32 k = 0; k < reps && on[ci]; ++k) {
                auto r = cands[ci]();
                std::vector<double> steps;
                on[ci] = r->build(b, steps, kBuildBudget);
                worst.push_back(*std::max_element(steps.begin(), steps.end()) / 1000);
                p99.push_back(pct(steps, 0.99) / 1000);
                mid.push_back(median(steps) / 1000);
            }
            if (on[ci]) std::printf("%-44s %14.2f %14.2f %12.3f\n", rs[ci]->name().c_str(), median(worst), median(p99), median(mid));
            else
                std::printf("%-44s stopped: filling the board took over %.0f s (worst step so far %.0f ms)\n", rs[ci]->name().c_str(),
                            kBuildBudget, worst.back());
            progress(rs[ci]->name().c_str());
        }

        for (size_t ci = 0; ci < rs.size(); ++ci) {
            std::vector<double> steps;
            if (on[ci]) on[ci] = rs[ci]->build(b, steps, kBuildBudget);
        }
        progress("built");
        std::vector<std::vector<std::vector<double>>> t(rs.size(), std::vector<std::vector<double>>(kWorkCount));
        for (u32 f = 0; f < frames + 2; ++f)
            for (int w = 0; w < kWorkCount; ++w)
                for (size_t k = 0; k < rs.size(); ++k) {
                    size_t ci = (k + f + size_t(w)) % rs.size();
                    if (!on[ci] || (w == kHintCold && !rs[ci]->hint())) continue;
                    double us = rs[ci]->run(Work(w), b);
                    if (f >= 2) t[ci][size_t(w)].push_back(us);
                }

        progress("frames");
        std::printf("\n%-44s", "p50 ns per op");
        for (int w = 0; w < kWorkCount; ++w) std::printf(" | %s", kWorkName[w]);
        std::printf("\n");
        for (size_t ci = 0; ci < rs.size(); ++ci) {
            if (!on[ci]) continue;
            std::printf("%-44s", rs[ci]->name().c_str());
            for (int w = 0; w < kWorkCount; ++w) {
                double us = median(t[ci][size_t(w)]);
                u32 ops = kWorkOps[w] ? kWorkOps[w] : u32(w == kAttach ? 2 * b.pick.size() : b.dirty.size());
                if (us == 0) std::printf(" | %8s", "-");
                else std::printf(" | %8.1f", us * 1000 / ops);
            }
            std::printf("\n");
        }

        std::printf("\n%-44s %16s %14s %20s %20s %14s\n", "memory", "B/live resident", "MB reserved", "after churn B/live", "after churn MB rsv.",
                    "churn ids");
        for (size_t ci = 0; ci < rs.size(); ++ci) {
            if (!on[ci]) continue;
            double res = double(rs[ci]->resident()) / double(rs[ci]->live()), rsv = double(rs[ci]->reserved()) / 1e6;
            u64 done = rs[ci]->sustain(sustain, kSustainBudget);
            std::printf("%-44s %16.1f %14.1f %20.1f %20.1f %14llu\n", rs[ci]->name().c_str(), res, rsv,
                        double(rs[ci]->resident()) / double(rs[ci]->live()), double(rs[ci]->reserved()) / 1e6, (unsigned long long)done);
            progress(rs[ci]->name().c_str());
        }
        std::printf("(sustained churn: up to %llu more ids created and deleted, %u per step, %.0f s at most per candidate)\n",
                    (unsigned long long)sustain, kStepIds, kSustainBudget);
        rs.clear();
        progress("mode done");
    }
    return 0;
}
