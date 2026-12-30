#include "davinci/lib/share.hpp"

#include <algorithm>
#include <cstring>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "davinci/lib/ink.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/lib/surface_stream.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/net/streams.hpp"
#include "davinci/render/description.hpp"

namespace dv::share {

const Author kFilling{kNodeDevice, sync::kSyncAgent};

namespace {

// How many components' past is kept for iPads that may not know it yet, and at most how many bytes of each: a second of a drag.
constexpr size_t kMostPast = 8192;
constexpr size_t kPastBytes = 8192;

const Pool& boards_of(World& w) {
    Store& s = w.store();
    return s.pools[size_t(s.meta[w.type<machines::Board>()].pool)];
}

Id original_of(World& w, Id entity) {
    const Copy* copy = w.get<Copy>(entity);
    return copy ? copy->of : entity;
}

// The entity, or something above it, is one iPad's own.
bool kept_own(World& w, Id entity) {
    for (Id up = entity; up; up = w.parent(up))
        if (const NotShared* mark = w.get<NotShared>(up); mark && !mark->types) return true;
    return false;
}

// The component's field that this one is, or is a part of.
std::string_view field_of(const FieldInfo& f) {
    const std::string_view name = f.name.view();
    return name.substr(0, name.find('.'));
}

} // namespace

void keep_own(World& w, Id entity, std::span<const TypeId> types) {
    std::vector<uint64_t> list;
    for (TypeId t : types) list.push_back(w.store().to_wire(t));
    // Taken off first, so the mark shows as new also on an entity that is deleted at once.
    w.remove<NotShared>(entity);
    w.set(entity, NotShared{sorted_list(w, std::move(list))});
}

Id in_tree(World& w, Id entity, Id machine) {
    const Id original = original_of(w, entity);
    const auto there = [&](Id id) { return w.alive(id) && machines::machine_of(w, id) == machine; };
    if (there(original)) return original;
    Id found;
    w.query<const Copy>().each([&](Id id, const Copy& c) {
        if (c.of == original && there(id)) found = id;
    });
    return found;
}

Id raised_on(World& w, Id entity) {
    const Id original = original_of(w, entity);
    return w.alive(original) && !kept_own(w, entity) && !kept_own(w, original) ? original : entity;
}

Id topmost(World& w, Id board) {
    Id top;
    order::Key highest = 0;
    for (Handle kid : w.kids(board))
        if (const Placement* at = w.get<Placement>(kid); at && order::key_of(*at) > highest) {
            highest = order::key_of(*at);
            top = kid.id;
        }
    return top;
}

Share::Share(World& w, size_t piece) : w_(w), s_(w.store()), piece_(piece), turn_(w.step_number()) {
    w_.type<Copy>();
    w_.type<NotShared>();
}

void Share::run() {
    const bool again = w_.step_number() > turn_ + 1, first_round = w_.step_number() != turn_;
    // What changed while it was off is not known, so it starts again from the trees as they are.
    if (again) forget();
    turn_ = w_.step_number();
    copy_changes(again, first_round);
}

void Share::keep_up() {
    if (trees_.size() > 1 && w_.step_number() <= turn_ + 1) copy_changes(false, false);
}

bool Share::filling(Id machine) const {
    const Pool& boards = boards_of(w_);
    if (boards.count < 2 || w_.step_number() > turn_ + 1) return false;
    for (const Tree& t : trees_)
        if (t.machine == machine) return !t.fill.empty();
    return std::any_of(boards.owner, boards.owner + boards.count, [&](Id board) { return w_.parent(board) == machine && shares(board); });
}

void Share::copy_changes(bool again, bool in_turn) {
    if (read_step_ != w_.step_number()) ops_read_ = changes_read_ = 0;
    read_step_ = w_.step_number();
    if (boards_of(w_).count < 2) return forget();
    const Author own_author = w_.author();
    const std::span<const LoggedOp> all_ops = w_.step_ops().subspan(ops_read_);
    const std::span<const Change> all_changes = w_.step_changes().subspan(changes_read_);
    // Its own writes add to those lists while it reads them.
    const std::vector<LoggedOp> ops(all_ops.begin(), all_ops.end());
    const std::vector<Change> changes(all_changes.begin(), all_changes.end());
    never_ = {s_.find_type(Reflect<ink::Unfinished>::name), s_.find_type(Reflect<StreamSource>::name), s_.find_type(Reflect<StreamEnd>::name), s_.find_type(Reflect<StreamState>::name),
              s_.find_type(Reflect<input::Selected>::name), s_.find_type(Reflect<PictureState>::name), s_.find_type(Reflect<RenderFailure>::name)};
    sink_ = s_.find_type(Reflect<StreamSink>::name);
    drop_trees();
    follow(ops, changes);
    find_trees(again);
    if (in_turn) fill();
    // Once everything has its place, so that what a value names is there to be named; that may bring more.
    for (size_t i = 0; i < fresh_.size(); ++i) level(Fresh(fresh_[i]));
    fresh_.clear();
    spread(ops, changes);
    write_as(own_author);
    ops_read_ = w_.step_ops().size();
    changes_read_ = w_.step_changes().size();
}

void Share::forget() {
    if (trees_.empty()) return;
    trees_.clear();
    numbers_.clear();
    originals_.clear();
    free_.clear();
    past_.clear();
    oldest_.clear();
}

void Share::write_as(const Author& by) {
    if (by == w_.author()) return;
    w_.collect(w_.author());
    w_.set_author(by);
}

bool Share::own(Id id) const {
    const NotShared* mark = w_.get<NotShared>(id);
    return mark && !mark->types;
}

bool Share::own(Id id, TypeId t) {
    const NotShared* mark = w_.get<NotShared>(id);
    return mark && sync::live_type(s_, lists_.get(w_, mark->types), t);
}

std::optional<Share::Spot> Share::spot_of(Id id) const {
    if (const uint32_t* n = numbers_.find(id.v))
        for (size_t k = 0; k < trees_.size(); ++k)
            if (trees_[k].at[*n] == id) return Spot{*n, k};
    return std::nullopt;
}

// The tree whose board the entity is under, and whether it is that iPad's own.
Share::Where Share::where_is(Id id, size_t& tree) const {
    bool kept = false;
    for (Id up = id; up; up = w_.parent(up)) {
        kept = kept || own(up);
        for (tree = 0; tree < trees_.size(); ++tree)
            if (trees_[tree].board == up) return kept ? Where::Own : Where::Shared;
    }
    return Where::Outside;
}

// An entity and everything under it, parents first, without what is its iPad's own unless asked for.
std::vector<Id> Share::under(Id top, bool with_own) const {
    std::vector<Id> out{top};
    for (size_t i = 0; i < out.size(); ++i)
        for (Handle kid : w_.kids(out[i]))
            if (with_own || !own(kid.id)) out.push_back(kid.id);
    return out;
}

// A board is shared while it stands under its machine and is not kept that iPad's own.
bool Share::shares(Id board) const {
    const Id machine = w_.parent(board);
    return machine && !w_.parent(machine) && !own(board);
}

// First of all, so what goes with an iPad's board stays on the others.
void Share::drop_trees() {
    for (size_t k = trees_.size(); k-- > 0;) {
        if (shares(trees_[k].board)) continue;
        for (uint32_t n = 0; n < originals_.size(); ++n) clear(k, n);
        trees_.erase(trees_.begin() + std::ptrdiff_t(k));
    }
}

// Boards that were shared before come first, as they are; each new one is filled from those.
void Share::find_trees(bool again) {
    const Pool& pool = boards_of(w_);
    const std::vector<Id> boards(pool.owner, pool.owner + pool.count);
    std::vector<std::pair<bool, Id>> found;
    for (Id board : boards) {
        const bool known = std::any_of(trees_.begin(), trees_.end(), [&](const Tree& t) { return t.board == board; });
        if (known || !shares(board)) continue;
        const bool before = w_.has<Copy>(board) || std::any_of(boards.begin(), boards.end(), [&](Id other) {
            const Copy* copy = w_.get<Copy>(other);
            return copy && copy->of == board;
        });
        found.emplace_back(!before, board);
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return std::pair(a.first, a.second.v) < std::pair(b.first, b.second.v); });
    const auto fresh = std::find_if(found.begin(), found.end(), [](const auto& f) { return f.first; });
    for (auto f = found.begin(); f != fresh; ++f) add_tree(f->second, false);
    if (again) catch_up();
    for (auto f = fresh; f != found.end(); ++f) add_tree(f->second, true);
}

