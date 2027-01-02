#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <future>
#include <optional>
#include <thread>
#include <utility>

#include "copy_block.hpp"
#include "davinci/bytes.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
#include "davinci/sync.hpp"

namespace dv {

namespace {

using Clock = std::chrono::steady_clock;

// How long a step that comes late still leaves a waiting copy.
constexpr auto kPause = std::chrono::milliseconds(1);
// What a step has room for of all pushes, about 0.5 ms on CI; it stops after the frame that goes past this, and the rest waits for the next.
struct Room {
    size_t commands = 5000, bytes = size_t(1) << 20;
    explicit operator bool() const { return commands && bytes; }
    void use(size_t c, size_t b) {
        commands -= std::min(commands, c);
        bytes -= std::min(bytes, b);
    }
};
// A larger payload is hashed on another thread, as that would take most of a step.
constexpr size_t kHashedInStep = size_t(256) << 10;
// How long a system that should stop has, before it's ended.
constexpr auto kGrace = std::chrono::seconds(2);
constexpr const char* kNoCommands = "it broke the way changes are handed in";

void nobody_takes(CopyBlock& b) {
    b.stop.store(Stop::NobodyTakes);
    ring(b);
}

// One of DaVinci's own, on a thread of this process.
class ThreadRun final : public AsyncRun {
public:
    ThreadRun(const CopyStart& start, const World::SystemFn& fn) : block_(new CopyBlock) {
        block_->start = start;
        thread_ = std::thread([this, fn] { run(fn); });
    }
    ~ThreadRun() override {
        nobody_takes(*block_);
        thread_.join();
    }
    CopyBlock& block() override { return *block_; }
    bool gone(std::string& why) override {
        if (!gone_.load()) return false;
        why = why_;
        return true;
    }
    bool end() override { return false; }

private:
    void run(const World::SystemFn& fn) {
        try {
            run_on_copy(*block_, fn);
        } catch (const std::exception& e) {
            why_ = std::string("it threw: ") + e.what();
        } catch (...) {
            why_ = "it threw";
        }
        gone_.store(true);
    }
    std::unique_ptr<CopyBlock> block_;
    std::string why_;
    std::atomic<bool> gone_{false};
    std::thread thread_;
};

// Adds n entries, which `write` puts there. More than there is room for are only counted, so every copy sees that it missed some.
template <class List, class F> void append(List& list, uint64_t n, F&& write) {
    const uint64_t at = list.end.load();
    list.reached.store(at + n, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    if (n <= List::kEntries) write(at);
    list.end.store(at + n);
}

} // namespace

// A board's side of its asynchronous systems: the list of changes, dv.running, and who runs.
class AsyncSystems final : public World::BesideSteps {
public:
    explicit AsyncSystems(World& w);
    ~AsyncSystems() override;
    static AsyncSystems& of(World& w);

    void add(const std::string& name, AsyncStart start, Author author);
    void add_own(const std::string& name, AsyncStart start, Author author, uint16_t hand);
    void before_step() override;
    void after_step() override;
    void describe(const World::System& s, World::SystemInfo& info) const override;
    AsyncStart on_thread(World::SystemFn fn) const override;

    AsyncTellFn tell;
    AskedFn asked;

private:
    // A frame of a push, and where in the pushes it ends.
    struct Frame {
        uint64_t end;
        std::vector<std::byte> commands;
    };
    // One that runs, for as long as its system is on the list and on.
    struct Running {
        std::shared_ptr<World::System> system;
        uint16_t number = 0;
        // What it was started by and for whom, which may have been replaced since.
        std::shared_ptr<const AsyncStart> start;
        Author author;
        std::unique_ptr<AsyncRun> run;
        // The board's number for each of the system's types.
        std::vector<TypeId> types;
        // Of a push too large for the room, what waits for the rest of it.
        std::deque<Frame> aside;
        // A payload that came in part, how much of it, and its hash once all of it is here.
        Payloads::NewBytes payload;
        size_t filled = 0;
        std::future<Hash128> hash;
        std::optional<Clock::time_point> stopped;
        // Why nothing more is taken from it.
        std::string broken;
        // Its system was switched off meanwhile, so nothing more is taken from it, also once that is on again.
        bool switched_off = false;

