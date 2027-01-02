#include "davinci/world.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
#include "davinci/step_reads.hpp"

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
    const uint32_t key = n.fetch_add(1, std::memory_order_relaxed);
    DV_CHECK(key < kMaxTypeKeys, "more than %u C++ component types in one process", kMaxTypeKeys);
    return key;
}

uint32_t next_list_key() {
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
    beside_.reset();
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

void World::set_session_step(uint64_t step) {
    {
        std::lock_guard<std::mutex> g(session_m_);
        session_step_ = step;
    }
    session_cv_.notify_all();
}

void World::wait_session_step(uint64_t step) {
    std::unique_lock<std::mutex> g(session_m_);
    session_cv_.wait(g, [&] { return session_step_ >= step; });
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
    const bool found = t != kNoType && s_->type(t).layout_hash == layout_hash(d);
    // Beside other systems a type is only looked up, and the step's thread notes and registers it after them; no entity has one that isn't found.
    if (together_) {
        std::lock_guard<std::mutex> g(asked_m_);
        asked_.try_emplace(d.name, key, describe_fn);
        return found ? t : placeholder(key);
    }
    if (!found) t = deferred_ ? queue_type(d, key) : component(d);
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

TypeDesc World::described(TypeId t) const {
    const auto key = std::find(type_cache_.begin(), type_cache_.end(), t) - type_cache_.begin();
    return describers_.at(size_t(key))();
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
    if (key >= describers_.size()) describers_.resize(key + 1, nullptr);
    const TypeId now = t == kNoType ? placeholder(key) : t;
    if (type_cache_[key] != now) list_cache_.clear();
    if (type_cache_[key] != kNoType && type_cache_[key] != now) ++code_version_;
    type_cache_[key] = now;
    describers_[key] = describe_fn;
}

// A new layout for a name already in use becomes the next version, and this device's values are converted to it.
TypeId World::component(const TypeDesc& d) {
    // A placeholder for a description stands past those of the C++ types.
    static std::atomic<uint32_t> described{detail::kMaxTypeKeys};
    if (deferred_) return bound_or_queued(d, described.fetch_add(1, std::memory_order_relaxed));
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
    for (uint32_t key = 0; key < describers_.size(); ++key) {
        TypeId was = type_cache_[key];
        if (!unbound(was) || !describers_[key]) continue;
        type_cache_[key] = kNoType;
        TypeId now = resolve(key, describers_[key]);
        if (now == was) continue;
        move_observers(was, now);
        ++code_version_;
    }
}

void World::move_observers(TypeId from, TypeId to) {
    for (ObserversByType& by_type : observers_) {
        const auto moving = by_type.find(from);
        if (moving == by_type.end()) continue;
        ObserverList list = std::move(moving->second);
        by_type.erase(moving);
        for (auto& o : list) {
            o->type = to;
            prepare(o->hears, to);
            by_type[to].push_back(std::move(o));
        }
    }
}

bool World::convert_values(TypeId from, TypeId to) {
    const TypeInfo& b = s_->type(to);
    std::vector<std::byte> defaults(b.defaults.data, b.defaults.data + b.defaults.n);
    return reshape(from, to, defaults);
}

// Converts every value of `from` to `to` by field name. All or nothing.
bool World::reshape(TypeId from, TypeId to, const std::vector<std::byte>& defaults) {
    const TypeInfo& a = s_->type(from);
    const TypeInfo& b = s_->type(to);
    std::vector<Id> ids;
    std::vector<std::byte> values;
    auto take = [&](Id id) {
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
        forget_lists();
        for (uint32_t key = 0; key < describers_.size(); ++key)
            if (type_cache_[key] == to) type_cache_[key] = placeholder(key);
        ++code_version_;
        return false;
    }
    for (size_t i = 0; i < ids.size(); ++i) {
        s_->add(ids[i], to, b.size ? values.data() + i * b.size : nullptr);
        s_->remove(ids[i], from);
    }
    return true;
}

void World::forget_lists() {
    s_->forget_lists();
    list_cache_.clear();
}

Id World::create_raw(Id parent, std::span<const ComponentValue> values, uint32_t list_key) {
    const uint32_t list = deferred_ || iterating_ ? 0 : s_->list_of(values);
    if (!list) return create_raw(parent, values);
    if (list_key >= list_cache_.size()) list_cache_.resize(list_key + 1);
    list_cache_[list_key] = list;
    return s_->create(parent, list, values.data());
}

Id World::create_raw(Id parent, std::span<const ComponentValue> values) {
    if (!deferred_ && !iterating_)
        if (const uint32_t list = s_->list_of(values)) return s_->create(parent, list, values.data());
    const Id id = s_->new_id();
    create_with_id(id, parent, values);
    return id;
}

bool World::create_with_id(Id id, Id parent, std::span<const ComponentValue> values) {
    if (!id.counter() || s_->alive(id)) return false;
    const bool now = !deferred_ && !iterating_;
    if (now ? !s_->list_of(values) : !all_given(values)) {
        create_with_id(id, parent);
        for (const ComponentValue& v : values) set_raw(id, v.type, v.value);
        return true;
    }
    if (now) return s_->create_with_id(id, parent, values);
    create_later(id, parent, values);
    return true;
}

bool World::all_given(std::span<const ComponentValue> values) const {
    uint32_t size = 0;
    return std::all_of(values.begin(), values.end(), [&](const ComponentValue& v) { return sized(v.type, size) && (v.value || !size); });
}

// Mid-iteration the values are queued as sets right after the entity, which is made with them.
void World::create_later(Id id, Id parent, std::span<const ComponentValue> values) {
    if (!deferred_) {
        cmds_.push_back({CmdKind::Create, kNoType, id, parent, {}, 0, uint32_t(values.size()), false});
        for (const ComponentValue& v : values) set_raw(id, v.type, v.value);
        return;
    }
    Writer w;
    for (const ComponentValue& v : values) {
        uint32_t size = 0;
        sized(v.type, size);
        w.u32(v.type);
        w.bytes(v.value, size);
    }
    queue(StructChange::Kind::Create, id, parent).value = std::move(w.buf());
}

void World::set_deferred(bool on) {
    DV_CHECK(!iterating_, "set_deferred: not while a query iterates");
    flush();
    end_turn();
    deferred_ = on;
}

std::vector<StructChange> World::take_structure() {
    queued_types_.clear();
    removed_.clear();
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
    const Store::Seat seat = s_->seat_of(h);
    if (deferred_) return set_in_turn(h, seat, t, value, size);
    if (!iterating_) {
        if (!*seat.place) return false;
        s_->add(h, seat, t, value);
        return true;
    }
    if (cmds_.empty() && s_->get(seat, t)) {
        s_->add(h, seat, t, value);
        return true;
    }
    const auto* bytes = static_cast<const std::byte*>(value);
    Cmd c{CmdKind::Set, t, h.id, {}, {}, uint32_t(cmd_data_.size()), value ? size : 0, value != nullptr};
    if (c.size) cmd_data_.insert(cmd_data_.end(), bytes, bytes + size);
    cmds_.push_back(c);
    return true;
}

// One that is there when a queued change is applied keeps its value too.
bool World::add_raw(Handle h, TypeId t, const void* start) {
    if (s_->has(h.id, t) && !removed_in_turn(h.id, t)) return set_raw(h, t, nullptr);
    if (!set_raw(h, t, start)) return false;
    if (deferred_) structure_.back().has_value = false;
    else if (iterating_) cmds_.back().has_value = false;
    return true;
}

// Agents' code: a value the entity has is written in place, if it is different; a new component is queued, also one that this turn removed.
bool World::set_in_turn(Handle h, Store::Seat seat, TypeId t, const void* value, uint32_t size) {
    if (const void* now = s_->get(seat, t); now && !queues_all_ && !removed_in_turn(h.id, t)) {
        if (value && !same_value(s_->type(t), now, value)) s_->add(h, seat, t, value);
        return true;
    }
    StructChange& c = queue(StructChange::Kind::Set, h.id, {}, t);
    c.has_value = value != nullptr;
    if (const auto* bytes = static_cast<const std::byte*>(value)) c.value.assign(bytes, bytes + size);
    return true;
}

bool World::remove_raw(Handle h, TypeId t) {
    if (deferred_) {
        queue(StructChange::Kind::Remove, h.id, {}, t);
        removed_.insert({h.id.v, t});
    } else if (!iterating_) s_->remove(h, t);
    else cmds_.push_back({CmdKind::Remove, t, h.id, {}, {}, 0, 0, false});
    return true;
}

bool World::set_parent(Handle h, Handle parent) {
    if (deferred_) queue(StructChange::Kind::Parent, h.id, parent.id);
    else if (!iterating_) return s_->set_parent(h, parent);
    else cmds_.push_back({CmdKind::Parent, kNoType, h.id, parent.id, {}, 0, 0, false});
    return true;
}

// The event is heard here; a deferred world queues it for the process that owns the store, which emits it.
bool World::send_raw(Handle target, TypeId t, const void* data, size_t size) {
    uint32_t want = 0;
    if (!sized(t, want) || size != want) {
        report("event of an unbound type to %llx ignored", (unsigned long long)target.id.v);
        return false;
    }
    const auto* bytes = static_cast<const std::byte*>(data);
    if (deferred_) {
        StructChange& c = queue(StructChange::Kind::Event, target.id, {}, t);
        c.has_value = true;
        c.value.assign(bytes, bytes + size);
        return true;
    }
    if (!s_->alive(target)) return false;
    emit_raw(t, target.id, data, size);
    return true;
}

void World::set_delivery(TypeId t, std::string_view field, Delivery d) {
    if (follows_registry_) return report("delivery of %s is set on the node, which owns the registry", t < s_->meta.n ? s_->type(t).name.p : "a type");
    s_->set_delivery(t, field, d);
}

void World::touch(Handle h, TypeId t) { s_->mark(h, t); }

Id World::copy(Id id) {
    if (!deferred_ && !iterating_) return s_->copy(id, parent(id));
    return copy_later(id, {}, s_->new_id(), /*twin=*/true);
}

Id World::copy(Id id, Id parent) {
    if (!deferred_ && !iterating_) return s_->copy(id, parent);
    return copy_later(id, parent, s_->new_id());
}

Id World::copy_as(Id source, Id parent, Id root) {
    if (!root.counter() || s_->alive(root)) return Id{};
    if (!deferred_ && !iterating_) return s_->copy(source, parent, root);
    return copy_later(source, parent, root);
}

// A twin's parent is known only when its source has been made.
Id World::copy_later(Id source, Id parent, Id root, bool twin) {
    if (deferred_) queue(twin ? StructChange::Kind::Twin : StructChange::Kind::Copy, root, parent).source = source;
    else cmds_.push_back({twin ? CmdKind::Twin : CmdKind::Copy, kNoType, source, parent, root, 0, 0, false});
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
    // The value of a queued set, one it only starts with if the entity has none; no set at all, with a report, when its type died in the meantime.
    auto value_of = [&](const Cmd& c) -> std::optional<ComponentValue> {
        if (!dead(c.type)) return ComponentValue{c.type, c.has_value || (c.size && !s_->has(c.id, c.type)) ? data.data() + c.off : nullptr};
        report("write of %s to %llx ignored: its layout could not be installed", s_->type(c.type).name.p, (unsigned long long)c.id.v);
        return std::nullopt;
    };
    std::vector<ComponentValue> values;
    for (size_t i = 0; i < cmds.size(); ++i) {
        const Cmd& c = cmds[i];
        switch (c.kind) {
        case CmdKind::Create:
            values.clear();
            for (uint32_t n = c.size; n > 0; --n)
                if (const auto v = value_of(cmds[++i])) values.push_back(*v);
            s_->create_with_id(c.id, s_->alive(c.other) ? c.other : Id{}, values);
            break;
        case CmdKind::Destroy: s_->destroy(c.id); break;
        case CmdKind::Set:
            if (const auto v = value_of(c); v && s_->alive(c.id)) s_->add(c.id, v->type, v->value);
            break;
        case CmdKind::Remove:
            if (!dead(c.type)) s_->remove(c.id, c.type);
            break;
        case CmdKind::Parent: s_->set_parent(c.id, c.other); break;
        case CmdKind::Copy: s_->copy(c.id, c.other, c.extra); break;
        case CmdKind::Twin: s_->copy(c.id, s_->parent(c.id), c.extra); break;
        case CmdKind::Reshape: reshape(TypeId(c.off), c.type, reshape_defaults_[c.size]); break;
        }
    }
}

namespace {
// DaVinci's own systems outside Systems, in the order they run.
constexpr std::pair<World::Phase, const char*> kLibraryOrder[] = {
    {World::Phase::Receive, "dv.code_process"},
    {World::Phase::Receive, "dv.order.made"},
    {World::Phase::Receive, "dv.network"},
    {World::Phase::Receive, "dv.sync"},
    {World::Phase::Receive, "dv.receive_events"},
    {World::Phase::Receive, "dv.processes"},
    {World::Phase::Receive, "dv.devices"},
    {World::Phase::Observers, "dv.sync.stamp"},
    {World::Phase::Observers, "dv.code_process.observers"},
    {World::Phase::Observers, "dv.share"},
    {World::Phase::Publish, "dv.payloads"},
    {World::Phase::Publish, "dv.text.changed"},
    {World::Phase::Publish, "dv.derive"},
    {World::Phase::Publish, "dv.save"},
    {World::Phase::Publish, "dv.sync.send"},
    {World::Phase::Publish, "dv.send_events"},
    {World::Phase::Publish, "dv.scene"},
    {World::Phase::Publish, "dv.render"},
};
} // namespace

namespace {

template <class T> T read_as(const std::byte* at) {
    T v;
    std::memcpy(&v, at, sizeof(T));
    return v;
}

std::string number(const char* format, auto value) {
    char buf[40];
    std::snprintf(buf, sizeof(buf), format, value);
    return buf;
}

std::string value_text(Scalar kind, const std::byte* at) {
    switch (kind) {
    case Scalar::F32: return number("%g", double(read_as<float>(at)));
    case Scalar::F64: return number("%g", read_as<double>(at));
    case Scalar::I8: return std::to_string(read_as<int8_t>(at));
    case Scalar::I16: return std::to_string(read_as<int16_t>(at));
    case Scalar::I32: return std::to_string(read_as<int32_t>(at));
    case Scalar::I64: return std::to_string(read_as<int64_t>(at));
    case Scalar::U8: return std::to_string(read_as<uint8_t>(at));
    case Scalar::U16: return std::to_string(read_as<uint16_t>(at));
    case Scalar::U32: return std::to_string(read_as<uint32_t>(at));
    case Scalar::U64: return std::to_string(read_as<uint64_t>(at));
    case Scalar::Bool: return read_as<uint8_t>(at) ? "true" : "false";
    case Scalar::Id: return std::to_string(read_as<Id>(at).v);
    case Scalar::Hash128: return number("%016llx", (unsigned long long)read_as<Hash128>(at).hi) + number("%016llx", (unsigned long long)read_as<Hash128>(at).lo);
    case Scalar::Bytes: break;
    }
    return "?";
}

// Fields by name, those of one vector or struct together, as "pos 100 50 0".
std::string fields_text(const TypeInfo& type, const std::byte* value) {
    std::string out;
    std::string_view last;
    for (const FieldInfo& f : type.fields) {
        const std::string_view name = f.name.view(), group = name.substr(0, name.rfind('.'));
        if (group.size() == name.size() || group != last) out += (out.empty() ? "" : ", ") + std::string(group);
        last = group;
        for (uint32_t i = 0; i < f.count; ++i) out += " " + value_text(f.kind, value + f.offset + size_t(i) * f.size);
    }
    return out;
}

} // namespace

std::string describe(World& w, Id id) {
    const Store& s = w.store();
    std::string out;
    for (TypeId t = 0; t < s.type_count(); ++t) {
        const auto* value = static_cast<const std::byte*>(s.get(id, t));
        if (!value) continue;
        out += (out.empty() ? "" : "\n") + std::string(s.type(t).name.view());
        if (s.type(t).fields.n) out += "{" + fields_text(s.type(t), value) + "}";
    }
    return out;
}

// A deferred world runs no systems, so what DaVinci's parts have the board's run has no place in it.
void library_system(World& w, const std::string& name, World::SystemFn fn) {
    if (w.deferred()) return;
    const auto* own = std::find_if(std::begin(kLibraryOrder), std::end(kLibraryOrder), [&](const auto& s) { return s.second == name; });
    DV_CHECK(own != std::end(kLibraryOrder), "system %s has no place in the step", name.c_str());
    for (const auto* later = own + 1; later != std::end(kLibraryOrder) && later->first == own->first; ++later)
        if (w.in_library(later->second)) return w.system_before(later->second, name, std::move(fn));
    w.system(own->first, name, std::move(fn));
}

namespace {
bool contains(const std::vector<std::string>& names, const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); }

void add_name(std::vector<std::string>& names, const std::string& name) {
    if (!contains(names, name)) names.push_back(name);
}
} // namespace

World::System World::own_system(std::string name, HowOften how_often, Author author, Phase phase) {
    System s{std::move(name), author, how_often, phase};
    s.own = true;
    return s;
}

World::System World::with_code(System s, SystemCode fn) {
    s.queries = fn.queries ? fn.queries() : nullptr;
    s.code = std::move(fn.alone);
    return s;
}

void World::set_code(System& s, SystemCode fn) {
    DV_CHECK(!s.start || fn.alone, "system %s is asynchronous, so its code takes the World and no queries", s.name.c_str());
    if (s.start) s.start = std::make_shared<const AsyncStart>(beside_->on_thread(*fn.alone));
    else s = with_code(std::move(s), std::move(fn));
    ++code_version_;
}

World::SystemList::const_iterator World::find_system(const std::string& name) const {
    return std::find_if(systems_->begin(), systems_->end(), [&](const auto& s) { return !s->stopped && s->name == name; });
}

World::SystemList::const_iterator World::find_own(const std::string& name) const {
    return std::find_if(systems_->begin(), systems_->end(), [&](const auto& s) { return s->own && s->name == name; });
}

World::System& World::system_named(const std::string& name) const {
    const auto at = find_system(name);
    DV_CHECK(at != systems_->end(), "no system named %s", name.c_str());
    return **at;
}

World::SystemAsk& World::ask(SystemAsk::Kind kind, const std::string& name) {
    if (deferred_) queue(StructChange::Kind::Ask, {});
    SystemAsk& a = asks_.emplace_back();
    a.kind = kind;
    a.name = name;
    return a;
}

void World::ask_add(std::string name, PlainCode code, HowOften how_often, Place place, Id entity) {
    SystemAsk& a = ask(SystemAsk::Kind::Add, name);
    a.code = code;
    a.how_often = how_often;
    a.place = std::move(place);
    a.entity = entity;
}

void World::insert(SystemList::const_iterator at, System s) {
    if (s.entity) to_tidy_ = true;
    auto next = std::make_shared<SystemList>(systems_->begin(), at);
    next->push_back(std::make_shared<System>(std::move(s)));
    next->insert(next->end(), at, systems_->end());
    systems_ = std::move(next);
    ++systems_version_;
}

// One of DaVinci's own goes into the library stopped if its name was stopped, or if an agent's system has it.
void World::add_system(SystemList::const_iterator at, System s) {
    s.since = step_number();
    const auto taken = find_system(s.name);
    if (s.own) {
        s.installed = s.how_often;
        if (const auto mine = find_own(s.name); mine != systems_->end() && (*mine)->stopped) {
            (*mine)->installed = s.installed;
            (*mine)->code = std::move(s.code);
            (*mine)->queries = std::move(s.queries);
            (*mine)->start = std::move(s.start);
            ++code_version_;
            return;
        }
        s.stopped = contains(stopped_systems_, s.name) || (taken != systems_->end() && !(*taken)->own);
    }
    DV_CHECK(s.stopped || taken == systems_->end(), "system %s already exists", s.name.c_str());
    insert(at, std::move(s));
}

// DaVinci's own before agents' code, which goes to the end; only dv.running comes after that.
void World::add_last(System s) {
    s.agents = !s.own;
    const auto at = s.agents ? find_own(kRunning) : std::find_if(systems_->begin(), systems_->end(), [&](const auto& other) { return other->agents && other->phase == s.phase; });
    add_system(at, std::move(s));
}

// Beside a system, also one of DaVinci's own that is stopped; beside a name that isn't there, last or first in Systems.
void World::add_beside(const Place& place, System s) {
    auto at = find_system(place.beside);
    if (at == systems_->end()) at = find_own(place.beside);
    if (at == systems_->end() && place.before) return add_last(std::move(s));
    if (at == systems_->end()) return add_system(systems_->begin(), std::move(s));
    s.phase = (*at)->phase;
    s.agents = (*at)->agents;
    add_system(place.before || (*at)->name == kRunning ? at : std::next(at), std::move(s));
}

void World::system(std::string name, SystemCode fn, HowOften how_often, Author author) {
    system(Phase::Systems, std::move(name), std::move(fn), how_often, author);
}

void World::system(Phase phase, std::string name, SystemCode fn, HowOften how_often, Author author) {
    if (asks()) return ask_add(std::move(name), fn.plain(), how_often, {phase});
    add_last(with_code(own_system(std::move(name), how_often, author, phase), std::move(fn)));
}

void World::agent_system(std::string name, SystemCode fn, HowOften how_often, Author author, const Place& place, Id entity) {
    if (asks()) return ask_add(std::move(name), fn.plain(), how_often, place, entity);
    System s = with_code({std::move(name), author, how_often, place.phase}, std::move(fn));
    s.entity = entity;
    if (place.beside.empty()) add_last(std::move(s));
    else add_beside(place, std::move(s));
}

void World::system(Id entity, std::string name, EntityFn fn, HowOften how_often, Author author) {
    if (asks()) return ask_add(std::move(name), fn.plain(), how_often, {}, entity);
    System s = with_code(own_system(std::move(name), how_often, author), [entity, fn = std::move(fn)](World& w) { fn(w, entity); });
    s.entity = entity;
    add_last(std::move(s));
}

void World::system_before(const std::string& before, std::string name, SystemCode fn, HowOften how_often, Author author) {
    if (asks()) return ask_add(std::move(name), fn.plain(), how_often, {Phase::Systems, before, true});
    add_beside({Phase::Systems, before, true}, with_code(own_system(std::move(name), how_often, author), std::move(fn)));
}

void World::system_after(const std::string& after, std::string name, SystemCode fn, HowOften how_often, Author author) {
    if (asks()) return ask_add(std::move(name), fn.plain(), how_often, {Phase::Systems, after, false});
    add_beside({Phase::Systems, after, false}, with_code(own_system(std::move(name), how_often, author), std::move(fn)));
}

bool World::system(const std::string& name) {
    if (asks()) {
        ask(SystemAsk::Kind::Start, name);
        return true;
    }
    bool started = false;
    if (!has_system(name)) {
        std::erase(stopped_systems_, name);
        if (const auto own = find_own(name); own != systems_->end()) {
            System& s = **own;
            s.stopped = s.crashed = false;
            s.enabled = true;
            s.how_often = s.installed;
            s.since = step_number();
            if (s.start) s.start = std::make_shared<const AsyncStart>(*s.start);
            started = true;
        }
    }
    each_observer(*this, [&](Observer& o) {
        if (o.name != name || !o.stopped) return;
        o.stopped = false;
        o.from = next_op();
        started = true;
    });
    std::erase(stopped_observers_, name);
    ++systems_version_;
    return started;
}

void World::replace_system(const std::string& name, SystemCode fn) {
    if (asks()) {
        ask(SystemAsk::Kind::Replace, name).code = fn.plain();
        return;
    }
    System& s = system_named(name);
    set_code(s, std::move(fn));
    s.crashed = false;
    ++systems_version_;
}

// The one that is there, so it runs in this step if its turn is still to come.
World::System& World::hand_over(SystemList::const_iterator at, Author author) {
    System& s = **at;
    if (s.own) {
        System mine = s;
        mine.stopped = true;
        s.own = false;
        add_name(stopped_systems_, s.name);
        insert(std::next(at), std::move(mine));
    }
    s.author = author;
    s.hand = 0;
    return s;
}

bool World::replace_system(const std::string& name, SystemCode fn, Author author) {
    if (asks()) {
        replace_system(name, std::move(fn));
        return true;
    }
    const auto at = find_system(name), own = find_own(name);
    if (at == systems_->end() && own == systems_->end()) return false;
    if (at == systems_->end()) {
        System next{name, author, (*own)->installed, (*own)->phase};
        next.start = (*own)->start;
        set_code(next, std::move(fn));
        add_system(own, std::move(next));
        return true;
    }
    hand_over(at, author);
    replace_system(name, std::move(fn));
    return true;
}

void World::set_how_often(const std::string& name, HowOften how_often) {
    if (asks()) {
        ask(SystemAsk::Kind::SetHowOften, name).how_often = how_often;
        return;
    }
    const auto at = find_system(name);
    if (at == systems_->end()) return;
    (*at)->how_often = how_often;
    (*at)->since = step_number();
    (*at)->set_again = true;
    ++systems_version_;
}

HowOften World::how_often(const std::string& name) const {
    for (const SystemInfo& s : mirrored_.systems)
        if (s.name == name) return s.how_often;
    const auto at = find_system(name);
    return at == systems_->end() ? HowOften{} : (*at)->how_often;
}

uint64_t World::counts_from(const std::string& name) const {
    const auto at = find_system(name);
    return at == systems_->end() ? 0 : (*at)->since;
}

void World::set_counts_from(const std::string& name, uint64_t step) {
    const auto at = find_system(name);
    if (at == systems_->end()) return;
    (*at)->since = step;
    ++systems_version_;
}

void World::set_crashed(const std::string& name, bool crashed) {
    const auto at = find_system(name);
    if (at == systems_->end() || (*at)->crashed == crashed) return;
    (*at)->crashed = crashed;
    ++systems_version_;
}

void World::enable_system(const std::string& name, bool on) {
    if (asks()) {
        ask(SystemAsk::Kind::Enable, name).on = on;
        return;
    }
    const auto at = find_system(name);
    if (at == systems_->end() || (*at)->enabled == on) return;
    (*at)->enabled = on;
    ++systems_version_;
}

void World::enable_author(uint16_t agent, bool on) {
    if (asks()) {
        SystemAsk& a = ask(SystemAsk::Kind::EnableAuthor, {});
        a.agent = agent;
        a.on = on;
        return;
    }
    if (author_enabled(agent) == on) return;
    if (!agent) return report("agent 0 is DaVinci itself and can't be switched off");
    if (on) std::erase(authors_off_, agent);
    else authors_off_.push_back(agent);
    ++systems_version_;
}

// Off as well, so a step that is running skips it.
void World::drop_system(System& s) {
    s.enabled = false;
    auto next = std::make_shared<SystemList>(*systems_);
    std::erase_if(*next, [&](const auto& other) { return other.get() == &s; });
    systems_ = std::move(next);
    ++systems_version_;
}

void World::remove_system(const std::string& name) {
    if (asks()) return stop_system(name);
    auto at = find_own(name);
    if (at == systems_->end()) at = find_system(name);
    if (at != systems_->end()) drop_system(*std::shared_ptr<System>(*at));
}

void World::stop_system(const std::string& name) {
    if (asks()) {
        ask(SystemAsk::Kind::Remove, name);
        return;
    }
    const auto at = find_system(name);
    if (at != systems_->end() && !(*at)->own) return drop_system(*std::shared_ptr<System>(*at));
    if (at != systems_->end()) (*at)->stopped = true;
    add_name(stopped_systems_, name);
    ++systems_version_;
}

bool World::has_system(const std::string& name) const {
    if (deferred_) return std::any_of(mirrored_.systems.begin(), mirrored_.systems.end(), [&](const SystemInfo& s) { return s.name == name; });
    return find_system(name) != systems_->end();
}

std::vector<World::SystemInfo> World::systems() const {
    if (deferred_) return mirrored_.systems;
    std::vector<SystemInfo> out;
    out.reserve(systems_->size());
    for (const auto& s : *systems_) {
        if (s->stopped) continue;
        out.push_back({s->name, s->phase, s->how_often, s->enabled, author_enabled(s->author.agent), s->author, s->crashed, s->entity});
        out.back().asynchronous = s->start != nullptr;
        if (s->start) beside_->describe(*s, out.back());
    }
    std::stable_sort(out.begin(), out.end(), [](const SystemInfo& a, const SystemInfo& b) { return a.phase < b.phase; });
    return out;
}

std::vector<World::LibraryInfo> World::library() const {
    if (deferred_) return mirrored_.library;
    std::vector<LibraryInfo> out;
    each_observer(*this, [&](const Observer& o) {
        if (!o.settings.agents) out.push_back({o.name, Phase::Observers, true, !o.stopped});
    });
    for (const auto& s : *systems_)
        if (s->own) out.push_back({s->name, s->phase, false, !s->stopped});
    std::stable_sort(out.begin(), out.end(), [](const LibraryInfo& a, const LibraryInfo& b) { return a.phase < b.phase; });
    return out;
}

void World::mirror_systems(Mirrored board) {
    authors_off_ = board.authors_off;
    mirrored_ = std::move(board);
}

// One of DaVinci's own whose name was stopped goes into the library stopped, in place of an earlier one.
void World::observe(Hears what, TypeId t, std::string name, ObserverFn fn, ObserverSettings settings) {
    if (deferred_ || (copy_ && what != Hears::Event)) return ask_observe(what, t, name, fn.plain(), settings);
    // What was written so far came before it.
    if (what != Hears::Event) collect(author_);
    prepare(what, t);
    const bool stopped = !settings.agents && contains(stopped_observers_, name);
    if (stopped) remove_observer(name);
    ObserverList& list = observers_[size_t(what)][t];
    list.push_back(std::make_unique<Observer>(Observer{std::move(name), std::move(fn), settings, what, t, next_op(), stopped}));
    if (settings.existing == Existing::Hear) waiting_.push_back(list.back().get());
    if (settings.entity) to_tidy_ = true;
    ++systems_version_;
}

void World::ask_observe(Hears what, TypeId t, const std::string& name, PlainCode code, const ObserverSettings& settings) {
    SystemAsk& a = ask(SystemAsk::Kind::Observe, name);
    a.code = code;
    a.entity = settings.entity;
    a.hears = what;
    a.type = described(t);
    a.existing = settings.existing;
}

void World::remove_observer(const std::string& name, bool agents_only) {
    if (asks_to_remove(name)) return stop_observer(name);
    each_observer(*this, [&](Observer& o) {
        if (o.name == name && (!agents_only || o.settings.agents)) o.ended = to_tidy_ = true;
    });
    ++systems_version_;
}

void World::stop_observer(const std::string& name) {
    if (asks_to_remove(name)) {
        ask(SystemAsk::Kind::RemoveObserver, name);
        return;
    }
    each_observer(*this, [&](Observer& o) {
        if (o.name == name) o.stopped = true;
    });
    add_name(stopped_observers_, name);
    ++systems_version_;
}

bool World::has_observer(const std::string& name) const {
    if (deferred_)
        return contains(mirrored_.observers, name) ||
               std::any_of(mirrored_.library.begin(), mirrored_.library.end(), [&](const LibraryInfo& o) { return o.observer && o.runs && o.name == name; });
    bool found = false;
    each_observer(*this, [&](const Observer& o) { found |= !o.stopped && o.name == name; });
    return found;
}

std::span<const Change> World::step_changes() {
    if (publishing_) return published_changes_;
    collect(author_);
    return changes_;
}

std::span<const LoggedOp> World::step_ops() {
    if (publishing_) return published_ops_;
    collect(author_);
    return ops_;
}

void World::emit_raw(TypeId t, Id id, const void* data, size_t size, uint64_t step) {
    if (deferred_) {
        send_raw(id, t, data, size);
        return;
    }
    size_t at = events_.size(), padded = align_up(size, 8);
    events_.resize(at + sizeof(EventHdr) + padded);
    EventHdr h{t, uint32_t(size), id, step};
    std::memcpy(events_.data() + at, &h, sizeof(h));
    std::memcpy(events_.data() + at + sizeof(EventHdr), data, size);
    if (t != raised_type_) {
        raised_type_ = t;
        raised_names_ = t < s_->type_count() && names_payloads(s_->type(t));
    }
    // The bytes an event names stay until it was heard and sent.
    if (raised_names_ && payloads_) for_each_hash_in(s_->type(t), data, [this](Hash128 h) { payloads_->touch(h, step_number()); });
}

void World::collect(Author author) {
    if (author.device == kLocalDevice) author.device = s_->device;
    s_->drain_changes([&](Id id, TypeId t, const void*) { changes_.push_back({id, t, author}); });
    if (s_->last_values.n) take_last_values();
    s_->drain_log([&](const StructOp& op) {
        ops_.push_back({op, author});
        to_tidy_ |= op.op == Op::Destroy;
    });
    if (!s_->orphans.n) return;
    if (t_parent_gone_ == kNoType) t_parent_gone_ = s_->find_type(Reflect<ParentGone>::name);
    s_->drain_orphans([&](const Orphan& o) {
        ParentGone e{o.parent};
        if (t_parent_gone_ != kNoType) emit_raw(t_parent_gone_, o.child, &e, sizeof(e));
    });
}

void World::take_last_values() {
    const std::byte* bytes = s_->last_bytes.data;
    const std::vector<std::byte>& kept = last_bytes_.emplace_back(bytes, bytes + s_->last_bytes.n);
    for (const LastValue& last : s_->last_values) last_values_.push_back({next_op() + last.op, last.type, kept.data() + last.at});
}

const std::byte* World::last_value(TypeId t, uint64_t op) {
    while (seen_last_ < last_values_.size() && last_values_[seen_last_].op < op) ++seen_last_;
    for (size_t i = seen_last_; i < last_values_.size() && last_values_[i].op == op; ++i)
        if (last_values_[i].type == t) return last_values_[i].value;
    return nullptr;
}

// Collects only when the author changes, so each change keeps its own.
void World::write_as(Author author) {
    if (author == author_) return;
    collect(author_);
    author_ = author;
}

// What an agent's run-once code changes is collected by itself, so it can be told from what a system of the same agent changes.
size_t World::begin_by_hand(const System& s) {
    if (!beside_ || publishing_ || !s.how_often.once || !s.author.agent) return kNotByHand;
    collect(author_);
    by_hand_.push_back({s.author.agent, changes_.size(), changes_.size(), ops_.size(), ops_.size()});
    return by_hand_.size() - 1;
}

void World::end_by_hand(size_t at) {
    if (at == kNotByHand) return;
    collect(author_);
    by_hand_[at].changes_end = changes_.size();
    by_hand_[at].ops_end = ops_.size();
}

// A system whose work wasn't done stays due.
void World::run_one(System& s) {
    if (!may_run(s)) return;
    const size_t hand = begin_by_hand(s);
    const detail::AtEnd end([this, hand] { end_by_hand(hand); });
    write_as(s.author);
    s.set_again = still_due_ = false;
    runs_once_ = s.how_often.once;
    const std::shared_ptr<const SystemFn> code = s.code;
    (*code)(*this);
    flush();
    if (!still_due_ && !s.set_again) has_run(s);
}

inline bool World::due(const System& s, double& rate) {
    if (s.how_often.seconds <= 0) return true;
    if (!rate) rate = own_steps_per_second(*this);
    return double(step_number() - s.since) >= std::round(s.how_often.seconds * rate);
}

size_t World::run_stretch(const std::shared_ptr<const SystemList>& systems, size_t first, double& rate) {
    Stretch& stretch = planned(systems, first);
    for (const Group& group : stretch.groups) {
        bool any = false;
        running_.clear();
        for (System* s : group.systems) {
            running_.push_back(s->enabled && !s->stopped && due(*s, rate) && may_run(*s) ? s : nullptr);
            any |= running_.back() != nullptr;
        }
        if (any) run_group(group);
    }
    return stretch.end;
}

void World::run(QuerySystem& system) {
    system.prepare(*this, code_version_);
    system.run();
    queues_all_ = deferred_;
    const detail::AtEnd end([this] { queues_all_ = false; });
    system.apply(*this);
}

// A system added meanwhile waits for the phase to run again; one removed or switched off is skipped.
void World::run_phase(Phase phase) {
    const std::shared_ptr<const SystemList> run = systems_;
    const Author own = author_;
    double rate = 0;
    for (size_t at = 0; at < run->size(); ++at) {
        System& s = *(*run)[at];
        if (s.phase != phase || s.start) continue;
        if (s.queries) at = run_stretch(run, at, rate) - 1;
        else if (s.enabled && !s.stopped && due(s, rate)) run_one(s);
    }
    write_as(own);
}

// A step that took longer, in seconds, was a pause, which says nothing of how often the machine steps.
constexpr double kPause = 0.1;
// The part each frame has in how long a step usually takes.
constexpr double kUsualPull = 1.0 / 16;

void World::shown_at(double seconds) {
    const std::pair now{step_number(), seconds};
    const auto before = std::exchange(shown_, now);
    if (!before || before->first == now.first) return;
    const double took = (seconds - before->second) / double(now.first - before->first);
    if (took < kPause) usual_step_ += (took - usual_step_) * (usual_step_ > 0 ? kUsualPull : 1);
}

// Changes made since the last step are the world's own author's.
void World::step() {
    const InStep in_step;
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    s_->step_seconds = stepped_at_ ? now - *stepped_at_ : 0;
    stepped_at_ = now;
    const Author own = author_;
    if (beside_) beside_->before_step();
    run_phase(Phase::Receive);
    collect(own);
    run_phase(Phase::Systems);
    collect(own);
    dispatch_observers();
    author_ = own;
    last_values_.clear();
    last_bytes_.clear();
    seen_last_ = 0;
    if (to_tidy_) tidy();
    ops_before_ += ops_.size();
    published_changes_.clear();
    published_ops_.clear();
    published_changes_.swap(changes_);
    published_ops_.swap(ops_);
    seen_ops_ = seen_changes_ = 0;
    publishing_ = true;
    run_phase(Phase::Publish);
    publishing_ = false;
    s_->give_back();
    ++s_->step;
    if (beside_) beside_->after_step();
    by_hand_.clear();
    heard_.clear();
}

namespace {
std::vector<Id> entities_with(const Store& s, TypeId t) {
    std::vector<Id> out;
    if (s.meta[t].pool >= 0) {
        const Pool& p = s.pools[size_t(s.meta[t].pool)];
        out.assign(p.owner, p.owner + p.count);
        return out;
    }
    for (uint32_t i = 1; i < s.tables.n; ++i)
        if (s.table_has(i, t)) out.insert(out.end(), s.tables[i].ids, s.tables[i].ids + s.tables[i].rows);
    return out;
}
} // namespace

void World::prepare(Hears what, TypeId t) {
    if (t >= s_->meta.n) return;
    if (what == Hears::Removed) s_->keep_last(t, true);
    if (what != Hears::Changed || told_.contains(t)) return;
    Told& told = told_.emplace(t, next_op()).first->second;
    for (const Id id : entities_with(*s_, t)) {
        const Store::Seat seat = s_->seat_of(id);
        told.news(s_->type(t), id, seat.slot, s_->get(seat, t));
    }
}

void World::tidy() {
    to_tidy_ = false;
    const auto gone = [&](Id entity) { return entity && !s_->alive(entity); };
    const auto over = [&](const auto& o) { return o->ended || gone(o->settings.entity); };
    std::erase_if(waiting_, over);
    for (ObserversByType& by_type : observers_)
        for (auto& [t, list] : by_type)
            if (std::erase_if(list, over)) ++systems_version_;
    const auto unheard = [](const auto& of_type) { return of_type.second.empty(); };
    for (const auto& [t, list] : observers_[size_t(Hears::Removed)])
        if (list.empty() && !unbound(t)) s_->keep_last(t, false);
    for (ObserversByType& by_type : observers_) std::erase_if(by_type, unheard);
    std::erase_if(told_, [&](const auto& of_type) { return !observers_[size_t(Hears::Changed)].contains(of_type.first); });
    const std::shared_ptr<const SystemList> all = systems_;
    for (const auto& s : *all)
        if (gone(s->entity)) drop_system(*s);
}

// One of an entity hears that entity only, and once it is gone, only what went with it.
void World::tell(Observer& o, Id id, const void* value) {
    if (o.ended || o.stopped || !author_enabled(o.settings.author.agent)) return;
    if (const Id own = o.settings.entity; own && (own != id || (o.hears != Hears::Removed && !s_->alive(own)))) return;
    if (o.hears == Hears::Changed && !s_->has(id, o.type)) return;
    write_as(o.settings.author);
    o.fn(*this, id, value);
    flush();
}

// An observer added meanwhile hears what comes after it.
void World::tell(ObserverList& list, Id id, const void* value, uint64_t op) {
    for (size_t i = 0, n = list.size(); i < n; ++i)
        if (list[i]->from <= op) tell(*list[i], id, value);
}

void World::tell(Hears what, TypeId t, Id id, const void* value, uint64_t op) {
    const auto of_type = observers_[size_t(what)].find(t);
    if (of_type != observers_[size_t(what)].end()) tell(of_type->second, id, value, op);
}

void World::tell_added(TypeId t, Id id, uint64_t op) {
    if (const auto told = told_.find(t); told != told_.end()) told->second.forget(s_->slot_of(id), op);
    tell(Hears::Added, t, id, nullptr, op);
}

// A tag held nothing.
void World::tell_removed(TypeId t, Id id, uint64_t op) {
    const std::byte* last = s_->type(t).size ? last_value(t, op) : s_->tag_dummy;
    if (last) tell(Hears::Removed, t, id, last, op);
}

// Each entity once: what is new or different in this round comes the usual way.
void World::hear_existing() {
    std::vector<Observer*> waiting;
    waiting.swap(waiting_);
    for (Observer* o : waiting) {
        if (unbound(o->type) || !author_enabled(o->settings.author.agent)) {
            waiting_.push_back(o);
            continue;
        }
        collect(author_);
        o->from = next_op();
        for (const Id id : o->settings.entity ? std::vector{o->settings.entity} : entities_with(*s_, o->type)) {
            const Store::Seat seat = s_->seat_of(id);
            const void* value = s_->get(seat, o->type);
            if (!value || (o->hears == Hears::Changed && !told_.at(o->type).same(s_->type(o->type), id, seat.slot, value))) continue;
            tell(*o, id, value);
        }
    }
}

// Components that entities got and lost, in order, up to a place in the step's ops.
void World::hear_structure(size_t end) {
    if (seen_ops_ == end) return;
    // By type, so an op costs one look: whether someone hears that entities got it, or lost it.
    std::vector<uint8_t> got(s_->meta.n), lost(s_->meta.n);
    const auto mark = [](std::vector<uint8_t>& types, const auto& by_type) {
        for (const auto& of_type : by_type)
            if (of_type.first < types.size()) types[of_type.first] = true;
    };
    mark(got, told_);
    mark(got, observers_[size_t(Hears::Added)]);
    mark(lost, observers_[size_t(Hears::Removed)]);
    const bool any_lost = !observers_[size_t(Hears::Removed)].empty();
    for (; seen_ops_ < end; ++seen_ops_) {
        const auto [op, type, id, other] = ops_[seen_ops_].op;
        const uint64_t number = ops_before_ + seen_ops_;
        if (op == Op::Add && got[type]) tell_added(type, id, number);
        if (op == Op::Remove && lost[type]) tell_removed(type, id, number);
        if (op != Op::Create && !(op == Op::Destroy && any_lost)) continue;
        for (const TypeId t : std::span{s_->tables[type].types, s_->tables[type].ntypes}) {
            if (op == Op::Create && got[t]) tell_added(t, id, number);
            if (op == Op::Destroy && lost[t]) tell_removed(t, id, number);
        }
    }
}

// Changes come type by type. Of a value that was only visited, or is back at what it was, nobody is told.
void World::hear_changes(size_t end) {
    if (told_.empty()) seen_changes_ = end;
    TypeId type = kNoType;
    Told* told = nullptr;
    ObserverList* list = nullptr;
    for (; seen_changes_ < end; ++seen_changes_) {
        const Change c = changes_[seen_changes_];
        if (c.type != type) {
            type = c.type;
            const auto of_type = told_.find(type);
            told = of_type == told_.end() ? nullptr : &of_type->second;
            list = told ? &observers_[size_t(Hears::Changed)].at(type) : nullptr;
        }
        if (!told) continue;
        const Store::Seat seat = s_->seat_of(c.id);
        const void* value = s_->get(seat, type);
        if (!value) continue;
        if (const std::byte* news = told->news(s_->type(type), c.id, seat.slot, value)) tell(*list, c.id, news);
    }
}

void World::hear_events() {
    events_work_.clear();
    events_work_.swap(events_);
    TypeId type = kNoType;
    ObserverList* list = nullptr;
    each_event(events_work_, [&](const RaisedEvent& e) {
        if (e.type != type) {
            type = e.type;
            const auto of_type = observers_[size_t(Hears::Event)].find(type);
            list = of_type == observers_[size_t(Hears::Event)].end() ? nullptr : &of_type->second;
        }
        if (!list) return;
        event_step_ = e.step;
        tell(*list, e.id, e.bytes.data());
        event_step_ = kNoEventStep;
    });
    keep_for_publish(events_work_);
}

// Heard events stay until the next Publish ends, also those dispatched outside a step.
void World::keep_for_publish(std::vector<std::byte>& heard) {
    if (!keeps_step_events_ || heard.empty()) return heard.clear();
    if (heard_.empty()) return heard_.swap(heard);
    const size_t at = heard_.size();
    heard_.resize(at + heard.size());
    std::memcpy(heard_.data() + at, heard.data(), heard.size());
    heard.clear();
}

// Cursors persist until step() clears the lists, so observers see each change and op once.
void World::dispatch_observers() {
    const bool rounds = std::any_of(systems_->begin(), systems_->end(), [](const auto& s) { return s->phase == Phase::Observers; });
    if (!rounds && std::all_of(observers_.begin(), observers_.end(), [](const ObserversByType& by_type) { return by_type.empty(); })) {
        keep_for_publish(events_);
        seen_ops_ = ops_.size();
        seen_changes_ = changes_.size();
        return;
    }
    // What observers cause is heard in the next round, also when a change of author has it collected in this one.
    for (int round = 0; round < 64; ++round) {
        const size_t ops = ops_.size(), changes = changes_.size();
        if (!waiting_.empty()) hear_existing();
        hear_structure(ops);
        hear_changes(changes);
        hear_events();
        run_phase(Phase::Observers);
        collect(author_);
        if (ops_.size() == ops && changes_.size() == changes && events_.empty()) break;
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

template <class F> void QueryBase::each_match(F&& f) {
    refresh();
    const Store& s = *w_->s_;
    auto pool = [&](TypeId t) -> const Pool& { return s.pools[size_t(s.meta[t].pool)]; };
    auto visit = [&](Id e) {
        const Store::Seat seat = s.seat_of(e);
        for (TypeId t : sparse_req_)
            if (s.pool_index_at(pool(t), seat.slot) < 0) return;
        for (TypeId t : sparse_excl_)
            if (s.pool_index_at(pool(t), seat.slot) >= 0) return;
        f(seat);
    };
    if (!table_req_.empty() || sparse_req_.empty()) {
        for (uint32_t ti : matched_)
            for (uint32_t row = 0; row < s.tables[ti].rows; ++row) visit(s.tables[ti].ids[row]);
        return;
    }
    // Only sparse components: the smallest pool's owners.
    const Pool& smallest = pool(*std::ranges::min_element(sparse_req_, {}, [&](TypeId t) { return pool(t).count; }));
    for (uint32_t i = 0; i < smallest.count; ++i)
        if (matches(s.loc_of(*s.seat_of(smallest.owner[i]).place).table)) visit(smallest.owner[i]);
}

void QueryBase::keep_matches(Kept& kept, const TypeId* types, const bool* written, size_t n) {
    if (!tables_only()) {
        each_match([&](Store::Seat seat) {
            for (size_t k = 0; k < n; ++k)
                if (written[k]) kept.value(seat, types[k]);
        });
        return;
    }
    refresh();
    for (uint32_t ti : matched_)
        for (size_t k = 0; k < n; ++k)
            if (written[k]) kept.rows(w_->s_->tables[ti], types[k]);
}

std::vector<Id> QueryBase::matching() {
    std::vector<Id> ids;
    each_match([&](Store::Seat seat) { ids.push_back(w_->s_->id_at(seat.slot)); });
    return ids;
}

size_t QueryBase::count() {
    size_t n = 0;
    if (!tables_only()) {
        each_match([&](Store::Seat) { ++n; });
        return n;
    }
    refresh();
    for (uint32_t ti : matched_) n += w_->s_->tables[ti].rows;
    return n;
}

} // namespace dv
