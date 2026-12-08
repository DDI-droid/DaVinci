#include "davinci/sync.hpp"

#include <xxhash.h>

#include <algorithm>

namespace dv {

void register_framework(World& w) {
    w.component<Placement>(Storage::Table);
    w.component<Authority>(Storage::Sparse, kTypeNoCopy);
    w.component<LogicOn>(Storage::Sparse);
    w.component<RenderOn>(Storage::Sparse);
    w.component<Viewer>(Storage::Sparse);
    w.component<Connection>(Storage::Sparse);
    w.component<Audience>(Storage::Sparse, kTypeNoSync);
    w.component<OverrideOf>(Storage::Sparse, kTypeNoSync);
    w.component<LiveSync>(Storage::Sparse);
    w.component<Transient>(Storage::Sparse, kTypeNoSave);
    w.component<ParentGone>(Storage::Sparse, kTypeNoSync | kTypeNoSave);
    w.component<StepRate>(Storage::Sparse);
}

namespace sync {

namespace {

// One direction of an in-process link.
struct Pipe {
    std::mutex m;
    std::vector<std::byte> data;
    bool up = true;
};

class LoopLink : public Link {
public:
    LoopLink(std::shared_ptr<Pipe> out, std::shared_ptr<Pipe> in) : out_(std::move(out)), in_(std::move(in)) {}
    bool send(const std::byte* p, size_t n) override {
        std::lock_guard<std::mutex> g(out_->m);
        if (!out_->up) return false;
        out_->data.insert(out_->data.end(), p, p + n);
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

private:
    std::shared_ptr<Pipe> out_, in_;
};

} // namespace

std::pair<std::unique_ptr<Link>, std::unique_ptr<Link>> loop_pair() {
    auto a = std::make_shared<Pipe>(), b = std::make_shared<Pipe>();
    return {std::make_unique<LoopLink>(a, b), std::make_unique<LoopLink>(b, a)};
}

void encode_element(World& w, Id id, Id override_el, Writer& out) {
    out.id(id);
    out.id(w.parent(id));
    size_t count_at = out.mark_u32();
    uint32_t n = 0;
    const Store& s = w.store();
    each_component(w, id, override_el, [&](TypeId t, const void* v, size_t size) {
        out.u32(s.to_wire(t));
        out.bytes(v, size);
        ++n;
    });
    out.patch_u32(count_at, n);
}

uint64_t hash_element(World& w, Id id, Id override_el, Writer& scratch) {
    scratch.clear();
    encode_element(w, id, override_el, scratch);
    return XXH3_64bits(scratch.buf().data(), scratch.size());
}

Id apply_element(World& w, Reader& r) {
    Store& s = w.store();
    Id id = r.id(), parent = r.id();
    uint32_t n = r.u32();
    if (r.failed() || !id) return Id{};
    if (!s.alive(id)) s.create_with_id(id, Id{});
    if (s.parent(id) != parent) s.set_parent(id, s.alive(parent) ? parent : Id{});
    std::vector<TypeId> present;
    present.reserve(n);
    std::vector<std::byte> buf;
    for (uint32_t i = 0; i < n && !r.failed(); ++i) {
        TypeId wire = r.u32();
        auto [p, size] = r.bytes();
        if (r.failed()) break;
        TypeId t = s.from_wire(wire);
        if (t >= s.meta.n || size != s.meta[t].size) {
            w.report("sync: component %u of %llx arrived with %zu bytes, which does not match this board; skipped", wire, (unsigned long long)id.v, size);
            continue;
        }
        const void* v = p;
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
    }
    w.bytes(ti.defaults.data, ti.defaults.n);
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
        d.fields.push_back(std::move(f));
    }
    auto [p, size] = r.bytes();
    if (!r.failed() && size) d.defaults.assign(p, p + size);
    return d;
}

} // namespace sync
} // namespace dv
