#include "davinci/copy.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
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
// Notes are sorted and thinned out once this much came on top of twice what was left the last time.
constexpr size_t kThinOut = 4096;
// How many different lines about its system a copy hands in; code that does something wrong in a loop can't flood its author.
constexpr size_t kMostLines = 100;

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

// Keys noted one after the other.
struct Noted {
    std::vector<Key> keys;
    // How many were left the last time.
    size_t left = 0;

    void add(Id id, TypeId type = kNoType) { keys.push_back({id, type}); }
    void each_once() {
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        left = keys.size();
    }
    // A system may work for long between two pushes.
    void thin_out() {
        if (keys.size() >= left * 2 + kThinOut) each_once();
    }
    void clear() {
        keys.clear();
        left = 0;
    }
};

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

// The layout that t took the place of, if it did.
TypeId replaced_by(const Store& s, TypeId t) {
    for (TypeId old = 0; old < t; ++old)
        if (s.type(old).next_version == t) return old;
    return kNoType;
}

// The entries of a list since `from`, which moves on; false when some of them are gone, or being replaced.
template <class T, uint64_t N> bool read_on(const Ring<T, N>& list, uint64_t& from, std::vector<T>& out) {
    const uint64_t end = list.end.load(), n = end - from;
    out.resize(n <= N ? n : 0);
    const uint64_t first = from % N, behind = std::min<uint64_t>(out.size(), N - first);
    read_shared(&list.entries[first], out.data(), behind * sizeof(T));
    read_shared(&list.entries[0], out.data() + behind, (out.size() - behind) * sizeof(T));
    std::atomic_thread_fence(std::memory_order_acquire);
    const bool all = list.reached.load() - from <= N;
    from = end;
    return all;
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
    // The board is done with the pushes up to here. It may have dropped some of it, so all of it is looked at again.
    void landed(uint64_t taken, Noted& again) {
        for (int k = 0; k < 2 && taken >= ends_[older_]; ++k) {
            auto& half = halves_[older_];
            half.for_each([&](const Key& key, uint64_t) { again.add(key.id, key.type); });
            if (!half.empty()) half.clear();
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

bool sleep_on(CopyBlock& b, uint32_t heard, double seconds) {
    constexpr double kNsPerSecond = 1e9;
    const double whole = std::floor(seconds);
    timespec t{};
    if (std::isfinite(seconds)) t = {time_t(whole), long((seconds - whole) * kNsPerSecond)};
    return syscall(SYS_futex, reinterpret_cast<uint32_t*>(&b.bell), FUTEX_WAIT, heard, std::isfinite(seconds) ? &t : nullptr, nullptr, 0) == 0 || errno != EINTR;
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

bool sleep_on(CopyBlock& b, uint32_t heard, double seconds) {
    std::unique_lock<std::mutex> g(bells_m);
    const auto rang = [&] { return b.bell.load() != heard; };
    if (std::isfinite(seconds)) bells.wait_for(g, std::chrono::duration<double>(seconds), rang);
    else bells.wait(g, rang);
    return true;
}
#endif

// A system's copy of the ECS, beside what the board had when they last met.
class Copy {
public:
    Copy(CopyBlock& b, const PutAskFn& put_ask);
    static Copy& of(World& w) {
        DV_CHECK(w.copy_, "pull, push and wait work on an asynchronous system's copy only");
        return *w.copy_;
    }
    World& world() { return *w_; }
    bool pull();
    void push();
    bool wait(Id entity, double seconds);
    void tell_author(const std::string& text) { lines_.push_back(text); }
    void keep_edits() { keeps_edits_ = true; }
    std::vector<Edit> take_edits() { return std::exchange(edits_, {}); }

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
        bool others;
        std::vector<std::byte> bytes;
    };

    // A change as it was listed, and what went when it came. Either may come one pull before the other, so both stay until the end of the next.
    struct Listing {
        uint16_t hand;
        Key key;
        uint64_t pull;
    };
    struct Was {
        bool had = false;
        uint64_t pull = 0;
        std::vector<std::byte> before;
        // An entity that went: what it had.
        std::vector<std::pair<TypeId, std::vector<std::byte>>> parts;
    };

    bool stopped() const { return b_.stop.load() != Stop::No; }
    Was* remember(Id id, TypeId t, bool had);
    void remember_gone(Id id);
    void find_edits();
    void take_own();
    void next_ids();
    void same_types();
    TypeId both_know(const TypeDesc& d);
    bool on_board(TypeId t) const { return t < board_type_.size() && board_type_[t] != kNoType; }
    TypeId ours(TypeId t) const;

    bool by_others(uint16_t from) const { return from != b_.start.number && from != kFollows; }
    bool read_changes(Id waits_on);
    bool read_events(Id waits_on);
    void look_again();
    bool do_part();
    void begin_part();
    bool caught_up();
    bool learn_types();
    bool look();
    bool list_everyone();
    bool look_at(const Key& k, bool all);
    bool look_at_entity(Id id, BoardReader::Place& at, bool all);
    bool look_at_value(Id id, const BoardReader::Place& at, TypeId t, bool even_none);

    void merge();
    void merge_got(const Got& g);
    bool merge_entity(const Got& g);
    void merge_value(Id id, TypeId t, bool has, const std::byte* value);
    bool move(Id id, Id parent);
    void place_the_rest();
    void deliver();

    bool read_payload(Hash128 h, std::vector<std::byte>& out);
    void ask_for(Hash128 h, bool ask);
    void hand_payloads();
    void hand_entities();
    bool hand_parent(Id id);
    void hand_value(Id id, TypeId t);
    void hand_asks();
    void hand_events();
    void hand_lines();
    const World::ObserversByType& observed(World::Hears what) const { return w_->observers_[size_t(what)]; }
    void say(const std::string& line);
    void tell_type(TypeId t);
    template <class F> void command(Handed what, F&& write);
    void send_frame();
    void send_the_rest();
    bool wait_for_room(uint64_t bytes);

    CopyBlock& b_;
    const PutAskFn& put_ask_;
    const StepList& steps_;
    BoardReader board_;
    // The copy the system works on, and what the board had, or was handed, when they last met. Both number types alike.
    std::unique_ptr<World> w_, last_;
    Store &mine_, &theirs_;
    uint64_t ids_end_;

    // What the system changed since its last push.
    Noted own_;
    std::vector<std::span<const std::byte>> payloads_;
    InFlight flying_;
    // What the board was asked for since the last pull, and whether it may ask others for it.
    std::unordered_map<Hash128, bool, Hash128Hash> asked_;
    // What the system's author should know, and what was said already.
    std::vector<std::string> lines_;
    std::set<std::string> said_;

    // How far the two lists are read; whether entries of them were gone before that, as all are for a new copy.
    uint64_t changes_read_, events_read_;
    bool behind_ = true, missed_events_ = false;
    std::vector<Listed> changes_;
    std::vector<ListedEvent> events_;
    std::vector<Heard> heard_;
    // How many of these are about what the copy has by the end of the pull.
    size_t ready_ = 0;
    // What a pull looks at now, and how far that is done.
    std::vector<Key> looks_;
    size_t looked_ = 0;
    // What was listed since: others' changes, and what the system did itself or followed from those.
    Noted news_, rest_;
    // What was in pushes that the board is done with, by the copy's type numbers.
    Noted landed_;
    // A copy of everything: how far the tables are read, and who is still to be looked at.
    bool everything_ = false;
    // It may pass over who moves meanwhile, so whoever changes is read whole in that part (2) and in the one after (1).
    int whole_parts_ = 0;
    uint32_t table_ = 1, row_ = UINT32_MAX;
    std::vector<Id> everyone_;
    // By the board's type numbers, the copy's, and the other way round; and how many of them are needed.
    std::vector<TypeId> type_of_, board_type_;
    size_t types_needed_ = 0;
    // What this pause gave, and the entity in it that was looked at whole last.
    std::vector<Got> got_;
    std::vector<std::byte> bytes_;
    Id whole_;
    // Who belongs under a parent that isn't here yet.
    std::unordered_map<Id, Id, IdHash> unplaced_;

    // brings_all_: this pull copies the whole board, so nothing in it is a change.
    bool keeps_edits_ = false, brings_all_ = false;
    uint64_t pulls_ = 0;
    std::vector<Listing> listings_;
    std::unordered_map<Key, Was, KeyHash> was_;
    std::vector<Edit> edits_;

    // The frame being written, how much was handed in, and the types the board was told of.
    Writer frame_;
    uint64_t handed_ = 0;
    std::vector<bool> told_;
};

Copy::Copy(CopyBlock& b, const PutAskFn& put_ask)
    : b_(b), put_ask_(put_ask), steps_(*b.start.steps), board_(b.start.board, b.start.steps), w_(World::create(b.start.board->device, b.start.board->arena->reserved())),
      last_(World::create(b.start.board->device, b.start.board->arena->reserved())), mine_(w_->store()), theirs_(last_->store()),
      ids_end_(b.start.first_id + kIdBlock), changes_read_(steps_.changes.end.load()), events_read_(steps_.events.end.load()) {
    w_->copy_ = this;
    w_->on_error = [this](const std::string& line) { say(line); };
    mine_.set_next_counter(mine_.device, b.start.first_id);
    w_->payloads_ = std::make_unique<Payloads>();
    w_->payloads_->on_put = [this](Hash128, const void* data, size_t n) { payloads_.emplace_back(static_cast<const std::byte*>(data), n); };
    w_->payloads_->backing = [this](Hash128 h, std::vector<std::byte>& out) { return read_payload(h, out); };
    w_->payloads_->on_miss = [this](Hash128 h, bool ask) { ask_for(h, ask); };
}

// Marks and structural changes, also those that code on the copy had the world collect.
void Copy::take_own() {
    if (mine_.next_counters[mine_.device] > ids_end_) throw std::runtime_error("it made more entities between two pushes than it has ids for, which is " + std::to_string(kIdBlock / 2));
    const auto noted = [&](const StructOp& op) { own_.add(op.id, op.op == Op::Add || op.op == Op::Remove ? op.type : kNoType); };
    for (const Change& c : w_->changes_) own_.add(c.id, c.type);
    for (const LoggedOp& o : w_->ops_) noted(o.op);
    w_->changes_.clear();
    w_->ops_.clear();
    w_->seen_changes_ = w_->seen_ops_ = 0;
    mine_.drain_changes([&](Id id, TypeId t, const void*) { own_.add(id, t); });
    mine_.drain_log(noted);
    mine_.drain_orphans([](const Orphan&) {});
    own_.thin_out();
}

void Copy::next_ids() {
    uint64_t& next = mine_.next_counters[mine_.device];
    if (ids_end_ - next > kIdBlock / 2) return;
    if (const uint64_t first = b_.next_ids.exchange(0)) {
        next = first;
        ids_end_ = first + kIdBlock;
    }
}

// The types the system made. For one that is a newer layout its values were converted, so what the board had is too.
void Copy::same_types() {
    while (theirs_.type_count() < mine_.type_count()) {
        const TypeId t = TypeId(theirs_.type_count());
        Writer out;
        sync::write_typedef(mine_, t, out);
        Reader in(out.buf());
        TypeId number;
        DV_CHECK(theirs_.register_type(sync::read_typedef(in, number)) == t, "a copy's two stores number their types alike");
        const TypeId old = replaced_by(theirs_, t);
        if (old == kNoType) continue;
        last_->convert_values(old, t);
        tell_type(t);
    }
}

// The board's type on the copy. For a newer layout the values here are converted as the board's were, also those the system hasn't handed in.
TypeId Copy::both_know(const TypeDesc& d) {
    const TypeId t = mine_.register_type(d);
    if (t < theirs_.type_count()) return t;
    DV_CHECK(theirs_.register_type(d) == t, "a copy's two stores number their types alike");
    const TypeId old = replaced_by(mine_, t);
    if (old == kNoType) return t;
    w_->convert_values(old, t);
    last_->convert_values(old, t);
    for (Key& k : own_.keys)
        if (k.type == old) k.type = t;
    return t;
}

// What the copy has a type's values in: a newer layout when the system brought one that isn't on the board yet.
TypeId Copy::ours(TypeId t) const {
    for (TypeId newer; (newer = mine_.type(t).next_version) != kNoType && !on_board(newer);) t = newer;
    return t;
}

// pull

bool Copy::pull() {
    DV_CHECK(!w_->iterating(), "pull: not inside a loop over the copy");
    // By now the board has what was put here; what was read goes too.
    if (payloads_.empty() && b_.written.load() == handed_) w_->payloads().sweep(~uint64_t(0), 0);
    asked_.clear();
    ++pulls_;
    take_own();
    same_types();
    const uint64_t next = mine_.next_counter(mine_.device);
    b_.asleep.store(Asleep::ForPause);
    look_again();
    // After a copy of everything comes what changed meanwhile.
    if (do_part()) do_part();
    b_.asleep.store(Asleep::No);
    place_the_rest();
    if (keeps_edits_) find_edits();
    forget_marks(mine_);
    forget_marks(theirs_);
    // The board's entities raised it past the system's own ids.
    mine_.next_counters[mine_.device] = next;
    next_ids();
    if (stopped()) return false;
    b_.last_pull.store(steps_.steps_done.load());
    if (std::exchange(missed_events_, false) && !observed(World::Hears::Event).empty())
        lines_.push_back("it missed events, as more came than are kept while it worked");
    hand_lines();
    send_the_rest();
    deliver();
    return true;
}

// What was in the pushes that the board is done with. Values of a type that isn't known to be on the board stay noted.
void Copy::look_again() {
    flying_.landed(b_.written.load(), landed_);
    std::erase_if(landed_.keys, [&](const Key& k) {
        const bool known = k.type == kNoType || on_board(k.type);
        if (known) rest_.add(k.id, k.type == kNoType ? kNoType : board_type_[k.type]);
        return known;
    });
}

// What is listed by now is what this part of the pull is about, so it ends however much changes meanwhile. True for a copy of everything.
bool Copy::do_part() {
    // In this order, as a step lists its changes before its events: what these are about comes with this part.
    read_events({});
    ready_ = heard_.size();
    read_changes({});
    begin_part();
    const bool everything = everything_;
    while (!stopped() && !caught_up()) {}
    return everything;
}

void Copy::begin_part() {
    looks_.clear();
    looked_ = 0;
    brings_all_ = everything_ = std::exchange(behind_, false);
    whole_parts_ = everything_ ? 2 : std::max(whole_parts_ - 1, 0);
    if (everything_) {
        table_ = 1;
        row_ = UINT32_MAX;
        everyone_.clear();
        // Those on the copy are looked at once more, for the ones the board no longer has.
        for (size_t t = 1; t < theirs_.tables.n; ++t)
            for (uint32_t row = 0; row < theirs_.tables[t].rows; ++row) looks_.push_back({theirs_.tables[t].ids[row]});
        return;
    }
    news_.keys.insert(news_.keys.end(), rest_.keys.begin(), rest_.keys.end());
    news_.each_once();
    looks_.swap(news_.keys);
    news_.clear();
    rest_.clear();
}

// Does what one pause allows; true once this part is done.
bool Copy::caught_up() {
    const bool nothing = !everything_ && everyone_.empty() && looks_.empty() && landed_.keys.empty();
    if (nothing && types_needed_ <= type_of_.size()) return true;
    const uint32_t bell = b_.bell.load();
    if (board_.open() && learn_types()) {
        look_again();
        // The board refused the types of the rest.
        landed_.clear();
        const bool done = look();
        merge();
        if (done) return true;
    }
    // After the pause, as a step may list more than can be read in one.
    read_changes({});
    read_events({});
    if (steps_.turn.load() % 2) sleep_on(b_, bell, kForever);
    return false;
}

// Reads the list of changes on from where it was left. True when there is news: a change someone else made, to this entity if one is named.
bool Copy::read_changes(Id waits_on) {
    if (!read_on(steps_.changes, changes_read_, changes_)) {
        behind_ = true;
        changes_.clear();
        news_.clear();
        rest_.clear();
    }
    bool news = behind_;
    for (const Listed& e : changes_) {
        const bool others = by_others(e.from);
        (others ? news_ : rest_).add(Id(e.id), e.type);
        if (keeps_edits_ && e.hand) listings_.push_back({e.hand, {Id(e.id), e.type}, pulls_});
        news |= others && (!waits_on || waits_on.v == e.id);
    }
    return news;
}

// The same for events, of which those that nothing here observes are left out.
bool Copy::read_events(Id waits_on) {
    if (!read_on(steps_.events, events_read_, events_)) {
        missed_events_ = true;
        events_.clear();
    }
    bool news = missed_events_;
    for (size_t i = 0; i < events_.size(); i += entries_of(events_[i].size)) {
        const ListedEvent& e = events_[i];
        news |= by_others(e.from) && (!waits_on || waits_on.v == e.id);
        if (e.type < type_of_.size() && !observed(World::Hears::Event).contains(type_of_[e.type])) continue;
        const auto* bytes = reinterpret_cast<const std::byte*>(events_.data() + i + 1);
        heard_.push_back({e.type, Id(e.id), e.step, by_others(e.from), {bytes, bytes + e.size}});
        types_needed_ = std::max(types_needed_, size_t(e.type) + 1);
    }
    return news;
}

bool Copy::learn_types() {
    while (type_of_.size() < board_.types()) {
        TypeDesc d;
        if (!board_.type(TypeId(type_of_.size()), d)) return false;
        const TypeId here = both_know(d);
        board_type_.resize(std::max(board_type_.size(), size_t(here) + 1), kNoType);
        board_type_[here] = TypeId(type_of_.size());
        type_of_.push_back(here);
    }
    return true;
}

// Reads what this part is about until the pause ends; true when that was all. What was listed since comes last, as far as the pause goes.
bool Copy::look() {
    if (everything_ && !list_everyone()) return false;
    for (; !everyone_.empty(); everyone_.pop_back())
        if (!look_at({everyone_.back()}, true)) return false;
    for (; looked_ < looks_.size(); ++looked_)
        if (!look_at(looks_[looked_], whole_parts_ == 1)) return false;
    read_changes({});
    read_events({});
    for (Noted* since : {&news_, &rest_})
        for (; !since->keys.empty(); since->keys.pop_back())
            if (!look_at(since->keys.back(), whole_parts_ > 0)) return true;
    return true;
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
            merge_got(g);
            continue;
        }
        if (merge_entity(g) || !g.all) continue;
        // It was here already: what the board no longer has of it goes.
        for (const TypeId t : components_of(theirs_, g.id)) {
            size_t k = i + 1;
            while (k < got_.size() && got_[k].type != kNoType && ours(type_of_[got_[k].type]) != t) ++k;
            if (k == got_.size() || got_[k].type == kNoType) merge_value(g.id, t, false, nullptr);
        }
    }
    got_.clear();
    bytes_.clear();
    whole_ = {};
}

// A value as the board has it, in the layout the copy has.
void Copy::merge_got(const Got& g) {
    const TypeId theirs = type_of_[g.type], t = ours(theirs);
    const std::byte* value = bytes_.data() + g.at;
    if (t == theirs) return merge_value(g.id, t, g.has, value);
    const TypeInfo& type = mine_.type(t);
    std::vector<std::byte> newer(type.defaults.data, type.defaults.data + type.defaults.n);
    newer.resize(type.size);
    if (g.has && !convert_by_name(mine_.type(theirs), value, type, newer.data())) return;
    if (!flying_.fields({g.id, theirs})) merge_value(g.id, t, g.has, newer.data());
}

// True when there is nothing more to compare: the entity is new here, or gone. What the system itself has on the way stays.
bool Copy::merge_entity(const Got& g) {
    const bool flying = flying_.fields({g.id});
    if (!g.has) {
        if (flying) return true;
        remember_gone(g.id);
        theirs_.destroy(g.id);
        mine_.destroy(g.id);
        return true;
    }
    const bool known = theirs_.alive(g.id);
    if (flying) return !known;
    if (!known) {
        remember(g.id, kNoType, false);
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
    if (had ? !has || !same_value(type, had, value) : has)
        if (Was* const was = remember(id, t, had != nullptr); was && had) was->before.assign(had, had + type.size);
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
    if (Was* const before = remember(id, kNoType, true)) {
        const auto* bytes = reinterpret_cast<const std::byte*>(&was);
        before->before.assign(bytes, bytes + sizeof(was));
    }
    if (mine_.alive(id) && mine_.parent(id) == was) mine_.set_parent(id, mine_.alive(parent) ? parent : Id{});
    return true;
}

void Copy::place_the_rest() {
    for (bool moved = true; moved && !unplaced_.empty();) {
        moved = false;
        for (const auto& [id, parent] : std::exchange(unplaced_, {})) moved |= theirs_.alive(id) && move(id, parent);
    }
    // The parents of the rest come with the next pull.
    for (const auto& [id, parent] : std::exchange(unplaced_, {})) rest_.add(id);
}

// What goes in this pull, the first time it does; none for what a copy of everything brings.
Copy::Was* Copy::remember(Id id, TypeId t, bool had) {
    if (!keeps_edits_ || brings_all_) return nullptr;
    const auto [at, first] = was_.try_emplace({id, t});
    if (!first) return nullptr;
    at->second.had = had;
    at->second.pull = pulls_;
    return &at->second;
}

void Copy::remember_gone(Id id) {
    if (!theirs_.alive(id)) return;
    Was* const was = remember(id, kNoType, true);
    if (!was) return;
    for (const TypeId t : components_of(theirs_, id)) {
        const auto* bytes = static_cast<const std::byte*>(theirs_.get(id, t));
        was->parts.push_back({t, {bytes, bytes + theirs_.type(t).size}});
    }
}

void Copy::find_edits() {
    std::set<std::pair<uint16_t, Key>> told;
    std::set<Key> found;
    const auto tell = [&](uint16_t hand, const Key& k, bool had, std::vector<std::byte> before) {
        const bool here = theirs_.alive(k.id);
        if (told.insert({hand, k}).second) edits_.push_back({hand, k.id, k.type, had, here && (k.type == kNoType || theirs_.get(k.id, k.type)), std::move(before)});
    };
    std::erase_if(listings_, [&](const Listing& l) {
        Key k = l.key;
        if (k.type != kNoType && k.type >= type_of_.size()) return l.pull < pulls_;
        if (k.type != kNoType) k.type = ours(type_of_[k.type]);
        const auto at = was_.find(k);
        if (at == was_.end()) return l.pull < pulls_;
        found.insert(k);
        const Was& was = at->second;
        tell(l.hand, k, was.had, was.before);
        for (const auto& [t, before] : was.parts) tell(l.hand, {k.id, t}, true, before);
        if (k.type != kNoType || was.had || !theirs_.alive(k.id)) return true;
        for (const TypeId t : components_of(theirs_, k.id)) {
            found.insert({k.id, t});
            tell(l.hand, {k.id, t}, false, {});
        }
        return true;
    });
    std::erase_if(was_, [&](const auto& entry) { return entry.second.pull < pulls_ || found.contains(entry.first); });
}

void Copy::deliver() {
    const auto ready = heard_.begin() + ptrdiff_t(std::exchange(ready_, 0));
    const std::vector<Heard> now(std::move_iterator(heard_.begin()), std::move_iterator(ready));
    heard_.erase(heard_.begin(), ready);
    for (const Heard& h : now) {
        w_->set_event_step(h.step);
        w_->tell(World::Hears::Event, type_of_[h.type], h.id, h.bytes.data(), ~uint64_t(0));
    }
    w_->set_event_step(World::kNoEventStep);
}

// wait

bool Copy::wait(Id entity, double seconds) {
    const auto from = Clock::now();
    // Something the last pull had no time for.
    const auto matches = [&](Id id) { return !entity || id == entity; };
    bool news = std::any_of(news_.keys.begin(), news_.keys.end(), [&](const Key& k) { return matches(k.id); }) ||
                std::any_of(heard_.begin(), heard_.end(), [&](const Heard& h) { return h.others && matches(h.id); });
    b_.waits_on.store(entity.v);
    b_.news.store(false);
    b_.asleep.store(Asleep::ForChange);
    // From here on the board says when something came.
    news |= read_changes(entity);
    news |= read_events(entity);
    while (!news) {
        const uint32_t bell = b_.bell.load();
        const double left = seconds - std::chrono::duration<double>(Clock::now() - from).count();
        news = b_.news.load() || stopped() || left <= 0;
        if (!news) news = !sleep_on(b_, bell, left);
        // It also wakes everyone before the list of events has gone round, or some would be lost.
        news |= read_events(entity);
    }
    return pull();
}

// push

void Copy::push() {
    DV_CHECK(!w_->iterating(), "push: not inside a loop over the copy");
    take_own();
    own_.each_once();
    same_types();
    hand_payloads();
    hand_entities();
    hand_asks();
    hand_events();
    hand_lines();
    send_the_rest();
    flying_.ends_at(handed_);
    own_.clear();
    forget_marks(theirs_);
    b_.last_push.store(steps_.steps_done.load());
    next_ids();
}

// Found in a pause and copied while steps go on; the board may let go of the bytes meanwhile, which their hash shows.
bool Copy::read_payload(Hash128 h, std::vector<std::byte>& out) {
    const std::byte* at = nullptr;
    size_t size = 0;
    b_.asleep.store(Asleep::ForPause);
    for (uint32_t bell = b_.bell.load(); !board_.open_payloads() || !board_.payload(h, at, size); bell = b_.bell.load()) {
        if (b_.stop.load() == Stop::NobodyTakes) break;
        if (steps_.turn.load() % 2) sleep_on(b_, bell, kForever);
    }
    b_.asleep.store(Asleep::No);
    if (!at) return false;
    out.resize(size);
    read_shared(at, out.data(), size);
    return true;
}

// The board loads what it doesn't have, once a pull.
void Copy::ask_for(Hash128 h, bool ask) {
    const auto [asked, first] = asked_.try_emplace(h, ask);
    if (!first && (!ask || std::exchange(asked->second, true))) return;
    command(Handed::Fetch, [&](Writer& w) {
        w.put(h);
        w.u8(ask);
    });
    send_the_rest();
}

void Copy::hand_payloads() {
    for (const std::span<const std::byte> p : std::exchange(payloads_, {})) {
        size_t at = 0;
        do {
            const size_t n = std::min(kFrameBytes, p.size() - at);
            command(Handed::Payload, [&](Writer& w) {
                w.var(p.size());
                w.bytes(p.data() + at, n);
            });
            at += n;
        } while (at < p.size());
        // The board writes the next frame once it has this payload.
        send_frame();
    }
}

// New ones first, then who moved, then values, and last the deleted, whose children the board frees itself.
void Copy::hand_entities() {
    std::vector<Id> moved, deleted;
    for (const Key& k : own_.keys) {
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
    for (const Key& k : own_.keys)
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

// What the system asked of the board's systems, once the entities they may belong to are there.
void Copy::hand_asks() {
    for (World::SystemAsk& a : w_->take_asks()) {
        if (!put_ask_) {
            say("only agents' asynchronous systems can hand in systems and observers");
            continue;
        }
        const std::vector<std::byte> ask = put_ask_(a);
        command(Handed::Ask, [&](Writer& w) { w.bytes(ask.data(), ask.size()); });
    }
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

void Copy::hand_lines() {
    for (const std::string& line : std::exchange(lines_, {})) command(Handed::Line, [&](Writer& w) { w.str(line); });
}

void Copy::say(const std::string& line) {
    if (said_.size() < kMostLines && said_.insert(line).second) lines_.push_back(line);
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
    if (need > kPushBytes) throw std::runtime_error("one value of " + std::to_string(size) + " bytes is more than a push can hand in");
    if (at && (need > behind || (at >= kFrontAgain && b_.taken.load() == handed_))) {
        if (!wait_for_room(behind)) return frame_.clear();
        std::memcpy(b_.pushes + at, &kFromTheStart, sizeof(kFromTheStart));
        b_.handed.store(handed_ += behind);
    }
    if (!wait_for_room(need)) return frame_.clear();
    std::byte* to = b_.pushes + handed_ % kPushBytes;
    std::memcpy(to, &size, sizeof(size));
    std::memcpy(to + sizeof(size), frame_.buf().data(), size);
    b_.handed.store(handed_ += need);
    frame_.clear();
}

// From here on the board may write what was handed in.
void Copy::send_the_rest() {
    send_frame();
    b_.complete.store(handed_);
}

// Only a push larger than all the room waits here, for the steps to make some; false when there are no more steps.
bool Copy::wait_for_room(uint64_t bytes) {
    const auto room = [&] { return handed_ + bytes - b_.taken.load() <= kPushBytes; };
    if (room()) return true;
    b_.asleep.store(Asleep::ForRoom);
    uint32_t bell = b_.bell.load();
    for (; !room() && b_.stop.load() != Stop::NobodyTakes; bell = b_.bell.load()) sleep_on(b_, bell, kForever);
    b_.asleep.store(Asleep::No);
    return room();
}

bool pull(World& w) { return Copy::of(w).pull(); }
void push(World& w) { Copy::of(w).push(); }
bool wait(World& w, Id entity, double seconds) { return Copy::of(w).wait(entity, seconds); }
bool wait(World& w, double seconds) { return Copy::of(w).wait({}, seconds); }
void tell_author(World& w, const std::string& text) { Copy::of(w).tell_author(text); }
void keep_edits(World& w) { Copy::of(w).keep_edits(); }
std::vector<Edit> take_edits(World& w) { return Copy::of(w).take_edits(); }

size_t copy_block_bytes() { return sizeof(CopyBlock); }

CopyBlock& make_copy_block(void* memory, const CopyStart& start) {
    auto* b = new (memory) CopyBlock;
    b->start = start;
    return *b;
}

void run_on_copy(CopyBlock& block, const World::SystemFn& fn, const PutAskFn& put_ask) {
    Copy copy(block, put_ask);
    fn(copy.world());
    copy.push();
    block.returned.store(1);
}

std::shared_ptr<World> open_copy(CopyBlock& block) {
    static const PutAskFn hands_in_no_systems;
    const auto copy = std::make_shared<Copy>(block, hands_in_no_systems);
    return {copy, &copy->world()};
}

} // namespace dv
