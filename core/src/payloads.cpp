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
        e.data.assign(static_cast<const std::byte*>(data), static_cast<const std::byte*>(data) + n);
        e.stored = true;
        bytes_ += n;
    }
    e.touched = step;
    return h;
}

const std::vector<std::byte>* Payloads::get(Hash128 h) const {
    auto it = map_.find(h);
    return it == map_.end() || !it->second.stored ? nullptr : &it->second.data;
}

const std::vector<std::byte>* Payloads::fetch(Hash128 h, uint64_t step) {
    if (const auto* d = get(h)) return d;
    std::vector<std::byte> data;
    if (!backing || !backing(h, data) || content_hash(data.data(), data.size()) != h) return nullptr;
    put(data.data(), data.size(), step);
    return get(h);
}

void Payloads::pin(Hash128 h, bool on) {
    auto it = map_.find(h);
    if (it != map_.end()) it->second.pinned = on;
}

uint32_t Payloads::refs(Hash128 h) const {
    auto it = map_.find(h);
    return it == map_.end() ? 0 : it->second.refs;
}

// References to a payload this store does not have yet are counted too, so it is kept once it arrives.
void Payloads::ref(Hash128 h, int delta, uint64_t step) {
    if (!h) return;
    Entry& e = map_[h];
    e.refs = uint32_t(int64_t(e.refs) + delta < 0 ? 0 : int64_t(e.refs) + delta);
    e.touched = step;
}

size_t Payloads::sweep(uint64_t step, uint64_t grace) {
    size_t freed = 0;
    for (auto it = map_.begin(); it != map_.end();) {
        Entry& e = it->second;
        if (!e.refs && !e.pinned && step >= e.touched + grace) {
            bytes_ -= e.data.size();
            it = map_.erase(it);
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
    hook_ = w.on_publish([this](World& wd, std::span<const Change> c, std::span<const LoggedOp> o) { observe(wd, c, o); });
}

void Payloads::observe(World& w, std::span<const Change> changes, std::span<const LoggedOp> ops) {
    Store& s = w.store();
    uint64_t step = w.step_number();
    if (has_hash_fields_.size() < s.type_count()) {
        size_t from = has_hash_fields_.size();
        has_hash_fields_.resize(s.type_count(), 0);
        for (size_t t = from; t < s.type_count(); ++t)
            for (const FieldInfo& f : s.type(TypeId(t)).fields) has_hash_fields_[t] |= f.kind == Scalar::Hash128;
    }
    auto refresh = [&](Id id, TypeId t) {
        if (t >= has_hash_fields_.size() || !has_hash_fields_[t]) return;
        auto& held = held_[id.v];
        for (auto it = held.begin(); it != held.end();) {
            if (it->first == t) {
                ref(it->second, -1, step);
                it = held.erase(it);
            } else {
                ++it;
            }
        }
        const std::byte* v = static_cast<const std::byte*>(s.get(id, t));
        if (v)
            for (const FieldInfo& f : s.type(t).fields) {
                if (f.kind != Scalar::Hash128) continue;
                for (uint32_t k = 0; k < f.count; ++k) {
                    Hash128 h;
                    std::memcpy(&h, v + f.offset + k * sizeof(Hash128), sizeof(h));
                    if (!h) continue;
                    ref(h, +1, step);
                    held.emplace_back(t, h);
                }
            }
        if (held.empty()) held_.erase(id.v);
    };
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        if (op.op == Op::Destroy) {
            auto it = held_.find(op.id.v);
            if (it == held_.end()) continue;
            for (auto& [t, h] : it->second) ref(h, -1, step);
            held_.erase(it);
        } else if (op.op == Op::Create && op.type < s.tables.n) {
            for (uint32_t i = 0; i < s.tables[op.type].ntypes; ++i) refresh(op.id, s.tables[op.type].types[i]);
        } else if (op.op == Op::Add || op.op == Op::Remove) {
            refresh(op.id, op.type);
        }
    }
    for (const Change& c : changes) refresh(c.id, c.type);
}

} // namespace dv
