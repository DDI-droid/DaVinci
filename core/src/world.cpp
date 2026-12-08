#include "davinci/world.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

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
    if (t == kNoType || s_->type(t).layout_hash != layout_hash(d)) t = component(d);
    remember(key, describe_fn, t);
    return type_cache_[key];
}

void World::remember(uint32_t key, TypeDesc (*describe_fn)(), TypeId t) {
    if (key >= type_cache_.size()) {
        type_cache_.resize(key + 1, kNoType);
        describers_.resize(key + 1, nullptr);
    }
    type_cache_[key] = t == kNoType || unbound(t) ? placeholder(key) : t;
    describers_[key] = describe_fn;
}

// A new layout for a name already in use becomes the next version, and this device's values are converted to it.
TypeId World::component(const TypeDesc& d) {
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
        if (!unbound(now)) move_observers(was, now);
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
    if (access_on_ && !may(parent ? Handle(parent) : Handle(root_id()), Right::AddChild)) return Id{};
    if (!iterating_) return s_->create(parent);
    Id id = s_->new_id();
    cmds_.push_back({CmdKind::Create, kNoType, id, parent, {}, 0, 0, false});
    return id;
}

bool World::destroy(Handle h) {
    Gate g = gate(h, Right::Remove);
    if (g == Gate::Refuse) return false;
    if (g == Gate::Route) {
        route(WriteOp::Destroy, h.id, kNoType);
        return true;
    }
    if (!iterating_) s_->destroy(h);
    else cmds_.push_back({CmdKind::Destroy, kNoType, h.id, {}, {}, 0, 0, false});
    return true;
}

// While iterating, a write that needs no structural change runs at once unless earlier writes are queued.
bool World::set_raw(Handle h, TypeId t, const void* value) {
    if (t >= s_->meta.n || dead(t)) {
        report("write of an unbound type to %llx ignored", (unsigned long long)h.id.v);
        return false;
    }
    uint32_t size = s_->meta[t].size;
    uint32_t s = s_->slot_of(h);
    Gate g = type_gate(Handle{h.id, s}, t);
    if (g == Gate::Refuse) return false;
    if (g == Gate::Route) {
        Outgoing& o = routed_set(h.id, t);
        if (value && size) std::memcpy(o.value.data(), value, size);
        o.written = 1;
        return true;
    }
    if (!iterating_ || (cmds_.empty() && s_->get_at(s, t))) {
        s_->add(Handle{h.id, s}, t, value);
        return true;
    }
    Cmd c{CmdKind::Set, t, h.id, {}, {}, uint32_t(cmd_data_.size()), size, value != nullptr};
    if (value && size) cmd_data_.insert(cmd_data_.end(), static_cast<const std::byte*>(value), static_cast<const std::byte*>(value) + size);
    cmds_.push_back(c);
    return true;
}

bool World::remove_raw(Handle h, TypeId t) {
    if (t >= s_->meta.n) return false;
    Gate g = type_gate(h, t);
    if (g == Gate::Refuse) return false;
    if (g == Gate::Route) {
        route(WriteOp::Remove, h.id, t);
        return true;
    }
    if (!iterating_) s_->remove(h, t);
    else cmds_.push_back({CmdKind::Remove, t, h.id, {}, {}, 0, 0, false});
    return true;
}

bool World::set_parent(Handle h, Handle parent) {
    if (access_on_ && !may(parent.id ? parent : Handle(root_id()), Right::AddChild)) return false;
    Gate g = gate(h, Right::Change);
    if (g == Gate::Refuse) return false;
    if (g == Gate::Route) {
        route(WriteOp::Parent, h.id, kNoType).parent = parent.id;
        return true;
    }
    if (!iterating_) return s_->set_parent(h, parent);
    cmds_.push_back({CmdKind::Parent, kNoType, h.id, parent.id, {}, 0, 0, false});
    return true;
}

bool World::send_raw(Handle target, TypeId t, const void* data, size_t size) {
    if (t >= s_->meta.n || !synced_type(t)) {
        report("event of a type the board does not know, to %llx, not sent", (unsigned long long)target.id.v);
        return false;
    }
    Gate g = gate(target, Right::Change);
    if (g == Gate::Refuse) return false;
    if (g == Gate::Here) {
        emit_raw(t, target.id, data, size);
        return true;
    }
    Outgoing& o = route(WriteOp::Event, target.id, t);
    o.step = board_step();
    o.value.assign(static_cast<const std::byte*>(data), static_cast<const std::byte*>(data) + size);
    return true;
}

bool World::move_to(std::span<const Id> ids, uint16_t device) {
    if (!access_on_ || ids.empty()) return false;
    for (Id id : ids)
        if (!s_->alive(id) || !may(id, Right::Move)) return false;
    Outgoing& o = route(WriteOp::Move, ids[0], kNoType);
    o.to = device;
    o.group.assign(ids.begin(), ids.end());
    return true;
}

