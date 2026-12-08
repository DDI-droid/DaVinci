#pragma once
#include <cstring>
#include <string_view>
#include <type_traits>
#include <utility>

#include "davinci/arena.hpp"

namespace dv {

// Arena-backed vector of trivially copyable values; three words, so it can live inside shared memory.
template <class T> struct Vec {
    static_assert(std::is_trivially_copyable_v<T>);
    T* data = nullptr;
    size_t n = 0;
    size_t cap = 0;

    size_t size() const { return n; }
    bool empty() const { return n == 0; }
    T& operator[](size_t i) { return data[i]; }
    const T& operator[](size_t i) const { return data[i]; }
    T* begin() { return data; }
    T* end() { return data + n; }
    const T* begin() const { return data; }
    const T* end() const { return data + n; }
    T& back() { return data[n - 1]; }

    void reserve(Arena* a, size_t c) {
        if (c <= cap) return;
        size_t nc = cap ? cap : 8;
        while (nc < c) nc *= 2;
        data = static_cast<T*>(a->realloc(data, nc * sizeof(T), alignof(T) < 16 ? 16 : alignof(T)));
        cap = nc;
    }
    void push(Arena* a, const T& v) {
        if (n == cap) {
            T copy = v;
            reserve(a, n + 1);
            data[n++] = copy;
            return;
        }
        data[n++] = v;
    }
    void resize(Arena* a, size_t c, const T& fill) {
        reserve(a, c);
        for (size_t i = n; i < c; ++i) data[i] = fill;
        n = c;
    }
    void pop() { --n; }
    void clear() { n = 0; }
    void swap_remove(size_t i) {
        --n;
        if (i != n) data[i] = data[n];
    }
    void free(Arena* a) {
        a->free(data);
        data = nullptr;
        n = cap = 0;
    }
};

// A set of numbers below 2^36 that finds its lowest member in six word reads: each level marks the non-empty words below it.
struct LowBits {
    static constexpr int kLevels = 6;
    static constexpr uint64_t kNone = ~uint64_t(0);
    Vec<uint64_t> level[kLevels];

    void insert(Arena* a, uint64_t i) {
        for (int l = 0; l < kLevels; ++l, i >>= 6) {
            Vec<uint64_t>& v = level[l];
            if ((i >> 6) >= v.n) v.resize(a, (i >> 6) + 1, 0);
            uint64_t& w = v.data[i >> 6];
            bool had = w != 0;
            w |= uint64_t(1) << (i & 63);
            if (had) return;
        }
    }
    // i must be a member.
    void erase(uint64_t i) {
        for (int l = 0; l < kLevels; ++l, i >>= 6) {
            uint64_t& w = level[l].data[i >> 6];
            w &= ~(uint64_t(1) << (i & 63));
            if (w) return;
        }
    }
    uint64_t lowest() const {
        const Vec<uint64_t>& top = level[kLevels - 1];
        if (!top.n || !top.data[0]) return kNone;
        uint64_t i = 0;
        for (int l = kLevels - 1; l >= 0; --l) i = i << 6 | uint64_t(__builtin_ctzll(level[l].data[i]));
        return i;
    }
};

// First in, first out over a Vec; the space before the head is reused once the head passes half of it.
template <class T> struct Fifo {
    Vec<T> items;
    size_t head = 0;

    bool empty() const { return head == items.n; }
    size_t size() const { return items.n - head; }
    T& front() { return items.data[head]; }
    void push(Arena* a, const T& v) { items.push(a, v); }
    // Pushes v ahead of the items it comes before, keeping an ordered queue ordered; the front stays where it is.
    template <class Before> void push_ordered(Arena* a, const T& v, Before before) {
        items.push(a, v);
        for (size_t i = items.n - 1; i > head + 1 && before(v, items.data[i - 1]); --i) std::swap(items.data[i], items.data[i - 1]);
    }
    void pop() {
        if (++head == items.n) {
            items.clear();
            head = 0;
        } else if (head * 2 > items.n) {
            std::memmove(static_cast<void*>(items.data), items.data + head, size() * sizeof(T));
            items.n -= head;
            head = 0;
        }
    }
};

// Like Vec, but each element lives in its own arena block, so references to elements stay valid as it grows.
template <class T> struct StableVec {
    static_assert(std::is_trivially_copyable_v<T>);
    Vec<T*> ptrs;
    size_t n = 0;

    size_t size() const { return n; }
    T& operator[](size_t i) { return *ptrs.data[i]; }
    const T& operator[](size_t i) const { return *ptrs.data[i]; }
    void push(Arena* a, const T& v) {
        T* p = static_cast<T*>(a->alloc(sizeof(T), alignof(T) < 16 ? 16 : alignof(T)));
        std::memcpy(static_cast<void*>(p), &v, sizeof(T));
        ptrs.push(a, p);
        n = ptrs.n;
    }
};

struct Str {
    char* p = nullptr;
    uint32_t len = 0;
    std::string_view view() const { return {p, len}; }
    static Str make(Arena* a, std::string_view s) {
        Str r;
        r.p = static_cast<char*>(a->alloc(s.size() + 1));
        std::memcpy(r.p, s.data(), s.size());
        r.p[s.size()] = 0;
        r.len = uint32_t(s.size());
        return r;
    }
    void free(Arena* a) { a->free(p); p = nullptr; len = 0; }
};

// Open-addressing multimap from a 64-bit hash to a 32-bit value; callers verify the full key.
struct HashIndex {
    struct Slot {
        uint64_t key;
        uint32_t val;
        uint32_t state;
    };
    Slot* slots = nullptr;
    size_t cap = 0, count = 0, used = 0;

