#include "davinci/world.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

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
uint32_t next_type_slot() {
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
    return w;
}

World::World(Store* s) : s_(s) {}

World::~World() {
    if (owned_arena_) Arena::destroy(owned_arena_);
}

// A lookup by C++ type finds the board's entry for that name and layout, whatever storage it was registered with.
TypeId World::resolve(uint32_t slot, TypeDesc (*describe_fn)()) {
    TypeDesc d = describe_fn();
    TypeId t = s_->find_type(d.name);
    if (t == kNoType || s_->type(t).layout_hash != layout_hash(d)) t = component(d);
    if (slot >= slots_.size()) slots_.resize(slot + 1, kNoType);
    slots_[slot] = t;
    return t;
}

TypeId World::component(const TypeDesc& d) {
    if (!follows_registry_) return s_->register_type(d);
    TypeId t = s_->find_type(d.name);
    DV_CHECK(t != kNoType, "type %s is not on this board (the node defines every type)", d.name.c_str());
    DV_CHECK(s_->type(t).layout_hash == layout_hash(d), "type %s here differs from the board's version", d.name.c_str());
    return t;
}

Id World::create(Id parent) {
    if (!iterating_) return s_->create(parent);
    Id id = s_->new_id();
    cmds_.push_back({CmdKind::Create, kNoType, id, parent, {}, 0, 0, false});
    return id;
}

void World::destroy(Id id) {
    if (!iterating_) return s_->destroy_tree(id);
    cmds_.push_back({CmdKind::Destroy, kNoType, id, {}, {}, 0, 0, false});
}

// While iterating, a write that needs no structural change runs at once, unless earlier writes are already queued:
// then it queues too, so writes land in the order code made them.
void World::set_raw(Id id, TypeId t, const void* value) {
    if (!iterating_ || (cmds_.empty() && s_->alive(id) && s_->has(id, t))) {
        s_->add(id, t, value);
        return;
    }
    uint32_t size = s_->meta[t].size;
    Cmd c{CmdKind::Set, t, id, {}, {}, uint32_t(cmd_data_.size()), size, value != nullptr};
    if (value && size) cmd_data_.insert(cmd_data_.end(), static_cast<const std::byte*>(value), static_cast<const std::byte*>(value) + size);
    cmds_.push_back(c);
}

void World::remove_raw(Id id, TypeId t) {
    if (!iterating_) return s_->remove(id, t);
    cmds_.push_back({CmdKind::Remove, t, id, {}, {}, 0, 0, false});
}

bool World::set_parent(Id id, Id parent) {
    if (!iterating_) return s_->set_parent(id, parent);
    cmds_.push_back({CmdKind::Parent, kNoType, id, parent, {}, 0, 0, false});
    return true;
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
    for (const Cmd& c : cmds) {
        switch (c.kind) {
        case CmdKind::Create: s_->create_with_id(c.id, s_->alive(c.other) ? c.other : Id{}); break;
        case CmdKind::Destroy: s_->destroy_tree(c.id); break;
        case CmdKind::Set:
            if (s_->alive(c.id)) s_->add(c.id, c.type, c.has_value ? data.data() + c.off : nullptr);
            break;
        case CmdKind::Remove: s_->remove(c.id, c.type); break;
        case CmdKind::Parent: s_->set_parent(c.id, c.other); break;
        case CmdKind::Copy: s_->copy(c.id, c.other, c.extra); break;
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
}

// Systems run from a snapshot of the list, so code that adds or reorders systems takes effect next step. Each phase
// returns the author to what it was before the step.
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
    for (size_t i = 0; i < publish_.size(); ++i) {
        PublishFn p = publish_[i].second;
        if (p) p(*this, changes_, ops_);
    }
    changes_.clear();
    ops_.clear();
    seen_ops_ = seen_changes_ = 0;
    ++s_->step;
}

// Changes are collected only when the next observer has a different author, so every change keeps its author
// without a drain per call.
void World::run_list(std::deque<Observer>& list, Id id, const void* data) {
    for (size_t i = 0, n = list.size(); i < n; ++i) {
        const Observer& o = list[i];
        if (!(o.author == author_)) {
            collect(author_);
            author_ = o.author;
        }
        o.fn(*this, id, data);
        flush();
    }
}

void World::run_observers(std::unordered_map<TypeId, std::deque<Observer>>& map, TypeId t, Id id, const void* data) {
    auto it = map.find(t);
    if (it != map.end()) run_list(it->second, id, data);
}

// Observers see each change and structural op once: the cursors persist until step() clears the lists, so a
// dispatch() outside a step does not replay what an earlier one handled.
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
                    if (!(o.author == author_)) {
                        collect(author_);
                        author_ = o.author;
                    }
                    o.fn(*this, c.id, d);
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