void World::set_delivery(TypeId t, std::string_view field, Delivery d) {
    if (follows_registry_) return report("delivery of %s is set on the node, which owns the registry", t < s_->meta.n ? s_->type(t).name.p : "a type");
    s_->set_delivery(t, field, d);
}

void World::bind_access_types() {
    if (access_types_seen_ == s_->type_count()) return;
    access_types_seen_ = s_->type_count();
    t_auth_ = s_->find_type(Reflect<Authority>::name);
    t_access_ = s_->find_type(Reflect<Access>::name);
    t_root_ = s_->find_type(Reflect<Root>::name);
}

uint16_t World::owner_at(uint32_t slot, Id id) {
    bind_access_types();
    if (t_auth_ != kNoType)
        if (auto* a = static_cast<const Authority*>(s_->get_at(slot, t_auth_))) return a->device;
    return id.device();
}

bool World::owned_at(uint32_t slot, Id id) { return owner_at(slot, id) == s_->device && !handed_off_.count(id.v); }

bool World::synced_type(TypeId t) const { return t < s_->meta.n && !(s_->types[t].flags & kTypeNoSync); }

Right World::right_for(TypeId t) const { return t == t_access_ && t != kNoType ? Right::ChangeAccess : Right::Change; }

Id World::root_id() {
    bind_access_types();
    if (t_root_ >= s_->meta.n || s_->meta[t_root_].pool < 0) return Id{};
    const Pool& p = s_->pools[size_t(s_->meta[t_root_].pool)];
    return p.count ? s_->id_at(p.owner_slot[0]) : Id{};
}

// The Access ruling an element: the highest enforced one on it or above, else the nearest; parentless elements sit under the root.
Id World::access_source(Handle h) {
    bind_access_types();
    if (t_access_ >= s_->meta.n) return Id{};
    Id nearest, enforced, top;
    auto look = [&](Id e) {
        auto* a = static_cast<const Access*>(s_->get(e, t_access_));
        if (!a) return;
        if (!nearest) nearest = e;
        if (a->enforced) enforced = e;
    };
    for (Id e = h.id; e; e = s_->parent(e)) {
        look(e);
        top = e;
    }
    if (Id r = root_id(); r && r != top) look(r);
    return enforced ? enforced : nearest;
}

bool World::may_device(Handle h, Right r, uint16_t device) {
    if (device == kNodeDevice && !follows_registry_) return true;
    Id from = access_source(h);
    Access a = from ? *static_cast<const Access*>(s_->get(from, t_access_)) : default_access();
    uint8_t g = a.grants[size_t(r)];
    if (g & kToEveryone) return true;
    if ((g & kToOwner) && owner_at(s_->slot_of(h), h.id) == device) return true;
    if (!(g & kToListed) || !a.listed) return false;
    const auto* list = payloads().fetch(a.listed, s_->step);
    if (!list) return false;
    const uint64_t* v = reinterpret_cast<const uint64_t*>(list->data());
    return std::binary_search(v, v + list->size() / sizeof(uint64_t), uint64_t(device));
}

// Tags answer for Change while nothing waits to be recomputed; anything else walks the tree.
bool World::may(Handle h, Right r) {
    if (!access_on_ || is_node() || !s_->device) return true;
    if (r == Right::Change && access_marked_.empty() && t_may_ != kNoType) {
        uint32_t s = s_->slot_of(h);
        if (s) return s_->table_has(s_->loc_at(s).table, t_may_);
    }
    return may_device(h, r, s_->device);
}

World::Gate World::gate(Handle h, Right r) {
    if (!access_on_) return Gate::Here;
    uint32_t s = s_->slot_of(h);
    if (!s) return Gate::Here;
    if (!may(Handle{h.id, s}, r)) return Gate::Refuse;
    return owned_at(s, h.id) ? Gate::Here : Gate::Route;
}

// Local types are written anywhere; Authority only by the node, which moves ownership.
World::Gate World::type_gate(Handle h, TypeId t) {
    if (!access_on_ || !synced_type(t)) return Gate::Here;
    bind_access_types();
    if (t == t_auth_) return is_node() ? Gate::Here : Gate::Refuse;
    return gate(h, right_for(t));
}

Outgoing& World::route(WriteOp op, Id target, TypeId type) {
    if (op != WriteOp::Set) {
        auto lo = routed_sets_.lower_bound({target.v, 0});
        routed_sets_.erase(lo, routed_sets_.lower_bound({target.v + 1, 0}));
    }
    Outgoing& o = outgoing_.emplace_back();
    o.op = op;
    o.target = target;
    o.type = type;
    return o;
}