// What was made or deleted while it was off; what was taken out of something deleted goes where it stands on the other iPads.
void Share::catch_up() {
    write_as(kFilling);
    // What each iPad has, also what is its own.
    std::vector<std::vector<bool>> has;
    for (const Tree& t : trees_) {
        has.emplace_back(originals_.size());
        for (Id id : under(t.board, true))
            if (const uint32_t* n = numbers_.find(original_of(w_, id).v)) has.back()[*n] = true;
    }
    for (uint32_t n = 0; n < originals_.size(); ++n) {
        if (s_.alive(originals_[n]) || std::all_of(has.begin(), has.end(), [&](const auto& there) { return there[n]; })) continue;
        const Id copy = std::find_if(trees_.begin(), trees_.end(), [&](const Tree& t) { return bool(t.at[n]); })->at[n];
        take_away(copy);
        w_.destroy(copy);
    }
    for (const Tree& t : trees_)
        for (Id id : under(t.board, false))
            for (size_t k = 0; k < trees_.size(); ++k)
                if (!has[k][*numbers_.find(id.v)]) copy_into(k, id);
    for (uint32_t n = 0; n < originals_.size(); ++n) {
        const auto stands = [&](const Tree& t) { return t.at[n] && w_.parent(t.at[n]); };
        const auto placed = std::find_if(trees_.begin(), trees_.end(), stands);
        if (placed != trees_.end() && std::any_of(trees_.begin(), trees_.end(), [&](const Tree& t) { return t.at[n] && !stands(t); })) move(placed->at[n], kFilling);
    }
}

