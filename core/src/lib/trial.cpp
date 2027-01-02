#include "davinci/lib/trial.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "../store_fields.hpp"
#include "davinci/framework.hpp"
#include "davinci/kept.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/payloads.hpp"

namespace dv::trial {

namespace {

constexpr const char* kClock = "dv.trial.clock";
// What a trial makes is numbered from here, far past every id a board gives, so its ids are told from all others.
constexpr uint64_t kFirstMade = uint64_t(1) << (Id::kCounterBits - 1);

template <class F> void each_entity(const Store& s, F&& f) {
    for (size_t t = 1; t < s.tables.n; ++t)
        for (uint32_t row = 0; row < s.tables[t].rows; ++row) f(s.tables[t].ids[row]);
}

// Calls f(id, value) for each entity with a component.
template <class F> void each_value(const Store& s, TypeId t, F&& f) {
    if (t >= s.type_count()) return;
    const uint32_t size = s.meta[t].size;
    if (s.meta[t].pool >= 0) {
        const Pool& p = s.pools[size_t(s.meta[t].pool)];
        for (uint32_t i = 0; i < p.count; ++i) f(p.owner[i], s.pool_at(p, i));
        return;
    }
    for (uint32_t k = 1; k < s.tables.n; ++k) {
        if (!s.table_has(k, t)) continue;
        const Table& tb = s.tables[k];
        const std::byte* values = tb.cols[s.col_index[size_t(k) * s.stride + t]].data;
        for (uint32_t row = 0; row < tb.rows; ++row) f(tb.ids[row], size ? values + size_t(row) * size : s.tag_dummy);
    }
}

std::vector<Id> with_all_under(const Store& s, Id root) {
    std::vector<Id> ids{root};
    for (size_t i = 0; i < ids.size(); ++i)
        for (const Id kid : s.kids(ids[i])) ids.push_back(kid);
    return ids;
}

void copy_types(Store& to, const Store& from) {
    for (TypeId t = 0; t < from.type_count(); ++t) DV_CHECK(to.register_type(desc_of(from, t)) == t, "a trial numbers its types as the world it is of");
}

// Into a store that has the same types and none of these entities; children keep their order.
void copy_entities(Store& to, const Store& from, std::span<const Id> ids) {
    std::vector<uint32_t> tables(from.tables.n);
    for (const Id id : ids) {
        const uint32_t place = from.place_of(id), at = from.loc_of(place).table;
        const Table& had = from.tables[at];
        if (!tables[at]) tables[at] = to.table_for(had.types, had.ntypes);
        to.create_in_with_id(id, tables[at]);
        const uint32_t now = to.place_of(id);
        for (const TypeId t : std::span(had.types, had.ntypes))
            if (const uint32_t size = from.meta[t].size) std::memcpy(to.placed(now, t, size), from.placed(place, t, size), size);
    }
    for (size_t k = 0; k < from.pools.n; ++k) {
        const Pool& p = from.pools[k];
        for (uint32_t i = 0; i < p.count; ++i)
            if (to.alive(p.owner[i])) to.add(p.owner[i], p.type, from.pool_at(p, i));
    }
    for (const Id id : ids)
        for (const Id kid : from.kids(id)) to.set_parent(kid, id);
    forget_marks(to);
    to.log.free(to.arena);
}

// What each machine works out for itself, such as an entity's bounds, so the board does too.
bool worked_out(const TypeInfo& t) {
    constexpr uint32_t kHereOnly = kTypeNoSync | kTypeNoSave;
    return (t.flags & kHereOnly) == kHereOnly;
}

std::string name_of(const TypeInfo& t) { return std::string(t.name.view()); }

const std::byte* bytes_of(const Store& s, Id id, TypeId t) { return static_cast<const std::byte*>(s.get(id, t)); }

} // namespace

struct Trial::Private {
    std::unique_ptr<World> world;
    std::unique_ptr<board::Library> library;
    // What the trial began with, in the same arena.
    Store* before = nullptr;
    // One entity's trial: that entity, and its parent outside.
    Id root, above;
    // The first id the trial could make itself.
    uint64_t first_made = 0;
    // Payloads stored first in the trial.
    std::vector<Hash128> payloads;
    bool kept = false;

    // By the clock on the wall a trial's steps would take no time.
    void add_clock(float rate) {
        world->system(World::Phase::Receive, kClock, [rate](World& w) { w.store().step_seconds = 1.0 / double(steps_per_second(w, rate)); });
    }

