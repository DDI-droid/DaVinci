#include "davinci/world.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#include "davinci/access.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

namespace dv {


void fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fputs("davinci: fatal: ", stderr);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    std::abort();
}

namespace detail {
uint32_t next_type_key() {
    static std::atomic<uint32_t> n{0};
    return n.fetch_add(1, std::memory_order_relaxed);
}
} // namespace detail

std::unique_ptr<World> World::create(uint16_t device, size_t reserve) {
    Arena* a = Arena::create_private(reserve);
    Store* s = Store::create(a, device);
    a->root = s;
    auto w = std::make_unique<World>(s);
    w->owned_arena_ = a;
    if (a->reserved() < reserve)
        w->report("arena: asked for %zu MB of address, got %zu MB; columns grow in place up to %zu MB", reserve >> 20, a->reserved() >> 20,
                  a->reserved() >> 28);
    return w;
}

World::World(Store* s) : s_(s) {
    on_error = [](const std::string& m) { std::fprintf(stderr, "davinci: %s\n", m.c_str()); };
}

World::~World() {
    payloads_.reset();
    if (owned_arena_) Arena::destroy(owned_arena_);
}

Payloads& World::payloads() {
    if (!payloads_) {
        payloads_ = std::make_unique<Payloads>();
        payloads_->track(*this);
    }
    return *payloads_;
}

void World::report(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (on_error) on_error(buf);
}

// A lookup by C++ type finds the board's entry for that name and layout, whatever storage it was registered with.
TypeId World::resolve(uint32_t key, TypeDesc (*describe_fn)()) {
    TypeDesc d = describe_fn();
    TypeId t = s_->find_type(d.name);
    if (t == kNoType || s_->type(t).layout_hash != layout_hash(d)) t = deferred_ ? queue_type(d, key) : component(d);
    remember(key, describe_fn, t);
    return type_cache_[key];
}

TypeId World::bound_or_queued(const TypeDesc& d, uint32_t key) {
    TypeId t = s_->find_type(d.name);
    if (t != kNoType && s_->type(t).layout_hash == layout_hash(d)) return t;
    return queue_type(d, key);
}

// A layout queued already this turn keeps its placeholder.
TypeId World::queue_type(const TypeDesc& d, uint32_t key) {
    uint64_t lh = layout_hash(d);
    for (auto [p, at] : queued_types_)
        if (structure_[at].desc.name == d.name && layout_hash(structure_[at].desc) == lh) return p;
    StructChange& c = queue(StructChange::Kind::Register, {}, {}, placeholder(key));
    c.desc = d;
    queued_types_.push_back({c.type, structure_.size() - 1});
    return c.type;
}

const TypeDesc* World::queued_type(TypeId p) const {
    if (!deferred_) return nullptr;
    for (auto [q, at] : queued_types_)
        if (q == p) return &structure_[at].desc;
    return nullptr;
}

bool World::sized(TypeId t, uint32_t& size) const {
    if (t < s_->meta.n && !dead(t)) {
        size = s_->meta[t].size;
        return true;
    }
    const TypeDesc* d = queued_type(t);
    if (d) size = d->size;
    return d != nullptr;
}

void World::remember(uint32_t key, TypeDesc (*describe_fn)(), TypeId t) {
    if (key >= type_cache_.size()) {
        type_cache_.resize(key + 1, kNoType);
        describers_.resize(key + 1, nullptr);
    }
    type_cache_[key] = t == kNoType ? placeholder(key) : t;
    describers_[key] = describe_fn;
}