void Share::add_tree(Id board, bool fresh) {
    const size_t tree = trees_.size();
    trees_.push_back({w_.parent(board), board, std::vector<Id>(originals_.size()), {}, {}});
    write_as(kFilling);
    // What is on the first board is entered as the next one is filled with it.
    if (fresh && !tree) return (void)enter(tree, board);
    if (fresh) {
        const Id first = trees_.front().board;
        w_.set(board, Copy{originals_[*numbers_.find(first.v)], true});
        fresh_.push_back({first, board, kFilling});
    }
    const std::vector<Id> mine = under(board, false);
    for (Id id : mine) enter(tree, id);
    if (const Copy* copy = w_.get<Copy>(board); !copy || !copy->filling) return;
    for (size_t k = 0; k < tree; ++k) {
        trees_[tree].fill.push_back(trees_[k].board);
        if (const Id top = topmost(w_, trees_[k].board)) bring(tree, top);
        if (!fresh) continue;
        for (Id id : mine) copy_into(k, id);
    }
}

// Each new iPad's tree gets some more of what the others have.
void Share::fill() {
    write_as(kFilling);
    for (size_t tree = 0; tree < trees_.size(); ++tree) {
        if (trees_[tree].fill.empty()) continue;
        for (size_t n = 0; n < piece_ && !trees_[tree].fill.empty(); ++n) {
            const Id id = trees_[tree].fill.front();
            trees_[tree].fill.pop_front();
            size_t from = 0;
            if (!s_.alive(id) || where_is(id, from) != Where::Shared || from == tree) continue;
            if (!trees_[tree].kept.count(originals_[enter(from, id)].v)) copy_into(tree, id);
            for (Handle kid : w_.kids(id))
                if (!own(kid.id)) trees_[tree].fill.push_back(kid.id);
        }
        if (trees_[tree].fill.empty()) w_.write<Copy>(trees_[tree].board)->filling = false;
    }
}