        bool replaced() const { return start != system->start; }
    };
    // Which of a step's changes and events one system handed in, as places in the world's lists.
    struct Pushed {
        uint16_t number, hand;
        size_t changes, changes_end, ops, ops_end, events, events_end;
    };

    void run();
    bool listed(const Running& r) const;
    bool on(const World::System& s) const { return s.enabled && !s.stopped && !s.crashed && w_.author_enabled(s.author.agent); }
    void start_new();
    void stop_the_rest();
    uint64_t block_of_ids();
    void take(Running& r, Room& room);
    bool take_frame(Running& r, uint64_t complete, uint64_t handed, Room& room);
    void write_frame(Running& r, const Frame& frame, Room& room);
    bool write(Running& r, Reader& in);
    bool write_value(Running& r, Reader& in);
    bool write_payload(Running& r, Reader& in);
    bool payload_stored(Running& r);
    TypeId type_of(Running& r, TypeId theirs);
    // Whether it can go; one that crashed stays listed and its author hears of it.
    bool ended(Running& r);
    void say(const World::System& s, Author author, const std::string& what, bool crashed = false);
    void crash(World::System& s, const std::string& why);
    void show_times();
    uint16_t from(size_t i, size_t Pushed::*first, size_t Pushed::*end) const;
    uint16_t hand(size_t i, size_t Pushed::*first, size_t Pushed::*end, size_t World::ByHand::*once, size_t World::ByHand::*once_end) const;
    void list_changes();
    void list_events();
    void wake(uint64_t changes, uint64_t events);

