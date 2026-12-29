#include "davinci/plan.hpp"

#include <algorithm>
#include <chrono>

#include "davinci/world.hpp"

namespace dv {

namespace {

// How long a thread that ran out of work stays awake: the next group of a step comes within microseconds.
constexpr double kAwake = 50e-6;
// A split loop has this many pieces for each thread, so that all end at about the same time, of at most so many rows.
constexpr size_t kPieces = 8, kPieceRows = 4096;
// A short system is timed again after so many steps: one that gets long is shared about half a second later.
constexpr uint64_t kTimedAfter = 32;

double seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

void relax() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

// Returns once the number is another one: awake for a while, then asleep.
void wait_beyond(const std::atomic<uint32_t>& number, uint32_t seen) {
    const double until = seconds() + kAwake;
    do {
        for (int i = 0; i < 64; ++i) {
            if (number.load() != seen) return;
            relax();
        }
    } while (seconds() < until);
    number.wait(seen);
}

// Whether two ordered lists share a type.
bool meet(const std::vector<TypeId>& a, const std::vector<TypeId>& b) {
    return std::ranges::any_of(a, [&](TypeId t) { return std::ranges::binary_search(b, t); });
}

} // namespace

bool SystemAccess::clashes(const SystemAccess& other) const { return meet(writes, other.writes) || meet(writes, other.reads) || meet(other.writes, reads); }

Needs needs_of(std::span<const SystemAccess* const> systems) {
    Needs needs(systems.size());
    for (uint32_t i = 0; i < systems.size(); ++i)
        for (uint32_t before = 0; before < i; ++before)
            if (systems[before]->clashes(*systems[i])) needs[i].push_back(before);
    return needs;
}

Commands::Part& Commands::part() {
    static thread_local Part part;
    return part;
}

// The ids of earlier rows come first, so that they are the same on every run.
Id Commands::new_id() {
    if (Part& in = part(); in.of)
        for (; in.before < in.index; ++in.before)
            while (!in.of->ended[in.before].load(std::memory_order_acquire)) std::this_thread::yield();
    return w_->store().new_id();
}

Id Commands::create(Id parent) {
    const Id id = new_id();
    write_down({[](World& w, const Command& c, const std::byte*) { w.create_with_id(c.id, c.other); }, id, parent});
    return id;
}

void Commands::destroy(Id id) {
    write_down({[](World& w, const Command& c, const std::byte*) { w.destroy(c.id); }, id});
}

void Commands::set_parent(Id id, Id parent) {
    write_down({[](World& w, const Command& c, const std::byte*) { w.set_parent(c.id, c.other); }, id, parent});
}

std::byte* Commands::room(Command c, size_t bytes) {
    const Part& in = part();
    Queue& q = in.of ? in.of->queues[in.index] : queue_;
    c.values = q.values.size();
    q.commands.push_back(c);
    q.values.resize(c.values + bytes);
    return q.values.data() + c.values;
}

void Commands::Queue::append(const Queue& other) {
    const size_t before = values.size();
    values.insert(values.end(), other.values.begin(), other.values.end());
    for (Command c : other.commands) {
        c.values += before;
        commands.push_back(c);
    }
}

void Commands::in_part(Parts& parts, uint32_t index, const std::function<void()>& run) {
    part() = {&parts, index};
    const detail::AtEnd end([&] {
        part() = {};
        parts.ended[index].store(true, std::memory_order_release);
    });
    run();
}

void Commands::apply(World& w) {
    for (const Command& c : queue_.commands) c.run(w, c, queue_.values.data() + c.values);
    queue_.clear();
}

void QuerySystem::prepare(World& w, uint64_t types) {
    // A run that threw left its commands here.
    commands_.queue_.clear();
    if (types_ == types) return;
    types_ = types;
    commands_.w_ = &w;
    access_ = {};
    take(w);
    for (std::vector<TypeId>* list : {&access_.reads, &access_.writes}) {
        std::ranges::sort(*list);
        list->erase(std::unique(list->begin(), list->end()), list->end());
    }
    std::erase_if(access_.reads, [&](TypeId t) { return std::ranges::binary_search(access_.writes, t); });
}

struct Threads::Job {
    const std::function<void(uint32_t)>& f;
    uint32_t n;
    // How many more threads may join, and what the first piece that threw did.
    uint32_t wanted;
    std::exception_ptr threw;
    std::atomic<uint32_t> next{0}, inside{0};
};

Threads::Threads(uint32_t beside) {
    for (uint32_t i = 0; i < beside; ++i) threads_.emplace_back([this] { help(); });
}

Threads::~Threads() {
    stop_ = true;
    ++called_;
    called_.notify_all();
    for (std::thread& t : threads_) t.join();
}

void Threads::run(uint32_t n, uint32_t helpers, const std::function<void(uint32_t)>& f) {
    Job job{f, n, helpers, {}};
    {
        std::lock_guard<std::mutex> g(m_);
        jobs_.push_back(&job);
    }
    ++called_;
    for (uint32_t i = 0; i < helpers; ++i) called_.notify_one();
    work(job);
    {
        std::lock_guard<std::mutex> g(m_);
        std::erase(jobs_, &job);
    }
    for (uint32_t seen = left_; job.inside; seen = left_) wait_beyond(left_, seen);
    if (job.threw) std::rethrow_exception(job.threw);
}

void Threads::help() {
    uint32_t seen = 0;
    for (;;) {
        wait_beyond(called_, seen);
        seen = called_;
        if (stop_) return;
        while (Job* job = join()) {
            work(*job);
            // The last touch of the job, which may be gone after it.
            --job->inside;
            ++left_;
            left_.notify_all();
        }
    }
}

Threads::Job* Threads::join() {
    std::lock_guard<std::mutex> g(m_);
    const auto job = std::ranges::find_if(jobs_, [](const Job* j) { return j->wanted && j->next < j->n; });
    if (job == jobs_.end()) return nullptr;
    --(*job)->wanted;
    ++(*job)->inside;
    return *job;
}

void Threads::work(Job& job) {
    for (uint32_t i = job.next++; i < job.n; i = job.next++) {
        try {
            job.f(i);
        } catch (...) {
            std::lock_guard<std::mutex> g(m_);
            if (!job.threw) job.threw = std::current_exception();
        }
    }
}

uint32_t threads_for_systems(uint32_t cores) {
    const uint32_t pool = std::clamp(cores / 4, 1u, 4u);
    return cores > 2 * pool ? cores - 2 * pool : 1;
}

void World::set_threads(uint32_t threads, double worth_waking) {
    threads_.reset();
    most_threads_ = std::max(threads, 1u);
    worth_waking_ = worth_waking;
}

Threads& World::threads() {
    if (!threads_) threads_ = std::make_unique<Threads>(most_threads_ - 1);
    return *threads_;
}

uint32_t World::helpers(double seconds, size_t pieces) const {
    const double most = double(std::min(size_t(most_threads_ - 1), pieces));
    return uint32_t(worth_waking_ > 0 ? std::min(most, seconds / worth_waking_) : most);
}

// Those of other phases and asynchronous ones stand between them and are left out.
World::Stretch& World::planned(const std::shared_ptr<const SystemList>& systems, size_t first) {
    if (plan_.systems != systems || plan_.code_version != code_version_) plan_ = {systems, code_version_, {}};
    for (Stretch& s : plan_.stretches)
        if (s.first == first) return s;
    Stretch s{first, first, {}};
    for (; s.end < systems->size(); ++s.end) {
        System& next = *(*systems)[s.end];
        if (next.phase != (*systems)[first]->phase || next.start) continue;
        if (!next.queries) break;
        next.queries->prepare(*this, code_version_);
        if (s.groups.empty() || !s.groups.back().takes(next)) s.groups.emplace_back();
        s.groups.back().systems.push_back(&next);
        s.groups.back().code.push_back(next.queries);
    }
    for (Group& g : s.groups) {
        std::vector<const SystemAccess*> access;
        for (const auto& code : g.code) access.push_back(&code->access());
        g.needs = needs_of(access);
    }
    return plan_.stretches.emplace_back(std::move(s));
}

// Commands are done after all systems before theirs and before all that come later. Marks don't say whose they are, so one group has one author's of each type.
bool World::Group::takes(const System& next) const {
    if (code.back()->access().commands || code.back()->elsewhere() != next.queries->elsewhere()) return false;
    for (size_t i = 0; i < systems.size(); ++i)
        if (systems[i]->author != next.author && meet(code[i]->access().writes, next.queries->access().writes)) return false;
    return true;
}

// With several authors, the marks from before are collected first and each system's own after.
void World::run_group(const Group& group) {
    const System* const first = *std::ranges::find_if(running_, [](const System* s) { return s != nullptr; });
    const bool one_author = std::ranges::all_of(running_, [&](const System* s) { return !s || s->author == first->author; });
    if (one_author) write_as(first->author);
    else collect(author_);
    for (size_t i = 0; i < running_.size(); ++i)
        if (running_[i]) group.code[i]->prepare(*this, code_version_);
    {
        together_ = true;
        const detail::AtEnd end([this] { together_ = false; });
        run_beside(group);
    }
    if (!asked_.empty())
        for (const auto& [name, type] : std::exchange(asked_, {})) resolve(type.first, type.second);
    // Only the last of a group takes Commands, so nothing of an earlier one is left to collect.
    for (size_t i = 0; i < running_.size(); ++i) {
        System* const s = running_[i];
        if (!s) continue;
        if (!one_author) collect_writes(s->author, group.code[i]->access());
        author_ = s->author;
        still_due_ = false;
        group.code[i]->apply(*this);
        if (!still_due_) has_run(*s);
    }
}

// Those that are shared are timed in every run, short ones only now and then, so that they cost what they cost on one thread.
void World::run_beside(const Group& group) {
    if (Elsewhere* const elsewhere = group.code[0]->elsewhere()) {
        std::vector<QuerySystem*> due;
        for (size_t i = 0; i < running_.size(); ++i) due.push_back(running_[i] ? group.code[i].get() : nullptr);
        return elsewhere->run(due, group.needs);
    }
    const bool may_share = running_.size() > 1 && most_threads_ > 1;
    double all = 0, longest = 0;
    bool timed = false;
    if (may_share)
        for (const System* s : running_) {
            if (!s) continue;
            all += s->took;
            longest = std::max(longest, s->took);
            timed |= step_number() >= s->timed_next;
        }
    uint32_t more = may_share ? helpers(all - longest, running_.size() - 1) : 0;
    if (more) more = helpers(all - longest_chain(group), running_.size() - 1);
    if (!more && !timed) {
        for (size_t i = 0; i < running_.size(); ++i)
            if (running_[i]) group.code[i]->run();
        return;
    }
    const auto run = [&](size_t i) {
        System* const s = running_[i];
        if (!s) return;
        const double began = seconds();
        group.code[i]->run();
        s->took = seconds() - began;
        s->timed_next = step_number() + kTimedAfter;
    };
    if (more) return share(group.needs, more, run);
    for (size_t i = 0; i < running_.size(); ++i) run(i);
}

// The seconds that no number of threads can save: of the systems that wait for each other, one after another.
double World::longest_chain(const Group& group) const {
    std::vector<double> ends(running_.size());
    for (size_t i = 0; i < ends.size(); ++i) {
        for (const uint32_t before : group.needs[i]) ends[i] = std::max(ends[i], ends[before]);
        if (running_[i]) ends[i] += running_[i]->took;
    }
    return *std::ranges::max_element(ends);
}

// Each thread takes the first system whose needs are done, until none is left.
void World::share(const Needs& needs, uint32_t more, const std::function<void(size_t)>& run) {
    std::mutex m;
    std::vector<bool> begun(needs.size()), done(needs.size());
    // All before this one have begun.
    size_t first = 0;
    std::atomic<uint32_t> ended{0};
    threads().run(more + 1, more, [&](uint32_t) {
        std::unique_lock<std::mutex> lock(m);
        for (;;) {
            while (first < needs.size() && begun[first]) ++first;
            if (first == needs.size()) return;
            size_t i = first;
            while (i < needs.size() && (begun[i] || !std::ranges::all_of(needs[i], [&](uint32_t before) { return bool(done[before]); }))) ++i;
            const uint32_t seen = ended;
            if (i < needs.size()) begun[i] = true;
            lock.unlock();
            if (i == needs.size()) {
                wait_beyond(ended, seen);
                lock.lock();
                continue;
            }
            const detail::AtEnd end([&] {
                lock.lock();
                done[i] = true;
                ++ended;
                ended.notify_all();
            });
            run(i);
        }
    });
}

void World::collect_writes(Author by, const SystemAccess& access) {
    const Author author{by.device == kLocalDevice ? s_->device : by.device, by.agent};
    for (const TypeId t : access.writes)
        if (t < s_->meta.n && s_->changed_types[t])
            s_->drain_changes_of(t, [&](Id id, TypeId type, const void*) { changes_.push_back({id, type, author}); });
}

// On this thread at first, until that tells how long the rest will take. A loop inside a part of another stays there whole, so its commands keep their place.
void World::split(size_t rows, Commands* commands, const std::function<void(size_t, size_t)>& f) {
    if (most_threads_ == 1 || Commands::part().of) return f(0, rows);
    const size_t piece = std::clamp(rows / (most_threads_ * kPieces), size_t(1), kPieceRows);
    const double enough = worth_waking_ / 10, from = seconds();
    size_t done = 0;
    double took = 0;
    for (size_t next = piece; done < rows && took < enough; next *= 2) {
        const size_t to = std::min(done + next, rows);
        f(done, to);
        done = to;
        took = seconds() - from;
    }
    if (done == rows) return;
    const size_t pieces = (rows - done + piece - 1) / piece;
    const uint32_t more = helpers(took / double(std::max(done, size_t(1))) * double(rows - done), pieces);
    if (!more) return f(done, rows);
    const auto run = [&](uint32_t i) {
        const size_t at = done + size_t(i) * piece;
        f(at, std::min(at + piece, rows));
    };
    if (!commands) return threads().run(uint32_t(pieces), more, run);
    Commands::Parts parts{uint32_t(pieces)};
    threads().run(uint32_t(pieces), more, [&](uint32_t i) { commands->in_part(parts, i, [&] { run(i); }); });
    for (const Commands::Queue& q : parts.queues) commands->queue_.append(q);
}

} // namespace dv
