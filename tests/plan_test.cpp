#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <thread>

#include <unistd.h>
#include <xxhash.h>

#include "davinci/copy.hpp"
#include "davinci/framework.hpp"
#include "davinci/save.hpp"
#include "test_components.hpp"
#include "test_world.hpp"

using namespace dv;

namespace p {
struct A { uint64_t v; };
struct B { uint64_t v; };
struct C { uint64_t v; };
struct D { uint64_t v; };
// Few entities have one, so it stands in a pool.
struct Rare { uint64_t v; };
struct Said { uint64_t v; };
} // namespace p

DV_FIELDS(p::A, v)
DV_FIELDS(p::B, v)
DV_FIELDS(p::C, v)
DV_FIELDS(p::D, v)
DV_FIELDS(p::Rare, v)
DV_SPARSE(p::Rare)
DV_FIELDS(p::Said, v)
DV_LOCAL(p::Said)

namespace {

using Clock = std::chrono::steady_clock;

#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr int kPlans = 200, kRuns = 24;
#else
constexpr int kPlans = 1000, kRuns = 100;
#endif

std::unique_ptr<World> small_world() { return test_world(0, size_t(1) << 28); }

// Shares out everything there is, however short.
std::unique_ptr<World> world_on(uint32_t threads) {
    auto w = small_world();
    w->set_threads(threads, 0);
    return w;
}

void work_for(std::chrono::microseconds time) {
    for (const auto until = Clock::now() + time; Clock::now() < until;) {}
}

// Systems that wait here until as many have come, which they only do while they all run.
struct Meeting {
    std::atomic<int> here{0};
    bool wait(int all) {
        ++here;
        for (const auto until = Clock::now() + std::chrono::seconds(20); here < all; std::this_thread::yield())
            if (Clock::now() > until) return false;
        return true;
    }
};

// Whether two of them ran together, seen by those that come while one is there.
struct Overlap {
    std::atomic<int> now{0};
    std::atomic<bool> seen{false};
    void stay() {
        if (++now > 1) seen = true;
        work_for(std::chrono::microseconds(300));
        --now;
    }
};

// Work of some length, and whether any of it was done elsewhere than on the step's own thread.
struct Work {
    std::atomic<bool> elsewhere{false};
    const std::thread::id own = std::this_thread::get_id();
    void run(std::chrono::microseconds time) {
        work_for(time);
        if (std::this_thread::get_id() != own) elsewhere = true;
    }
};
constexpr auto kLong = std::chrono::microseconds(400);

// Of 200 steps, those where nothing ran elsewhere than on the step's own thread; now and then a busy machine makes a short system seem long.
int steps_without(World& w, std::atomic<bool>& elsewhere) {
    int stayed = 0;
    for (int i = 0; i < 200; ++i) {
        elsewhere = false;
        w.step();
        stayed += !elsewhere;
    }
    return stayed;
}

} // namespace

TEST_CASE("plan: systems that write different components run at the same time, also beside those that only read what others read") {
    auto w = world_on(3);
    w->create({}, t::Pos{1, 1}, t::Vel{2, 2}, t::Mass{3});
    Meeting m;
    std::atomic<int> met{0};
    w->system("pos", [&](Query<t::Pos, const t::Mass>) { met += m.wait(3); });
    w->system("vel", [&](Query<const t::Mass, t::Vel>) { met += m.wait(3); });
    w->system("mass", [&](Query<const t::Mass>) { met += m.wait(3); });
    w->step();
    CHECK(met == 3);
}

TEST_CASE("plan: two that clash never run together and keep the order they were added in") {
    auto w = world_on(4);
    const Id e = w->create({}, t::Pos{1, 0}, t::Vel{0, 0});
    Overlap o;
    const auto times = [&](float by) {
        return [&o, by](Query<t::Pos> q) {
            o.stay();
            q.each([&](Id, t::Pos& pos) { pos.x = pos.x * 10 + by; });
        };
    };
    w->system("one", times(1));
    w->system("two", times(2));
    w->system("reads", [&](Query<const t::Pos> q, Query<t::Vel> to) {
        o.stay();
        float x = 0;
        q.each([&](Id, const t::Pos& pos) { x = pos.x; });
        to.each([&](Id, t::Vel& v) { v.x = x; });
    });
    w->system("three", times(3));
    w->step();
    CHECK(w->get<t::Pos>(e)->x == 1123);
    CHECK(w->get<t::Vel>(e)->x == 112);
    CHECK_FALSE(o.seen);
}

