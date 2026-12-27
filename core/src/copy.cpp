#include "davinci/copy.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <unordered_map>

#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "board_reader.hpp"
#include "copy_block.hpp"
#include "davinci/bytes.hpp"
#include "davinci/payloads.hpp"
#include "davinci/steady.hpp"
#include "davinci/sync.hpp"

namespace dv {

namespace {

using Clock = std::chrono::steady_clock;

// A frame of a push goes to the board once it is this long.
constexpr size_t kFrameBytes = size_t(64) << 10;
// A push into empty room starts at the front again past this, so a quiet system keeps little memory in use.
constexpr uint64_t kFrontAgain = uint64_t(1) << 20;
// What a system changed is sorted and thinned out once this much came on top of twice what was left the last time.
constexpr size_t kThinOut = 4096;

// What to look at: a component of an entity or, with none, the entity itself, which comes before its components.
struct Key {
    Id id;
    TypeId type = kNoType;
    bool operator==(const Key&) const = default;
    bool operator<(const Key& o) const { return id != o.id ? id < o.id : type + 1 < o.type + 1; }
};
struct KeyHash {
    size_t operator()(const Key& k) const { return size_t(k.id.v * 0x9E3779B97F4A7C15ull ^ k.type); }
};

void keep_each_once(std::vector<Key>& keys) {
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
}

// A bit for each field of a value, the last for all from there on. All of them: the component itself came or went.
constexpr uint64_t kWhole = ~uint64_t(0);
constexpr uint64_t bit_of(uint32_t field) { return uint64_t(1) << std::min(field, 63u); }

// Calls f(bit, offset, size) for each field of a type; one that names none counts as one field.
template <class F> void each_field(const TypeInfo& t, F&& f) {
    if (!t.fields.n && t.size) f(uint64_t(1), 0u, t.size);
    for (uint32_t k = 0; k < t.fields.n; ++k) f(bit_of(k), t.fields[k].offset, t.fields[k].size * t.fields[k].count);
}

std::vector<TypeId> components_of(const Store& s, Id id) {
    const Table& t = s.tables[s.loc(id)->table];
    std::vector<TypeId> out(t.types, t.types + t.ntypes);
    if (s.may_have_sparse(id))
        for (size_t i = 0; i < s.pools.n; ++i)
            if (s.pool_get(s.pools[i], id)) out.push_back(s.pools[i].type);
    return out;
}

void forget_marks(Store& s) {
    s.drain_changes([](Id, TypeId, const void*) {});
    s.drain_log([](const StructOp&) {});
    s.drain_orphans([](const Orphan&) {});
}

// What was handed in and isn't on the board yet. In two halves, so a field handed in over and over still leaves the older one.
class InFlight {
public:
    void add(const Key& k, uint64_t fields) { *halves_[older_ ^ 1].try_emplace(k, 0).first |= fields; }
    void ends_at(uint64_t handed) { ends_[older_ ^ 1] = handed; }
    // The board is done with the pushes up to here.
    void landed(uint64_t taken) {
        for (int k = 0; k < 2 && taken >= ends_[older_]; ++k) {
            if (!halves_[older_].empty()) halves_[older_].clear();
            older_ ^= 1;
        }
    }
    uint64_t fields(const Key& k) const {
        uint64_t all = 0;
        for (const auto& half : halves_)
            if (const uint64_t* f = half.empty() ? nullptr : half.find(k)) all |= *f;
        return all;
    }

private:
    std::array<SteadyMap<Key, uint64_t, KeyHash>, 2> halves_;
    std::array<uint64_t, 2> ends_{};
    size_t older_ = 0;
};

} // namespace

#if defined(__linux__)
// The block may be shared between processes, so the futex is too.
void ring(CopyBlock& b) {
    b.bell.fetch_add(1);
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(&b.bell), FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

void sleep_on(CopyBlock& b, uint32_t heard, double seconds) {
    constexpr double kNsPerSecond = 1e9;
    const double whole = std::floor(seconds);
    timespec t{};
    if (std::isfinite(seconds)) t = {time_t(whole), long((seconds - whole) * kNsPerSecond)};
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(&b.bell), FUTEX_WAIT, heard, std::isfinite(seconds) ? &t : nullptr, nullptr, 0);
}
#else
namespace {
std::mutex bells_m;
std::condition_variable bells;
} // namespace

// Off Linux asynchronous systems run on threads only, which share one place to sleep.
void ring(CopyBlock& b) {
    {
        std::lock_guard<std::mutex> g(bells_m);
        b.bell.fetch_add(1);
    }
    bells.notify_all();
}

void sleep_on(CopyBlock& b, uint32_t heard, double seconds) {
    std::unique_lock<std::mutex> g(bells_m);
    const auto rang = [&] { return b.bell.load() != heard; };
    if (std::isfinite(seconds)) bells.wait_for(g, std::chrono::duration<double>(seconds), rang);
    else bells.wait(g, rang);
}
#endif

// A system's copy of the ECS, beside what the board had when they last met.
class Copy {
public:
    explicit Copy(CopyBlock& b);
    static Copy& of(World& w) {
        DV_CHECK(w.copy_, "pull, push and wait work on an asynchronous system's copy only");
        return *w.copy_;
    }
    World& world() { return *w_; }
    bool pull();
    void push();
    bool wait(Id entity, double seconds);

private:
    // One thing as the board had it: an entity and its parent, or a value, whose bytes are in bytes_.
    struct Got {
        Id id;
        TypeId type = kNoType;
        bool has = false;
        // All the entity's components follow.
        bool all = false;
        Id parent;
        size_t at = 0;
    };
    struct Heard {
        TypeId type;
        Id id;
        uint64_t step;
        std::vector<std::byte> bytes;
    };