// The entity's number, that of the one it is a copy of if there is one.
uint32_t Share::enter(size_t tree, Id id) {
    const Id original = original_of(w_, id);
    uint32_t n = 0;
    if (const uint32_t* known = numbers_.find(original.v)) {
        n = *known;
    } else {
        if (free_.empty()) {
            free_.push_back(uint32_t(originals_.size()));
            originals_.emplace_back();
            for (Tree& t : trees_) t.at.emplace_back();
        }
        n = free_.back();
        free_.pop_back();
        originals_[n] = original;
        numbers_[original.v] = n;
    }
    trees_[tree].at[n] = id;
    numbers_[id.v] = n;
    return n;
}

// Makes the entity in another tree, unless it is there or that tree lacks its place.
void Share::copy_into(size_t tree, Id id) {
    const uint32_t* n = numbers_.find(id.v);
    if (!n || trees_[tree].at[*n]) return;
    const uint32_t number = *n;
    const Id parent = bring(tree, w_.parent(id));
    // What is brought for it may have brought it too.
    if (!parent || trees_[tree].at[number]) return;
    const Id made = w_.create(parent, Copy{originals_[number]});
    trees_[tree].at[number] = made;
    numbers_[made.v] = number;
    fresh_.push_back({id, made, w_.author()});
}

// What stands for the entity in a tree, if anything does; one that is still being filled gets it at once.
Id Share::bring(size_t tree, Id id) {
    const auto there = [&] {
        const uint32_t* n = numbers_.find(id.v);
        return n ? trees_[tree].at[*n] : Id{};
    };
    if (there() || trees_[tree].fill.empty() || !s_.alive(id)) return there();
    const Author by = w_.author();
    write_as(kFilling);
    if (const uint32_t* n = numbers_.find(id.v); !n) {
        place(id);
    } else if (!trees_[tree].kept.count(originals_[*n].v)) {
        copy_into(tree, id);
        // What is in it still has its turn, wherever the iPad moves this one meanwhile.
        trees_[tree].fill.push_back(id);
    }
    write_as(by);
    return there();
}

// A tree no longer has this one; a number no tree has is free again.
void Share::clear(size_t tree, uint32_t number) {
    const Id mine = std::exchange(trees_[tree].at[number], Id{});
    if (!mine) return;
    if (mine != originals_[number]) numbers_.erase(mine.v);
    if (std::any_of(trees_.begin(), trees_.end(), [&](const Tree& t) { return bool(t.at[number]); })) return;
    numbers_.erase(originals_[number].v);
    free_.push_back(number);
}

