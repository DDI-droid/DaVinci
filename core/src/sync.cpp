#include "davinci/sync.hpp"

#include <blake3.h>

#include <algorithm>
#include <cmath>

#include "davinci/access.hpp"
#include "davinci/payloads.hpp"
#include "davinci/session.hpp"

namespace dv {

void register_framework(World& w) {
    w.component<Placement>(Storage::Table);
    w.component<Authority>(Storage::Sparse, kTypeNoCopy);
    w.component<RenderOn>(Storage::Sparse);
    w.component<Connection>(Storage::Sparse);
    w.component<Audience>(Storage::Sparse, kTypeNoSync);
    w.component<OverrideOf>(Storage::Sparse, kTypeNoSync);
    w.component<LiveSync>(Storage::Sparse);
    w.component<ParentGone>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<WriteDropped>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<HandoverMissed>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<BoardJoined>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<WorldBatch>(Storage::Sparse, kTypeNoSync);
    w.component<StepRate>(Storage::Sparse);
    w.component<Root>(Storage::Sparse);
    w.component<Bounds>(Storage::Table, kTypeNoSync | kTypeNoSave);
    w.component<Access>(Storage::Sparse);
    w.component<IPad>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    w.component<InputSource>(Storage::Sparse);
    w.component<OutputPort>(Storage::Sparse);
    w.component<Screen>(Storage::Sparse);
    w.component<ScreenView>(Storage::Sparse);
    w.component<ViewState>(Storage::Sparse);
    w.component<GpuFeatures>(Storage::Sparse);
    w.component<InputCategory>(Storage::Sparse);
    w.component<InputBinding>(Storage::Sparse);
    w.component<Node>(Storage::Sparse);
    w.component<MainNode>(Storage::Sparse);
    w.component<MachineKey>(Storage::Sparse);
    w.component<Addresses>(Storage::Sparse);
    w.component<Version>(Storage::Sparse);
    w.component<ConnectionState>(Storage::Sparse);
    w.component<MachineArrived>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
}

Id root(World& w) {
    Id found;
    w.query<const Root>().each([&](Id id, const Root&) {
        if (!found) found = id;
    });
    return found;
}

float steps_per_second(World& w, float fallback) {
    const StepRate* r = root_setting<StepRate>(w);
    return r && r->hz > 0 ? r->hz : fallback;
}

Hash128 sorted_list(World& w, std::vector<uint64_t> values) {
    if (values.empty()) return {};
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return w.payloads().put(values.data(), values.size() * sizeof(uint64_t), w.step_number());
}

Hash128 viewer_list(World& w, std::span<const Id> viewers) {
    std::vector<uint64_t> ids;
    for (Id v : viewers) ids.push_back(v.v);
    return sorted_list(w, std::move(ids));
}

std::vector<Id> read_viewer_list(World& w, Hash128 list) {
    std::vector<Id> out;
    const auto* data = list ? w.payloads().fetch(list, w.step_number()) : nullptr;
    if (!data) return out;
    out.resize(data->size() / sizeof(uint64_t));
    std::memcpy(static_cast<void*>(out.data()), data->data(), out.size() * sizeof(uint64_t));
    return out;
}

bool listed_allows(AudienceMode mode, std::span<const uint64_t> sorted, Id viewer) {
    if (mode == AudienceMode::Everyone) return true;
    bool in = std::binary_search(sorted.begin(), sorted.end(), viewer.v);
    return mode == AudienceMode::Only ? in : !in;
}

void set_audience(World& w, Id id, AudienceMode mode, std::span<const Id> viewers) {
    Audience a;
    a.mode = mode;
    a.viewers = mode == AudienceMode::Everyone ? Hash128{} : viewer_list(w, viewers);
    w.set(id, a);
}

void live_sync(World& w, Id id, float rate_hz, float precision, std::span<const TypeId> types, AudienceMode viewers_mode,
               std::span<const Id> viewers) {
    LiveSync ls;
    ls.rate_hz = rate_hz;
    ls.precision = precision;
    std::vector<uint64_t> wire;
    for (TypeId t : types) wire.push_back(w.store().to_wire(t));
    ls.types = sorted_list(w, std::move(wire));
    ls.viewers_mode = viewers_mode;
    ls.viewers = viewers_mode == AudienceMode::Everyone ? Hash128{} : viewer_list(w, viewers);
    w.set(id, ls);
}

namespace sync {

namespace {

// One direction of an in-process link, notify running after data lands, outside the lock.
struct Pipe {
    std::mutex m;
    std::vector<std::byte> data;
    std::function<void()> notify;
    bool up = true;
};

class LoopLink : public Link {
public:
    LoopLink(std::shared_ptr<Pipe> out, std::shared_ptr<Pipe> in) : out_(std::move(out)), in_(std::move(in)) {}
    ~LoopLink() override { on_arrival(nullptr); }
    bool send(const std::byte* p, size_t n) override {
        std::function<void()> notify;
        {
            std::lock_guard<std::mutex> g(out_->m);
            if (!out_->up) return false;
            out_->data.insert(out_->data.end(), p, p + n);
            notify = out_->notify;
        }
        if (notify) notify();
        return true;
    }
    void recv(std::vector<std::byte>& into) override {
        std::lock_guard<std::mutex> g(in_->m);
        into.insert(into.end(), in_->data.begin(), in_->data.end());
        in_->data.clear();
    }
    bool up() const override {
        std::lock_guard<std::mutex> g(out_->m);
        return out_->up;
    }
    void close() override {
        for (auto* p : {out_.get(), in_.get()}) {
            std::lock_guard<std::mutex> g(p->m);
            p->up = false;
            p->data.clear();
        }
    }
    void on_arrival(std::function<void()> f) override {
        std::lock_guard<std::mutex> g(in_->m);
        in_->notify = std::move(f);
    }

private:
    std::shared_ptr<Pipe> out_, in_;
};

} // namespace

std::pair<std::unique_ptr<Link>, std::unique_ptr<Link>> loop_pair() {
    auto a = std::make_shared<Pipe>(), b = std::make_shared<Pipe>();
    return {std::make_unique<LoopLink>(a, b), std::make_unique<LoopLink>(b, a)};
}

// Values in an older layout go out in the newest one, so every copy encodes and hashes alike.
void encode_element(World& w, Id id, Id override_el, Writer& out, size_t zero_run) {
    out.id(id);
    out.id(w.parent(id));
    const Store& s = w.store();
    struct Part {
        TypeId wire;
        const void* value;
        size_t size;
    };
    std::vector<Part> parts;
    std::deque<std::vector<std::byte>> converted;
    each_component(w, id, override_el, [&](TypeId t, const void* v, size_t size) {
        if (s.type(t).next_version != kNoType)
            if (TypeId to = upgrade(s, t, v, converted.emplace_back()); to != kNoType) {
                t = to;
                size = s.meta[to].size;
            }
        parts.push_back({s.to_wire(t), v, size});
    });
    std::sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.wire < b.wire; });
    out.u32(uint32_t(parts.size()));
    for (const Part& p : parts) {
        out.u32(p.wire);
        pack_value(out, p.value, p.size, zero_run);
    }
}

