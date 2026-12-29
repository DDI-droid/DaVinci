#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <vector>

#include "davinci/base.hpp"

// Several systems at the same time: what a system says it reads and writes, which of them it waits for, and the threads they run on.
namespace dv {

class World;
struct PlainCode;
template <class... Ts> class Query;
namespace detail {
template <class F, class... Ps> class QuerySystemOf;
}

// What a system reads and writes, as the queries it takes say it.
struct SystemAccess {
    // Each type once, in order; what it writes isn't among what it reads.
    std::vector<TypeId> reads, writes;
    // Whether it takes Commands: whatever comes after it may need what it creates and deletes.
    bool commands = false;
    bool clashes(const SystemAccess& other) const;
};

// For each of some systems, in the order they were added, the earlier ones that have to be done before it starts: the end is then as if one had run after another.
using Needs = std::vector<std::vector<uint32_t>>;
Needs needs_of(std::span<const SystemAccess* const> systems);

// How a system that takes queries creates, deletes and changes entities: written down while it runs, and done in that order before the next system that needs it.
class Commands {
public:
    // The id is the new entity's own, at once.
    Id create(Id parent = {});
    template <class T, class... Ts> Id create(Id parent, const T& first, const Ts&... rest);
    void destroy(Id id);
    template <class T> void set(Id id, const T& value);
    template <class T> void remove(Id id);
    void set_parent(Id id, Id parent);
    template <class E> void send(Id target, const E& event);

private:
    friend class World;
    friend class QuerySystem;
    struct Command {
        void (*run)(World& w, const Command& c, const std::byte* values);
        Id id, other = {};
        size_t values = 0;
    };
    struct Queue {
        std::vector<Command> commands;
        std::vector<std::byte> values;
        void append(const Queue& other);
        void clear() { commands.clear(), values.clear(); }
    };
    // Those of a split loop, which are put together in the order of its rows.
    struct Parts {
        explicit Parts(uint32_t n) : queues(n), ended(n) {}
        std::vector<Queue> queues;
        std::vector<std::atomic<bool>> ended;
    };
    // The part of a split loop that a thread is in, if any.
    struct Part {
        Parts* of = nullptr;
        // Which one, and how many of those before it are known to have ended.
        uint32_t index = 0, before = 0;
    };
    static Part& part();

    // What one value takes of a queue's bytes.
    template <class T> static constexpr size_t kRoom = align_up(sizeof(T), 16);
    Id new_id();
    // Writes one down and gives the room for its values.
    std::byte* room(Command c, size_t bytes);
    template <class... Ts> void write_down(Command c, const Ts&... values);
    void in_part(Parts& parts, uint32_t index, const std::function<void()>& run);
    void apply(World& w);

    World* w_ = nullptr;
    Queue queue_;
};

class QuerySystem;
// Runs systems whose code isn't in this process.
class Elsewhere {
public:
    // Those of a group, null for one that isn't due, each as soon as those it needs are done.
    virtual void run(std::span<QuerySystem* const> group, const Needs& needs) = 0;

protected:
    ~Elsewhere() = default;
};

// The code of a system that takes queries, with what it takes.
class QuerySystem {
public:
    virtual ~QuerySystem() = default;
    // On the step's own thread, before run() and access(); `types` tells when a C++ type got another number, so that it looks them up again.
    void prepare(World& w, uint64_t types);
    // On any thread, beside systems that it doesn't clash with.
    virtual void run() {}
    // Who runs it instead, if its code isn't here.
    virtual Elsewhere* elsewhere() { return nullptr; }
    // On the step's own thread, after its whole group: does what its Commands wrote down.
    virtual void apply(World& w) { commands_.apply(w); }
    const SystemAccess& access() const { return access_; }

protected:
    virtual void take(World& w) = 0;
    SystemAccess access_;
    Commands commands_;

private:
    uint64_t types_ = ~uint64_t(0);
};

namespace detail {
template <class T> inline constexpr bool kIsQuery = false;
template <class... Ts> inline constexpr bool kIsQuery<Query<Ts...>> = true;

// The parameters of a function or of a lambda.
template <class F> struct Params : Params<decltype(&F::operator())> {};
template <class R, class... Ps> struct Params<R (*)(Ps...)> {
    // Queries by value, and Commands& at most once.
    static constexpr bool kTaken = ((kIsQuery<Ps> || std::is_same_v<Ps, Commands&>) && ...) && (int(std::is_same_v<Ps, Commands&>) + ... + 0) <= 1;
    template <class F> static std::shared_ptr<QuerySystem> system(const F& fn);
    template <class By, class F> static PlainCode plain(const F& fn);
};
template <class C, class R, class... Ps> struct Params<R (C::*)(Ps...)> : Params<R (*)(Ps...)> {};
template <class C, class R, class... Ps> struct Params<R (C::*)(Ps...) const> : Params<R (*)(Ps...)> {};
} // namespace detail

// The threads that help the step's own; they sleep while there is nothing to do.
class Threads {
public:
    explicit Threads(uint32_t beside);
    ~Threads();
    Threads(const Threads&) = delete;
    Threads& operator=(const Threads&) = delete;
    // Calls f(i) for each i below n on this thread and at most `helpers` others, and returns when all are done, throwing what the first of them threw. f may call it too.
    void run(uint32_t n, uint32_t helpers, const std::function<void(uint32_t)>& f);

private:
    struct Job;
    void help();
    Job* join();
    void work(Job& job);

    std::mutex m_;
    std::vector<Job*> jobs_;
    // Goes up when there is a job, and when a thread leaves one.
    std::atomic<uint32_t> called_{0}, left_{0};
    std::atomic<bool> stop_{false};
    std::vector<std::thread> threads_;
};

// Seconds of work that make up for waking one thread, on CI's x86-64 and arm64 machines (bench/ecs/parallel.cpp).
constexpr double kWorthWaking = 50e-6;

// How many threads a machine gives the systems of its steps: its cores, without the quarter, 1 to 4, that each of the two pools beside the steps may take.
uint32_t threads_for_systems(uint32_t cores = std::thread::hardware_concurrency());

} // namespace dv
