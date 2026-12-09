#include "davinci/payloads.hpp"

#include <xxhash.h>

namespace dv {

Hash128 content_hash(const void* data, size_t n) {
    XXH128_hash_t h = XXH3_128bits(data, n);
    Hash128 out{h.low64, h.high64};
    if (!out) out.lo = 1;
    return out;
}

Hash128 Payloads::put(const void* data, size_t n, uint64_t step) {
    Hash128 h = content_hash(data, n);
    Entry& e = map_[h];
    if (!e.stored) {
        e.data = std::make_shared<const std::vector<std::byte>>(static_cast<const std::byte*>(data), static_cast<const std::byte*>(data) + n);
        e.stored = true;
        e.born = step;
        bytes_ += n;
    }
    e.touched = step;
    if (!e.refs) unreferenced_.insert(h);
    return h;
}

const std::vector<std::byte>* Payloads::get(Hash128 h) const {
    auto it = map_.find(h);
    return it == map_.end() || !it->second.stored ? nullptr : it->second.data.get();
}

std::shared_ptr<const std::vector<std::byte>> Payloads::share(Hash128 h) const {
    auto it = map_.find(h);
    return it == map_.end() || !it->second.stored ? nullptr : it->second.data;
}

const std::vector<std::byte>* Payloads::fetch(Hash128 h, uint64_t step) {
    if (const auto* d = get(h)) return d;
    std::vector<std::byte> data;
    if (!backing || !backing(h, data) || content_hash(data.data(), data.size()) != h) return nullptr;
    put(data.data(), data.size(), step);
    return get(h);
}

const std::vector<std::byte>* Payloads::held(Hash128 h, uint64_t step) {
    if (const auto* d = get(h)) return d;
    std::vector<std::byte> data;
    if (!local || !local(h, data) || content_hash(data.data(), data.size()) != h) return nullptr;
    put(data.data(), data.size(), step);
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
    auto it = map_.find(h);
    if (it != map_.end()) it->second.pinned = on;
}

uint32_t Payloads::refs(Hash128 h) const {
    auto it = map_.find(h);
    return it == map_.end() ? 0 : it->second.refs;
}

uint64_t Payloads::born(Hash128 h) const {
    auto it = map_.find(h);
    return it == map_.end() ? 0 : it->second.born;
}

Hash128 Payloads::previous(Hash128 h) const {
    auto it = previous_.find(h);
    return it == previous_.end() ? Hash128{} : it->second;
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
    size_t freed = 0;
    for (auto it = unreferenced_.begin(); it != unreferenced_.end();) {
        auto e = map_.find(*it);
        if (e == map_.end() || e->second.refs) {
            it = unreferenced_.erase(it);
        } else if (!e->second.pinned && step >= e->second.touched + grace) {
            bytes_ -= e->second.data ? e->second.data->size() : 0;
            previous_.erase(e->first);
            map_.erase(e);
            it = unreferenced_.erase(it);
            ++freed;
        } else {
            ++it;
        }
    }
    return freed;
}

Payloads::~Payloads() {
    if (tracked_) tracked_->remove_hook(hook_);
}

void Payloads::track(World& w) {
    if (tracked_) tracked_->remove_hook(hook_);
    tracked_ = &w;
    Store& s = w.store();
    held_.clear();
    for (auto& [h, e] : map_) e.refs = 0;
    for (uint32_t ti = 1; ti < s.tables.n; ++ti)
        for (uint32_t r = 0; r < s.tables[ti].rows; ++r)
            for (uint32_t c = 0; c < s.tables[ti].ntypes; ++c) refresh(s, s.tables[ti].ids[r], s.tables[ti].types[c], w.step_number());
    for (size_t pi = 0; pi < s.pools.n; ++pi)
        for (uint32_t i = 0; i < s.pools[pi].count; ++i) refresh(s, s.pools[pi].owner[i], s.pools[pi].type, w.step_number());
    for (auto& [h, e] : map_)
        if (!e.refs) unreferenced_.insert(h);
    hook_ = w.on_publish([this](World& wd, std::span<const Change> c, std::span<const LoggedOp> o) { observe(wd, c, o); });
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
    auto it = held_.find(id.v);
    if (it == held_.end()) {
        if (!n) return;
        it = held_.emplace(id.v, std::vector<std::pair<TypeId, Hash128>>{}).first;
    } else {
        size_t k = 0;
        bool same = true;
        for (const auto& [ht, h] : it->second)
            if (ht == t) same = same && k < n && now[k++] == h;
        if (same && k == n) return;
    }
    auto& held = it->second;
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
    if (held.empty()) held_.erase(it);
}

void Payloads::observe(World& w, std::span<const Change> changes, std::span<const LoggedOp> ops) {
    Store& s = w.store();
    uint64_t step = w.step_number();
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        if (op.op == Op::Destroy) {
            auto it = held_.find(op.id.v);
            if (it == held_.end()) continue;
            for (auto& [t, h] : it->second) ref(h, -1, step);
            held_.erase(it);
        } else if (op.op == Op::Create && op.type < s.tables.n) {
            for (uint32_t i = 0; i < s.tables[op.type].ntypes; ++i) refresh(s, op.id, s.tables[op.type].types[i], step);
        } else if (op.op == Op::Add || op.op == Op::Remove) {
            refresh(s, op.id, op.type, step);
        }
    }
    for (const Change& c : changes) refresh(s, c.id, c.type, step);
}

} // namespace dv
