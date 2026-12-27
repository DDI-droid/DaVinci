#include <algorithm>
#include <chrono>
#include <cstring>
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
// What is written of all pushes in one step, about 0.5 ms on CI; the rest waits for the next.
constexpr size_t kCommandsPerStep = 5000;
// How long a system that should stop has, before it's ended.
constexpr auto kGrace = std::chrono::seconds(2);

// One of DaVinci's own, on a thread of this process.
class ThreadRun final : public AsyncRun {
public:
    ThreadRun(const CopyStart& start, const World::SystemFn& fn) : block_(new CopyBlock) {
        block_->start = start;
        thread_ = std::thread([this, fn] { run(fn); });
    }
    ~ThreadRun() override {
        block_->stop.store(1);
        ring(*block_);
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

} // namespace

// A board's side of its asynchronous systems: the list of changes, dv.running, and who runs.
class AsyncSystems final : public World::BesideSteps {
public:
    explicit AsyncSystems(World& w);
    ~AsyncSystems() override;
    static AsyncSystems& of(World& w);

    void add(const std::string& name, AsyncStart start, Author author);
    void before_step() override;
    void after_step() override;
    void describe(const World::System& s, World::SystemInfo& info) const override;
    AsyncStart on_thread(World::SystemFn fn) const override;

    AsyncTellFn tell;

private:
    // One that runs, for as long as its system is on the list and on.
    struct Running {
        std::shared_ptr<World::System> system;
        uint16_t number = 0;
        // What it was started by, which another author may have replaced since.
        std::shared_ptr<const AsyncStart> start;
        std::unique_ptr<AsyncRun> run;
        // The board's number for each of the system's types, and a payload that came in part.
        std::vector<TypeId> types;
        std::vector<std::byte> payload;
        std::optional<Clock::time_point> stopped;
        bool broken = false;
    };
    // Which of a step's changes and events one system handed in, as places in the world's lists.
    struct Pushed {
        uint16_t number;
        size_t changes, changes_end, ops, ops_end, events, events_end;
    };

    void run();
    bool listed(const Running& r) const;
    bool on(const World::System& s) const { return s.enabled && !s.crashed && w_.author_enabled(s.author.agent); }
    void start_new();
    void stop_the_rest();
    uint64_t block_of_ids();
    // What is left of this step's commands after one system's pushes.
    size_t take(Running& r, size_t commands);
    size_t write_frame(Running& r, const std::vector<std::byte>& frame);
    bool write(Running& r, Reader& in);
    bool write_value(Running& r, Reader& in);
    TypeId type_of(const Running& r, TypeId theirs) const { return theirs < r.types.size() ? r.types[theirs] : kNoType; }
    // Whether it can go; one that crashed stays listed and its author hears of it.
    bool ended(Running& r);
    void show_times();
    uint16_t from(size_t i, size_t Pushed::*first, size_t Pushed::*end) const;
    void write_list();
    bool woken(const Running& r, uint64_t since) const;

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
    World::System own{World::kRunning, {}};
    own.agents = true;
    w.add_system(w.systems_->end(), std::move(own), [this](World&) { run(); });
}

AsyncSystems::~AsyncSystems() {
    for (Running& r : running_) r.run->block().stop.store(1);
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
        World::System& s = **at;
        s.start = std::move(code);
        s.author = author;
        s.crashed = false;
        ++w_.systems_version_;
        return;
    }
    World::System s{name, author};
    s.agents = true;
    s.start = std::move(code);
    w_.add_system(w_.find_system(World::kRunning), std::move(s), {});
}