    // DaVinci's own, stopped, without what reads files. An entity gets its place among its siblings when it is kept, on the board.
    void add_library() {
        library = std::make_unique<board::Library>(*world);
        world->destroy(library->open());
        Loader::remove(*world);
        world->remove_system("dv.order.made");
        world->remove_observer("dv.order");
        for (const World::LibraryInfo& own : world->library()) {
            if (own.observer) world->stop_observer(own.name);
            else if (own.name != World::kRunning) world->stop_system(own.name);
        }
        // What came and went so far is nobody's news.
        world->step();
    }

    void share_payloads(World& w) {
        Payloads& own = world->payloads();
        own.on_put = [this](Hash128 h, const void*, size_t) { payloads.push_back(h); };
        own.backing = [&w](Hash128 h, std::vector<std::byte>& out) {
            const PayloadBytes* const there = w.payloads().fetch(h, w.step_number());
            if (there) out.assign(there->begin(), there->end());
            return there != nullptr;
        };
    }

    void fill(const Store& from) {
        std::vector<Id> ids;
        if (root) ids = with_all_under(from, root);
        else each_entity(from, [&](Id id) { ids.push_back(id); });
        Store& s = world->store();
        before = Store::create(s.arena, s.device);
        copy_types(*before, from);
        copy_entities(*before, from, ids);
        copy_entities(s, from, ids);
        above = root ? from.parent(root) : Id{};
        s.set_next_counter(s.device, std::max(kFirstMade, from.next_counter(s.device)));
        first_made = s.next_counter(s.device);
    }

    Id parent_before(Id id) const { return id == root ? above : before->parent(id); }
};

namespace {

// One component of an entity that was there when the trial began.
struct Part {
    Id id;
    TypeId type;
};

// Keeps one trial: what it changed, beside what the world has by now.
class Keeping {
public:
    Keeping(World& trial, const Store& before, const std::function<Id(Id)>& parent_before, uint64_t first_made, World& w)
        : trial_world_(trial), trial_(trial.store()), before_(before), parent_before_(parent_before), first_made_(first_made), w_(w), now_(w.store()) {}

    void find_changes();
    std::vector<Changed> changed_meanwhile();
    std::vector<std::pair<Id, Id>> write();

private:
    void take_orphans();
    bool made(Id id) const { return id && trial_.alive(id) && !before_.alive(id); }
    TypeId there(TypeId t);
    Id parent_after(Id id) const { return made(id) || to_move_.contains(id) ? trial_.parent(id) : now_.parent(id); }
    size_t depth_after(Id id) const;

    void name(Id id, std::string component = {}, std::string field = {}) { changed_.push_back({id, std::move(component), std::move(field)}); }
    void check_deleted(Id id);
    void check_moved(Id id);
    void check_parent(Id parent);
    void check_value(Id id, TypeId t);

    Id translated(Id id) const;
    std::vector<std::byte> translated(const TypeInfo& type, const std::byte* value) const;
    void make(Id id);
    void write_value(const Part& p);

    World& trial_world_;
    Store& trial_;
    const Store& before_;
    const std::function<Id(Id)>& parent_before_;
    uint64_t first_made_;
    World& w_;
    Store& now_;