    bool stopped() const { return b_.stop.load(); }
    void take_own();
    void next_ids();
    void same_types();

    bool read_list(Id waits_on);
    void look_at_everything();
    bool caught_up();
    bool learn_types();
    bool look();
    bool list_everyone();
    bool look_at(const Key& k, bool all);
    bool look_at_entity(Id id, BoardReader::Place& at, bool all);
    bool look_at_value(Id id, const BoardReader::Place& at, TypeId t, bool even_none);

    void merge();
    bool merge_entity(const Got& g);
    void merge_value(Id id, TypeId t, bool has, const std::byte* value);
    bool move(Id id, Id parent);
    void place_the_rest();
    void deliver();

    void hand_payloads();
    void hand_entities();
    bool hand_parent(Id id);
    void hand_value(Id id, TypeId t);
    void hand_events();
    void tell_type(TypeId t);
    template <class F> void command(Handed what, F&& write);
    void send_frame();
    void wait_for_room(uint64_t bytes);

    CopyBlock& b_;
    const StepList& steps_;
    BoardReader board_;
    // The copy the system works on, and what the board had, or was handed, when they last met. Both number types alike.
    std::unique_ptr<World> w_, last_;
    Store &mine_, &theirs_;
    uint64_t ids_end_;

    // What the system changed since its last push.
    std::vector<Key> own_;
    size_t own_thin_ = 0;
    std::vector<std::vector<std::byte>> payloads_;
    InFlight flying_;

    // How far the list of changes is read, and what is still to be looked at because of it.
    uint64_t listed_;
    std::vector<Listed> raw_;
    std::vector<Key> looks_;
    std::vector<Heard> heard_;
    // A copy of everything: how far the tables are read, and who is still to be looked at.
    bool everything_ = true;
    uint32_t table_ = 1, row_ = UINT32_MAX;
    std::vector<Id> everyone_;
    // By the board's type numbers, the copy's.
    std::vector<TypeId> type_of_;
    // What this pause gave, and the entity in it that was looked at whole last.
    std::vector<Got> got_;
    std::vector<std::byte> bytes_;
    Id whole_;
    // Who belongs under a parent that isn't here yet.
    std::unordered_map<Id, Id, IdHash> unplaced_;