TEST_CASE("plan: a system starts as soon as those it needs are done, while others still run") {
    auto w = world_on(2);
    w->create({}, t::Pos{}, t::Vel{}, t::Mass{});
    Meeting m;
    std::atomic<int> met{0}, done{0};
    w->system("long", [&](Query<t::Pos>) { met += m.wait(2); });
    w->system("short", [&](Query<t::Vel>) { ++done; });
    w->system("after short", [&](Query<const t::Vel, t::Mass>) { met += done == 1 && m.wait(2); });
    w->step();
    CHECK(met == 2);
}

TEST_CASE("plan: a system that takes the World runs alone, after those before it and before those that follow") {
    auto w = world_on(4);
    w->create({}, t::Pos{}, t::Vel{}, t::Mass{});
    std::atomic<int> running{0};
    std::vector<int> beside;
    std::atomic<int> done{0};
    const auto counted = [&] {
        ++running;
        work_for(std::chrono::microseconds(200));
        --running;
        ++done;
    };
    w->system("a", [&](Query<t::Pos>) { counted(); });
    w->system("b", [&](Query<t::Vel>) { counted(); });
    w->system("world", [&](World&) { beside = {running, done}; });
    w->system("c", [&](Query<t::Mass>) { counted(); });
    w->step();
    CHECK(beside == std::vector{0, 2});
    CHECK(done == 3);
}

TEST_CASE("plan: a system waits for the earlier ones that write what it reads or writes, or read what it writes") {
    const auto of = [](std::vector<TypeId> reads, std::vector<TypeId> writes, bool commands = false) { return SystemAccess{reads, writes, commands}; };
    const std::vector<SystemAccess> all{of({}, {1}), of({1}, {2}), of({}, {3}), of({3}, {4}), of({4}, {}, true), of({}, {5}), of({5}, {}, true), of({}, {2, 5})};
    std::vector<const SystemAccess*> systems;
    for (const SystemAccess& a : all) systems.push_back(&a);
    CHECK(needs_of(systems) == Needs{{}, {0}, {}, {2}, {3}, {}, {5}, {1, 5, 6}});
    CHECK(needs_of({}).empty());
}

TEST_CASE("commands: what a system creates, changes and deletes is done in its order before the next system that was added") {
    auto w = world_on(4);
    const Id old = w->create({}, t::Pos{1, 0}, t::Selected{4}), other = w->create({}, t::Pos{2, 0});
    Id made, bare;
    int heard = 0;
    w->on<t::Hit>([&](World&, Id id, const t::Hit& h) { heard += id == made && h.force == 7; });
    w->system("makes", [&](Query<const t::Pos> q, Commands& c) {
        q.each([&](Id id, const t::Pos& pos) {
            if (pos.x == 1) c.destroy(id);
            else c.remove<t::Pos>(id);
        });
        made = c.create(other, t::Pos{3, 0}, t::Vel{4, 0});
        bare = c.create();
        c.set(made, t::Pos{5, 0});
        c.set(made, t::Selected{6});
        c.set_parent(bare, made);
        c.send(made, t::Hit{7});
        CHECK(w->alive(old));
        CHECK_FALSE(w->alive(made));
    });
    std::vector<float> there;
    w->system("next", [&](Query<const t::Pos, const t::Vel, const t::Selected> q) {
        q.each([&](Id id, const t::Pos& pos, const t::Vel& v, const t::Selected& s) { there = {float(id == made), pos.x, v.x, float(s.by)}; });
    });
    w->step();
    CHECK(there == std::vector<float>{1, 5, 4, 6});
    CHECK_FALSE(w->alive(old));
    CHECK_FALSE(w->has<t::Pos>(other));
    CHECK(w->parent(made) == other);
    CHECK(w->parent(bare) == made);
    CHECK(heard == 1);
}

TEST_CASE("commands: what a system wrote down before it threw isn't done in its next run") {
    auto w = world_on(2);
    bool throws = true;
    w->system("makes", [&](Query<const t::Vel>, Commands& c) {
        c.create({}, t::Pos{});
        if (std::exchange(throws, false)) throw std::runtime_error("makes");
    });
    CHECK_THROWS_WITH_AS(w->step(), "makes", std::runtime_error);
    w->step();
    int made = 0;
    w->query<const t::Pos>().each([&](Id, const t::Pos&) { ++made; });
    CHECK(made == 1);
}