// Deletes first, so one beats whatever else happened to the entity at that moment; then places, of which the last counts.
void Share::follow(std::span<const LoggedOp> ops, std::span<const Change> changes) {
    const TypeId mark = w_.type<NotShared>();
    for (const Change& c : changes)
        if (c.type == mark && own(c.id)) leave(c.id);
    for (const LoggedOp& o : ops) {
        if (o.op.op == Op::Add && o.op.type == mark && !s_.alive(o.op.id)) leave(o.op.id);
        if (o.op.op != Op::Destroy) continue;
        write_as(o.author);
        take_away(o.op.id);
    }
    std::vector<std::pair<Id, Author>> moves;
    std::unordered_set<uint32_t> placed;
    for (auto o = ops.rbegin(); o != ops.rend(); ++o) {
        const Op op = o->op.op;
        const bool unmarked = op == Op::Remove && o->op.type == mark;
        if (!s_.alive(o->op.id) || (op != Op::Create && op != Op::Parent && !unmarked)) continue;
        write_as(o->author);
        if (place(o->op.id) && placed.insert(*numbers_.find(o->op.id.v)).second) moves.emplace_back(o->op.id, o->author);
    }
    std::reverse(moves.begin(), moves.end());
    // A move that would make a loop now is tried again after the others.
    const auto move_all = [&] {
        for (size_t before = moves.size() + 1; moves.size() < before;) {
            before = moves.size();
            std::erase_if(moves, [&](const auto& m) { return move(m.first, m.second); });
        }
    };
    move_all();
    // What is left was moved into each other on several iPads: the last move counts, so all of it goes where it stands in that tree.
    if (!moves.empty()) {
        const auto [last, by] = moves.back();
        const std::vector<Id>& there = trees_[spot_of(last)->tree].at;
        for (auto& [id, mover] : moves)
            if (const Id same = there[*numbers_.find(id.v)]) {
                id = same;
                mover = by;
            }
        move_all();
    }
    // The rest of what was deleted goes too, but for what moved out of it.
    write_as(kFilling);
    for (; !rest_.empty(); rest_.pop_front()) {
        const Id id = rest_.front();
        if (!s_.alive(id) || w_.parent(id)) continue;
        const std::vector<Id> all = under(id, true);
        for (auto e = all.rbegin(); e != all.rend(); ++e) {
            take_away(*e);
            w_.destroy(*e);
        }
    }
    // With other components kept, or none any more, the entity takes the others' for the rest.
    const auto again = [&](Id id) {
        const std::optional<Spot> at = spot_of(id);
        for (size_t k = 0; at && k < trees_.size(); ++k)
            if (const Id there = trees_[k].at[at->number]; there && k != at->tree) return fresh_.push_back({there, id, kFilling, true});
    };
    for (const Change& c : changes)
        if (c.type == mark) again(c.id);
    for (const LoggedOp& o : ops)
        if (o.op.op == Op::Remove && o.op.type == mark) again(o.op.id);
}

// Shares an entity now under a board with what is under it, and takes one that left its board from the others; true for one that was shared in this tree already.
bool Share::place(Id id) {
    size_t tree = 0;
    const Where where = where_is(id, tree);
    if (const std::optional<Spot> was = spot_of(id)) {
        if (where == Where::Shared && was->tree == tree) return true;
        if (where == Where::Own && was->tree == tree) {
            leave(id);
            return false;
        }
        const std::vector<Id> all = under(id, true);
        for (auto e = all.rbegin(); e != all.rend(); ++e) take_away(*e);
    }
    if (where != Where::Shared) return false;
    // While all others are still being filled, the rest has its turn, and this one goes ahead with what it is in.
    const bool alone = std::ranges::all_of(trees_, [&](const Tree& t) { return &t == &trees_[tree] || !t.fill.empty(); });
    Id top = id;
    while (!alone && !spot_of(w_.parent(top))) top = w_.parent(top);
    for (Id e : alone ? std::vector{id} : under(top, false)) {
        if (spot_of(e)) continue;
        const uint32_t n = enter(tree, e);
        for (size_t k = 0; k < trees_.size(); ++k) {
            if (k == tree) continue;
            if (const Id there = trees_[k].at[n]) fresh_.push_back({there, e, kFilling, true});
            else copy_into(k, e);
            if (alone) trees_[k].fill.push_back(e);
        }
    }
    return false;
}

