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
uint32_t next_type_number() {
    static std::atomic<uint32_t> n{0};
    uint32_t number = n.fetch_add(1, std::memory_order_relaxed);
    DV_CHECK(number < kMaxTypeNumbers, "more than %u C++ types used as components in one process", kMaxTypeNumbers);
    return number;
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
TypeId World::meet(uint32_t key, TypeDesc (*describe_fn)()) const {
    if (key < met_.size() && met_[key].type != kNoType) return met_[key].type;
    TypeDesc d = describe_fn();
    TypeId t = s_->find_type(d.name);
    if (t == kNoType || s_->type(t).layout_hash != layout_hash(d)) return kNoType;
    return remember(key, describe_fn, t);
}

TypeId World::resolve(uint32_t key, TypeDesc (*describe_fn)()) {
    if (TypeId t = meet(key, describe_fn); t != kNoType) return t;
    TypeDesc d = describe_fn();
    return remember(key, describe_fn, deferred_ ? queue_type(d, key) : component(d));
}

const void* World::get_first(Id id, uint32_t key, TypeDesc (*describe_fn)()) const { return s_->get(id, meet(key, describe_fn)); }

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

TypeId World::remember(uint32_t key, TypeDesc (*describe_fn)(), TypeId t) const {
    if (key >= met_.size()) met_.resize(key + 1);
    if (t == kNoType) t = placeholder(key);
    type_ids_[key] = unbound(t) ? kNoType : t;
    met_[key] = {describe_fn, t};
    return t;
}

// A new layout for a name already in use becomes the next version, and this device's values are converted to it.
TypeId World::component(const TypeDesc& d) {
    // Its placeholder is past those of the C++ types.
    static std::atomic<uint32_t> next{detail::kMaxTypeNumbers};
    if (deferred_) return bound_or_queued(d, next.fetch_add(1, std::memory_order_relaxed));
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
    for (uint32_t key = 0; key < met_.size(); ++key) {
        TypeId was = met_[key].type;
        if (!unbound(was)) continue;
        met_[key].type = kNoType;
        TypeId now = resolve(key, met_[key].describe);
        if (now != was) move_observers(was, now);
    }
}

void World::move_observers(TypeId from, TypeId to) {
    for (auto* map : {&on_event_, &on_add_, &on_remove_, &on_set_}) {
        auto it = map->find(from);
        if (it == map->end()) continue;
        Observers moving = std::move(it->second);
        map->erase(it);
        Observers& dst = (*map)[to];
        for (auto& o : moving) dst.push_back(std::move(o));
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
        for (uint32_t key = 0; key < met_.size(); ++key)
            if (met_[key].type == to) remember(key, met_[key].describe, kNoType);
        return false;
    }
    for (size_t i = 0; i < ids.size(); ++i) {
        s_->add(ids[i], to, b.size ? values.data() + i * b.size : nullptr);
        s_->remove(ids[i], from);
    }
    return true;
}

void World::no_component(TypeId t) const { fatal("write: element has no %s", t < s_->meta.n ? s_->type(t).name.p : "unbound type"); }

Id World::create(Id parent) {
    if (!deferred_ && !iterating_) return s_->create(parent);
    Id id = s_->new_id();
    create_later(id, parent);
    return id;
}

bool World::create_with_id(Id id, Id parent) {
    if (!id.counter() || s_->alive(id)) return false;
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
    if (!deferred_ && !iterating_) {
        if (!s_->alive(h)) return false;
        s_->add(h, t, value);
        return true;
    }
    if ((deferred_ || cmds_.empty()) && s_->has(h, t)) {
        s_->add(h, t, value);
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

void World::touch(Handle h, TypeId t) {
    s_->mark(h, t);
    s_->any_dirty = true;
}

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
            for (auto& o : list)
                if (o->name == name) o->removed = observers_removed_ = true;
    ++turns_;
    if (!dispatching_) drop_removed();
}

void World::drop_removed() {
    if (!observers_removed_) return;
    observers_removed_ = false;
    for (auto* map : {&on_event_, &on_add_, &on_remove_, &on_set_})
        for (auto& [t, list] : *map) std::erase_if(list, [](const auto& o) { return o->removed; });
}

bool World::has_observer(const std::string& name) const {
    for (auto* map : {&on_event_, &on_add_, &on_remove_, &on_set_})
        for (auto& [t, list] : *map)
            for (const auto& o : list)
                if (!o->removed && o->name == name) return true;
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
    std::memcpy(events_.add(t, uint32_t(size), step, id), data, size);
}

void World::collect(Author author) {
    if (author.device == kLocalDevice) author.device = s_->device;
    s_->drain_changes([&](Id id, TypeId t, const void*) { changes_.push_back({id, t, author}); });
    collect_ops(author);
}

void World::collect_ops(Author author) {
    if (author.device == kLocalDevice) author.device = s_->device;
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
    collect(author_);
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

void World::run_observers(ObserverMap& map, TypeId t, Id id, const void* data) {
    auto it = map.find(t);
    if (it == map.end()) return;
    const Observers& list = it->second;
    for (size_t i = 0, n = list.size(); i < n; ++i)
        if (!list[i]->removed) run(*list[i], id, data);
}

const std::byte* World::run_events(Observer& o, const std::byte* at, const std::byte* end, size_t stride) {
    become(o.author);
    at = o.events(*this, at, end, stride);
    flush();
    return at;
}

// In the order they were emitted. An observer alone with its type hears events in a row in one call; more take turns at each.
void World::dispatch_events(const EventList& events) {
    const uint64_t outer = event_step_;
    events.each_row([&](const EventList::Row& row, const std::byte* at, const std::byte* end) {
        auto it = on_event_.find(row.type);
        if (it == on_event_.end()) return;
        const Observers& list = it->second;
        const size_t stride = row.stride();
        event_step_ = row.step;
        while (at != end) {
            const size_t n = list.size();
            if (n == 1 && !list.front()->removed) {
                at = run_events(*list.front(), at, end, stride);
                continue;
            }
            for (size_t i = 0; i < n; ++i)
                if (!list[i]->removed) run_events(*list[i], at, at + stride, stride);
            at += stride;
        }
    });
    event_step_ = outer;
}

// Cursors persist until step() clears the lists, so observers see each change and op once.
void World::dispatch_observers() {
    if (on_add_.empty() && on_remove_.empty() && on_set_.empty() && on_event_.empty() && observer_round_.empty()) {
        events_.clear();
        seen_ops_ = ops_.size();
        seen_changes_ = changes_.size();
        return;
    }
    struct Dispatching {
        World* w;
        explicit Dispatching(World* w) : w(w) { ++w->dispatching_; }
        ~Dispatching() {
            if (--w->dispatching_ == 0) w->drop_removed();
        }
    } guard(this);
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
                const Observers& list = it->second;
                for (size_t i = 0, n = list.size(); i < n; ++i) {
                    const void* d = s_->get(c.id, c.type);
                    if (!d) break;
                    if (!list[i]->removed) run(*list[i], c.id, d);
                }
            }
        ci = changes_.size();
        // Handlers emit into the other list while this one is read.
        EventList events;
        std::swap(events, spare_events_);
        std::swap(events, events_);
        dispatch_events(events);
        events.clear();
        std::swap(events, spare_events_);
        for (size_t i = 0; i < observer_round_.size(); ++i) {
            HookFn h = observer_round_[i].second;
            if (h) h(*this);
        }
        // Written values are collected only for observers of them; otherwise their marks wait for the step's end.
        if (on_set_.empty()) collect_ops(author_);
        else collect(author_);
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
