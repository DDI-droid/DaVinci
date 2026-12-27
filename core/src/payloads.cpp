#include "davinci/payloads.hpp"

#include <blake3.h>

#include <cstring>

namespace dv {

// BLAKE3's first 128 bits.
Hash128 content_hash(const void* data, size_t n) {
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, data, n);
    uint8_t bytes[16];
    blake3_hasher_finalize(&hasher, bytes, sizeof(bytes));
    Hash128 out;
    std::memcpy(&out.lo, bytes, sizeof(out.lo));
    std::memcpy(&out.hi, bytes + sizeof(out.lo), sizeof(out.hi));
    if (!out) out.lo = 1;
    return out;
}

Hash128 Payloads::put(const void* data, size_t n, uint64_t step) {
    Hash128 h = content_hash(data, n);
    if (keep(h, data, n, step) && on_put) on_put(h, data, n);
    return h;
}

bool Payloads::keep(Hash128 h, const void* data, size_t n, uint64_t step) {
    Entry& e = map_[h];
    bool fresh = !e.stored;
    if (fresh) {
        e.data = std::make_shared<const std::vector<std::byte>>(static_cast<const std::byte*>(data), static_cast<const std::byte*>(data) + n);
        e.stored = true;
        e.born = step;
        bytes_ += n;
        ++arrivals_;
    }
    e.touched = step;
    if (!e.refs) unreferenced_.insert(h);
    return fresh;
}

const std::vector<std::byte>* Payloads::get(Hash128 h) const {
    const Entry* e = map_.find(h);
    return e && e->stored ? e->data.get() : nullptr;
}

std::shared_ptr<const std::vector<std::byte>> Payloads::share(Hash128 h) const {
    const Entry* e = map_.find(h);
    return e && e->stored ? e->data : nullptr;
}

bool Payloads::touch(Hash128 h, uint64_t step) {
    Entry* e = map_.find(h);
    if (!e || !e->stored) return false;
    e->touched = step;
    return true;
}

const std::vector<std::byte>* Payloads::fetch(Hash128 h, uint64_t step) {
    if (const auto* d = get(h)) return d;
    std::vector<std::byte> data;
    if (!backing || !backing(h, data) || content_hash(data.data(), data.size()) != h) return nullptr;
    keep(h, data.data(), data.size(), step);
    return get(h);
}

const std::vector<std::byte>* Payloads::held(Hash128 h, uint64_t step) {
    if (const auto* d = get(h)) return d;
    std::vector<std::byte> data;
    if (!local || !local(h, data) || content_hash(data.data(), data.size()) != h) return nullptr;
    keep(h, data.data(), data.size(), step);
    return get(h);
}

const std::vector<std::byte>* Payloads::newest_held(Hash128 h, uint64_t step, bool ask, Hash128& version) {
    constexpr int kVersions = 64;
    version = h;
    if (const auto* d = ask ? fetch(h, step) : held(h, step)) return d;
    for (int k = 0; k < kVersions && (version = previous(version)); ++k)
        if (const auto* d = held(version, step)) return d;
    version = {};
    return nullptr;
}

void Payloads::pin(Hash128 h, bool on) {
    if (Entry* e = map_.find(h)) e->pinned = on;
}

uint32_t Payloads::refs(Hash128 h) const {
    const Entry* e = map_.find(h);
    return e ? e->refs : 0;
}

uint64_t Payloads::born(Hash128 h) const {
    const Entry* e = map_.find(h);
    return e ? e->born : 0;
}

Hash128 Payloads::previous(Hash128 h) const {
    const Hash128* p = previous_.find(h);
    return p ? *p : Hash128{};
}

// References to a payload not held yet are counted too, so it is kept once it arrives.
void Payloads::ref(Hash128 h, int delta, uint64_t step) {
    if (!h) return;
    Entry& e = map_[h];
    e.refs = uint32_t(int64_t(e.refs) + delta < 0 ? 0 : int64_t(e.refs) + delta);
    e.touched = step;
    if (e.refs) unreferenced_.erase(h);
    else unreferenced_.insert(h);
}

size_t Payloads::sweep(uint64_t step, uint64_t grace) {
    std::vector<Hash128> freed;
    // Leaves the set those referred to again, or freed.
    unreferenced_.erase_if([&](Hash128 h) {
        const Entry* e = map_.find(h);
        if (!e || e->refs) return true;
        if (e->pinned || step < e->touched + grace) return false;
        freed.push_back(h);
        return true;
    });
    for (Hash128 h : freed) {
        const Entry* e = map_.find(h);
        bytes_ -= e->data ? e->data->size() : 0;
        previous_.erase(h);
        map_.erase(h);
    }
    return freed.size();
}