TEST_CASE("plan: a board has one thread until its machine gives more, and short systems stay on it") {
    auto w = small_world();
    w->create({}, t::Pos{}, t::Vel{}, t::Mass{});
    Work work;
    auto time = kLong;
    w->system("a", [&](Query<t::Pos>) { work.run(time); });
    w->system("b", [&](Query<t::Vel>) { work.run(time); });
    w->system("c", [&](Query<t::Mass>) { work.run(time); });
    for (int i = 0; i < 20; ++i) w->step();
    CHECK_FALSE(work.elsewhere);

    SUBCASE("what is worth waking another thread for is shared") {
        w->set_threads(4);
        for (int i = 0; i < 200 && !work.elsewhere; ++i) w->step();
        CHECK(work.elsewhere);
    }
    SUBCASE("what isn't stays") {
        w->set_threads(4);
        time = std::chrono::microseconds(0);
        w->step();
        CHECK(steps_without(*w, work.elsewhere) > 190);
    }
}

TEST_CASE("plan: long systems stay shared when another one comes or goes") {
    auto w = small_world();
    w->create({}, t::Pos{}, t::Vel{});
    w->set_threads(4);
    std::optional<Meeting> meeting;
    std::atomic<int> met{0};
    const auto work = [&] {
        work_for(kLong);
        if (meeting) met += meeting->wait(2);
    };
    w->system("a", [&](Query<t::Pos>) { work(); });
    w->system("b", [&](Query<t::Vel>) { work(); });
    w->step();
    // They meet only while both run, however late the other thread comes.
    for (int i = 1; i <= 20; ++i) {
        w->system("once", [](World&) {}, once());
        meeting.emplace();
        w->step();
        REQUIRE(met == 2 * i);
    }
}

TEST_CASE("plan: long systems that run now and then are shared, also beside short ones that run in every step") {
    auto w = small_world();
    w->create({}, t::Pos{}, t::Vel{}, t::Mass{}, t::Link{});
    w->set_threads(4);
    Work work;
    w->system("a", [](Query<t::Pos>) {});
    w->system("b", [](Query<t::Vel>) {});
    w->system("c", [&](Query<t::Mass>) { work.run(kLong); }, every(3.0 / 60));
    w->system("d", [&](Query<t::Link>) { work.run(kLong); }, every(3.0 / 60));
    for (int i = 0; i < 200; ++i) w->step();
    CHECK(work.elsewhere);
}

TEST_CASE("plan: the threads for systems leave the two pools beside the steps their quarter each") {
    CHECK(threads_for_systems(0) == 1);
    CHECK(threads_for_systems(2) == 1);
    CHECK(threads_for_systems(4) == 2);
    CHECK(threads_for_systems(8) == 4);
    CHECK(threads_for_systems(64) == 56);
}

TEST_CASE("plan: each change keeps the author of the system that made it, also of systems that ran together") {
    auto w = world_on(4);
    const Id e = w->create({}, t::Pos{}, t::Vel{}, t::Mass{});
    w->step();
    std::map<TypeId, std::vector<uint16_t>> by;
    w->system(World::Phase::Publish, "note", [&](World& wd) {
        by.clear();
        for (const Change& c : wd.step_changes()) by[c.type].push_back(c.author.agent);
    });
    const auto agent = [](uint16_t n) { return Author{kLocalDevice, n}; };
    w->system("before", [&](World& wd) { wd.write<t::Pos>(e)->y = 1; }, agent(9));
    w->system("one", [](Query<t::Pos> q) { q.each([](Id, t::Pos& pos) { pos.x += 1; }); }, agent(1));
    w->system("three", [](Query<t::Mass> q) { q.each([](Id, t::Mass& m) { m.kg += 1; }); }, agent(3));
    w->system("two", [](Query<t::Vel> q, Commands& c) {
        q.each([&](Id id, t::Vel& v) {
            v.x += 1;
            c.set(id, t::Selected{1});
        });
    }, agent(2));
    w->step();
    CHECK(by[w->type<t::Pos>()] == std::vector<uint16_t>{9, 1});
    CHECK(by[w->type<t::Vel>()] == std::vector<uint16_t>{2});
    CHECK(by[w->type<t::Selected>()] == std::vector<uint16_t>{2});
    CHECK(by[w->type<t::Mass>()] == std::vector<uint16_t>{3});
}