// A new layout for a name already in use becomes the next version, and this device's values are converted to it.
TypeId World::component(const TypeDesc& d) {
    if (deferred_) return bound_or_queued(d, detail::next_type_key());
    TypeId latest = s_->find_type(d.name);
    if (follows_registry_ && !(d.flags & kTypeNoSync)) {
        if (latest != kNoType && s_->type(latest).layout_hash == layout_hash(d)) return latest;
        if (!s_->local_of.n) return kNoType;
        if (latest == kNoType) report("type %s is not on this board; the node defines every synced type", d.name.c_str());
        else report("type %s here differs from the board's; it is not bound", d.name.c_str());
        return kNoType;
    }
    TypeId t = s_->register_type(d);
    const TypeInfo& ti = s_->type(t);
    if (ti.flags & kTypeDead) {
        report("type %s: this layout could not be installed earlier; it is not bound", d.name.c_str());
        return kNoType;
    }
    if (ti.next_version != kNoType) {
        report("type %s v%u has a newer layout on this board (v%u); this code's layout is not bound", d.name.c_str(), ti.version,
               s_->type(s_->latest_version(t)).version);
        return kNoType;
    }
    if (latest != kNoType && t != latest && ti.layout_hash != s_->type(latest).layout_hash) {
        if (iterating_) {
            reshape_defaults_.push_back(d.defaults);
            cmds_.push_back({CmdKind::Reshape, t, {}, {}, {}, latest, uint32_t(reshape_defaults_.size() - 1), false});
        } else if (!reshape(latest, t, d.defaults)) {
            return kNoType;
        }
    } else if (ti.storage != d.storage || (ti.flags & ~uint32_t(kTypeTag)) != (d.flags & ~uint32_t(kTypeTag))) {
        report("type %s was registered earlier with other storage or flags; the earlier ones apply", d.name.c_str());
    }
    return t;
}

void World::rebind_types() {
    for (uint32_t key = 0; key < type_cache_.size(); ++key) {
        TypeId was = type_cache_[key];
        if (!unbound(was) || key >= describers_.size() || !describers_[key]) continue;
        type_cache_[key] = kNoType;
        TypeId now = resolve(key, describers_[key]);
        if (now != was) move_observers(was, now);
    }
}

void World::move_observers(TypeId from, TypeId to) {
    for (auto* map : {&on_event_, &on_add_, &on_remove_, &on_set_}) {
        auto it = map->find(from);
        if (it == map->end()) continue;
        std::deque<Observer> moving = std::move(it->second);
        map->erase(it);
        std::deque<Observer>& dst = (*map)[to];
        for (Observer& o : moving) dst.push_back(std::move(o));
    }
}

bool World::convert_owned(TypeId from, TypeId to) {
    const TypeInfo& b = s_->type(to);
    std::vector<std::byte> defaults(b.defaults.data, b.defaults.data + b.defaults.n);
    return reshape(from, to, defaults);
}

// Converts this device's values of `from` to `to` by field name; other owners convert theirs. All or nothing.
bool World::reshape(TypeId from, TypeId to, const std::vector<std::byte>& defaults) {
    TypeId t_auth = type<Authority>();
    const TypeInfo& a = s_->type(from);
    const TypeInfo& b = s_->type(to);
    std::vector<Id> ids;
    std::vector<std::byte> values;
    auto owned = [&](Id id) {
        auto* au = static_cast<const Authority*>(t_auth < s_->meta.n ? s_->get(id, t_auth) : nullptr);
        return (au ? au->device : id.device()) == s_->device;
    };
    auto take = [&](Id id) {
        if (!owned(id)) return true;
        std::vector<std::byte> v(b.size);
        if (defaults.size() == b.size) v = defaults;
        if (b.size && !convert_by_name(a, s_->get(id, from), b, v.data())) return false;
        ids.push_back(id);
        values.insert(values.end(), v.begin(), v.end());
        return true;
    };
    bool ok = true;
    if (a.pool >= 0) {
        const Pool& p = s_->pools[size_t(a.pool)];
        for (uint32_t i = 0; i < p.count && ok; ++i) ok = take(p.owner[i]);
    } else {
        for (uint32_t ti = 1; ti < s_->tables.n && ok; ++ti)
            if (s_->table_has(ti, from))
                for (uint32_t r = 0; r < s_->tables[ti].rows && ok; ++r) ok = take(s_->tables[ti].ids[r]);
    }
    if (!ok) {
        report("type %s: values cannot be converted to the new layout; nothing was changed", a.name.p);
        s_->types[from].next_version = kNoType;
        s_->types[to].flags |= kTypeDead;
        for (uint32_t key = 0; key < type_cache_.size(); ++key)
            if (type_cache_[key] == to) type_cache_[key] = placeholder(key);
        return false;
    }
    for (size_t i = 0; i < ids.size(); ++i) {
        s_->add(ids[i], to, b.size ? values.data() + i * b.size : nullptr);
        s_->remove(ids[i], from);
    }
    return true;
}

