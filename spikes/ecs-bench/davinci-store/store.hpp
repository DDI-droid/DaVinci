#pragma once
// Prototype DaVinci store: archetype tables for hot components, paged sparse pools for toggled and agent-defined ones,
// O(1) id lookup, runtime-registered byte components, per-entity dirty bits, parent column + children index.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace dv {

using Entity = uint32_t;
using CompId = uint32_t;
constexpr uint32_t kDead = 0xFFFFFFFFu;
constexpr uint32_t kRowBits = 24, kRowMask = (1u << kRowBits) - 1;

enum class Storage : uint8_t { Table, Sparse };

struct Field { std::string name, type; uint32_t offset, size; };

struct CompInfo {
    std::string name;
    uint32_t size, align;
    Storage storage;
    std::vector<Field> fields;
};

// Byte buffer of fixed-size elements; grows without zero-filling.
struct Buffer {
    uint32_t elem = 0;
    size_t count = 0, cap = 0;
    std::unique_ptr<std::byte[]> mem;
    std::byte* ptr() const { return mem.get(); }
    std::byte* at(size_t i) const { return mem.get() + i * elem; }
    void reserve(size_t n) {
        if (n <= cap) return;
        auto nm = std::make_unique_for_overwrite<std::byte[]>(n * elem);
        if (count) std::memcpy(nm.get(), mem.get(), count * elem);
        mem = std::move(nm); cap = n;
    }
    std::byte* pushRaw() { if (count == cap) reserve(std::max<size_t>(cap * 2, 1024)); return at(count++); }
    void push(const void* v) { std::byte* d = pushRaw(); if (v) std::memcpy(d, v, elem); else std::memset(d, 0, elem); }
    void swapRemove(size_t i) { --count; if (i != count) std::memcpy(at(i), at(count), elem); }
};

struct Table {
    uint64_t mask = 0;
    std::vector<CompId> comps;
    std::vector<Buffer> cols;
    std::vector<int16_t> colOf;
    std::vector<Entity> ids;
    uint32_t rows() const { return uint32_t(ids.size()); }
    template <class T> T* col(CompId c) { return reinterpret_cast<T*>(cols[size_t(colOf[c])].ptr()); }
    bool has(CompId c) const { return c < colOf.size() && colOf[c] >= 0; }
};

// Dense values, a flat id -> slot index, and a membership bitset (1 bit per id, stays in cache) so attach
// never has to load the index to check for an existing value.
struct Pool {
    Buffer data;
    std::vector<Entity> owner;
    std::vector<int32_t> index;
    std::vector<uint64_t> bits;
    bool has(Entity e) const { size_t w = e >> 6; return w < bits.size() && (bits[w] >> (e & 63) & 1); }
    void grow(Entity e) {
        if (e >= index.size()) index.resize(std::max<size_t>(size_t(e) + 1, index.size() * 2));
        if ((e >> 6) >= bits.size()) bits.resize(std::max<size_t>((size_t(e) >> 6) + 1, bits.size() * 2), 0);
    }
    int32_t slot(Entity e) const { return has(e) ? index[e] : -1; }
    void reserveIds(size_t n) { if (n > index.size()) index.resize(n); if ((n + 63) / 64 > bits.size()) bits.resize((n + 63) / 64, 0); }
    std::byte* add(Entity e, const void* v) {
        grow(e);
        if (has(e)) { std::byte* d = data.at(size_t(index[e])); if (v) std::memcpy(d, v, data.elem); return d; }
        bits[e >> 6] |= 1ull << (e & 63);
        index[e] = int32_t(owner.size());
        owner.push_back(e);
        data.push(v);
        return data.at(owner.size() - 1);
    }
    void remove(Entity e) {
        if (!has(e)) return;
        int32_t s = index[e];
        size_t last = owner.size() - 1;
        if (size_t(s) != last) { Entity m = owner[last]; owner[size_t(s)] = m; index[m] = s; }
        data.swapRemove(size_t(s));
        owner.pop_back();
        bits[e >> 6] &= ~(1ull << (e & 63));
    }
    template <class T> T* get(Entity e) { int32_t s = slot(e); return s < 0 ? nullptr : reinterpret_cast<T*>(data.at(size_t(s))); }
};

struct World {
    std::vector<CompInfo> comps;
    std::vector<int32_t> poolOf;
    std::vector<Pool> pools;
    std::vector<Table> tables;
    std::unordered_map<uint64_t, uint32_t> tableOfMask;
    std::vector<uint32_t> loc;
    std::vector<Entity> freeIds;

    std::vector<uint32_t> parent, idxInParent;
    std::vector<std::vector<Entity>> children;

    std::vector<uint8_t> dirty;
    std::vector<Entity> changed[8];

    static constexpr uint32_t kMaxComps = 64;
    std::vector<std::byte*> colBase;
    void refreshBases(uint32_t table) {
        Table& t = tables[table];
        for (size_t i = 0; i < t.comps.size(); ++i) colBase[size_t(table) * kMaxComps + t.comps[i]] = t.cols[i].ptr();
    }

    CompId registerComponent(std::string name, uint32_t size, uint32_t align, Storage s, std::vector<Field> fields = {}) {
        CompId c = CompId(comps.size());
        comps.push_back({std::move(name), size, align, s, std::move(fields)});
        if (s == Storage::Sparse) { poolOf.push_back(int32_t(pools.size())); pools.emplace_back(); pools.back().data.elem = size; }
        else poolOf.push_back(-1);
        for (auto& t : tables) t.colOf.resize(comps.size(), -1);
        return c;
    }
    template <class T> CompId component(std::string name, Storage s) { return registerComponent(std::move(name), sizeof(T), alignof(T), s); }