    // Each that the trial made comes after its parent.
    std::vector<Id> made_, moved_, deleted_;
    std::vector<Part> parts_;
    std::unordered_set<Id, IdHash> to_move_;
    std::vector<Changed> changed_;
    std::unordered_map<Id, Id, IdHash> fresh_;
};

// What stood under something the trial deleted goes too, as on a board.
void Keeping::take_orphans() {
    std::vector<Id> orphans;
    each_entity(before_, [&](Id id) {
        if (trial_.alive(id)) return;
        for (const Id kid : before_.kids(id))
            if (trial_.alive(kid) && !trial_.parent(kid)) orphans.push_back(kid);
    });
    for (const Id orphan : orphans)
        for (const Id id : with_all_under(trial_, orphan)) trial_world_.destroy(id);
}

void Keeping::find_changes() {
    take_orphans();
    each_entity(before_, [&](Id id) {
        if (!trial_.alive(id)) deleted_.push_back(id);
        else if (trial_.parent(id) != before_.parent(id)) moved_.push_back(id);
    });
    to_move_.insert(moved_.begin(), moved_.end());
    each_entity(trial_, [&](Id id) {
        if (!before_.alive(id) && !made(trial_.parent(id))) made_.push_back(id);
    });
    for (size_t i = 0; i < made_.size(); ++i)
        for (const Id kid : trial_.kids(made_[i]))
            if (made(kid)) made_.push_back(kid);
    for (TypeId t = 0; t < trial_.type_count(); ++t) {
        const TypeInfo& type = trial_.type(t);
        if (worked_out(type)) continue;
        each_value(before_, t, [&](Id id, const void* had) {
            const Store::Seat seat = trial_.seat_of(id);
            const void* now = trial_.get(seat, t);
            if (*seat.place && (!now || !same_value(type, had, now))) parts_.push_back({id, t});
        });
        each_value(trial_, t, [&](Id id, const void*) {
            if (before_.alive(id) && !before_.get(id, t)) parts_.push_back({id, t});
        });
    }
}

// The world's number of a type with these fields, if that is how the world has it now.
TypeId Keeping::there(TypeId t) {
    const TypeInfo& type = trial_.type(t);
    const TypeId now = now_.find_type(type.name.view());
    return now != kNoType && now_.type(now).layout_hash == type.layout_hash ? now : kNoType;
}

std::vector<Changed> Keeping::changed_meanwhile() {
    for (const Id id : deleted_) check_deleted(id);
    for (const Id id : moved_) check_moved(id);
    for (const Id id : made_) check_parent(trial_.parent(id));
    for (const Part& p : parts_) {
        if (now_.alive(p.id)) check_value(p.id, p.type);
        else name(p.id);
    }
    std::sort(changed_.begin(), changed_.end(), [](const Changed& a, const Changed& b) { return std::tie(a.id, a.component, a.field) < std::tie(b.id, b.component, b.field); });
    changed_.erase(std::unique(changed_.begin(), changed_.end()), changed_.end());
    return std::move(changed_);
}

// All of it has to be as it was, also what stands under it, as that would go with it.
void Keeping::check_deleted(Id id) {
    if (!now_.alive(id)) return;
    if (now_.parent(id) != parent_before_(id)) name(id, {}, "parent");
    for (const TypeId t : components_of(before_, id))
        if (!worked_out(before_.type(t))) check_value(id, t);
    for (const TypeId t : components_of(now_, id)) {
        const TypeInfo& type = now_.type(t);
        if (!worked_out(type) && !before_.get(id, before_.find_type(type.name.view(), type.layout_hash))) name(id, name_of(type));
    }
    for (const Id kid : now_.kids(id))
        if (!before_.alive(kid) || before_.parent(kid) != id) name(kid, {}, "parent");
}

void Keeping::check_moved(Id id) {
    if (!now_.alive(id)) return name(id);
    if (now_.parent(id) != parent_before_(id)) name(id, {}, "parent");
    const Id parent = trial_.parent(id);
    check_parent(parent);
    // Somebody may have put the new parent under it meanwhile; no way up is longer than all there are.
    size_t left = now_.live_entities() + made_.size();
    for (Id up = parent; up && left; up = parent_after(up), --left)
        if (up == id) return name(parent, {}, "parent");
}

void Keeping::check_parent(Id parent) {
    if (parent && !made(parent) && !now_.alive(parent)) name(parent);
}

// Of a component that the trial left there only the fields it changed have to be as they were.
void Keeping::check_value(Id id, TypeId t) {
    const TypeInfo& type = trial_.type(t);
    const TypeId numbered = there(t);
    const bool other_fields = numbered == kNoType && now_.find_type(type.name.view()) != kNoType;
    const std::byte *had = bytes_of(before_, id, t), *tried = bytes_of(trial_, id, t), *now = bytes_of(now_, id, numbered);
    if (other_fields || !had != !now) return name(id, name_of(type));
    if (!had) return;
    each_field(type, [&](uint32_t k, uint32_t at, uint32_t size) {
        if (tried && !std::memcmp(tried + at, had + at, size)) return;
        if (std::memcmp(now + at, had + at, size)) name(id, name_of(type), type.fields.n ? std::string(type.fields[k].name.view()) : std::string());
    });
}

size_t Keeping::depth_after(Id id) const {
    size_t n = 0;
    while ((id = parent_after(id))) ++n;
    return n;
}

// First those the trial made, then who moved, from the top down, then values, and last who goes.
std::vector<std::pair<Id, Id>> Keeping::write() {
    std::vector<std::pair<Id, Id>> ids;
    for (const Id id : made_) ids.emplace_back(id, now_.new_id());
    fresh_.insert(ids.begin(), ids.end());
    for (const Id id : made_) make(id);
    std::vector<std::pair<size_t, Id>> moves;
    for (const Id id : moved_) moves.emplace_back(depth_after(id), id);
    std::sort(moves.begin(), moves.end());
    for (const auto& [depth, id] : moves) w_.set_parent(id, translated(trial_.parent(id)));
    for (const Part& p : parts_) write_value(p);
    for (const Id id : deleted_)
        if (now_.alive(id)) w_.destroy(id);
    return ids;
}

// One the trial made and deleted again is none.
Id Keeping::translated(Id id) const {
    const auto at = fresh_.find(id);
    if (at != fresh_.end()) return at->second;
    return id.device() == trial_.device && id.counter() >= first_made_ ? Id{} : id;
}

std::vector<std::byte> Keeping::translated(const TypeInfo& type, const std::byte* value) const {
    std::vector<std::byte> out(value, value + type.size);
    for (const FieldInfo& f : type.fields) {
        if (f.kind != Scalar::Id) continue;
        for (uint32_t k = 0; k < f.count; ++k) {
            std::byte* const at = out.data() + f.offset + k * sizeof(Id);
            Id id;
            std::memcpy(&id, at, sizeof(id));
            id = translated(id);
            std::memcpy(at, &id, sizeof(id));
        }
    }
    return out;
}

void Keeping::make(Id id) {
    std::vector<std::vector<std::byte>> bytes;
    std::vector<ComponentValue> values;
    for (const TypeId t : components_of(trial_, id)) {
        const TypeInfo& type = trial_.type(t);
        if (worked_out(type)) continue;
        bytes.push_back(translated(type, bytes_of(trial_, id, t)));
        values.push_back({w_.component(desc_of(trial_, t)), bytes.back().data()});
    }
    w_.create_with_id(fresh_.at(id), translated(trial_.parent(id)), values);
}

void Keeping::write_value(const Part& p) {
    const TypeInfo& type = trial_.type(p.type);
    const TypeId t = w_.component(desc_of(trial_, p.type));
    const std::byte *had = bytes_of(before_, p.id, p.type), *tried = bytes_of(trial_, p.id, p.type);
    if (!tried) {
        w_.remove_raw(p.id, t);
        return;
    }
    std::vector<std::byte> value = translated(type, tried);
    // What somebody else did to its other fields stays.
    if (const std::byte* now = had ? bytes_of(now_, p.id, t) : nullptr)
        each_field(type, [&](uint32_t, uint32_t at, uint32_t size) {
            if (!std::memcmp(tried + at, had + at, size)) std::memcpy(value.data() + at, now + at, size);
        });
    w_.set_raw(p.id, t, value.data());
}

} // namespace

Trial::Trial(std::unique_ptr<Private> p) : p_(std::move(p)) {}
Trial::Trial(Trial&&) noexcept = default;
Trial& Trial::operator=(Trial&&) noexcept = default;
Trial::~Trial() = default;

World& Trial::world() { return *p_->world; }

Result Trial::keep(World& w) {
    DV_CHECK(!w.iterating() && !world().iterating(), "trial: not kept inside a loop");
    if (p_->kept) throw std::logic_error("this trial was kept already: fork another one");
    const std::function<Id(Id)> parent_before = [this](Id id) { return p_->parent_before(id); };
    Keeping keeping(world(), *p_->before, parent_before, p_->first_made, w);
    keeping.find_changes();
    Result result;
    result.changed = keeping.changed_meanwhile();
    if (!result.changed.empty()) return result;
    for (const Hash128 h : p_->payloads)
        if (const PayloadBytes* bytes = world().payloads().get(h)) w.payloads().put(bytes->data(), bytes->size(), w.step_number());
    result.made = keeping.write();
    result.done = p_->kept = true;
    return result;
}

Trial fork(World& w, Id root) {
    DV_CHECK(!w.iterating(), "trial: not forked inside a loop");
    if (root && !w.alive(root)) throw std::invalid_argument("there is no entity " + std::to_string(root.v) + " to try something with");
    auto p = std::make_unique<Trial::Private>();
    p->world = World::create(w.device(), w.store().arena->reserved());
    p->world->on_error = [&w](const std::string& line) { w.report("in a trial: %s", line.c_str()); };
    p->world->store().step = w.board_step();
    p->root = root;
    copy_types(p->world->store(), w.store());
    p->add_clock(steps_per_second(w));
    p->add_library();
    p->share_payloads(w);
    p->fill(w.store());
    return Trial(std::move(p));
}

} // namespace dv::trial