void encode_placement(World& w, Id id, Writer& out, size_t zero_run) {
    out.id(id);
    out.id(w.parent(id));
    const Store& s = w.store();
    TypeId t = s.find_type(Reflect<Placement>::name);
    const void* v = t != kNoType ? s.get(id, t) : nullptr;
    out.u32(v ? 1 : 0);
    if (!v) return;
    out.u32(s.to_wire(t));
    pack_value(out, v, s.meta[t].size, zero_run);
}

// Over plain values in the newest layout, so wire packing never changes a hash.
uint64_t hash_element(World& w, Id id, Id override_el, Writer& scratch) {
    scratch.clear();
    scratch.id(id);
    scratch.id(w.parent(id));
    const Store& s = w.store();
    std::vector<std::pair<TypeId, size_t>> parts;
    std::deque<std::vector<std::byte>> converted;
    std::vector<const void*> values;
    each_component(w, id, override_el, [&](TypeId t, const void* v, size_t size) {
        if (s.type(t).next_version != kNoType)
            if (TypeId to = upgrade(s, t, v, converted.emplace_back()); to != kNoType) {
                t = to;
                size = s.meta[to].size;
            }
        parts.push_back({s.to_wire(t), size});
        values.push_back(v);
    });
    std::vector<size_t> order(parts.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return parts[a].first < parts[b].first; });
    for (size_t i : order) {
        scratch.u32(parts[i].first);
        scratch.raw(values[i], parts[i].second);
    }
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    blake3_hasher_update(&hasher, scratch.buf().data(), scratch.size());
    uint64_t out = 0;
    blake3_hasher_finalize(&hasher, reinterpret_cast<uint8_t*>(&out), sizeof(out));
    return out;
}