Id World::create(Id parent) {
    if (!may_adopt(parent)) return Id{};
    if (!deferred_ && !iterating_) return s_->create(parent);
    Id id = s_->new_id();
    create_later(id, parent);
    return id;
}

bool World::create_with_id(Id id, Id parent) {
    if (!id.counter() || s_->alive(id) || !may_adopt(parent)) return false;
    if (!deferred_ && !iterating_) return s_->create_with_id(id, parent);
    create_later(id, parent);
    return true;
}

void World::create_later(Id id, Id parent) {
    if (deferred_) queue(StructChange::Kind::Create, id, parent);
    else cmds_.push_back({CmdKind::Create, kNoType, id, parent, {}, 0, 0, false});
}

void World::set_deferred(bool on) {
    DV_CHECK(!iterating_, "set_deferred: not while a query iterates");
    flush();
    deferred_ = on;
}

std::vector<StructChange> World::take_structure() {
    queued_types_.clear();
    return std::exchange(structure_, {});
}

StructChange& World::queue(StructChange::Kind kind, Id id, Id parent, TypeId type) {
    StructChange& c = structure_.emplace_back();
    c.kind = kind;
    c.id = id;
    c.parent = parent;
    c.type = type;
    return c;
}

bool World::destroy(Handle h) {
    if (!may_write(h, kNoType)) return route(ReqOp::Destroy, h.id, kNoType);
    if (!owner_allowed(ReqOp::Destroy, h.id, kNoType)) return false;
    if (deferred_) queue(StructChange::Kind::Destroy, h.id);
    else if (!iterating_) s_->destroy(h);
    else cmds_.push_back({CmdKind::Destroy, kNoType, h.id, {}, {}, 0, 0, false});
    return true;
}

// Mid-iteration, a non-structural write runs at once unless writes are queued; a deferred world writes in place.
bool World::set_raw(Handle h, TypeId t, const void* value) {
    uint32_t size = 0;
    if (!sized(t, size)) {
        report("write of an unbound type to %llx ignored", (unsigned long long)h.id.v);
        return false;
    }
    uint32_t s = s_->slot_of(h);
    if (!may_write_at(s, h.id, t)) {
        if (!allowed(ReqOp::Set, h.id, t)) return false;
        Request& q = pending_set(h.id, t);
        if (value && size) std::memcpy(q.value.data(), value, size);
        q.written = 1;
        return true;
    }
    if (!owner_allowed(ReqOp::Set, h.id, t)) return false;
    if (!deferred_ && !iterating_) {
        if (!s) return false;
        s_->add(Handle{h.id, s}, t, value);
        return true;
    }
    if ((deferred_ || cmds_.empty()) && s_->get_at(s, t)) {
        s_->add(Handle{h.id, s}, t, value);
        return true;
    }
    const auto* bytes = static_cast<const std::byte*>(value);
    if (deferred_) {
        StructChange& c = queue(StructChange::Kind::Set, h.id, {}, t);
        c.has_value = value != nullptr;
        if (value) c.value.assign(bytes, bytes + size);
        return true;
    }
    Cmd c{CmdKind::Set, t, h.id, {}, {}, uint32_t(cmd_data_.size()), size, value != nullptr};
    if (value && size) cmd_data_.insert(cmd_data_.end(), bytes, bytes + size);
    cmds_.push_back(c);
    return true;
}

bool World::remove_raw(Handle h, TypeId t) {
    if (t < s_->meta.n && !may_write(h, t)) return route(ReqOp::Remove, h.id, t);
    if (!owner_allowed(ReqOp::Remove, h.id, t)) return false;
    if (deferred_) queue(StructChange::Kind::Remove, h.id, {}, t);
    else if (!iterating_) s_->remove(h, t);
    else cmds_.push_back({CmdKind::Remove, t, h.id, {}, {}, 0, 0, false});
    return true;
}