TEST_CASE("plan: how often, switched off, replaced and removed hold for systems that take queries") {
    auto w = world_on(2);
    w->create({}, t::Pos{}, t::Vel{});
    std::atomic<int> a{0}, b{0}, c{0};
    const auto counts = [](std::atomic<int>& n) { return [&n](Query<t::Vel>) { ++n; }; };
    w->system("once", counts(a), once());
    w->system("every third", counts(b), every(3.0 / 60));
    w->system("off", counts(c));
    w->enable_system("off", false);
    for (int i = 0; i < 6; ++i) w->step();
    CHECK(a == 1);
    CHECK_FALSE(w->has_system("once"));
    CHECK(b == 1);
    CHECK(c == 0);
    w->replace_system("off", [&](Query<t::Pos>) { c += 10; });
    w->enable_system("off", true);
    w->system_before("off", "swaps", [&](World& wd) { wd.replace_system("off", [&](Query<t::Pos> q) { q.each([&](Id, t::Pos&) { c += 100; }); }); });
    w->step();
    CHECK(c == 100);
    w->remove_system("swaps");
    w->remove_system("off");
    w->step();
    CHECK(c == 100);
}

TEST_CASE("plan: one of DaVinci's own that takes queries is stopped, gets new code in the library and starts again") {
    auto w = world_on(2);
    w->create({}, t::Pos{}, t::Vel{});
    int a = 0, b = 0;
    w->system("a", [&](Query<t::Pos>) { ++a; });
    w->system("b", [&](Query<t::Vel>) { ++b; });
    w->step();
    w->stop_system("a");
    w->step();
    CHECK(a == 1);
    CHECK(b == 2);
    w->system("a", [&](Query<const t::Pos>) { a += 10; });
    w->step();
    CHECK(a == 1);
    CHECK(w->system("a"));
    w->step();
    CHECK(a == 11);
    CHECK(b == 4);
}

TEST_CASE("plan: an entity made after the marks of one type were taken is marked too") {
    auto w = world_on(1);
    int heard = 0;
    for (int i = 0; i < 2; ++i) {
        w->create({}, t::Pos{}, t::Vel{});
        w->store().drain_changes_of(w->type<t::Pos>(), [&](Id, TypeId, const void*) { ++heard; });
    }
    CHECK(heard == 2);
}

namespace {

void waits(World& copy) {
    while (wait(copy)) {}
}

// Whether an asynchronous system can have code of this type.
template <class Code> constexpr bool kRunsBeside = requires(World& w, Code code) { w.system("beside", code, asynchronous); };

} // namespace

TEST_CASE("plan: an asynchronous system takes no part in a step, and those before and after it run at the same time") {
    auto w = world_on(2);
    w->create({}, t::Pos{}, t::Vel{});
    Meeting m;
    std::atomic<int> met{0};
    w->system("first", waits, asynchronous);
    w->system("a", [&](Query<t::Pos>) { met += m.wait(2); });
    w->system("between", waits, asynchronous);
    w->system("b", [&](Query<t::Vel>) { met += m.wait(2); });
    w->step();
    CHECK(met == 2);
}

TEST_CASE("plan: new code for an asynchronous system runs beside the steps too") {
    auto w = world_on(2);
    w->system("beside", waits, asynchronous);
    w->step();
    std::atomic<bool> ran{false}, in_step{false};
    w->replace_system("beside", [&, own = std::this_thread::get_id()](World& copy) {
        in_step = std::this_thread::get_id() == own;
        ran = true;
        waits(copy);
    });
    for (const auto until = Clock::now() + std::chrono::seconds(20); !ran && Clock::now() < until; std::this_thread::yield()) w->step();
    CHECK(ran);
    CHECK_FALSE(in_step);
}

TEST_CASE("plan: an asynchronous system has a copy of the World and no queries, so code that takes some doesn't compile for it") {
    CHECK(kRunsBeside<void (*)(World&)>);
    CHECK_FALSE(kRunsBeside<void (*)(Query<t::Pos>)>);
    CHECK_FALSE(kRunsBeside<SystemCode>);
}

TEST_CASE("plan: a query leaves out what without() names, for that run, also a component nobody has met yet") {
    auto w = world_on(2);
    w->create({}, t::Pos{});
    w->create({}, t::Pos{}, t::Vel{});
    std::vector<int> found;
    w->system("a", [&](Query<const t::Pos> q) {
        int n = 0;
        q.each([&](Id, const t::Pos&) { ++n; });
        q.without<t::Vel>();
        q.each([&](Id, const t::Pos&) { n += 10; });
        q.without<t::Big>();
        q.each([&](Id, const t::Pos&) { n += 100; });
        found.push_back(n);
    });
    w->system("b", [](Query<t::Vel>) {});
    w->step();
    w->step();
    CHECK(found == std::vector{112, 112});
}