Id apply_element(World& w, Reader& r, bool make_parent) {
    Store& s = w.store();
    Id id = r.id(), parent = r.id();
    uint32_t n = r.u32();
    if (r.failed() || !id.counter()) return Id{};
    if (!s.alive(id)) s.create_with_id(id, Id{});
    if (make_parent && parent.counter() && parent != id && !s.alive(parent)) s.create_with_id(parent, Id{});
    if (s.parent(id) != parent) s.set_parent(id, s.alive(parent) ? parent : Id{});
    std::vector<TypeId> present;
    present.reserve(n);
    std::vector<std::byte> buf, packed;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        TypeId wire = r.u32();
        TypeId t = s.from_wire(wire);
        if (t >= s.meta.n) {
            r.bytes();
            w.report("sync: component %u of %llx is not on this board; skipped", wire, (unsigned long long)id.v);
            continue;
        }
        if (!unpack_value(r, s.meta[t].size, packed)) {
            if (r.failed()) break;
            w.report("sync: component %u of %llx does not match this board's layout; skipped", wire, (unsigned long long)id.v);
            continue;
        }
        const void* v = packed.data();
        t = upgrade(s, t, v, buf);
        if (t == kNoType) {
            w.report("sync: component %u of %llx is in an old layout that cannot be converted; skipped", wire, (unsigned long long)id.v);
            continue;
        }
        present.push_back(t);
        void* cur = s.get(id, t);
        size_t sz = s.meta[t].size;
        if (!cur || (sz && std::memcmp(cur, v, sz) != 0)) s.add(id, t, sz ? v : nullptr);
    }
    std::vector<TypeId> extra;
    each_component(w, id, Id{}, [&](TypeId t, const void*, size_t) {
        if (std::find(present.begin(), present.end(), t) == present.end()) extra.push_back(t);
    });
    for (TypeId t : extra) s.remove(id, t);
    return id;
}

bool encoded_component(const Store& s, Reader r, TypeId t, std::vector<std::byte>& out) {
    r.id();
    r.id();
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        TypeId got = s.from_wire(r.u32());
        if (got == t) return got < s.meta.n && unpack_value(r, s.meta[got].size, out);
        r.bytes();
    }
    return false;
}

void skip_element(Reader& r) {
    r.id();
    r.id();
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        r.u32();
        r.bytes();
    }
}

TypeId upgrade(const Store& s, TypeId t, const void*& data, std::vector<std::byte>& buf) {
    TypeId to = s.latest_version(t);
    if (to == t || to >= s.meta.n) return t;
    const TypeInfo& b = s.type(to);
    buf.assign(b.size, std::byte{0});
    if (b.defaults.n == b.size && b.size) std::memcpy(buf.data(), b.defaults.data, b.size);
    if (b.size && !convert_by_name(s.type(t), data, b, buf.data())) return kNoType;
    data = buf.data();
    return to;
}

void write_request(Writer& w, const Request& q, uint16_t from, TypeId wire_type) {
    w.u64(q.id);
    w.u16(from);
    w.u8(uint8_t(q.op));
    w.id(q.target);
    w.u32(wire_type);
    w.id(q.parent);
    w.u32(q.number);
    w.u16(q.device);
    w.u64(q.step);
    w.bytes(q.value.data(), q.value.size());
}

void write_typedef(const Store& s, TypeId t, Writer& w) {
    const TypeInfo& ti = s.type(t);
    w.u32(t);
    w.str(ti.name.view());
    w.u32(ti.version);
    w.u32(ti.size);
    w.u32(ti.align);
    w.u32(ti.flags);
    w.u8(uint8_t(ti.storage));
    w.str(ti.source.p ? ti.source.view() : std::string_view{});
    w.u32(uint32_t(ti.fields.size()));
    for (const FieldInfo& f : ti.fields) {
        w.str(f.name.view());
        w.u32(f.offset);
        w.u32(f.size);
        w.u32(f.count);
        w.u8(uint8_t(f.kind));
        w.u8(uint8_t(f.delivery));
    }
    w.bytes(ti.defaults.data, ti.defaults.n);
}