// Puts the others where this one stands; false if one can't go there yet.
bool Share::move(Id id, const Author& by) {
    const std::optional<Spot> at = spot_of(id);
    if (!at) return true;
    bool done = true;
    for (size_t k = 0; k < trees_.size(); ++k) {
        if (k == at->tree) continue;
        // Where it stands now may have had its turn already.
        if (!trees_[k].fill.empty()) trees_[k].fill.push_back(id);
        const Id copy = trees_[k].at[at->number];
        if (!copy) continue;
        write_as(by);
        const Id parent = bring(k, w_.parent(id));
        if (!parent || w_.parent(copy) == parent) continue;
        if (w_.set_parent(copy, parent)) remember(copy, kNoType, nullptr);
        else done = false;
    }
    return done;
}

// The entity and everything under it are their iPad's own from now on; what was under a deleted one is read where another iPad has it.
void Share::leave(Id id) {
    const std::optional<Spot> at = spot_of(id);
    if (!at) return;
    Id standing = id;
    for (const Tree& t : trees_)
        if (!s_.alive(standing) && t.at[at->number]) standing = t.at[at->number];
    for (Id e : under(standing, true))
        if (const uint32_t* n = numbers_.find(e.v)) {
            if (!trees_[at->tree].fill.empty()) trees_[at->tree].kept.insert(originals_[*n].v);
            clear(at->tree, *n);
        }
}

// An entity gone from its board goes from the others.
void Share::take_away(Id id) {
    const std::optional<Spot> at = spot_of(id);
    if (!at) return;
    for (size_t k = 0; k < trees_.size(); ++k) {
        const Id copy = trees_[k].at[at->number];
        clear(k, at->number);
        if (!copy || copy == id) continue;
        for (Handle kid : w_.kids(copy))
            if (const uint32_t* n = numbers_.find(kid.id.v); n ? !trees_[at->tree].at[*n] : !own(kid.id)) rest_.push_back(kid.id);
        w_.destroy(copy);
    }
}

// The last change of a component counts, in whichever iPad's tree it was made.
void Share::spread(std::span<const LoggedOp> ops, std::span<const Change> changes) {
    std::unordered_set<uint64_t> done;
    const auto one = [&](Id id, TypeId t, const Author& by) {
        const std::optional<Spot> at = spot_of(id);
        if (!at || !sync::synced(s_, t) || own(id, t) || !done.insert(uint64_t(at->number) << 32 | t).second) return;
        for (size_t k = 0; k < trees_.size(); ++k)
            if (const Id copy = trees_[k].at[at->number]; copy && k != at->tree) give(id, copy, t, by, true);
    };
    for (auto o = ops.rbegin(); o != ops.rend(); ++o)
        if (o->op.op == Op::Add || o->op.op == Op::Remove) one(o->op.id, o->op.type, o->author);
    for (auto c = changes.rbegin(); c != changes.rend(); ++c) one(c->id, c->type, c->author);
}

// A new copy gets everything; one that is shared again takes its place and the rest from another iPad's.
void Share::level(const Fresh& f) {
    if (!spot_of(f.from) || !spot_of(f.to)) return;
    if (f.known) move(f.from, f.by);
    std::vector<TypeId> types;
    for (Id id : {f.from, f.to}) sync::each_component(w_, id, [&](TypeId t, const void*, size_t) { types.push_back(t); });
    for (TypeId t : types) give(f.from, f.to, t, f.by, f.known);
}

// Makes a component of one entity what it is on another; known is one its iPad may be changing at this moment. The iPad that draws a stroke finishes it, and the machine that makes a stream makes it for every iPad.
void Share::give(Id from, Id to, TypeId t, const Author& by, bool known) {
    if (!sync::synced(s_, t) || std::ranges::find(never_, t) != never_.end() || t == w_.type<NotShared>() || own(from, t) || own(to, t)) return;
    write_as(by);
    const TypeInfo& type = s_.type(t);
    const void* value = s_.get(from, t);
    if (value) {
        const auto* bytes = static_cast<const std::byte*>(value);
        value_.assign(bytes, bytes + type.size);
        if (t != sink_) name_own(type, spot_of(to)->tree);
    }
    const void* had = s_.get(to, t);
    if (value ? had && (!type.size || same_value(type, had, value_.data())) : !had) return;
    if (known) remember(to, t, had);
    if (value) s_.add(to, t, type.size ? value_.data() : nullptr);
    else s_.remove(to, t);
}