    template <class F> bool find(uint64_t key, F&& match, uint32_t& out) const {
        if (!cap) return false;
        size_t m = cap - 1, i = mix(key) & m;
        for (;;) {
            const Slot& s = slots[i];
            if (s.state == 0) return false;
            if (s.state == 1 && s.key == key && match(s.val)) {
                out = s.val;
                return true;
            }
            i = (i + 1) & m;
        }
    }
    void insert(Arena* a, uint64_t key, uint32_t val) {
        if ((used + 1) * 4 >= cap * 3) rehash(a, cap ? (count * 2 >= cap / 2 ? cap * 2 : cap) : 16);
        size_t m = cap - 1, i = mix(key) & m;
        while (slots[i].state == 1) i = (i + 1) & m;
        if (slots[i].state == 0) ++used;
        slots[i] = {key, val, 1};
        ++count;
    }
    bool erase(uint64_t key, uint32_t val) {
        if (!cap) return false;
        size_t m = cap - 1, i = mix(key) & m;
        for (;;) {
            Slot& s = slots[i];
            if (s.state == 0) return false;
            if (s.state == 1 && s.key == key && s.val == val) {
                s.state = 2;
                --count;
                return true;
            }
            i = (i + 1) & m;
        }
    }
    void free(Arena* a) {
        a->free(slots);
        slots = nullptr;
        cap = count = used = 0;
    }

private:
    static uint64_t mix(uint64_t k) {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdull;
        k ^= k >> 33;
        return k;
    }
    void rehash(Arena* a, size_t ncap) {
        Slot* old = slots;
        size_t ocap = cap;
        slots = static_cast<Slot*>(a->alloc(ncap * sizeof(Slot)));
        std::memset(slots, 0, ncap * sizeof(Slot));
        cap = ncap;
        count = used = 0;
        for (size_t i = 0; i < ocap; ++i)
            if (old[i].state == 1) {
                size_t m = cap - 1, j = mix(old[i].key) & m;
                while (slots[j].state) j = (j + 1) & m;
                slots[j] = old[i];
                ++count;
                ++used;
            }
        a->free(old);
    }
};

} // namespace dv