    uint32_t tableFor(uint64_t mask) {
        auto it = tableOfMask.find(mask);
        if (it != tableOfMask.end()) return it->second;
        Table t;
        t.mask = mask;
        t.colOf.assign(comps.size(), -1);
        for (CompId c = 0; c < comps.size(); ++c)
            if (mask >> c & 1) {
                t.colOf[c] = int16_t(t.comps.size());
                t.comps.push_back(c);
                t.cols.emplace_back();
                t.cols.back().elem = comps[c].size;
            }
        uint32_t idx = uint32_t(tables.size());
        tables.push_back(std::move(t));
        tableOfMask.emplace(mask, idx);
        colBase.resize(tables.size() * kMaxComps, nullptr);
        refreshBases(idx);
        return idx;
    }
    void reserveRows(uint32_t table, size_t rows) {
        Table& t = tables[table];
        t.ids.reserve(rows);
        for (auto& b : t.cols) b.reserve(rows);
        refreshBases(table);
    }
    void reserveEntities(size_t n) { loc.reserve(n); parent.reserve(n); idxInParent.reserve(n); dirty.reserve(n); }

    Entity create(uint32_t table) {
        Entity e;
        if (!freeIds.empty()) { e = freeIds.back(); freeIds.pop_back(); }
        else { e = Entity(loc.size()); loc.push_back(kDead); parent.push_back(kDead); idxInParent.push_back(0); dirty.push_back(0); }
        Table& t = tables[table];
        uint32_t row = t.rows();
        t.ids.push_back(e);
        bool grew = false;
        for (auto& b : t.cols) { grew |= b.count == b.cap; b.pushRaw(); }
        if (grew) refreshBases(table);
        loc[e] = (table << kRowBits) | row;
        return e;
    }
    void removeRow(Entity e) {
        uint32_t l = loc[e];
        Table& t = tables[l >> kRowBits];
        uint32_t row = l & kRowMask, last = t.rows() - 1;
        for (auto& b : t.cols) b.swapRemove(row);
        if (row != last) { Entity m = t.ids[last]; t.ids[row] = m; loc[m] = (l & ~kRowMask) | row; }
        t.ids.pop_back();
    }
    void destroy(Entity e) {
        removeRow(e);
        for (auto& p : pools) if (p.slot(e) >= 0) p.remove(e);
        if (parent[e] != kDead) unlink(e);
        dirty[e] = 0;
        loc[e] = kDead;
        freeIds.push_back(e);
    }
    // Moves an entity to the table for its new mask, copying the columns both tables share.
    void setMask(Entity e, uint64_t mask) {
        uint32_t l = loc[e];
        uint32_t from = l >> kRowBits, to = tableFor(mask);
        if (from == to) return;
        Table& src = tables[from];
        uint32_t srow = l & kRowMask;
        Table& dst = tables[to];
        uint32_t drow = dst.rows();
        dst.ids.push_back(e);
        for (size_t i = 0; i < dst.comps.size(); ++i) {
            std::byte* d = dst.cols[i].pushRaw();
            int16_t si = src.has(dst.comps[i]) ? src.colOf[dst.comps[i]] : int16_t(-1);
            if (si >= 0) std::memcpy(d, src.cols[size_t(si)].at(srow), dst.cols[i].elem);
            else std::memset(d, 0, dst.cols[i].elem);
        }
        refreshBases(to);
        removeRow(e);
        loc[e] = (to << kRowBits) | drow;
    }

    template <class T> T& get(Entity e, CompId c) {
        uint32_t l = loc[e];
        return reinterpret_cast<T*>(colBase[size_t(l >> kRowBits) * kMaxComps + c])[l & kRowMask];
    }
    void prefetchLoc(Entity e) const { __builtin_prefetch(&loc[e]); }
    void prefetchComp(Entity e, CompId c, int rw = 0) const {
        uint32_t l = loc[e];
        const std::byte* p = colBase[size_t(l >> kRowBits) * kMaxComps + c] + size_t(l & kRowMask) * comps[c].size;
        if (rw) __builtin_prefetch(p, 1); else __builtin_prefetch(p, 0);
    }
    std::byte* sparseAdd(Entity e, CompId c, const void* v) { return pools[size_t(poolOf[c])].add(e, v); }
    void sparseRemove(Entity e, CompId c) { pools[size_t(poolOf[c])].remove(e); }
    Pool& pool(CompId c) { return pools[size_t(poolOf[c])]; }

    void ensureParents(size_t n) { if (children.size() < n) children.resize(n); }
    void link(Entity e, uint32_t p) { parent[e] = p; idxInParent[e] = uint32_t(children[p].size()); children[p].push_back(e); }
    void unlink(Entity e) {
        auto& c = children[parent[e]];
        uint32_t i = idxInParent[e];
        Entity last = c.back();
        c[i] = last; idxInParent[last] = i; c.pop_back();
        parent[e] = kDead;
    }

    void markChanged(Entity e, uint8_t bit) {
        uint8_t m = uint8_t(1u << bit);
        if (!(dirty[e] & m)) { dirty[e] |= m; changed[bit].push_back(e); }
    }
    template <class F> void drainChanged(uint8_t bit, F&& f) {
        uint8_t m = uint8_t(1u << bit);
        for (Entity e : changed[bit]) { f(e); dirty[e] &= uint8_t(~m); }
        changed[bit].clear();
    }

    // Calls f(table) for every table holding all components in `required`.
    template <class F> void each(uint64_t required, F&& f) {
        for (auto& t : tables) if ((t.mask & required) == required && t.rows()) f(t);
    }
};

} // namespace dv