Payloads::~Payloads() {
    if (tracked_) tracked_->remove_system("dv.payloads");
}

void Payloads::track(World& w) {
    if (tracked_) tracked_->remove_system("dv.payloads");
    tracked_ = &w;
    Store& s = w.store();
    held_.clear();
    map_.for_each([](const Hash128&, Entry& e) { e.refs = 0; });
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r)
            for (uint32_t c = 0; c < s.tables[ti].ntypes; ++c) refresh(s, s.tables[ti].ids[r], s.tables[ti].types[c], w.step_number());
    for (size_t pi = 0; pi < s.pools.n; ++pi)
        for (uint32_t i = 0; i < s.pools[pi].count; ++i) refresh(s, s.pools[pi].owner[i], s.pools[pi].type, w.step_number());
    map_.for_each([&](const Hash128& h, const Entry& e) {
        if (!e.refs) unreferenced_.insert(h);
    });
    library_system(w, "dv.payloads", [this](World& wd) { observe(wd, wd.step_changes(), wd.step_ops()); });
}

// Allocates nothing when the element's references of type t did not change.
void Payloads::refresh(Store& s, Id id, TypeId t, uint64_t step) {
    if (has_hash_fields_.size() < s.type_count()) {
        size_t from = has_hash_fields_.size();
        has_hash_fields_.resize(s.type_count(), 0);
        for (size_t k = from; k < s.type_count(); ++k)
            for (const FieldInfo& f : s.type(TypeId(k)).fields) has_hash_fields_[k] |= f.kind == Scalar::Hash128;
    }
    if (t >= has_hash_fields_.size() || !has_hash_fields_[t]) return;
    constexpr size_t kInline = 16;
    Hash128 inline_now[kInline];
    std::vector<Hash128> many;
    size_t n = 0;
    for_each_hash(s, id, t, [&](Hash128 h) {
        if (n < kInline) inline_now[n] = h;
        else {
            if (many.empty()) many.assign(inline_now, inline_now + kInline);
            many.push_back(h);
        }
        ++n;
    });
    const Hash128* now = many.empty() ? inline_now : many.data();
    auto* found = held_.find(id.v);
    if (!found) {
        if (!n) return;
        found = held_.try_emplace(id.v).first;
    } else {
        size_t k = 0;
        bool same = true;
        for (const auto& [ht, h] : *found)
            if (ht == t) same = same && k < n && now[k++] == h;
        if (same && k == n) return;
    }
    // Only other tables change below, so this stays in place.
    auto& held = *found;
    size_t k = 0;
    for (const auto& [ht, h] : held)
        if (ht == t && k < n) {
            if (h != now[k]) previous_[now[k]] = h;
            ++k;
        }
    for (auto e = held.begin(); e != held.end();) {
        if (e->first == t) {
            ref(e->second, -1, step);
            e = held.erase(e);
        } else {
            ++e;
        }
    }
    for (size_t k = 0; k < n; ++k) {
        ref(now[k], +1, step);
        held.emplace_back(t, now[k]);
    }
    if (held.empty()) held_.erase(id.v);
}

void Payloads::observe(World& w, std::span<const Change> changes, std::span<const LoggedOp> ops) {
    Store& s = w.store();
    uint64_t step = w.step_number();
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        if (op.op == Op::Destroy) {
            auto* held = held_.find(op.id.v);
            if (!held) continue;
            for (auto& [t, h] : *held) ref(h, -1, step);
            held_.erase(op.id.v);
        } else if (op.op == Op::Create && op.type < s.tables.n) {
            for (uint32_t i = 0; i < s.tables[op.type].ntypes; ++i) refresh(s, op.id, s.tables[op.type].types[i], step);
        } else if (op.op == Op::Add || op.op == Op::Remove) {
            refresh(s, op.id, op.type, step);
        }
    }
    for (const Change& c : changes) refresh(s, c.id, c.type, step);
    settle();
}

// Each table's resize moves on a little every step, so none waits for its next change to finish.
void Payloads::settle() {
    map_.settle(kSettleBuckets);
    held_.settle(kSettleBuckets);
    unreferenced_.settle(kSettleBuckets);
    previous_.settle(kSettleBuckets);
}

} // namespace dv
