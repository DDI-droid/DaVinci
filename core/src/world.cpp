#include "davinci/world.hpp"

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#include "davinci/bytes.hpp"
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
    if (key >= describers_.size()) describers_.resize(key + 1, nullptr);
    const TypeId now = t == kNoType ? placeholder(key) : t;
    if (type_cache_[key] != now) list_cache_.clear();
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
        if (now != was) move_observers(was, now);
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
    Cmd c{CmdKind::Set, t, h.id, {}, {}, uint32_t(cmd_data_.size()), size, value != nullptr};
    if (value && size) cmd_data_.insert(cmd_data_.end(), bytes, bytes + size);
    cmds_.push_back(c);
    return true;
}

// Agents' code: a value the entity has is written in place, if it is different; a new component is queued.
bool World::set_in_turn(Handle h, Store::Seat seat, TypeId t, const void* value, uint32_t size) {
    if (const void* now = s_->get(seat, t)) {
        if (value && !same_value(s_->type(t), now, value)) s_->add(h, seat, t, value);
        return true;
    }
    StructChange& c = queue(StructChange::Kind::Set, h.id, {}, t);
    c.has_value = value != nullptr;
    if (const auto* bytes = static_cast<const std::byte*>(value)) c.value.assign(bytes, bytes + size);
    return true;
}

bool World::remove_raw(Handle h, TypeId t) {
    if (deferred_) queue(StructChange::Kind::Remove, h.id, {}, t);
    else if (!iterating_) s_->remove(h, t);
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

Id World::copy(Id id) { return copy(id, parent(id)); }

Id World::copy(Id id, Id parent) {
    if (!deferred_ && !iterating_) return s_->copy(id, parent);
    return copy_later(id, parent, s_->new_id());
}

Id World::copy_as(Id source, Id parent, Id root) {
    if (!root.counter() || s_->alive(root)) return Id{};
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
    // The value of a queued set; none, with a report, when its type died in the meantime.
    auto value_of = [&](const Cmd& c) -> std::optional<ComponentValue> {
        if (!dead(c.type)) return ComponentValue{c.type, c.has_value ? data.data() + c.off : nullptr};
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
        case CmdKind::Reshape: reshape(TypeId(c.off), c.type, reshape_defaults_[c.size]); break;
        }
    }
}