TEST_CASE("plan: a component that only without() names is known after the first run, so no later one looks for it again") {
    auto w = world_on(2);
    w->create({}, t::Pos{});
    w->system("a", [](Query<const t::Pos> q) { q.without<t::Big>(); });
    w->step();
    CHECK(w->store().find_type(describe<t::Big>().name) != kNoType);
}

TEST_CASE("plan: a system whose component this world can't bind yet finds it once it can") {
    auto w = small_world();
    w->follow_registry(true);
    w->store().wire_mapped = true;
    w->on_error = [](const std::string&) {};
    int found = 0;
    w->system("a", [&](Query<const t::Hit> q) { q.each([&](Id, const t::Hit& h) { found += int(h.force); }); });
    w->step();
    w->store().map_wire(w->store().register_type(describe<t::Hit>()), 40);
    w->rebind_types();
    w->create({}, t::Hit{3});
    w->step();
    CHECK(found == 3);
}

TEST_CASE("plan: what a system throws reaches the step once the others of its group have ended") {
    auto w = world_on(3);
    w->create({}, t::Pos{}, t::Vel{}, t::Mass{});
    std::atomic<int> ended{0};
    w->system("a", [&](Query<t::Pos>) { throw std::runtime_error("a"); });
    w->system("b", [&](Query<t::Vel>) { work_for(std::chrono::milliseconds(2)), ++ended; });
    w->system("c", [&](Query<t::Mass>) { work_for(std::chrono::milliseconds(2)), ++ended; });
    CHECK_THROWS_WITH_AS(w->step(), "a", std::runtime_error);
    CHECK(ended == 2);
    w->remove_system("a");
    w->step();
    CHECK(ended == 4);
}

namespace {

// Two worlds with the same 20,000 entities in several tables.
struct Split {
    std::unique_ptr<World> w;
    explicit Split(uint32_t threads) : w(world_on(threads)) {
        for (int i = 0; i < 20'000; ++i) {
            const Id e = w->create({}, t::Pos{float(i), 0}, t::Vel{1, 0});
            if (i % 3 == 0) w->set(e, t::Mass{double(i)});
            if (i % 7 == 0) w->add<t::Frozen>(e);
        }
        w->step();
    }
};

struct Written {
    std::vector<std::tuple<uint64_t, TypeId, float>> changes;
    std::vector<std::tuple<Op, TypeId, uint64_t, uint64_t>> ops;
    bool operator==(const Written&) const = default;
};

Written step_of(World& w) {
    Written out;
    w.system(World::Phase::Publish, "written", [&](World& wd) {
        for (const Change& c : wd.step_changes())
            if (const t::Pos* pos = wd.get<t::Pos>(c.id)) out.changes.push_back({c.id.v, c.type, pos->x});
        for (const LoggedOp& o : wd.step_ops()) out.ops.push_back({o.op.op, o.op.type, o.op.id.v, o.op.other.v});
    }, once());
    w.step();
    return out;
}

} // namespace

TEST_CASE("par_each: visits what each() visits, on several threads, with the same marks") {
    Split one(1), four(4);
    std::mutex m;
    std::set<std::thread::id> on;
    const auto moves = [&](auto loop) {
        return [&, loop](Query<t::Pos, const t::Vel> q) {
            q.without<t::Frozen>();
            loop(q, [&](Id id, t::Pos& pos, const t::Vel& v) {
                pos.x += v.x + float(id.counter() % 3);
                if (id.counter() % 100 == 0) {
                    std::lock_guard<std::mutex> g(m);
                    on.insert(std::this_thread::get_id());
                }
            });
        };
    };
    one.w->system("moves", moves([](auto& q, auto f) { q.each(f); }));
    four.w->system("moves", moves([](auto& q, auto f) { q.par_each(f); }));
    for (int i = 0; i < 20; ++i) CHECK(step_of(*one.w) == step_of(*four.w));
    CHECK(on.size() > 1);
}

TEST_CASE("par_each: in a system that takes the World, and with little to do on the step's own thread") {
    Split four(4);
    double sum = 0;
    four.w->system("moves", [&](World& w) {
        w.query<t::Pos>().par_each([](Id, t::Pos& pos) { pos.y = pos.x * 2; });
        w.query<const t::Pos>().each([&](Id, const t::Pos& pos) { sum += pos.y; });
    });
    four.w->step();
    CHECK(sum == 20'000.0 * 19'999.0);

    auto w = small_world();
    w->set_threads(4);
    for (int i = 0; i < 100; ++i) w->create({}, t::Pos{1, 0});
    std::atomic<bool> elsewhere{false};
    w->system("short", [&, own = std::this_thread::get_id()](Query<t::Pos> q) {
        q.par_each([&](Id, t::Pos& pos) {
            pos.x += 1;
            if (std::this_thread::get_id() != own) elsewhere = true;
        });
    });
    CHECK(steps_without(*w, elsewhere) > 190);
}