void AsyncSystems::before_step() {
    if (std::any_of(running_.begin(), running_.end(), [](Running& r) { return r.run->block().asleep.load() == Asleep::ForPause; }))
        std::this_thread::sleep_until(ended_at_ + kPause);
    // Nobody may see a write of this step before this.
    steps_->turn.store(steps_->turn.load() | 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void AsyncSystems::after_step() {
    const uint64_t since = steps_->end.load();
    write_list();
    steps_->steps_done.store(w_.step_number());
    ended_at_ = Clock::now();
    steps_->turn.fetch_add(1);
    for (Running& r : running_) {
        const Asleep asleep = r.run->block().asleep.load();
        if (asleep == Asleep::ForPause || (asleep == Asleep::ForChange && woken(r, since))) ring(r.run->block());
    }
}

// dv.running
void AsyncSystems::run() {
    start_new();
    stop_the_rest();
    size_t commands = kCommandsPerStep;
    for (Running& r : running_) commands = take(r, commands);
    std::erase_if(running_, [&](Running& r) { return ended(r); });
    // The next step begins with another one, so none waits for the others for good.
    if (running_.size() > 1) std::rotate(running_.begin(), running_.begin() + 1, running_.end());
    show_times();
}

bool AsyncSystems::listed(const Running& r) const {
    return std::find(w_.systems_->begin(), w_.systems_->end(), r.system) != w_.systems_->end();
}

void AsyncSystems::start_new() {
    for (const auto& s : *w_.systems_) {
        if (!s->start || !on(*s)) continue;
        if (std::any_of(running_.begin(), running_.end(), [&](const Running& r) { return r.system == s; })) continue;
        // Numbers go round; 0 and the last are taken.
        last_number_ = uint16_t(last_number_ % (kFollows - 1) + 1);
        const uint64_t ids = w_.store().next_counter(w_.device());
        std::unique_ptr<AsyncRun> run = (*s->start)({&w_.store(), steps_, ids, last_number_});
        if (!run) continue;
        block_of_ids();
        run->block().next_ids.store(block_of_ids());
        running_.push_back({s, last_number_, s->start, std::move(run), {}, {}, {}});
    }
}

void AsyncSystems::stop_the_rest() {
    for (Running& r : running_) {
        const bool goes_on = listed(r) && on(*r.system) && r.start == r.system->start && !r.broken;
        if (!goes_on && !r.stopped) {
            r.stopped = Clock::now();
            r.run->block().stop.store(1);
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

// Whole frames, in the author's name. What a system that is switched off hands in is dropped.
size_t AsyncSystems::take(Running& r, size_t commands) {
    CopyBlock& b = r.run->block();
    const uint64_t handed = b.handed.load();
    uint64_t taken = b.taken.load();
    if (r.broken || (listed(r) && !on(*r.system))) {
        b.taken.store(handed);
        return commands;
    }
    if (taken == handed || !commands) return commands;
    w_.collect(w_.author_);
    w_.author_ = r.system->author;
    Pushed p{r.number, w_.changes_.size(), 0, w_.ops_.size(), 0, w_.heard_.size() + w_.events_.size(), 0};
    std::vector<std::byte> frame;
    while (taken != handed && commands && !r.broken) {
        const uint64_t at = taken % kPushBytes, behind = kPushBytes - at;
        uint32_t size = 0;
        std::memcpy(&size, b.pushes + at, sizeof(size));
        const uint64_t whole = size == kFromTheStart ? behind : align_up(sizeof(size) + size, 8);
        // Another process wrote this, so none of it is taken for granted.
        r.broken = whole > behind || whole > handed - taken;
        if (r.broken) break;
        if (size != kFromTheStart) {
            frame.assign(b.pushes + at + sizeof(size), b.pushes + at + sizeof(size) + size);
            commands -= std::min(commands, write_frame(r, frame));
        }
        b.taken.store(taken += whole);
    }
    w_.collect(w_.author_);
    p.changes_end = w_.changes_.size();
    p.ops_end = w_.ops_.size();
    p.events_end = w_.heard_.size() + w_.events_.size();
    pushed_.push_back(p);
    w_.author_ = {};
    return commands;
}

size_t AsyncSystems::write_frame(Running& r, const std::vector<std::byte>& frame) {
    Reader in(frame);
    size_t n = 0;
    while (!in.done() && write(r, in)) ++n;
    r.broken |= in.failed() || !in.done();
    return n;
}

// One command; a change to an entity that is gone by now is dropped. False when it can't be read.
bool AsyncSystems::write(Running& r, Reader& in) {
    switch (Handed(in.u8())) {
    case Handed::Type: {
        TypeId theirs = 0;
        const TypeDesc d = sync::read_typedef(in, theirs);
        // No system has more types than this; the number comes from another process.
        if (in.failed() || theirs > UINT16_MAX) return false;
        const TypeId same = w_.store().find_type(d.name, layout_hash(d));
        if (theirs >= r.types.size()) r.types.resize(size_t(theirs) + 1, kNoType);
        r.types[theirs] = same != kNoType ? same : r.run->type_for(w_, d);
        return true;
    }
    case Handed::Payload: {
        const bool last = in.u8() != 0;
        const auto [p, n] = in.bytes();
        if (in.failed()) return false;
        r.payload.insert(r.payload.end(), p, p + n);
        if (last) w_.payloads().put(r.payload.data(), r.payload.size(), w_.board_step());
        if (last) r.payload.clear();
        return true;
    }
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
    case Handed::Event: {
        const Id id = in.id();
        const TypeId t = type_of(r, in.u32());
        const auto [p, n] = in.bytes();
        if (!in.failed() && t != kNoType) w_.send_raw(id, t, p, n);
        return !in.failed();
    }
    }
    return false;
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
    // It may have handed in more just before; that is taken first.
    if (b.taken.load() != b.handed.load() && !r.broken) return false;
    // One that was asked to stop did.
    if (!listed(r) || (r.stopped && !r.broken)) return true;
    if (r.broken) why = "it broke the way changes are handed in";
    else if (b.returned.load()) {
        w_.drop_system(*r.system);
        return true;
    }
    r.system->crashed = true;
    ++w_.systems_version_;
    if (tell) tell(r.system->name, r.system->author, why, true);
    else w_.report("system %s crashed: %s", r.system->name.c_str(), why.c_str());
    return true;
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
    if (double(w_.step_number() - times_at_) < double(steps_per_second(w_))) return;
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

// Everything the step changed, then what Publish changed after that, which the next step's lists begin with.
void AsyncSystems::write_list() {
    w_.collect(w_.author_);
    uint64_t n = w_.published_changes_.size() - listed_changes_ + w_.published_ops_.size() - listed_ops_ + w_.changes_.size() + w_.ops_.size();
    World::each_event(w_.heard_, [&](const RaisedEvent& e) { n += 1 + entries_after(e.bytes.size()); });

    uint64_t at = steps_->end.load();
    steps_->reached.store(at + n, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    // More than there is room for: every copy has to copy everything.
    const bool fits = n <= StepList::kEntries;
    const auto list = [&](Id id, TypeId t, uint16_t from) { steps_->at(at++) = {id.v, t, from, 0}; };
    const auto list_op = [&](const StructOp& op, uint16_t from) { list(op.id, op.op == Op::Add || op.op == Op::Remove ? op.type : kNoType, from); };
    if (fits) {
        const uint64_t end = at + n;
        for (size_t i = listed_ops_; i < w_.published_ops_.size(); ++i) list_op(w_.published_ops_[i].op, from(i, &Pushed::ops, &Pushed::ops_end));
        for (size_t i = listed_changes_; i < w_.published_changes_.size(); ++i)
            list(w_.published_changes_[i].id, w_.published_changes_[i].type, from(i, &Pushed::changes, &Pushed::changes_end));
        for (const LoggedOp& o : w_.ops_) list_op(o.op, kFollows);
        for (const Change& c : w_.changes_) list(c.id, c.type, kFollows);
        size_t place = 0;
        World::each_event(w_.heard_, [&](const RaisedEvent& e) {
            steps_->at(at++) = {e.id.v, e.type, from(place, &Pushed::events, &Pushed::events_end), 1};
            place += sizeof(World::EventHdr) + align_up(e.bytes.size(), 8);
            const EventHead head{e.step, e.bytes.size()};
            std::memcpy(&steps_->at(at++), &head, sizeof(head));
            for (size_t done = 0; done < e.bytes.size(); done += sizeof(Listed))
                std::memcpy(&steps_->at(at++), e.bytes.data() + done, std::min(sizeof(Listed), e.bytes.size() - done));
        });
        DV_CHECK(at == end, "the list of changes was counted wrong");
    } else {
        at += n;
    }
    steps_->end.store(at);
    listed_changes_ = w_.changes_.size();
    listed_ops_ = w_.ops_.size();
    pushed_.clear();
}

// Whether what the last step listed is news for a system that sleeps until something changes.
bool AsyncSystems::woken(const Running& r, uint64_t since) const {
    const uint64_t end = steps_->end.load(), entity = r.run->block().waits_on.load();
    // Everyone reads the list on before it has gone round, or an event for them could be lost.
    constexpr uint64_t kHalf = StepList::kEntries / 2;
    if (since / kHalf != end / kHalf) return true;
    for (uint64_t i = since; i < end; ++i) {
        const Listed& e = steps_->at(i);
        if (e.from != r.number && e.from != kFollows && (!entity || e.id == entity)) return true;
        if (!e.is_event) continue;
        EventHead head;
        std::memcpy(&head, &steps_->at(i + 1), sizeof(head));
        i += entries_after(head.size);
    }
    return false;
}

AsyncStart AsyncSystems::on_thread(World::SystemFn fn) const {
    return [fn = std::move(fn)](const CopyStart& start) { return std::make_unique<ThreadRun>(start, fn); };
}

void World::system(std::string name, SystemFn fn, Asynchronous, Author author) {
    DV_CHECK(!has_system(name), "system %s already exists", name.c_str());
    AsyncSystems& all = AsyncSystems::of(*this);
    all.add(name, all.on_thread(std::move(fn)), author);
}

void async_system(World& w, const std::string& name, AsyncStart start, Author author) { AsyncSystems::of(w).add(name, std::move(start), author); }

void on_async_news(World& w, AsyncTellFn tell) { AsyncSystems::of(w).tell = std::move(tell); }

} // namespace dv