bool World::set_parent(Handle h, Handle parent) {
    if (!may_write(h, kNoType)) return route(ReqOp::Parent, h.id, kNoType, parent.id);
    if (!owner_allowed(ReqOp::Parent, h.id, kNoType, parent.id)) return false;
    if (deferred_) queue(StructChange::Kind::Parent, h.id, parent.id);
    else if (!iterating_) return s_->set_parent(h, parent);
    else cmds_.push_back({CmdKind::Parent, kNoType, h.id, parent.id, {}, 0, 0, false});
    return true;
}

TypeId World::authority_type() {
    if (t_auth_ == kNoType && auth_checked_ != s_->type_count()) {
        auth_checked_ = s_->type_count();
        t_auth_ = s_->find_type(Reflect<Authority>::name);
    }
    return t_auth_;
}

uint16_t World::owner_at(uint32_t slot, Id id) {
    TypeId ta = authority_type();
    if (ta != kNoType)
        if (auto* a = static_cast<const Authority*>(s_->get_at(slot, ta))) return a->device;
    return id.device();
}

// Only the owner writes an element's synced state; the node alone writes Authority; local-only types are free.
bool World::may_write_at(uint32_t slot, Id id, TypeId t) {
    if (!slot) return true;
    if (t != kNoType && (t >= s_->meta.n || (s_->types[t].flags & kTypeNoSync))) return true;
    if (t != kNoType && t == authority_type() && s_->device == kNodeDevice) return true;
    return owner_at(slot, id) == s_->device;
}

bool World::allowed(ReqOp op, Id target, TypeId t, Id parent) { return access_allows(*this, op, target, t, parent, s_->device); }

// Local-only types stay free, and the node holds every right.
bool World::owner_allowed(ReqOp op, Id id, TypeId t, Id parent) {
    if (s_->device == kNodeDevice) return true;
    if (t != kNoType && (t >= s_->meta.n || (s_->types[t].flags & kTypeNoSync))) return true;
    return allowed(op, id, t, parent);
}

// Whether this device may add a child to the parent, or to the root when parentless.
bool World::may_adopt(Id parent) { return may_add_child(*this, parent, s_->device); }

// The owner hears an event at once; elsewhere it goes to the owner under Access; a deferred world sends all on.
bool World::send_raw(Handle target, TypeId t, const void* data, size_t size) {
    uint32_t want = 0;
    if (!sized(t, want) || size != want) {
        report("event of an unbound type to %llx ignored", (unsigned long long)target.id.v);
        return false;
    }
    uint32_t slot = s_->slot_of(target);
    if (!slot && !deferred_) return false;
    if (!allowed(ReqOp::Event, target.id, t)) return false;
    if (!deferred_ && owner_at(slot, target.id) == s_->device) {
        emit_raw(t, target.id, data, size);
        return true;
    }
    Request& q = queue_request(ReqOp::Event, target.id, t);
    q.value.assign(static_cast<const std::byte*>(data), static_cast<const std::byte*>(data) + size);
    return true;
}

// A write Access allows goes to the owner; one it refuses is false, with nothing sent.
bool World::route(ReqOp op, Id target, TypeId type, Id parent) {
    if (!allowed(op, target, type, parent)) return false;
    queue_request(op, target, type, parent);
    return true;
}

std::vector<std::byte>& World::refused_value(TypeId t) {
    std::vector<std::byte>& v = refused_[t];
    if (v.empty()) v.resize(std::max<uint32_t>(s_->meta[t].size, 1));
    return v;
}

Request& World::queue_request(ReqOp op, Id target, TypeId type, Id parent, uint16_t device) {
    if (op != ReqOp::Set) {
        auto lo = pending_sets_.lower_bound({target.v, 0});
        pending_sets_.erase(lo, pending_sets_.lower_bound({target.v + 1, 0}));
    }
    Request& q = requests_.emplace_back();
    q.id = next_request_++;
    q.op = op;
    q.target = target;
    q.type = type;
    q.parent = parent;
    q.device = device;
    q.step = board_step();
    TypeId ta = authority_type();
    if (auto* a = ta != kNoType ? static_cast<const Authority*>(s_->get(target, ta)) : nullptr) q.number = a->number;
    return q;
}