void round_floats(const TypeInfo& t, std::byte* value, float precision) {
    if (precision <= 0) return;
    for (const FieldInfo& f : t.fields)
        for (uint32_t k = 0; k < f.count; ++k) {
            if (f.kind == Scalar::F32) {
                std::byte* p = value + f.offset + k * sizeof(float);
                float v;
                std::memcpy(&v, p, sizeof(v));
                v = std::round(v / precision) * precision;
                std::memcpy(p, &v, sizeof(v));
            } else if (f.kind == Scalar::F64) {
                std::byte* p = value + f.offset + k * sizeof(double);
                double v;
                std::memcpy(&v, p, sizeof(v));
                v = std::round(v / precision) * double(precision);
                std::memcpy(p, &v, sizeof(v));
            }
        }
}

bool live_type(const Store& s, const std::vector<uint64_t>* types, TypeId t) {
    return !types || types->empty() || std::binary_search(types->begin(), types->end(), uint64_t(s.to_wire(t)));
}

const std::vector<uint64_t>* ListCache::get(World& w, Hash128 h) {
    if (!h) return nullptr;
    if (auto it = lists_.find(h); it != lists_.end()) return &it->second;
    const auto* data = w.payloads().fetch(h, w.step_number());
    if (!data) return nullptr;
    std::vector<uint64_t> values(data->size() / sizeof(uint64_t));
    std::memcpy(values.data(), data->data(), values.size() * sizeof(uint64_t));
    return &lists_.emplace(h, std::move(values)).first->second;
}

TypeDesc read_typedef(Reader& r, TypeId& id) {
    TypeDesc d;
    id = r.u32();
    d.name = r.str();
    d.version = r.u32();
    d.size = r.u32();
    d.align = r.u32();
    d.flags = r.u32();
    d.storage = Storage(r.u8());
    d.source = r.str();
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        FieldDesc f;
        f.name = r.str();
        f.offset = r.u32();
        f.size = r.u32();
        f.count = r.u32();
        f.kind = Scalar(r.u8());
        f.delivery = Delivery(r.u8());
        d.fields.push_back(std::move(f));
    }
    auto [p, size] = r.bytes();
    if (!r.failed() && size) d.defaults.assign(p, p + size);
    return d;
}

void IdSet::set(Id id, bool on) {
    uint64_t key = id.v >> kPageShift, bit = uint64_t(1) << (id.v % kWordBits);
    size_t i = find(key);
    if (on) {
        if (i == kNone) i = insert(key);
        bits_[i][word_of(id)] |= bit;
        return;
    }
    if (i == kNone) return;
    bits_[i][word_of(id)] &= ~bit;
    if (std::all_of(bits_[i].begin(), bits_[i].end(), [](uint64_t w) { return !w; })) erase_at(i);
}

void IdSet::clear() {
    keys_.clear();
    bits_.clear();
    count_ = 0;
}

// Linear probing at most half full, an emptied page leaving no tombstone.
size_t IdSet::insert(uint64_t key) {
    if ((count_ + 1) * 2 > keys_.size()) resize(std::max(kFirstSlots, keys_.size() * 2));
    size_t m = keys_.size() - 1, i = mix(key) & m;
    while (keys_[i] != kEmpty) i = (i + 1) & m;
    keys_[i] = key;
    ++count_;
    return i;
}

// Later pages of the run move back into the hole, keeping each reachable from its home slot.
void IdSet::erase_at(size_t i) {
    size_t m = keys_.size() - 1;
    for (size_t j = (i + 1) & m; keys_[j] != kEmpty; j = (j + 1) & m) {
        size_t home = mix(keys_[j]) & m;
        if (((j - home) & m) < ((j - i) & m)) continue;
        keys_[i] = keys_[j];
        bits_[i] = bits_[j];
        i = j;
    }
    keys_[i] = kEmpty;
    bits_[i] = Bits{};
    --count_;
}

void IdSet::resize(size_t slots) {
    std::vector<uint64_t> keys(slots, kEmpty);
    std::vector<Bits> bits(slots);
    keys.swap(keys_);
    bits.swap(bits_);
    count_ = 0;
    for (size_t k = 0; k < keys.size(); ++k)
        if (keys[k] != kEmpty) bits_[insert(keys[k])] = bits[k];
}

} // namespace sync
} // namespace dv