namespace {
// DaVinci's own systems outside Systems, in the order they run.
constexpr std::pair<World::Phase, const char*> kLibraryOrder[] = {
    {World::Phase::Receive, "dv.code_process"},
    {World::Phase::Receive, "dv.pairing"},
    {World::Phase::Receive, "dv.order.made"},
    {World::Phase::Receive, "dv.network"},
    {World::Phase::Receive, "dv.sync"},
    {World::Phase::Receive, "dv.receive_events"},
    {World::Phase::Receive, "dv.processes"},
    {World::Phase::Receive, "dv.devices"},
    {World::Phase::Observers, "dv.sync.stamp"},
    {World::Phase::Observers, "dv.code_process.observers"},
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

void library_system(World& w, const std::string& name, World::SystemFn fn) {
    const auto* own = std::find_if(std::begin(kLibraryOrder), std::end(kLibraryOrder), [&](const auto& s) { return s.second == name; });
    DV_CHECK(own != std::end(kLibraryOrder), "system %s has no place in the step", name.c_str());
    for (const auto* later = own + 1; later != std::end(kLibraryOrder) && later->first == own->first; ++later)
        if (w.has_system(later->second)) return w.system_before(later->second, name, std::move(fn));
    w.system(own->first, name, std::move(fn));
}

World::SystemList::const_iterator World::find_system(const std::string& name) const {
    return std::find_if(systems_->begin(), systems_->end(), [&](const auto& s) { return s->name == name; });
}

World::System& World::system_named(const std::string& name) const {
    const auto at = find_system(name);
    DV_CHECK(at != systems_->end(), "no system named %s", name.c_str());
    return **at;
}

void World::add_system(SystemList::const_iterator at, System s, SystemFn fn) {
    DV_CHECK(!has_system(s.name), "system %s already exists", s.name.c_str());
    s.since = step_number();
    s.code = std::make_shared<const SystemFn>(std::move(fn));
    auto next = std::make_shared<SystemList>(systems_->begin(), at);
    next->push_back(std::make_shared<System>(std::move(s)));
    next->insert(next->end(), at, systems_->end());
    systems_ = std::move(next);
    ++systems_version_;
}

void World::system(std::string name, SystemFn fn, HowOften how_often, Author author) {
    system(Phase::Systems, std::move(name), std::move(fn), how_often, author);
}

void World::system(Phase phase, std::string name, SystemFn fn, HowOften how_often, Author author) {
    const auto agents = std::find_if(systems_->begin(), systems_->end(), [&](const auto& s) { return s->agents && s->phase == phase; });
    add_system(agents, {std::move(name), author, how_often, phase}, std::move(fn));
}

void World::agent_system(std::string name, SystemFn fn, HowOften how_often, Author author) {
    add_system(systems_->end(), {std::move(name), author, how_often, Phase::Systems, true}, std::move(fn));
}

void World::system(Id entity, std::string name, std::function<void(World&, Id)> fn, HowOften how_often, Author author) {
    system(name, [entity, fn = std::move(fn)](World& w) { fn(w, entity); }, how_often, author);
    set_entity(name, entity);
}

void World::set_entity(const std::string& name, Id entity) {
    system_named(name).entity = entity;
    to_tidy_ = true;
    ++systems_version_;
}

void World::system_before(const std::string& before, std::string name, SystemFn fn, HowOften how_often, Author author) {
    const auto at = find_system(before);
    if (at == systems_->end()) return system(std::move(name), std::move(fn), how_often, author);
    add_system(at, {std::move(name), author, how_often, (*at)->phase, (*at)->agents}, std::move(fn));
}

void World::system_after(const std::string& after, std::string name, SystemFn fn, HowOften how_often, Author author) {
    const auto at = find_system(after);
    if (at == systems_->end()) return add_system(systems_->begin(), {std::move(name), author, how_often}, std::move(fn));
    add_system(std::next(at), {std::move(name), author, how_often, (*at)->phase, (*at)->agents}, std::move(fn));
}

void World::replace_system(const std::string& name, SystemFn fn) {
    System& s = system_named(name);
    s.code = std::make_shared<const SystemFn>(std::move(fn));
    s.crashed = false;
    ++systems_version_;
}

void World::replace_system(const std::string& name, SystemFn fn, Author author) {
    system_named(name).author = author;
    replace_system(name, std::move(fn));
}

void World::set_how_often(const std::string& name, HowOften how_often) {
    const auto at = find_system(name);
    if (at == systems_->end()) return;
    (*at)->how_often = how_often;
    (*at)->since = step_number();
    (*at)->set_again = true;
    ++systems_version_;
}

HowOften World::how_often(const std::string& name) const {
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
    const auto at = find_system(name);
    if (at == systems_->end() || (*at)->enabled == on) return;
    (*at)->enabled = on;
    ++systems_version_;
}

void World::enable_author(uint16_t agent, bool on) {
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
    if (const auto at = find_system(name); at != systems_->end()) {
        const std::shared_ptr<System> removed = *at;
        drop_system(*removed);
    }
}

bool World::has_system(const std::string& name) const { return find_system(name) != systems_->end(); }

std::vector<World::SystemInfo> World::systems() const {
    if (deferred_) return mirrored_;
    std::vector<SystemInfo> out;
    out.reserve(systems_->size());
    for (const auto& s : *systems_) out.push_back({s->name, s->phase, s->how_often, s->enabled, author_enabled(s->author.agent), s->author, s->crashed, s->entity});
    std::stable_sort(out.begin(), out.end(), [](const SystemInfo& a, const SystemInfo& b) { return a.phase < b.phase; });
    return out;
}

void World::run_system(const std::string& name) {
    const auto at = find_system(name);
    if (at == systems_->end() || !(*at)->enabled) return;
    const std::shared_ptr<System> s = *at;
    const Author prev = author_;
    run_one(*s);
    write_as(prev);
}

void World::observe(Hears what, TypeId t, std::string name, ObserverFn fn, ObserverSettings settings) {
    // What was written so far came before it. In a deferred world that is for the owning process to collect.
    if (!deferred_ && what != Hears::Event) collect(author_);
    prepare(what, t);
    ObserverList& list = observers_[size_t(what)][t];
    list.push_back(std::make_unique<Observer>(Observer{std::move(name), std::move(fn), settings, what, t, next_op()}));
    if (settings.existing == Existing::Hear) waiting_.push_back(list.back().get());
    if (settings.entity) to_tidy_ = true;
}

void World::remove_observer(const std::string& name) {
    for (ObserversByType& by_type : observers_)
        for (auto& [t, list] : by_type)
            for (auto& o : list)
                if (o->name == name) o->ended = to_tidy_ = true;
}

bool World::has_observer(const std::string& name) const {
    for (const ObserversByType& by_type : observers_)
        for (const auto& [t, list] : by_type)
            for (const auto& o : list)
                if (!o->ended && o->name == name) return true;
    return false;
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

// A system whose work wasn't done stays due; one that ran once goes.
void World::run_one(System& s) {
    if (s.crashed || !author_enabled(s.author.agent)) return;
    if (s.entity && !s_->alive(s.entity)) return drop_system(s);
    write_as(s.author);
    s.set_again = still_due_ = false;
    runs_once_ = s.how_often.once;
    const std::shared_ptr<const SystemFn> code = s.code;
    (*code)(*this);
    flush();
    if (still_due_ || s.set_again) return;
    s.since = step_number();
    if (s.how_often.seconds > 0) ++systems_version_;
    if (s.how_often.once) drop_system(s);
}

// A system added meanwhile waits for the phase to run again; one removed or switched off is skipped.
void World::run_phase(Phase phase) {
    const std::shared_ptr<const SystemList> run = systems_;
    const Author own = author_;
    double rate = 0;
    const auto due = [&](const System& s) {
        if (s.how_often.seconds <= 0) return true;
        if (!rate) rate = steps_per_second(*this);
        return double(step_number() - s.since) >= std::round(s.how_often.seconds * rate);
    };
    for (const auto& s : *run)
        if (s->phase == phase && s->enabled && due(*s)) run_one(*s);
    write_as(own);
}

// Changes made since the last step are the world's own author's.
void World::step() {
    const Author own = author_;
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
    heard_.clear();
    s_->give_back();
    ++s_->step;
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
    if (deferred_ || t >= s_->meta.n) return;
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
        for (auto& [t, list] : by_type) std::erase_if(list, over);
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
    if (o.ended || !author_enabled(o.settings.author.agent)) return;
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