// A Set routed this step takes later writes of the same component, so one write carries the last value.
Outgoing& World::routed_set(Id id, TypeId t) {
    auto it = routed_sets_.find({id.v, t});
    if (it != routed_sets_.end()) return outgoing_[it->second];
    routed_sets_[{id.v, t}] = outgoing_.size();
    Outgoing& o = route(WriteOp::Set, id, t);
    uint32_t size = s_->meta[t].size;
    o.value.assign(size, std::byte{0});
    if (const void* cur = s_->get(id, t); cur && size) std::memcpy(o.value.data(), cur, size);
    o.written = 0;
    return o;
}

std::vector<Outgoing> World::take_outgoing() {
    std::vector<Outgoing> out;
    out.reserve(outgoing_.size());
    for (Outgoing& o : outgoing_)
        if (o.written) out.push_back(std::move(o));
    outgoing_.clear();
    routed_sets_.clear();
    return out;
}

void World::track_access(bool on) {
    access_on_ = on;
    if (!on) return;
    t_may_ = type<MayChange>();
    t_owned_ = type<Owned>();
    for (uint32_t ti = 1; ti < s_->tables.n; ++ti)
        for (uint32_t r = 0; r < s_->tables[ti].rows; ++r) mark_access(s_->tables[ti].ids[r], false);
}

void World::hand_off(Id id, bool on) {
    if (on ? handed_off_.insert(id.v).second : handed_off_.erase(id.v) > 0) mark_access(id, false);
}

void World::mark_access(Id id, bool subtree) {
    uint8_t& m = access_marked_[id.v];
    m |= subtree ? 1 : 0;
}

// Elements whose Access, parent or owner changed, or that are new, get their tags recomputed.
void World::note_access(std::span<const Change> changes, std::span<const LoggedOp> ops) {
    bind_access_types();
    for (const LoggedOp& lo : ops) {
        const StructOp& op = lo.op;
        if (op.op == Op::Create) mark_access(op.id, false);
        else if (op.op == Op::Parent) mark_access(op.id, true);
        else if ((op.op == Op::Add || op.op == Op::Remove) && op.type != kNoType && op.type == t_access_) mark_access(op.id, true);
        else if ((op.op == Op::Add || op.op == Op::Remove) && op.type != kNoType && op.type == t_auth_) mark_access(op.id, false);
        else if (op.op == Op::Add && op.type != kNoType && op.type == t_root_) track_access(true);
    }
    for (const Change& c : changes) {
        if (c.type == kNoType) continue;
        if (c.type == t_access_) mark_access(c.id, true);
        else if (c.type == t_auth_) mark_access(c.id, false);
    }
}

void World::refresh_access() {
    if (!access_on_ || iterating_ || access_marked_.empty()) return;
    std::unordered_map<uint64_t, uint8_t> marked;
    marked.swap(access_marked_);
    std::vector<Handle> todo;
    std::unordered_set<uint64_t> seen;
    for (auto [v, subtree] : marked) {
        std::vector<Handle> stack{s_->handle(Id(v))};
        while (!stack.empty()) {
            Handle e = stack.back();
            stack.pop_back();
            if (!s_->alive(e) || !seen.insert(e.id.v).second) continue;
            todo.push_back(e);
            if (subtree)
                for (Handle c : s_->kids(e)) stack.push_back(c);
        }
    }
    bool node = is_node();
    for (Handle e : todo) {
        uint32_t s = s_->slot_of(e);
        if (!s) continue;
        bool owned = owned_at(s, e.id), changeable = node || may_device(Handle{e.id, s}, Right::Change, s_->device);
        uint32_t table = s_->loc_at(s).table;
        if (s_->table_has(table, t_owned_) != owned) owned ? (void)s_->add(e, t_owned_, nullptr) : s_->remove(e, t_owned_);
        if (node) continue;
        table = s_->loc_at(s_->slot_of(e)).table;
        if (s_->table_has(table, t_may_) != changeable) changeable ? (void)s_->add(e, t_may_, nullptr) : s_->remove(e, t_may_);
    }
}

void World::touch(Handle h, TypeId t) {
    if (type_gate(h, t) != Gate::Here) return report("touch of %llx ignored: another device owns it", (unsigned long long)h.id.v);
    s_->mark(h, t);
    s_->any_dirty = 1;
}

Id World::copy(Id id) { return copy(id, parent(id)); }

Id World::copy(Id id, Id parent) {
    if (!iterating_) return s_->copy(id, parent);
    Id root = s_->new_id();
    cmds_.push_back({CmdKind::Copy, kNoType, id, parent, root, 0, 0, false});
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
    for (auto& [hid, fn] : step_begin_)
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

void World::emit_raw(TypeId t, Id id, const void* data, size_t size) {
    size_t at = events_.size(), padded = align_up(size, 8);
    events_.resize(at + sizeof(EventHdr) + padded);
    EventHdr h{t, uint32_t(size), id};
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
    if (on_add_.empty() && on_remove_.empty() && on_set_.empty() && on_event_.empty()) {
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
            if (list) run_list(*list, h.id, payload);
        }
        events_work_.clear();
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