    World& w_;
    StepList* steps_;
    std::vector<Running> running_;
    std::vector<Pushed> pushed_;
    uint16_t last_number_ = 0;
    // The changes that were made in Publish of the step before, and listed with it.
    size_t listed_changes_ = 0, listed_ops_ = 0;
    Clock::time_point ended_at_{};
    uint64_t times_shown_ = 0, times_at_ = 0;
};

AsyncSystems::AsyncSystems(World& w) : w_(w) {
    Store& s = w.store();
    steps_ = new (s.arena->alloc(sizeof(StepList))) StepList;
    w.keep_step_events();
    World::System own = World::with_code(World::own_system(World::kRunning, {}, {}), [this](World&) { run(); });
    own.agents = true;
    w.add_system(w.systems_->end(), std::move(own));
}

AsyncSystems::~AsyncSystems() {
    for (Running& r : running_) nobody_takes(r.run->block());
    running_.clear();
    w_.store().arena->free(steps_);
}

AsyncSystems& AsyncSystems::of(World& w) {
    if (!w.beside_) w.beside_ = std::make_unique<AsyncSystems>(w);
    return static_cast<AsyncSystems&>(*w.beside_);
}

void AsyncSystems::add(const std::string& name, AsyncStart start, Author author) {
    auto code = std::make_shared<const AsyncStart>(std::move(start));
    if (const auto at = w_.find_system(name); at != w_.systems_->end() && (*at)->start) {
        World::System& s = w_.hand_over(at, author);
        s.start = std::move(code);
        s.crashed = false;
        ++w_.systems_version_;
        return;
    }
    World::System s{name, author};
    s.start = std::move(code);
    w_.add_last(std::move(s));
}

void AsyncSystems::add_own(const std::string& name, AsyncStart start, Author author, uint16_t hand) {
    World::System s = World::own_system(name, {}, author);
    s.hand = hand;
    s.start = std::make_shared<const AsyncStart>(std::move(start));
    w_.add_last(std::move(s));
}

void AsyncSystems::before_step() {
    if (std::any_of(running_.begin(), running_.end(), [](Running& r) { return r.run->block().asleep.load() == Asleep::ForPause; }))
        std::this_thread::sleep_until(ended_at_ + kPause);
    // Nobody may see a write of this step before this.
    steps_->turn.store(steps_->turn.load() | 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void AsyncSystems::after_step() {
    w_.collect(w_.author_);
    const uint64_t changes = steps_->changes.end.load(), events = steps_->events.end.load();
    list_changes();
    list_events();
    pushed_.clear();
    steps_->steps_done.store(w_.step_number());
    ended_at_ = Clock::now();
    steps_->turn.fetch_add(1);
    wake(changes, events);
}

// dv.running
void AsyncSystems::run() {
    start_new();
    stop_the_rest();
    Room room;
    size_t next = 0;
    for (size_t i = 0; i < running_.size(); ++i) {
        const bool had_room(room);
        take(running_[i], room);
        if (had_room && !room) next = i + 1;
    }
    // The next step begins after the one that used the room up, so each large push holds up the others by one step.
    std::rotate(running_.begin(), running_.begin() + ptrdiff_t(next), running_.end());
    std::erase_if(running_, [&](Running& r) { return ended(r); });
    show_times();
}

bool AsyncSystems::listed(const Running& r) const {
    return std::find(w_.systems_->begin(), w_.systems_->end(), r.system) != w_.systems_->end();
}

void AsyncSystems::start_new() {
    const auto systems = w_.systems_;
    for (const auto& s : *systems) {
        if (!s->start || !on(*s)) continue;
        // One that was removed runs until it has stopped; the next of its name comes after it.
        if (std::any_of(running_.begin(), running_.end(), [&](const Running& r) { return r.system->name == s->name; })) continue;
        // Numbers go round; 0 and the last are taken.
        last_number_ = uint16_t(last_number_ % (kFollows - 1) + 1);
        const uint64_t ids = w_.store().next_counter(w_.device());
        Running r{s, last_number_, s->start, s->author, {}, {}, {}, {}, {}, {}, {}, {}, {}};
        try {
            r.run = (*s->start)({&w_.store(), steps_, ids, last_number_});
        } catch (const std::exception& e) {
            crash(*s, e.what());
            continue;
        }
        if (!r.run) continue;
        block_of_ids();
        r.run->block().next_ids.store(block_of_ids());
        running_.push_back(std::move(r));
    }
}

void AsyncSystems::stop_the_rest() {
    for (Running& r : running_) {
        const bool goes_on = listed(r) && on(*r.system) && !r.replaced() && r.broken.empty();
        if (!goes_on && !r.stopped) {
            r.stopped = Clock::now();
            r.run->block().stop.store(Stop::Asked);
            ring(r.run->block());
        }
        if (r.stopped && Clock::now() > *r.stopped + kGrace) r.run->end();
        if (!r.run->block().next_ids.load()) r.run->block().next_ids.store(block_of_ids());
    }
}

uint64_t AsyncSystems::block_of_ids() {
    Store& s = w_.store();
    const uint64_t first = s.next_counter(s.device);
    s.set_next_counter(s.device, first + kIdBlock);
    return first;
}

// Complete pushes, in the author's name. What a system hands in from when it is switched off until it has ended is dropped.
void AsyncSystems::take(Running& r, Room& room) {
    CopyBlock& b = r.run->block();
    const uint64_t complete = b.complete.load(), handed = b.handed.load();
    r.switched_off |= !w_.author_enabled(r.author.agent) || (listed(r) && !r.system->enabled);
    if (r.switched_off || !r.broken.empty()) {
        r.aside.clear();
        b.taken.store(handed);
        b.written.store(handed);
        return;
    }
    if (!payload_stored(r) || b.written.load() == handed || !room) return;
    w_.collect(w_.author_);
    w_.author_ = r.author;
    Pushed p{r.number, listed(r) ? r.system->hand : uint16_t(0), w_.changes_.size(), 0, w_.ops_.size(), 0, w_.heard_.size() + w_.events_.size(), 0};
    while (room && r.broken.empty() && payload_stored(r) && take_frame(r, complete, handed, room)) {}
    w_.collect(w_.author_);
    p.changes_end = w_.changes_.size();
    p.ops_end = w_.ops_.size();
    p.events_end = w_.heard_.size() + w_.events_.size();
    pushed_.push_back(p);
    w_.author_ = {};
}

// Writes the next frame, or puts it aside while its push isn't complete and the system waits for room; false when there is none for now.
bool AsyncSystems::take_frame(Running& r, uint64_t complete, uint64_t handed, Room& room) {
    CopyBlock& b = r.run->block();
    if (!r.aside.empty() && r.aside.front().end <= complete) {
        write_frame(r, r.aside.front(), room);
        r.aside.pop_front();
        return true;
    }
    const uint64_t taken = b.taken.load(), at = taken % kPushBytes, behind = kPushBytes - at;
    if (taken == handed) return false;
    uint32_t size = 0;
    std::memcpy(&size, b.pushes + at, sizeof(size));
    const uint64_t length = size == kFromTheStart ? behind : align_up(sizeof(size) + size, 8);
    // Another process wrote this, so none of it is taken for granted.
    if (length > behind || length > handed - taken) {
        r.broken = kNoCommands;
        return false;
    }
    const std::byte* from = b.pushes + at + sizeof(size);
    // A payload shows nowhere until the rest is written, so it's stored at once.
    const bool ready = taken + length <= complete || size == kFromTheStart || Handed(*from) == Handed::Payload;
    if (!ready && b.asleep.load() != Asleep::ForRoom) return false;
    Frame frame{taken + length, {from, from + size}};
    if (ready && r.aside.empty()) {
        write_frame(r, frame, room);
    } else {
        room.use(0, size);
        r.aside.push_back(std::move(frame));
    }
    b.taken.store(taken + length);
    return true;
}

void AsyncSystems::write_frame(Running& r, const Frame& frame, Room& room) {
    Reader in(frame.commands);
    size_t n = 0;
    bool read = true;
    for (; read && !in.done(); ++n) read = write(r, in);
    if (!read && r.broken.empty()) r.broken = kNoCommands;
    room.use(n, frame.commands.size());
    r.run->block().written.store(frame.end);
}

// One command; a change to an entity that is gone by now is dropped. False when it can't be read.
bool AsyncSystems::write(Running& r, Reader& in) {
    switch (Handed(in.u8())) {
    case Handed::Type: {
        TypeId theirs = 0;
        const TypeDesc d = sync::read_typedef(in, theirs);
        // No system has more types than this; the number comes from another process.
        if (in.failed() || theirs > UINT16_MAX) return false;
        TypeId ours = w_.store().find_type(d.name, layout_hash(d));
        if (ours == kNoType) ours = r.run->type_for(w_, d);
        else if (w_.store().type(ours).flags & kTypeDead) ours = kNoType;
        if (theirs >= r.types.size()) r.types.resize(size_t(theirs) + 1, kNoType);
        r.types[theirs] = ours;
        if (ours == kNoType) say(*r.system, r.author, "the board can't have its " + d.name + ", so none of its values or events are taken");
        return true;
    }
    case Handed::Payload: return write_payload(r, in);
    case Handed::Create: {
        const Id id = in.id(), parent = in.id();
        if (in.failed() || id.device() != w_.device() || id.counter() >= w_.store().next_counter(w_.device())) return false;
        w_.create_with_id(id, parent);
        return true;
    }
    case Handed::Parent: {
        const Id id = in.id(), parent = in.id();
        if (!in.failed()) w_.set_parent(id, parent);
        return !in.failed();
    }
    case Handed::Set: return write_value(r, in);
    case Handed::Remove: {
        const Id id = in.id();
        const TypeId t = type_of(r, in.u32());
        if (!in.failed() && t != kNoType) w_.remove_raw(id, t);
        return !in.failed();
    }
    case Handed::Destroy: {
        const Id id = in.id();
        if (!in.failed()) w_.destroy(id);
        return !in.failed();
    }
    case Handed::Ask: {
        const auto [p, n] = in.bytes();
        if (!in.failed() && asked) asked(r.author, {p, n});
        return !in.failed();
    }
    case Handed::Event: {
        const Id id = in.id();
        const TypeId t = type_of(r, in.u32());
        const auto [p, n] = in.bytes();
        if (!in.failed() && t != kNoType) w_.send_raw(id, t, p, n);
        return !in.failed();
    }
    case Handed::Line: {
        const std::string line = in.str();
        if (!in.failed()) say(*r.system, r.author, line);
        return !in.failed();
    }
    case Handed::Fetch: {
        const Hash128 h = in.get<Hash128>();
        const bool ask = in.u8() != 0;
        if (in.failed()) return false;
        ask ? w_.payloads().fetch(h, w_.board_step()) : w_.payloads().held(h, w_.board_step());
        return true;
    }
    }
    return false;
}

// The board's type for one of the system's. None for a layout that the board has a newer one of by now, which its author is told once.
TypeId AsyncSystems::type_of(Running& r, TypeId theirs) {
    if (theirs >= r.types.size() || r.types[theirs] == kNoType) return kNoType;
    const TypeInfo& type = w_.store().type(r.types[theirs]);
    if (type.next_version == kNoType) return r.types[theirs];
    r.types[theirs] = kNoType;
    // One that was replaced starts again with the board's layout.
    if (!r.replaced()) say(*r.system, r.author, "its " + std::string(type.name.view()) + " has an older layout than the board's, so none of its values or events are taken");
    return kNoType;
}

// A part of a payload, written to where all of it stays; false when there isn't that much memory.
bool AsyncSystems::write_payload(Running& r, Reader& in) {
    const uint64_t size = in.var();
    const auto [p, n] = in.bytes();
    // The one before is still being hashed only when the system put both into one frame.
    if (in.failed() || r.hash.valid()) return false;
    if (!r.payload) {
        r.payload = w_.payloads().new_bytes(size);
        r.filled = 0;
    }
    if (!r.payload) r.broken = "there is no memory for its payload of " + std::to_string(size) + " bytes";
    if (!r.payload || n > r.payload->size() - r.filled) return false;
    if (n) std::memcpy(r.payload->data() + r.filled, p, n);
    r.filled += n;
    if (r.filled < r.payload->size()) return true;
    // Where no thread is to be had it's hashed in the step.
    const auto how = size > kHashedInStep ? std::launch::async | std::launch::deferred : std::launch::deferred;
    r.hash = std::async(how, [all = r.payload.get()] { return content_hash(all->data(), all->size()); });
    payload_stored(r);
    return true;
}

// Whether what comes after a payload can be written: it's on the board, or there is none.
bool AsyncSystems::payload_stored(Running& r) {
    if (!r.hash.valid()) return true;
    if (r.hash.wait_for(std::chrono::seconds(0)) == std::future_status::timeout) return false;
    w_.payloads().put(r.hash.get(), std::move(r.payload), w_.board_step());
    return true;
}

// The fields that were handed in, over what the board has now. A field of a component that was taken off meanwhile is dropped.
bool AsyncSystems::write_value(Running& r, Reader& in) {
    const Id id = in.id();
    const TypeId t = type_of(r, in.u32());
    const bool whole = in.u8() != 0;
    const uint64_t runs = in.var();
    const bool known = !in.failed() && t != kNoType;
    const size_t size = known ? w_.store().type(t).size : 0;
    const void* now = known ? w_.store().get(id, t) : nullptr;
    std::vector<std::byte> value(size);
    if (now && size) std::memcpy(value.data(), now, size);
    for (uint64_t k = 0; k < runs && !in.failed(); ++k) {
        const uint64_t at = in.var();
        const auto [p, n] = in.bytes();
        if (in.failed()) return false;
        if (!known) continue;
        if (at > size || n > size - at) return false;
        if (n) std::memcpy(value.data() + at, p, n);
    }
    if (known && (whole || now) && w_.store().alive(id)) w_.set_raw(id, t, value.data());
    return !in.failed();
}

bool AsyncSystems::ended(Running& r) {
    CopyBlock& b = r.run->block();
    std::string why;
    // It has handed in everything, so nothing is lost with the rest of it.
    if (b.returned.load()) r.run->end();
    if (!r.run->gone(why)) return false;
    // It may have handed in more just before; that is written first. A push that it didn't finish goes with it.
    if (r.broken.empty() && (b.written.load() < std::min(b.complete.load(), b.handed.load()) || !payload_stored(r))) return false;
    // One that was asked to stop did.
    if (!listed(r) || r.replaced() || (r.stopped && r.broken.empty())) return true;
    if (!r.broken.empty()) crash(*r.system, r.broken);
    else if (b.returned.load()) w_.drop_system(*r.system);
    else if (!r.run->again()) crash(*r.system, why);
    return true;
}

void AsyncSystems::say(const World::System& s, Author author, const std::string& what, bool crashed) {
    if (tell) tell(s.name, author, what, crashed);
    else w_.report("system %s%s: %s", s.name.c_str(), crashed ? " crashed" : "", what.c_str());
}

void AsyncSystems::crash(World::System& s, const std::string& why) {
    s.crashed = true;
    ++w_.systems_version_;
    say(s, s.author, why, true);
}

void AsyncSystems::describe(const World::System& s, World::SystemInfo& info) const {
    for (const Running& r : running_)
        if (r.system.get() == &s) {
            info.last_pull = r.run->block().last_pull.load();
            info.last_push = r.run->block().last_push.load();
        }
}

// Whoever keeps the list looks again when its version goes up, for these times once a second at most.
void AsyncSystems::show_times() {
    if (double(w_.step_number() - times_at_) < double(own_steps_per_second(w_))) return;
    times_at_ = w_.step_number();
    uint64_t times = 0;
    for (const Running& r : running_) times += r.run->block().last_pull.load() + r.run->block().last_push.load();
    if (std::exchange(times_shown_, times) != times) ++w_.systems_version_;
}

uint16_t AsyncSystems::from(size_t i, size_t Pushed::*first, size_t Pushed::*end) const {
    for (const Pushed& p : pushed_)
        if (i >= p.*first && i < p.*end) return p.number;
    return kFromAStep;
}

// The agent whose own hand made a change, 0 for none; what its systems change isn't.
uint16_t AsyncSystems::hand(size_t i, size_t Pushed::*first, size_t Pushed::*end, size_t World::ByHand::*once, size_t World::ByHand::*once_end) const {
    for (const Pushed& p : pushed_)
        if (i >= p.*first && i < p.*end) return p.hand;
    for (const World::ByHand& h : w_.by_hand_)
        if (i >= h.*once && i < h.*once_end) return h.hand;
    return 0;
}

// Everything the step changed, then what Publish changed after that, which the next step's lists begin with.
void AsyncSystems::list_changes() {
    const uint64_t n = w_.published_changes_.size() - listed_changes_ + w_.published_ops_.size() - listed_ops_ + w_.changes_.size() + w_.ops_.size();
    append(steps_->changes, n, [&](uint64_t at) {
        const auto list = [&](Id id, TypeId t, uint16_t from, uint16_t hand = 0) { steps_->changes.at(at++) = {id.v, t, from, hand}; };
        const auto list_op = [&](const StructOp& op, uint16_t from, uint16_t hand = 0) { list(op.id, op.op == Op::Add || op.op == Op::Remove ? op.type : kNoType, from, hand); };
        using ByHand = World::ByHand;
        for (size_t i = listed_ops_; i < w_.published_ops_.size(); ++i)
            list_op(w_.published_ops_[i].op, from(i, &Pushed::ops, &Pushed::ops_end), hand(i, &Pushed::ops, &Pushed::ops_end, &ByHand::ops, &ByHand::ops_end));
        for (size_t i = listed_changes_; i < w_.published_changes_.size(); ++i)
            list(w_.published_changes_[i].id, w_.published_changes_[i].type, from(i, &Pushed::changes, &Pushed::changes_end),
                 hand(i, &Pushed::changes, &Pushed::changes_end, &ByHand::changes, &ByHand::changes_end));
        for (const LoggedOp& o : w_.ops_) list_op(o.op, kFollows);
        for (const Change& c : w_.changes_) list(c.id, c.type, kFollows);
    });
    listed_changes_ = w_.changes_.size();
    listed_ops_ = w_.ops_.size();
}

void AsyncSystems::list_events() {
    uint64_t n = 0;
    World::each_event(w_.heard_, [&](const RaisedEvent& e) { n += entries_of(e.bytes.size()); });
    append(steps_->events, n, [&](uint64_t at) {
        size_t place = 0;
        World::each_event(w_.heard_, [&](const RaisedEvent& e) {
            steps_->events.at(at++) = {e.id.v, e.step, e.bytes.size(), e.type, from(place, &Pushed::events, &Pushed::events_end)};
            place += sizeof(World::EventHdr) + align_up(e.bytes.size(), 8);
            for (size_t done = 0; done < e.bytes.size(); done += sizeof(ListedEvent))
                std::memcpy(&steps_->events.at(at++), e.bytes.data() + done, std::min(sizeof(ListedEvent), e.bytes.size() - done));
        });
    });
}

// Rings for those that sleep until a pause, for room, or for something in what the step just listed.
void AsyncSystems::wake(uint64_t changes, uint64_t events) {
    const uint64_t changes_end = steps_->changes.end.load(), events_end = steps_->events.end.load();
    // Everyone reads the events on before their list has gone round, or some would be lost.
    constexpr uint64_t kEvents = decltype(StepList::events)::kEntries, kHalf = kEvents / 2;
    const bool everyone = events / kHalf != events_end / kHalf;
    // A step that did more than there is room for is news for everyone.
    const bool not_listed = changes_end - changes > decltype(StepList::changes)::kEntries || events_end - events > kEvents;
    std::vector<std::pair<CopyBlock*, uint64_t>> waiting;
    // Most entities are on nobody's mind, which a bit for each of 64 groups of them says at once.
    uint64_t groups = 0;
    const auto group = [](uint64_t id) { return uint64_t(1) << (id * 0x9E3779B97F4A7C15ull >> 58); };
    for (Running& r : running_) {
        CopyBlock& b = r.run->block();
        const Asleep asleep = b.asleep.load();
        if (asleep == Asleep::No) continue;
        if (not_listed) b.news.store(true);
        if (asleep != Asleep::ForChange || everyone || not_listed) ring(b);
        if (asleep != Asleep::ForChange || not_listed) continue;
        const uint64_t entity = b.waits_on.load();
        waiting.push_back({&b, entity});
        groups |= entity ? group(entity) : ~uint64_t(0);
    }
    const auto news = [&](const auto& e) {
        if (e.from == kFollows || !(groups & group(e.id))) return;
        std::erase_if(waiting, [&](const auto& w) {
            const auto& [b, entity] = w;
            if (e.from == b->start.number || (entity && entity != e.id)) return false;
            b->news.store(true);
            ring(*b);
            return true;
        });
    };
    for (uint64_t i = changes; i < changes_end && !waiting.empty(); ++i) news(steps_->changes.at(i));
    for (uint64_t i = events; i < events_end && !waiting.empty(); i += entries_of(steps_->events.at(i).size)) news(steps_->events.at(i));
}

AsyncStart AsyncSystems::on_thread(World::SystemFn fn) const {
    return [fn = std::move(fn)](const CopyStart& start) { return std::make_unique<ThreadRun>(start, fn); };
}

void World::system(std::string name, SystemFn fn, Asynchronous, Author author) {
    if (asks()) {
        ask_add(std::move(name), fn.plain(), {}, {});
        asks_.back().asynchronous = true;
        return;
    }
    AsyncSystems& beside = AsyncSystems::of(*this);
    beside.add_own(name, beside.on_thread(std::move(fn)), author, 0);
}

void async_system(World& w, const std::string& name, AsyncStart start, Author author) { AsyncSystems::of(w).add(name, std::move(start), author); }

void library_async_system(World& w, const std::string& name, AsyncStart start, uint16_t hand) { AsyncSystems::of(w).add_own(name, std::move(start), {}, hand); }

void on_async_news(World& w, AsyncTellFn tell, AskedFn asked) {
    AsyncSystems& all = AsyncSystems::of(w);
    all.tell = std::move(tell);
    all.asked = std::move(asked);
}

void let_go(CopyBlock& block) {
    block.returned.store(1);
    nobody_takes(block);
}

bool was_let_go(const CopyBlock& block) { return block.returned.load() != 0; }

} // namespace dv