TEST_CASE("par_each: what the parts create and delete comes in the order of the rows, with the ids each() gives") {
    const auto makes = [](auto loop) {
        return [loop](Query<const t::Pos> q, Commands& c) {
            loop(q, [&c](Id id, const t::Pos& pos) {
                const int n = int(pos.x) % 50;
                if (n == 1) c.destroy(id);
                if (n == 2) c.set(id, t::Selected{uint32_t(pos.x)});
                if (n == 3) c.set(c.create(id, t::Pos{pos.x + 25, 0}), t::Link{id, {}});
                if (n == 4) c.remove<t::Pos>(id);
            });
        };
    };
    Split one(1), several(5);
    one.w->system("makes", makes([](auto& q, auto f) { q.each(f); }));
    several.w->system("makes", makes([](auto& q, auto f) { q.par_each(f); }));
    for (int i = 0; i < 5; ++i) CHECK(step_of(*one.w) == step_of(*several.w));
    CHECK(one.w->create() == several.w->create());
}

TEST_CASE("par_each: one inside another writes down what each() would, in the same order") {
    auto w = world_on(2);
    const Id rows[] = {w->create({}, t::Pos{0, 0}), w->create({}, t::Pos{1, 0})};
    for (int i = 0; i < 2; ++i) w->create({}, t::Vel{});
    // The second row waits for the first, so only the order in which the parts are put together is tested.
    std::atomic<int> turn{0};
    w->system("nests", [&](Query<const t::Pos> outer, Query<const t::Vel> inner, Commands& c) {
        outer.par_each([&](Id id, const t::Pos& pos) {
            while (turn != int(pos.x)) std::this_thread::yield();
            c.set(id, t::Mass{1});
            inner.par_each([&](Id, const t::Vel&) { c.set(id, t::Mass{2}); });
            c.set(id, t::Mass{3});
            ++turn;
        });
    });
    w->step();
    for (const Id id : rows) CHECK(w->get<t::Mass>(id)->kg == 3);
}