// A Set queued this step takes later writes of the same component, so one request carries the last value.
Request& World::pending_set(Id id, TypeId t) {
    auto it = pending_sets_.find({id.v, t});
    if (it != pending_sets_.end()) return requests_[it->second];
    pending_sets_[{id.v, t}] = requests_.size();
    Request& q = queue_request(ReqOp::Set, id, t);
    uint32_t size = s_->meta[t].size;
    q.value.assign(size, std::byte{0});
    if (const void* cur = s_->get(id, t); cur && size) std::memcpy(q.value.data(), cur, size);
    q.written = 0;
    return q;
}

void World::set_delivery(TypeId t, std::string_view field, Delivery d) {
    if (follows_registry_) return report("delivery of %s is set on the node, which owns the registry", t < s_->meta.n ? s_->type(t).name.p : "a type");
    s_->set_delivery(t, field, d);
}

// One request names the whole group after its mode and wait; a deferred world may move elements its turn created.
bool World::move(std::span<const Id> ids, uint16_t device, Handover mode, float wait_seconds) {
    if (ids.empty() || this->device() != kNodeDevice || !(wait_seconds >= 0)) return false;
    for (Id id : ids)
        if ((!deferred_ && !s_->alive(id)) || !allowed(ReqOp::Move, id)) return false;
    Request& q = queue_request(ReqOp::Move, ids.front(), kNoType, {}, device);
    uint32_t wait_ms = uint32_t(std::min(double(wait_seconds) * 1000.0, double(UINT32_MAX)));
    q.value.resize(kMoveHeader + ids.size() * sizeof(uint64_t));
    q.value[0] = std::byte(mode);
    std::memcpy(q.value.data() + 1, &wait_ms, sizeof(wait_ms));
    for (size_t i = 0; i < ids.size(); ++i) std::memcpy(q.value.data() + kMoveHeader + i * sizeof(uint64_t), &ids[i].v, sizeof(uint64_t));
    return true;
}

std::vector<Request> World::take_requests() {
    std::vector<Request> out;
    out.reserve(requests_.size());
    for (Request& q : requests_)
        if (q.written) out.push_back(std::move(q));
    requests_.clear();
    pending_sets_.clear();
    return out;
}

Ownership World::ownership() {
    TypeId ta = authority_type();
    const Pool* p = ta < s_->meta.n && s_->meta[ta].pool >= 0 ? &s_->pools[size_t(s_->meta[ta].pool)] : nullptr;
    return Ownership{s_->device, p && p->count ? p : nullptr};
}

void World::touch(Handle h, TypeId t) {
    if (!may_write(h, t)) return report("touch of %llx ignored: another device owns it", (unsigned long long)h.id.v);
    if (!owner_allowed(ReqOp::Set, h.id, t)) return;
    s_->mark(h, t);
    s_->any_dirty = 1;
}

Id World::copy(Id id) { return copy(id, parent(id)); }

Id World::copy(Id id, Id parent) {
    if (!may_adopt(parent)) return Id{};
    if (!deferred_ && !iterating_) return s_->copy(id, parent);
    return copy_later(id, parent, s_->new_id());
}

Id World::copy_as(Id source, Id parent, Id root) {
    if (!root.counter() || s_->alive(root) || !may_adopt(parent)) return Id{};
    if (!deferred_ && !iterating_) return s_->copy(source, parent, root);
    return copy_later(source, parent, root);
}

Id World::copy_later(Id source, Id parent, Id root) {
    if (deferred_) queue(StructChange::Kind::Copy, root, parent).source = source;
    else cmds_.push_back({CmdKind::Copy, kNoType, source, parent, root, 0, 0, false});
    return root;
}