// What a value names is the tree's own, where the tree has it.
void Share::name_own(const TypeInfo& type, size_t tree) {
    for (const FieldInfo& f : type.fields) {
        if (f.kind != Scalar::Id) continue;
        for (uint32_t i = 0; i < f.count; ++i) {
            std::byte* at = value_.data() + f.offset + size_t(i) * sizeof(Id);
            Id named;
            std::memcpy(&named, at, sizeof(named));
            if (const Id there = bring(tree, named)) std::memcpy(at, &there, sizeof(named));
        }
    }
}

// Keeps what an iPad had until another iPad's change; a live value is in a step of its own only once it settles.
void Share::remember(Id id, TypeId t, const void* had) {
    if (w_.author().agent != sync::kSyncAgent) return;
    uint64_t step = w_.step_number();
    const LiveSync* live = t == kNoType ? nullptr : w_.get<LiveSync>(id);
    if (live && sync::live_type(s_, lists_.get(w_, live->types), t)) step += sync::live_gap(*live, own_steps_per_second(w_));
    const auto [found, fresh] = past_.try_emplace(Part{id.v, t});
    std::vector<Past>& past = found->second;
    if (fresh) {
        oldest_.push_back(found->first);
        if (oldest_.size() > kMostPast) {
            past_.erase(oldest_.front());
            oldest_.pop_front();
        }
    }
    if (!past.empty() && past.back().step >= step) return;
    const auto* bytes = static_cast<const std::byte*>(had);
    const size_t size = had ? s_.type(t).size : 0;
    past.push_back({step, had != nullptr, std::vector<std::byte>(bytes, bytes + size)});
    // An iPad that is away still has the first, and one that is not has one of the last.
    if (past.size() > 1 + kPastBytes / (sizeof(Past) + size)) past.erase(past.begin() + 1);
}

uint64_t Share::brought(Id id, TypeId t) const {
    const auto found = past_.find(Part{id.v, t});
    return found == past_.end() || found->second.empty() ? 0 : found->second.back().step;
}

bool Share::merge(Id id, TypeId t, uint64_t applied, std::vector<std::byte>* value) {
    const auto found = past_.find(Part{id.v, t});
    if (found == past_.end()) return true;
    std::vector<Past>& past = found->second;
    std::erase_if(past, [&](const Past& p) { return p.step <= applied; });
    if (past.empty()) return true;
    const Past base = std::move(past.front());
    // Until it has this step, it goes on from what it made.
    past.assign(1, {w_.step_number(), value != nullptr, value ? *value : std::vector<std::byte>()});
    if (!base.had || !value) return base.had || value;
    const TypeInfo& type = s_.type(t);
    const auto* now = static_cast<const std::byte*>(s_.get(id, t));
    std::vector<std::byte> merged(now ? now : value->data(), (now ? now : value->data()) + type.size);
    bool changed = false;
    // A field with parts, as a position, is changed as a whole.
    for (size_t from = 0, to = 0; from < type.fields.size(); from = to) {
        bool mine = false;
        for (; to < type.fields.size() && field_of(type.fields[to]) == field_of(type.fields[from]); ++to) {
            const FieldInfo& f = type.fields[to];
            mine = mine || std::memcmp(base.value.data() + f.offset, value->data() + f.offset, size_t(f.size) * f.count);
        }
        for (size_t i = from; mine && i < to; ++i) {
            const FieldInfo& f = type.fields[i];
            std::memcpy(merged.data() + f.offset, value->data() + f.offset, size_t(f.size) * f.count);
        }
        changed = changed || mine;
    }
    *value = std::move(merged);
    return changed;
}

} // namespace dv::share