    // The frame being written, how much was handed in, and the types the board was told of.
    Writer frame_;
    uint64_t handed_ = 0;
    std::vector<bool> told_;
};

Copy::Copy(CopyBlock& b)
    : b_(b), steps_(*b.start.steps), board_(b.start.board, b.start.steps), w_(World::create(b.start.board->device, b.start.board->arena->reserved())),
      last_(World::create(b.start.board->device, b.start.board->arena->reserved())), mine_(w_->store()), theirs_(last_->store()),
      ids_end_(b.start.first_id + kIdBlock), listed_(steps_.end.load()) {
    w_->copy_ = this;
    mine_.set_next_counter(mine_.device, b.start.first_id);
    w_->payloads().on_put = [this](Hash128, const void* data, size_t n) {
        const auto* p = static_cast<const std::byte*>(data);
        payloads_.emplace_back(p, p + n);
    };
}

// Marks and structural changes, also those that code on the copy had the world collect.
void Copy::take_own() {
    const auto noted = [&](const StructOp& op) { own_.push_back({op.id, op.op == Op::Add || op.op == Op::Remove ? op.type : kNoType}); };
    for (const Change& c : w_->changes_) own_.push_back({c.id, c.type});
    for (const LoggedOp& o : w_->ops_) noted(o.op);
    w_->changes_.clear();
    w_->ops_.clear();
    w_->seen_changes_ = w_->seen_ops_ = 0;
    mine_.drain_changes([&](Id id, TypeId t, const void*) { own_.push_back({id, t}); });
    mine_.drain_log(noted);
    mine_.drain_orphans([](const Orphan&) {});
    if (own_.size() < own_thin_ * 2 + kThinOut) return;
    keep_each_once(own_);
    own_thin_ = own_.size();
}

void Copy::next_ids() {
    uint64_t& next = mine_.next_counters[mine_.device];
    DV_CHECK(next <= ids_end_, "an asynchronous system made more entities between two pushes than it has ids");
    if (ids_end_ - next > kIdBlock / 2) return;
    if (const uint64_t first = b_.next_ids.exchange(0)) {
        next = first;
        ids_end_ = first + kIdBlock;
    }
}

void Copy::same_types() {
    while (theirs_.type_count() < mine_.type_count()) {
        const TypeId t = TypeId(theirs_.type_count());
        Writer out;
        sync::write_typedef(mine_, t, out);
        Reader in(out.buf());
        TypeId number;
        DV_CHECK(theirs_.register_type(sync::read_typedef(in, number)) == t, "a copy's two stores number their types alike");
    }
}

// pull

bool Copy::pull() {
    DV_CHECK(!w_->iterating(), "pull: not inside a loop over the copy");
    take_own();
    const uint64_t next = mine_.next_counter(mine_.device);
    b_.asleep.store(Asleep::ForPause);
    while (!stopped() && !caught_up()) {}
    b_.asleep.store(Asleep::No);
    place_the_rest();
    forget_marks(mine_);
    forget_marks(theirs_);
    // The board's entities raised it past the system's own ids.
    mine_.next_counters[mine_.device] = next;
    next_ids();
    if (stopped()) return false;
    b_.last_pull.store(steps_.steps_done.load());
    deliver();
    return true;
}

// Does what one pause allows; true once the copy has everything there is.
bool Copy::caught_up() {
    const uint32_t bell = b_.bell.load();
    read_list({});
    if (!everything_ && everyone_.empty() && looks_.empty() && heard_.empty()) return true;
    if (!board_.open()) {
        if (steps_.turn.load() % 2) sleep_on(b_, bell, kForever);
        return false;
    }
    if (steps_.end.load() != listed_) return false;
    flying_.landed(b_.taken.load());
    const bool all = learn_types() && look();
    merge();
    return all;
}

// Reads the list on from where it was left. True when there is news in it: a change someone else made, to this entity if one is named.
bool Copy::read_list(Id waits_on) {
    const uint64_t end = steps_.end.load(), n = end - listed_;
    if (!n) return everything_;
    if (n <= StepList::kEntries) {
        raw_.resize(n);
        const uint64_t first = listed_ % StepList::kEntries, behind = std::min(n, StepList::kEntries - first);
        read_shared(&steps_.entries[first], raw_.data(), behind * sizeof(Listed));
        read_shared(&steps_.entries[0], raw_.data() + behind, (n - behind) * sizeof(Listed));
        std::atomic_thread_fence(std::memory_order_acquire);
    }
    // Too far behind: some of these entries are gone, or being replaced.
    const bool lost = steps_.reached.load() - listed_ > StepList::kEntries;
    listed_ = end;
    if (lost) {
        look_at_everything();
        return true;
    }
    bool news = everything_;
    for (uint64_t i = 0; i < n; ++i) {
        const Listed& e = raw_[i];
        news |= e.from != b_.start.number && e.from != kFollows && (!waits_on || waits_on.v == e.id);
        if (!e.is_event) {
            looks_.push_back({Id(e.id), e.type});
            continue;
        }
        EventHead head;
        std::memcpy(&head, &raw_[i + 1], sizeof(head));
        const auto* bytes = reinterpret_cast<const std::byte*>(raw_.data() + i + 2);
        heard_.push_back({e.type, Id(e.id), head.step, {bytes, bytes + head.size}});
        i += entries_after(head.size);
    }
    keep_each_once(looks_);
    return news;
}

// Everyone on the board is looked at whole, and those on the copy once more, for the ones the board no longer has.
void Copy::look_at_everything() {
    everything_ = true;
    table_ = 1;
    row_ = UINT32_MAX;
    everyone_.clear();
    looks_.clear();
    for (size_t t = 1; t < theirs_.tables.n; ++t)
        for (uint32_t row = 0; row < theirs_.tables[t].rows; ++row) looks_.push_back({theirs_.tables[t].ids[row]});
}

bool Copy::learn_types() {
    while (type_of_.size() < board_.types()) {
        TypeDesc d;
        if (!board_.type(TypeId(type_of_.size()), d)) return false;
        type_of_.push_back(mine_.register_type(d));
    }
    same_types();
    return true;
}

// Reads what there is to look at until the pause ends; true when that was all.
bool Copy::look() {
    if (everything_ && !list_everyone()) return false;
    for (; !everyone_.empty(); everyone_.pop_back())
        if (!look_at({everyone_.back()}, true)) return false;
    size_t done = 0;
    while (done < looks_.size() && look_at(looks_[done], false)) ++done;
    looks_.erase(looks_.begin(), looks_.begin() + ptrdiff_t(done));
    return looks_.empty();
}

// From each table's last row to its first, over several pauses if need be: a row that moves meanwhile only moves down.
bool Copy::list_everyone() {
    for (; table_ < board_.tables(); ++table_, row_ = UINT32_MAX) {
        const BoardReader::TableView* t;
        if (!board_.table(table_, t)) return false;
        for (row_ = std::min(row_, t->table.rows); row_;) {
            const uint32_t n = std::min(row_, kBlockRows);
            const size_t at = everyone_.size();
            everyone_.resize(at + n);
            if (!board_.read(t->table.ids + (row_ - n), everyone_.data() + at, n * sizeof(Id))) {
                everyone_.resize(at);
                return false;
            }
            row_ -= n;
        }
    }
    everything_ = false;
    return true;
}

// Reads one entity or value, all of it or none; an entity the copy doesn't have is read whole.
bool Copy::look_at(const Key& k, bool all) {
    if (k.id == whole_) return true;
    BoardReader::Place at;
    if (!board_.find(k.id, at)) return false;
    if (!at) {
        got_.push_back({k.id});
        return true;
    }
    const size_t things = got_.size(), bytes = bytes_.size();
    all |= !theirs_.alive(k.id);
    if (all || k.type == kNoType ? look_at_entity(k.id, at, all) : look_at_value(k.id, at, k.type, true)) return true;
    got_.resize(things);
    bytes_.resize(bytes);
    return false;
}

bool Copy::look_at_entity(Id id, BoardReader::Place& at, bool all) {
    if (!board_.stand(at)) return false;
    got_.push_back({id, kNoType, true, all, at.parent});
    if (!all) return true;
    const BoardReader::TableView* t;
    if (!board_.table(at.table, t)) return false;
    for (const TypeId type : t->types)
        if (!look_at_value(id, at, type, false)) return false;
    for (uint32_t p = 0; at.sparse() && p < board_.pools(); ++p)
        if (!look_at_value(id, at, board_.pool_type(p), false)) return false;
    whole_ = id;
    return true;
}

bool Copy::look_at_value(Id id, const BoardReader::Place& at, TypeId t, bool even_none) {
    Got g{id, t};
    g.at = bytes_.size();
    if (!board_.value(at, t, g.has, bytes_)) return false;
    if (g.has || even_none) got_.push_back(g);
    return true;
}

// Brings what this pause gave into the copy.
void Copy::merge() {
    for (size_t i = 0; i < got_.size(); ++i) {
        const Got& g = got_[i];
        if (g.type != kNoType) {
            merge_value(g.id, type_of_[g.type], g.has, bytes_.data() + g.at);
            continue;
        }
        if (merge_entity(g) || !g.all) continue;
        // It was here already: what the board no longer has of it goes.
        for (const TypeId t : components_of(theirs_, g.id)) {
            size_t k = i + 1;
            while (k < got_.size() && got_[k].type != kNoType && type_of_[got_[k].type] != t) ++k;
            if (k == got_.size() || got_[k].type == kNoType) merge_value(g.id, t, false, nullptr);
        }
    }
    got_.clear();
    bytes_.clear();
    whole_ = {};
}

// True when there is nothing more to compare: the entity is new here, or gone. What the system itself has on the way stays.
bool Copy::merge_entity(const Got& g) {
    const bool flying = flying_.fields({g.id});
    if (!g.has) {
        if (flying) return true;
        theirs_.destroy(g.id);
        mine_.destroy(g.id);
        return true;
    }
    const bool known = theirs_.alive(g.id);
    if (flying) return !known;
    if (!known) {
        theirs_.create_with_id(g.id);
        mine_.create_with_id(g.id);
    }
    move(g.id, g.parent);
    return !known;
}

// Field by field: one the system wrote and hasn't handed in stays, and so does one that is on its way.
void Copy::merge_value(Id id, TypeId t, bool has, const std::byte* value) {
    if (!theirs_.alive(id)) return;
    const uint64_t flying = flying_.fields({id, t});
    if (flying == kWhole) return;
    const TypeInfo& type = mine_.type(t);
    auto* had = static_cast<std::byte*>(theirs_.get(id, t));
    auto* now = static_cast<std::byte*>(mine_.get(id, t));
    if (!has) {
        if (had && now && same_value(type, had, now)) mine_.remove(id, t);
        theirs_.remove(id, t);
        return;
    }
    if (!had || !now) {
        if (!had && !now && mine_.alive(id)) mine_.add(id, t, value);
        theirs_.add(id, t, value);
        return;
    }
    each_field(type, [&](uint64_t bit, uint32_t at, uint32_t size) {
        if (flying & bit) return;
        if (!std::memcmp(now + at, had + at, size)) std::memcpy(now + at, value + at, size);
        std::memcpy(had + at, value + at, size);
    });
    for (const Gap& g : type.gaps) {
        std::memcpy(now + g.offset, value + g.offset, g.size);
        std::memcpy(had + g.offset, value + g.offset, g.size);
    }
}

// Under its parent on the board, unless the system moved it. False while that parent isn't here, or is still below it.
bool Copy::move(Id id, Id parent) {
    const Id was = theirs_.parent(id);
    unplaced_.erase(id);
    if (was == parent) return true;
    if ((parent && !theirs_.alive(parent)) || !theirs_.set_parent(id, parent)) {
        unplaced_[id] = parent;
        return false;
    }
    if (mine_.alive(id) && mine_.parent(id) == was) mine_.set_parent(id, mine_.alive(parent) ? parent : Id{});
    return true;
}

void Copy::place_the_rest() {
    for (bool moved = true; moved && !unplaced_.empty();) {
        moved = false;
        for (const auto& [id, parent] : std::exchange(unplaced_, {})) moved |= theirs_.alive(id) && move(id, parent);
    }
    unplaced_.clear();
}

void Copy::deliver() {
    for (const Heard& h : std::exchange(heard_, {})) {
        w_->set_event_step(h.step);
        w_->tell(World::Hears::Event, type_of_[h.type], h.id, h.bytes.data(), ~uint64_t(0));
    }
    w_->set_event_step(World::kNoEventStep);
}

// wait

bool Copy::wait(Id entity, double seconds) {
    const auto from = Clock::now();
    b_.waits_on.store(entity.v);
    b_.asleep.store(Asleep::ForChange);
    for (;;) {
        const uint32_t bell = b_.bell.load();
        const double left = seconds - std::chrono::duration<double>(Clock::now() - from).count();
        if (stopped() || read_list(entity) || left <= 0) break;
        sleep_on(b_, bell, left);
    }
    return pull();
}

// push

void Copy::push() {
    DV_CHECK(!w_->iterating(), "push: not inside a loop over the copy");
    take_own();
    keep_each_once(own_);
    same_types();
    hand_payloads();
    hand_entities();
    hand_events();
    send_frame();
    flying_.ends_at(handed_);
    own_.clear();
    own_thin_ = 0;
    forget_marks(theirs_);
    b_.last_push.store(steps_.steps_done.load());
    next_ids();
}

void Copy::hand_payloads() {
    for (const std::vector<std::byte>& p : std::exchange(payloads_, {}))
        for (size_t at = 0, n; at < p.size(); at += n) {
            n = std::min(kFrameBytes, p.size() - at);
            command(Handed::Payload, [&](Writer& w) {
                w.u8(at + n == p.size());
                w.bytes(p.data() + at, n);
            });
        }
}

// New ones first, then who moved, then values, and last the deleted, whose children the board frees itself.
void Copy::hand_entities() {
    std::vector<Id> moved, deleted;
    for (const Key& k : own_) {
        if (k.type != kNoType) continue;
        const bool here = mine_.alive(k.id), there = theirs_.alive(k.id);
        if (!here && there) deleted.push_back(k.id);
        if (!here) continue;
        if (!there) {
            const Id above = mine_.parent(k.id), parent = theirs_.alive(above) ? above : Id{};
            theirs_.create_with_id(k.id, parent);
            flying_.add({k.id}, kWhole);
            command(Handed::Create, [&](Writer& w) {
                w.id(k.id);
                w.id(parent);
            });
            for (const TypeId t : components_of(mine_, k.id)) hand_value(k.id, t);
        }
        if (mine_.parent(k.id) != theirs_.parent(k.id)) moved.push_back(k.id);
    }
    // One that goes under what was below it waits until that has moved.
    for (size_t before = moved.size() + 1; moved.size() < before;) {
        before = moved.size();
        std::erase_if(moved, [&](Id id) { return hand_parent(id); });
    }
    for (const Key& k : own_)
        if (k.type != kNoType) hand_value(k.id, k.type);
    for (const Id id : deleted) {
        theirs_.destroy(id);
        flying_.add({id}, kWhole);
        command(Handed::Destroy, [&](Writer& w) { w.id(id); });
    }
}

bool Copy::hand_parent(Id id) {
    const Id parent = mine_.parent(id), was = theirs_.parent(id);
    if (!parent && !mine_.alive(was)) return true;
    if (!theirs_.set_parent(id, parent)) return false;
    flying_.add({id}, kWhole);
    command(Handed::Parent, [&](Writer& w) {
        w.id(id);
        w.id(parent);
    });
    return true;
}

// The fields that differ from what the board had or was handed; a component that came goes whole.
void Copy::hand_value(Id id, TypeId t) {
    if (!mine_.alive(id) || !theirs_.alive(id)) return;
    const auto* now = static_cast<const std::byte*>(mine_.get(id, t));
    auto* had = static_cast<std::byte*>(theirs_.get(id, t));
    if (!now && !had) return;
    tell_type(t);
    if (!now) {
        theirs_.remove(id, t);
        flying_.add({id, t}, kWhole);
        command(Handed::Remove, [&](Writer& w) {
            w.id(id);
            w.u32(t);
        });
        return;
    }
    const TypeInfo& type = mine_.type(t);
    std::vector<Gap> runs;
    uint64_t fields = 0;
    if (had) {
        each_field(type, [&](uint64_t bit, uint32_t at, uint32_t size) {
            if (!std::memcmp(now + at, had + at, size)) return;
            std::memcpy(had + at, now + at, size);
            fields |= bit;
            if (!runs.empty() && runs.back().offset + runs.back().size == at) runs.back().size += size;
            else runs.push_back({at, size});
        });
        if (runs.empty()) return;
    } else {
        theirs_.add(id, t, now);
        fields = kWhole;
        runs.push_back({0, type.size});
    }
    flying_.add({id, t}, fields);
    command(Handed::Set, [&](Writer& w) {
        w.id(id);
        w.u32(t);
        w.u8(!had);
        w.var(runs.size());
        for (const Gap& r : runs) {
            w.var(r.offset);
            w.bytes(now + r.offset, r.size);
        }
    });
}

// What was sent and raised on the copy; the board gives it to its observers.
void Copy::hand_events() {
    World::each_event(std::exchange(w_->events_, {}), [&](const RaisedEvent& e) {
        if (e.type >= mine_.type_count()) return;
        tell_type(e.type);
        command(Handed::Event, [&](Writer& w) {
            w.id(e.id);
            w.u32(e.type);
            w.bytes(e.bytes.data(), e.bytes.size());
        });
    });
}

void Copy::tell_type(TypeId t) {
    if (t >= told_.size()) told_.resize(size_t(t) + 1);
    if (told_[t]) return;
    told_[t] = true;
    command(Handed::Type, [&](Writer& w) { sync::write_typedef(mine_, t, w); });
}

template <class F> void Copy::command(Handed what, F&& write) {
    frame_.u8(uint8_t(what));
    write(frame_);
    if (frame_.size() >= kFrameBytes) send_frame();
}

void Copy::send_frame() {
    const uint32_t size = uint32_t(frame_.size());
    if (!size) return;
    const uint64_t need = align_up(sizeof(size) + size, 8), at = handed_ % kPushBytes, behind = kPushBytes - at;
    DV_CHECK(need <= kPushBytes, "push: one value of %u bytes is larger than all the room there is", size);
    if (at && (need > behind || (at >= kFrontAgain && b_.taken.load() == handed_))) {
        wait_for_room(behind);
        std::memcpy(b_.pushes + at, &kFromTheStart, sizeof(kFromTheStart));
        b_.handed.store(handed_ += behind);
    }
    wait_for_room(need);
    std::byte* to = b_.pushes + handed_ % kPushBytes;
    std::memcpy(to, &size, sizeof(size));
    std::memcpy(to + sizeof(size), frame_.buf().data(), size);
    b_.handed.store(handed_ += need);
    frame_.clear();
}

// Only a push larger than all the room waits here, for the steps to make some.
void Copy::wait_for_room(uint64_t bytes) {
    const auto room = [&] { return handed_ + bytes - b_.taken.load() <= kPushBytes; };
    if (room()) return;
    b_.asleep.store(Asleep::ForPause);
    for (;;) {
        const uint32_t bell = b_.bell.load();
        if (room()) break;
        sleep_on(b_, bell, kForever);
    }
    b_.asleep.store(Asleep::No);
}

bool pull(World& w) { return Copy::of(w).pull(); }
void push(World& w) { Copy::of(w).push(); }
bool wait(World& w, Id entity, double seconds) { return Copy::of(w).wait(entity, seconds); }
bool wait(World& w, double seconds) { return Copy::of(w).wait({}, seconds); }

size_t copy_block_bytes() { return sizeof(CopyBlock); }

CopyBlock& make_copy_block(void* memory, const CopyStart& start) {
    auto* b = new (memory) CopyBlock;
    b->start = start;
    return *b;
}

void run_on_copy(CopyBlock& block, const World::SystemFn& fn) {
    Copy copy(block);
    fn(copy.world());
    copy.push();
    block.returned.store(1);
}

} // namespace dv