void World::apply_commands() {
    std::vector<Cmd> cmds;
    std::vector<std::byte> data;
    cmds.swap(cmds_);
    data.swap(cmd_data_);
    struct ClearDefaults {
        std::vector<std::vector<std::byte>>& v;
        ~ClearDefaults() { v.clear(); }
    } clear{reshape_defaults_};
    for (const Cmd& c : cmds) {
        switch (c.kind) {
        case CmdKind::Create: s_->create_with_id(c.id, s_->alive(c.other) ? c.other : Id{}); break;
        case CmdKind::Destroy: s_->destroy(c.id); break;
        case CmdKind::Set:
            if (dead(c.type)) report("write of %s to %llx ignored: its layout could not be installed", s_->type(c.type).name.p, (unsigned long long)c.id.v);
            else if (s_->alive(c.id)) s_->add(c.id, c.type, c.has_value ? data.data() + c.off : nullptr);
            break;
        case CmdKind::Remove:
            if (!dead(c.type)) s_->remove(c.id, c.type);
            break;
        case CmdKind::Parent: s_->set_parent(c.id, c.other); break;
        case CmdKind::Copy: s_->copy(c.id, c.other, c.extra); break;
        case CmdKind::Reshape: reshape(TypeId(c.off), c.type, reshape_defaults_[c.size]); break;
        }
    }
}

void World::system(std::string name, SystemFn fn, Author author) {
    DV_CHECK(!has_system(name), "system %s already exists", name.c_str());
    systems_.push_back(std::make_shared<System>(System{std::move(name), std::move(fn), author, true}));
}

void World::system_before(const std::string& before, std::string name, SystemFn fn, Author author) {
    DV_CHECK(!has_system(name), "system %s already exists", name.c_str());
    auto it = std::find_if(systems_.begin(), systems_.end(), [&](auto& s) { return s->name == before; });
    systems_.insert(it, std::make_shared<System>(System{std::move(name), std::move(fn), author, true}));
}

void World::system_after(const std::string& after, std::string name, SystemFn fn, Author author) {
    DV_CHECK(!has_system(name), "system %s already exists", name.c_str());
    auto it = std::find_if(systems_.begin(), systems_.end(), [&](auto& s) { return s->name == after; });
    systems_.insert(it == systems_.end() ? systems_.begin() : std::next(it), std::make_shared<System>(System{std::move(name), std::move(fn), author, true}));
}

void World::replace_system(const std::string& name, SystemFn fn) {
    for (auto& s : systems_)
        if (s->name == name) {
            auto copy = std::make_shared<System>(*s);
            copy->fn = std::move(fn);
            s = copy;
            return;
        }
    fatal("no system named %s", name.c_str());
}

void World::enable_system(const std::string& name, bool on) {
    for (auto& s : systems_)
        if (s->name == name) s->enabled = on;
}

void World::remove_hook(uint64_t id) {
    for (auto* hooks : {&step_begin_, &observer_round_})
        for (auto& [hid, fn] : *hooks)
            if (hid == id) fn = nullptr;
    for (auto& [hid, fn] : publish_)
        if (hid == id) fn = nullptr;
}

void World::remove_system(const std::string& name) {
    systems_.erase(std::remove_if(systems_.begin(), systems_.end(), [&](auto& s) { return s->name == name; }), systems_.end());
}

bool World::has_system(const std::string& name) const {
    for (auto& s : systems_)
        if (s->name == name) return true;
    return false;
}

void World::run_system(const std::string& name) {
    for (auto& sp : systems_) {
        if (sp->name != name || !sp->enabled) continue;
        std::shared_ptr<System> sys = sp;
        Author prev = author_;
        collect(prev);
        author_ = sys->author;
        sys->fn(*this);
        flush();
        collect(sys->author);
        author_ = prev;
        return;
    }
}

void World::remove_observer(const std::string& name) {
    for (auto* map : {&on_event_, &on_add_, &on_remove_, &on_set_})
        for (auto& [t, list] : *map)
            for (Observer& o : list)
                if (o.name == name) {
                    o.fn = nullptr;
                    o.name.clear();
                }
}