// Random plans of random systems: the same end and the same record on every run, however many threads.
namespace {

template <class T> constexpr int kNumber = 0;
template <> constexpr int kNumber<p::B> = 1;
template <> constexpr int kNumber<p::C> = 2;
template <> constexpr int kNumber<p::D> = 3;
template <> constexpr int kNumber<p::Rare> = 4;

// Who reads and writes which component right now.
struct Watch {
    std::atomic<int> reading[5]{}, writing[5]{};
    std::atomic<int> clashes{0};
};

class Use {
public:
    Use(Watch& w, std::vector<int> reads, std::vector<int> writes) : w_(w), reads_(std::move(reads)), writes_(std::move(writes)) {
        for (int t : reads_)
            if (++w_.reading[t], w_.writing[t]) ++w_.clashes;
        for (int t : writes_)
            if (w_.writing[t]++ || w_.reading[t]) ++w_.clashes;
    }
    ~Use() {
        for (int t : reads_) --w_.reading[t];
        for (int t : writes_) --w_.writing[t];
    }

private:
    Watch& w_;
    std::vector<int> reads_, writes_;
};

// The order of two of these shows in the result.
uint64_t mixed(uint64_t a, uint64_t b) { return (a ^ b) * 0x9E3779B97F4A7C15ull + (a >> 7); }

struct Planned {
    int kind, writes, reads;
    uint64_t number;
    Author author;
    HowOften how_often;
};
constexpr int kKinds = 8;

template <class W, class R> SystemCode system_of(const Planned& s, Watch& watch) {
    const uint64_t k = s.number;
    const std::vector<int> r{kNumber<R>}, wr{kNumber<W>};
    const auto change = [k](Id, W& w, const R& r) { w.v = mixed(w.v, r.v + k); };
    switch (s.kind) {
    case 0: return [=, &watch](Query<W, const R> q) { Use use(watch, r, wr); q.each(change); };
    case 1: return [=, &watch](Query<const R, W> q) { Use use(watch, r, wr); q.par_each([&](Id id, const R& from, W& to) { change(id, to, from); }); };
    case 2:
        return [=, &watch](Query<const R> from, Query<W> to) {
            Use use(watch, r, wr);
            uint64_t all = k;
            from.each([&](Id, const R& one) { all = mixed(all, one.v); });
            to.par_each([&](Id, W& w) { w.v = mixed(w.v, all); });
        };
    case 3:
        return [=, &watch](Query<W, const R> q) {
            Use use(watch, r, wr);
            q.each_tracked([&](Id id, Mut<W> w, const R& from) {
                if ((from.v + k) % 3 == 0) change(id, *w, from);
            });
        };
    case 4:
        return [=, &watch](Query<p::Rare, const R> q) {
            Use use(watch, r, {kNumber<p::Rare>});
            q.par_each([&](Id, p::Rare& rare, const R& from) { rare.v = mixed(rare.v, from.v + k); });
        };
    case 5:
        return [=, &watch](Query<W, const p::Rare> q) {
            Use use(watch, {kNumber<p::Rare>}, wr);
            q.each([&](Id, W& w, const p::Rare& from) { w.v = mixed(w.v, from.v + k); });
        };
    case 6:
        return [=, &watch](Query<W, const R> q, Commands& c) {
            Use use(watch, r, wr);
            q.par_each([&](Id id, W& w, const R& from) {
                change(id, w, from);
                const uint64_t pick = w.v % 97;
                if (pick < 4) c.create(pick < 2 ? id : Id{}, W{w.v}, R{from.v});
                else if (pick < 8) c.destroy(id);
                else if (pick < 12) c.set(id, p::Rare{w.v});
                else if (pick < 14) c.remove<R>(id);
                else if (pick < 16) c.remove<p::Rare>(id);
                else if (pick < 18) c.set_parent(id, c.create());
                else if (pick < 24) c.send(id, p::Said{w.v});
            });
        };
    default:
        return [=, &watch](World& w) {
            Use use(watch, {}, {0, 1, 2, 3, 4});
            w.query<W, const R>().par_each(change);
            w.query<const W>().each([&](Id id, const W& one) {
                if ((one.v + k) % 61 == 0) w.destroy(id);
                if ((one.v + k) % 61 == 1) w.create(id, R{one.v}, p::Rare{k});
            });
        };
    }
}

SystemCode code_of(const Planned& s, Watch& watch) {
    using namespace p;
    using Make = SystemCode (*)(const Planned&, Watch&);
    static constexpr Make kMake[4][4] = {{nullptr, &system_of<A, B>, &system_of<A, C>, &system_of<A, D>},
                                         {&system_of<B, A>, nullptr, &system_of<B, C>, &system_of<B, D>},
                                         {&system_of<C, A>, &system_of<C, B>, nullptr, &system_of<C, D>},
                                         {&system_of<D, A>, &system_of<D, B>, &system_of<D, C>, nullptr}};
    return kMake[s.writes][s.reads](s, watch);
}

using Plan = std::vector<Planned>;

// Every third plan has systems of several agents.
Plan random_plan(uint32_t seed) {
    std::mt19937 random(seed);
    Plan plan(2 + random() % 11);
    for (Planned& s : plan) {
        s.kind = int(random() % kKinds);
        s.writes = int(random() % 4);
        s.reads = int((s.writes + 1 + random() % 3) % 4);
        s.number = random();
        if (seed % 3 == 0) s.author.agent = uint16_t(random() % 3);
        if (random() % 8 == 0) s.how_often = random() % 2 ? once() : every(2.0 / 60);
    }
    return plan;
}

void fill(World& w, uint32_t seed) {
    std::mt19937_64 random(seed);
    for (int i = 0; i < 200; ++i) {
        const Id e = w.create({}, p::A{random()}, p::B{random()});
        const uint64_t more = random();
        if (more & 1) w.set(e, p::C{random()});
        if (more & 2) w.set(e, p::D{random()});
        if (more & 4) w.remove<p::A>(e);
        if (more % 5 == 0) w.set(e, p::Rare{random()});
    }
}

struct Digest {
    XXH3_state_t* state = XXH3_createState();
    Digest() { XXH3_64bits_reset(state); }
    ~Digest() { XXH3_freeState(state); }
    Digest(const Digest&) = delete;
    void add(const void* at, size_t n) { XXH3_64bits_update(state, at, n); }
    template <class... Ts> void values(const Ts&... v) { (add(&v, sizeof(v)), ...); }
    uint64_t value() const { return XXH3_64bits_digest(state); }
};

// Every row, value, pool and parent, in the store's own order.
uint64_t bits_of(const World& w) {
    const Store& s = w.store();
    Digest d;
    for (size_t i = 0; i < s.tables.n; ++i) {
        const Table& t = s.tables[i];
        d.add(t.types, t.ntypes * sizeof(TypeId));
        d.add(t.ids, t.rows * sizeof(Id));
        for (uint32_t c = 0; c < t.ntypes; ++c) d.add(t.cols[c].data, size_t(t.rows) * t.cols[c].elem);
        for (uint32_t r = 0; r < t.rows; ++r) d.values(s.parent(t.ids[r]));
    }
    for (size_t i = 0; i < s.pools.n; ++i) {
        d.add(s.pools[i].owner, s.pools[i].count * sizeof(Id));
        d.add(s.pools[i].data, size_t(s.pools[i].count) * s.pools[i].elem);
    }
    d.values(s.next_counter(0));
    return d.value();
}

struct End {
    uint64_t world = 0, record = 0;
    bool operator==(const End&) const = default;
};

enum class Order { Planned, OneByOne };

void add_all(World& w, const Plan& plan, Watch& watch, Order order) {
    for (size_t i = 0; i < plan.size(); ++i) {
        w.system("s" + std::to_string(i), code_of(plan[i], watch), plan[i].how_often, plan[i].author);
        // Nothing runs beside one that takes the World, so with these each of the others runs alone.
        if (order == Order::OneByOne) w.system("alone" + std::to_string(i), [](World&) {}, plan[i].author);
    }
}

End run(const Plan& plan, uint32_t seed, uint32_t threads, Order order, int& clashes) {
    auto w = world_on(threads);
    fill(*w, seed);
    Watch watch;
    Digest record;
    w->keep_step_events();
    w->system(World::Phase::Publish, "record", [&](World& wd) {
        for (const Change& c : wd.step_changes()) record.values(c.id, c.type, c.author.device, c.author.agent);
        for (const LoggedOp& o : wd.step_ops()) record.values(o.op.op, o.op.type, o.op.id, o.op.other, o.author.device, o.author.agent);
        wd.step_events([&](const RaisedEvent& e) { record.values(e.type, e.id, e.step), record.add(e.bytes.data(), e.bytes.size()); });
    });
    add_all(*w, plan, watch, order);
    for (int i = 0; i < 4; ++i) w->step();
    clashes += watch.clashes;
    return {bits_of(*w), record.value()};
}

struct TempDir {
    std::string path;
    TempDir() {
        char name[] = "/tmp/dvplan-XXXXXX";
        path = mkdtemp(name);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
    std::map<std::string, std::string> files() const {
        std::map<std::string, std::string> out;
        for (const auto& f : std::filesystem::recursive_directory_iterator(path)) {
            if (!f.is_regular_file()) continue;
            std::ifstream in(f.path(), std::ios::binary);
            out[f.path().filename()] = {std::istreambuf_iterator<char>(in), {}};
        }
        return out;
    }
};

} // namespace

TEST_CASE("plan: random plans end in the same world with the same record on every run, on 1 to 8 threads, as if one system had run after another") {
    // The pass over slots used before is about the slots.
    const int runs = test_slots() == Slots::Recycled ? kRuns / 10 : kRuns;
    int clashes = 0;
    std::vector<uint32_t> different;
    for (uint32_t seed = 0; seed < uint32_t(kPlans); ++seed) {
        const Plan plan = random_plan(seed);
        const End alone = run(plan, seed, 1, Order::OneByOne, clashes), planned = run(plan, seed, 1, Order::Planned, clashes);
        bool same = alone.world == planned.world && (seed % 3 == 0 || alone == planned);
        for (int i = 0; i < runs; ++i) same &= run(plan, seed, 1 + uint32_t(i) % 8, Order::Planned, clashes) == planned;
        if (!same) different.push_back(seed);
    }
    CHECK(different.empty());
    CHECK(clashes == 0);
}

TEST_CASE("plan: random plans save the same bytes on one thread and on several") {
    for (uint32_t seed = 0; seed < 30; ++seed) {
        std::map<std::string, std::string> saved[2];
        for (const uint32_t threads : {1u, 4u}) {
            TempDir dir;
            auto w = world_on(threads);
            fill(*w, seed);
            {
                save::Saver saver(*w, dir.path, 7);
                Watch watch;
                add_all(*w, random_plan(seed), watch, Order::Planned);
                for (int i = 0; i < 10; ++i) w->step();
                saver.flush();
            }
            saved[threads > 1] = dir.files();
        }
        REQUIRE(!saved[0].empty());
        CHECK(saved[0] == saved[1]);
    }
}