bool World::has_observer(const std::string& name) const {
    for (auto* map : {&on_event_, &on_add_, &on_remove_, &on_set_})
        for (auto& [t, list] : *map)
            for (const Observer& o : list)
                if (o.fn && o.name == name) return true;
    return false;
}

std::span<const Change> World::step_changes() {
    collect(author_);
    return changes_;
}

std::span<const LoggedOp> World::step_ops() {
    collect(author_);
    return ops_;
}

void World::emit_raw(TypeId t, Id id, const void* data, size_t size, uint64_t step) {
    size_t at = events_.size(), padded = align_up(size, 8);
    events_.resize(at + sizeof(EventHdr) + padded);
    EventHdr h{t, uint32_t(size), id, step};
    std::memcpy(events_.data() + at, &h, sizeof(h));
    std::memcpy(events_.data() + at + sizeof(EventHdr), data, size);
}

void World::collect(Author author) {
    if (author.device == kLocalDevice) author.device = s_->device;
    s_->drain_changes([&](Id id, TypeId t, const void*) { changes_.push_back({id, t, author}); });
    s_->drain_log([&](const StructOp& op) { ops_.push_back({op, author}); });
    if (!s_->orphans.n) return;
    if (t_parent_gone_ == kNoType) t_parent_gone_ = s_->find_type(Reflect<ParentGone>::name);
    s_->drain_orphans([&](const Orphan& o) {
        ParentGone e{o.parent};
        if (t_parent_gone_ != kNoType) emit_raw(t_parent_gone_, o.child, &e, sizeof(e));
    });
}

// Systems run from a snapshot of the list, so systems added during a step start next step.
void World::step() {
    Author base = author_;
    // Changes made since the last step belong to the world's own author, before any hook applies others' changes.
    collect(base);
    for (size_t i = 0; i < step_begin_.size(); ++i) {
        HookFn h = step_begin_[i].second;
        if (h) h(*this);
    }
    author_ = base;
    collect(base);
    std::vector<std::shared_ptr<System>> run = systems_;
    bool any = false;
    Author cur = base;
    for (auto& sys : run) {
        if (!sys->enabled) continue;
        if (any && !(sys->author == cur)) collect(cur);
        cur = sys->author;
        any = true;
        author_ = cur;
        sys->fn(*this);
        flush();
    }
    if (any) collect(cur);
    author_ = base;
    dispatch_observers();
    author_ = base;
    // Publish hooks see this step's changes; whatever they change themselves goes out with the next step.
    published_changes_.clear();
    published_ops_.clear();
    published_changes_.swap(changes_);
    published_ops_.swap(ops_);
    seen_ops_ = seen_changes_ = 0;
    for (size_t i = 0; i < publish_.size(); ++i) {
        PublishFn p = publish_[i].second;
        if (p) p(*this, published_changes_, published_ops_);
    }
    s_->give_back();
    ++s_->step;
}

// Changes are collected only when the next observer's author differs, so each change keeps its author.
void World::run_list(std::deque<Observer>& list, Id id, const void* data) {
    for (size_t i = 0, n = list.size(); i < n; ++i) {
        const Observer& o = list[i];
        if (!o.fn) continue;
        if (!(o.author == author_)) {
            collect(author_);
            author_ = o.author;
        }
        ObserverFn fn = o.fn;
        fn(*this, id, data);
        flush();
    }
}

void World::run_observers(std::unordered_map<TypeId, std::deque<Observer>>& map, TypeId t, Id id, const void* data) {
    auto it = map.find(t);
    if (it != map.end()) run_list(it->second, id, data);
}

// Cursors persist until step() clears the lists, so observers see each change and op once.
void World::dispatch_observers() {
    if (on_add_.empty() && on_remove_.empty() && on_set_.empty() && on_event_.empty() && observer_round_.empty()) {
        events_.clear();
        seen_ops_ = ops_.size();
        seen_changes_ = changes_.size();
        return;
    }
    size_t& ci = seen_changes_;
    size_t& oi = seen_ops_;
    for (int round = 0; round < 64; ++round) {
        size_t before = changes_.size() + ops_.size();
        if (!on_add_.empty() || !on_remove_.empty())
            for (; oi < ops_.size(); ++oi) {
                StructOp op = ops_[oi].op;
                if (op.op == Op::Add) run_observers(on_add_, op.type, op.id, nullptr);
                else if (op.op == Op::Remove) run_observers(on_remove_, op.type, op.id, nullptr);
                else if ((op.op == Op::Create || op.op == Op::Destroy) && op.type < s_->tables.n) {
                    auto& map = op.op == Op::Create ? on_add_ : on_remove_;
                    if (map.empty()) continue;
                    for (uint32_t i = 0; i < s_->tables[op.type].ntypes; ++i) run_observers(map, s_->tables[op.type].types[i], op.id, nullptr);
                }
            }
        oi = ops_.size();
        if (!on_set_.empty())
            for (; ci < changes_.size(); ++ci) {
                Change c = changes_[ci];
                auto it = on_set_.find(c.type);
                if (it == on_set_.end()) continue;
                std::deque<Observer>& list = it->second;
                for (size_t i = 0, n = list.size(); i < n; ++i) {
                    const void* d = s_->get(c.id, c.type);
                    if (!d) break;
                    const Observer& o = list[i];
                    if (!o.fn) continue;
                    if (!(o.author == author_)) {
                        collect(author_);
                        author_ = o.author;
                    }
                    ObserverFn fn = o.fn;
                    fn(*this, c.id, d);
                    flush();
                }
            }
        ci = changes_.size();
        events_work_.clear();
        events_work_.swap(events_);
        TypeId last_type = kNoType;
        std::deque<Observer>* list = nullptr;
        for (size_t at = 0; at < events_work_.size();) {
            EventHdr h;
            std::memcpy(&h, events_work_.data() + at, sizeof(h));
            const std::byte* payload = events_work_.data() + at + sizeof(EventHdr);
            at += sizeof(EventHdr) + align_up(h.size, 8);
            if (h.type != last_type) {
                auto it = on_event_.find(h.type);
                list = it == on_event_.end() ? nullptr : &it->second;
                last_type = h.type;
            }
            if (!list) continue;
            event_step_ = h.step;
            run_list(*list, h.id, payload);
            event_step_ = kNoEventStep;
        }
        events_work_.clear();
        for (size_t i = 0; i < observer_round_.size(); ++i) {
            HookFn h = observer_round_[i].second;
            if (h) h(*this);
        }
        collect(author_);
        if (changes_.size() + ops_.size() == before && events_.empty()) break;
    }
}

QueryBase::QueryBase(World* w, std::vector<TypeId> table_req, std::vector<TypeId> sparse_req)
    : w_(w), table_req_(std::move(table_req)), sparse_req_(std::move(sparse_req)) {}

void QueryBase::refresh() {
    Store& s = *w_->s_;
    for (; seen_ < s.tables.n; ++seen_)
        if (matches(uint32_t(seen_))) matched_.push_back(uint32_t(seen_));
}

bool QueryBase::matches(uint32_t ti) const {
    if (ti == 0) return false;
    const Store& s = *w_->s_;
    for (TypeId t : table_req_)
        if (!s.table_has(ti, t)) return false;
    for (TypeId t : table_excl_)
        if (s.table_has(ti, t)) return false;
    return true;
}

size_t QueryBase::count() {
    refresh();
    Store& s = *w_->s_;
    size_t n = 0;
    auto ok_sparse = [&](Id e) {
        for (TypeId t : sparse_req_)
            if (!s.pool_get(s.pools[s.meta[t].pool], e)) return false;
        for (TypeId t : sparse_excl_)
            if (s.pool_get(s.pools[s.meta[t].pool], e)) return false;
        return true;
    };
    for (uint32_t ti : matched_) {
        Table& tb = s.tables[ti];
        if (sparse_req_.empty() && sparse_excl_.empty()) n += tb.rows;
        else
            for (uint32_t r = 0; r < tb.rows; ++r) n += ok_sparse(tb.ids[r]);
    }
    return n;
}

} // namespace dv
