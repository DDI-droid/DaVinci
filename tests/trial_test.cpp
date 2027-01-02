// Trying something in a private copy of the ECS: what is in it, what stays untouched, and keeping it or throwing it away.
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "../core/src/store_fields.hpp"
#include "davinci/copy.hpp"
#include "davinci/framework.hpp"
#include "davinci/kept.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/trial.hpp"
#include "davinci/lib/world_placement.hpp"
#include "davinci/payloads.hpp"
#include "test_components.hpp"
#include "test_world.hpp"

using namespace dv;

namespace tried {
struct Wire {
    Id from, to;
    float width = 1;
};
struct Shot {
    Hash128 picture;
};
// Known to a trial only, until one is kept.
struct Mark {
    int32_t n = 0;
};
} // namespace tried
DV_FIELDS(tried::Wire, from, to, width)
DV_FIELDS(tried::Shot, picture)
DV_FIELDS(tried::Mark, n)
DV_SPARSE(tried::Mark)

namespace {

using namespace tried;
using t::Frozen;
using t::Mass;
using t::Pos;
using t::Selected;
using t::Vel;
using trial::Changed;
using Clock = std::chrono::steady_clock;

constexpr size_t kReserve = size_t(4) << 30;
constexpr auto kPatience = std::chrono::seconds(20);

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitized = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kSanitized = true;
#else
constexpr bool kSanitized = false;
#endif
#else
constexpr bool kSanitized = false;
#endif

double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// Two boxes on a board, the first with two children, of which one has a child of its own.
struct Board {
    std::unique_ptr<World> world = test_world(0, kReserve);
    board::Library library{*world};
    Id root = library.open();
    Id box = world->create(root, Placement{}, Pos{1, 2}, Vel{3, 4});
    Id left = world->create(box, Placement{}, Pos{5, 6}, Selected{7});
    Id right = world->create(box, Placement{}, Mass{8}, Frozen{});
    Id leaf = world->create(left, Placement{}, Pos{9, 10});
    Id other = world->create(root, Placement{}, Pos{11, 12});
    Id wire = world->create(root, Wire{left, other, 2});

    Board() { world->step(); }
    World* operator->() { return world.get(); }
    World& operator*() { return *world; }
};

std::vector<Id> kids_of(const World& w, Id id) {
    std::vector<Id> out;
    for (const Id kid : w.kids(id)) out.push_back(kid);
    return out;
}

std::vector<Id> all_of(const World& w) {
    std::vector<Id> out;
    const Store& s = w.store();
    for (size_t k = 1; k < s.tables.n; ++k) out.insert(out.end(), s.tables[k].ids, s.tables[k].ids + s.tables[k].rows);
    std::sort(out.begin(), out.end());
    return out;
}

// The first of these entities that isn't the same in both, with the same children in the same order; empty when all are.
std::string difference(const World& a, const World& b, const std::vector<Id>& ids) {
    for (const Id id : ids) {
        const std::string name = std::to_string(id.counter());
        if (!b.alive(id)) return name + " is missing";
        if (kids_of(a, id) != kids_of(b, id)) return name + " has other children";
        for (TypeId t = 0; t < a.store().type_count(); ++t) {
            const TypeInfo& type = a.store().type(t);
            const void *x = a.store().get(id, t), *y = b.store().get(id, b.store().find_type(type.name.view(), type.layout_hash));
            if (!x != !y || (x && !same_value(type, x, y))) return name + " has another " + type.name.p;
        }
    }
    return {};
}

// Everything in a world as it is now, to see later that nothing was written.
struct Before {
    std::unique_ptr<World> world = World::create(0, kReserve);
    explicit Before(const World& w) {
        for (const Id id : all_of(w)) world->create_with_id(id);
        for (TypeId t = 0; t < w.store().type_count(); ++t) {
            const TypeId here = world->component(desc_of(w.store(), t));
            for (const Id id : all_of(w))
                if (const void* v = w.store().get(id, t)) world->set_raw(id, here, v);
        }
        for (const Id id : all_of(w))
            for (const Id kid : w.kids(id)) world->set_parent(kid, id);
    }
    bool still(const World& w) const {
        const std::vector<Id> ids = all_of(*world);
        return ids == all_of(w) && difference(*world, w, ids).empty() && difference(w, *world, ids).empty();
    }
};

Id now(const trial::Result& r, Id in_trial) {
    for (const auto& [was, is] : r.made)
        if (was == in_trial) return is;
    return {};
}

bool names(const trial::Result& r, const Changed& c) { return std::find(r.changed.begin(), r.changed.end(), c) != r.changed.end(); }

} // namespace

TEST_CASE("trial: a fork of the board has every value, parent and order") {
    Board b;
    b->set_parent(b.leaf, b.box);
    b->step();
    trial::Trial trial = trial::fork(*b);
    CHECK(all_of(trial.world()) == all_of(*b));
    CHECK(difference(*b, trial.world(), all_of(*b)) == "");
    CHECK(kids_of(trial.world(), b.box) == std::vector<Id>{b.left, b.right, b.leaf});
}

TEST_CASE("trial: a fork of one entity has all that is under it, and nothing else") {
    Board b;
    trial::Trial trial = trial::fork(*b, b.box);
    std::vector<Id> branch{b.box, b.left, b.right, b.leaf};
    std::sort(branch.begin(), branch.end());
    CHECK(all_of(trial.world()) == branch);
    CHECK(difference(*b, trial.world(), branch) == "");
    CHECK(!trial.world().parent(b.box));
    CHECK_THROWS_AS(trial::fork(*b, Id(0, 999999)), std::invalid_argument);
}

TEST_CASE("trial: what it changes and steps stays in it") {
    Board b;
    const Before before(*b);
    const uint64_t step = b->step_number();
    {
        trial::Trial trial = trial::fork(*b);
        World& w = trial.world();
        w.set(b.box, Pos{100, 200});
        w.destroy(b.other);
        w.create(b.box, Pos{1, 1}, Mark{3});
        w.system("test.moves", [](World& w) { w.query<Pos>().each([](Id, Pos& p) { p.x += 1; }); });
        for (int i = 0; i < 3; ++i) w.step();
        CHECK(w.get<Pos>(b.box)->x == 103);
        CHECK(!b->has_system("test.moves"));
    }
    CHECK(before.still(*b));
    CHECK(b->step_number() == step);
    b->step();
    CHECK(before.still(*b));
    CHECK(b->step_changes().empty());
    CHECK(b->step_ops().empty());
}

TEST_CASE("trial: no system runs until it is started by name, and a step lasts as long as the board's") {
    Board b;
    b->set(b.root, StepRate{50});
    b->set(b.other, life::Lifetime{b->step_number() + 2});
    trial::Trial trial = trial::fork(*b);
    World& w = trial.world();
    double lasted = 0;
    w.system("test.time", [&](World& w) { lasted = w.store().step_seconds; });
    w.set(b.box, Placement{{10, 0, 0}});
    for (int i = 0; i < 5; ++i) w.step();
    CHECK(lasted == doctest::Approx(0.02));
    CHECK(w.alive(b.other));
    CHECK(w.get<WorldPlacement>(b.leaf)->pos.x == 0);

    REQUIRE(w.system("dv.lifetime"));
    REQUIRE(w.system("dv.derive"));
    w.step();
    CHECK(!w.alive(b.other));
    CHECK(w.get<WorldPlacement>(b.leaf)->pos.x == 10);
    CHECK(b->alive(b.other));
    CHECK(b->get<WorldPlacement>(b.leaf)->pos.x == 0);
}

TEST_CASE("trial: keeping it writes all of it, with new ids in every field") {
    Board b;
    trial::Trial trial = trial::fork(*b);
    World& w = trial.world();
    const Id group = w.create(b.root, Placement{}, Mass{1});
    const Id inner = w.create(group, Placement{}, Wire{b.left, group, 5});
    const Id gone = w.create(group);
    w.set(b.wire, Wire{inner, gone, 2});
    w.destroy(gone);
    w.set_parent(b.box, inner);
    w.set(b.left, Mark{4});
    w.set(b.left, Pos{50, 6});
    w.remove<Selected>(b.left);
    w.destroy(b.leaf);

    const trial::Result kept = trial.keep(*b);
    REQUIRE(kept);
    CHECK(kept.changed.empty());
    CHECK(kept.made.size() == 2);
    const Id group_now = now(kept, group), inner_now = now(kept, inner);
    REQUIRE(b->alive(group_now));
    REQUIRE(b->alive(inner_now));
    CHECK(group_now != group);
    CHECK(b->parent(group_now) == b.root);
    CHECK(b->parent(inner_now) == group_now);
    CHECK(b->parent(b.box) == inner_now);
    CHECK(b->get<Mass>(group_now)->kg == 1);
    CHECK(b->get<Wire>(inner_now)->from == b.left);
    CHECK(b->get<Wire>(inner_now)->to == group_now);
    CHECK(b->get<Wire>(b.wire)->from == inner_now);
    CHECK(!b->get<Wire>(b.wire)->to);
    CHECK(b->get<Mark>(b.left)->n == 4);
    CHECK(b->get<Pos>(b.left)->x == 50);
    CHECK(!b->has<Selected>(b.left));
    CHECK(!b->alive(b.leaf));
    CHECK_THROWS_AS(trial.keep(*b), std::logic_error);
    // The board gives what came its place among its siblings and on the board.
    b->step();
    CHECK(b->has<WorldPlacement>(inner_now));
    CHECK(order::key_of(*b->get<Placement>(group_now)) != 0);
}

TEST_CASE("trial: two entities that change places are kept") {
    Board b;
    trial::Trial trial = trial::fork(*b, b.box);
    World& w = trial.world();
    w.set_parent(b.leaf, b.box);
    w.set_parent(b.left, b.leaf);
    REQUIRE(trial.keep(*b));
    CHECK(b->parent(b.leaf) == b.box);
    CHECK(b->parent(b.left) == b.leaf);
    CHECK(b->parent(b.box) == b.root);
}

TEST_CASE("trial: a field that somebody changed meanwhile stays, and the result names it") {
    Board b;
    trial::Trial trial = trial::fork(*b);
    trial.world().set(b.box, Pos{100, 2});
    trial.world().set(b.other, Pos{0, 0});
    trial.world().create(b.root, Mass{1});
    b->set(b.box, Pos{7, 2});
    const Before before(*b);
    const trial::Result kept = trial.keep(*b);
    CHECK(!kept);
    CHECK(kept.changed == std::vector<Changed>{{b.box, "t::Pos", "x"}});
    CHECK(kept.made.empty());
    CHECK(before.still(*b));
}

TEST_CASE("trial: another field of the same component that somebody changed is kept beside it") {
    Board b;
    trial::Trial trial = trial::fork(*b);
    trial.world().set(b.box, Pos{100, 2});
    b->set(b.box, Pos{1, 20});
    REQUIRE(trial.keep(*b));
    CHECK(b->get<Pos>(b.box)->x == 100);
    CHECK(b->get<Pos>(b.box)->y == 20);
}

TEST_CASE("trial: a component that somebody took or gave meanwhile is named") {
    Board b;
    trial::Trial trial = trial::fork(*b);
    trial.world().set(b.box, Pos{100, 2});
    trial.world().set(b.other, Mass{1});
    b->remove<Pos>(b.box);
    b->set(b.other, Mass{2});
    const trial::Result kept = trial.keep(*b);
    CHECK(!kept);
    CHECK(kept.changed.size() == 2);
    CHECK(names(kept, {b.box, "t::Pos", ""}));
    CHECK(names(kept, {b.other, "t::Mass", ""}));
}

TEST_CASE("trial: what somebody deleted or moved meanwhile is named") {
    Board b;
    trial::Trial trial = trial::fork(*b);
    World& w = trial.world();
    w.set(b.leaf, Pos{1, 1});
    w.create(b.other, Mass{1});
    w.set_parent(b.right, b.left);
    b->destroy(b.leaf);
    b->destroy(b.other);
    b->set_parent(b.right, b.root);
    const Before before(*b);
    const trial::Result kept = trial.keep(*b);
    CHECK(!kept);
    CHECK(kept.changed.size() == 3);
    CHECK(names(kept, {b.leaf, "", ""}));
    CHECK(names(kept, {b.other, "", ""}));
    CHECK(names(kept, {b.right, "", "parent"}));
    CHECK(before.still(*b));
}

TEST_CASE("trial: what it deleted stays if somebody changed it meanwhile or put something under it") {
    Board b;
    trial::Trial trial = trial::fork(*b);
    trial.world().destroy(b.left);
    trial.world().destroy(b.other);
    b->set(b.leaf, Pos{9, 99});
    const Id guest = b->create(b.other);
    const trial::Result kept = trial.keep(*b);
    CHECK(!kept);
    CHECK(kept.changed.size() == 2);
    // It stood under what the trial deleted.
    CHECK(names(kept, {b.leaf, "t::Pos", "y"}));
    CHECK(names(kept, {guest, "", "parent"}));
    CHECK(b->alive(b.left));
    CHECK(b->alive(b.other));

    trial::Trial again = trial::fork(*b);
    again.world().destroy(b.left);
    // Somebody else did the same.
    b->destroy(b.leaf);
    b->destroy(b.left);
    CHECK(again.keep(*b));
    CHECK(!b->alive(b.left));
}

TEST_CASE("trial: it can't put an entity under one that somebody put under it meanwhile") {
    Board b;
    trial::Trial trial = trial::fork(*b);
    trial.world().set_parent(b.box, b.other);
    b->set_parent(b.other, b.box);
    const trial::Result kept = trial.keep(*b);
    CHECK(!kept);
    CHECK(names(kept, {b.other, "", "parent"}));
}

TEST_CASE("trial: payloads stay on the board, and what it made comes along when it is kept") {
    Board b;
    const std::string there = "a picture on the board", fresh = "a picture from the trial", dropped = "a picture thrown away";
    const Hash128 had = b->payloads().put(there.data(), there.size());
    b->set(b.box, Shot{had});
    trial::Trial trial = trial::fork(*b);
    World& w = trial.world();
    CHECK(!w.payloads().get(had));
    const PayloadBytes* read = w.payloads().fetch(w.get<Shot>(b.box)->picture);
    REQUIRE(read);
    CHECK(std::string(reinterpret_cast<const char*>(read->data()), read->size()) == there);
    const Hash128 made = w.payloads().put(fresh.data(), fresh.size());
    w.set(b.box, Shot{made});
    CHECK(!b->payloads().get(made));
    REQUIRE(trial.keep(*b));
    CHECK(b->get<Shot>(b.box)->picture == made);
    CHECK(b->payloads().get(made));

    trial::Trial thrown = trial::fork(*b);
    const Hash128 lost = thrown.world().payloads().put(dropped.data(), dropped.size());
    CHECK(!b->payloads().get(lost));
}

TEST_CASE("trial: a trial of a trial") {
    Board b;
    trial::Trial first = trial::fork(*b);
    const Id made = first.world().create(b.box, Pos{1, 1});
    trial::Trial second = trial::fork(first.world());
    const Id deeper = second.world().create(made, Wire{made, b.box, 1});
    CHECK(deeper != made);
    const trial::Result kept = second.keep(first.world());
    REQUIRE(kept);
    const trial::Result all = first.keep(*b);
    REQUIRE(all);
    const Id last = now(all, now(kept, deeper));
    REQUIRE(b->alive(last));
    CHECK(b->parent(last) == now(all, made));
    CHECK(b->get<Wire>(last)->from == now(all, made));
}

TEST_CASE("trial: an asynchronous system keeps one on its copy and hands it in") {
    Board b;
    struct Seen {
        std::atomic<bool> forked{false}, changed{false}, done{false};
        bool first = false, second = false;
        std::string difference;
        std::vector<Changed> named;
    };
    const auto seen = std::make_shared<Seen>();
    b->system(
        "test.tries",
        [seen, &b](World& w) {
            pull(w);
            trial::Trial late = trial::fork(w, b.box);
            late.world().set(b.box, Pos{-1, 2});
            seen->difference = difference(w, late.world(), {b.left, b.right, b.leaf});
            seen->forked = true;
            while (!seen->changed && wait(w, 0.001)) {}
            pull(w);
            const trial::Result refused = late.keep(w);
            seen->first = bool(refused);
            seen->named = refused.changed;

            trial::Trial trial = trial::fork(w, b.box);
            const Id made = trial.world().create(b.box, Mark{6});
            trial.world().set(b.left, Wire{made, b.other, 3});
            seen->second = bool(trial.keep(w));
            push(w);
            seen->done = true;
        },
        asynchronous);
    const auto until = [&](const std::atomic<bool>& flag) {
        for (const auto late = Clock::now() + kPatience; !flag; b->step())
            if (Clock::now() > late) return false;
        return true;
    };
    REQUIRE(until(seen->forked));
    b->set(b.box, Pos{70, 2});
    b->step();
    seen->changed = true;
    REQUIRE(until(seen->done));
    CHECK(seen->difference == "");
    CHECK(!seen->first);
    CHECK(seen->named == std::vector<Changed>{{b.box, "t::Pos", "x"}});
    CHECK(seen->second);
    for (const auto late = Clock::now() + kPatience; !b->has<Wire>(b.left) && Clock::now() < late;) b->step();
    REQUIRE(b->has<Wire>(b.left));
    const Id made = b->get<Wire>(b.left)->from;
    REQUIRE(b->has<Mark>(made));
    CHECK(b->get<Mark>(made)->n == 6);
    CHECK(b->parent(made) == b.box);
    CHECK(b->get<Pos>(b.box)->x == 70);
}

TEST_CASE("trial: a text is set only if it still says what it said") {
    Board b;
    const Id text = text::create(*b, "one", Hash128{}, {}, {}, b.root);
    CHECK(text::set_if_unchanged(*b, text, "one", "two"));
    CHECK(text::get_text(*b, text) == "two");
    CHECK(!text::set_if_unchanged(*b, text, "one", "three"));
    CHECK(text::get_text(*b, text) == "two");
    CHECK(!text::set_if_unchanged(*b, b.box, "", "three"));
}

namespace {

// "VmRSS", the memory in use, or "VmSize", the address space taken.
size_t process_bytes(const std::string& what) {
    std::ifstream status("/proc/self/status");
    for (std::string line; std::getline(status, line);)
        if (line.starts_with(what + ":")) return size_t(std::stoull(line.substr(what.size() + 1))) * 1024;
    return 0;
}

void draw(Board& b, size_t strokes) {
    std::vector<ink::Sample> samples(16);
    for (size_t i = 0; i < strokes; ++i) {
        for (size_t k = 0; k < samples.size(); ++k) samples[k] = {float(k) * 3, float((i + k * k) % 17), 0.5f, float(k) * 8};
        Placement at;
        at.pos = {double(i % 300) * 40, double(i / 300) * 40, 0};
        ink::create(*b, samples, {}, {}, at, b.root);
    }
    b->step();
}

} // namespace

TEST_CASE("trial: the memory of a hundred trials comes back") {
    Board b;
    draw(b, 2000);
    const auto one = [&] {
        trial::Trial trial = trial::fork(*b);
        trial.world().create(b.box, Pos{1, 1});
        trial.world().step();
    };
    for (int i = 0; i < 10; ++i) one();
    const size_t memory = process_bytes("VmRSS"), address = process_bytes("VmSize");
    REQUIRE(memory > 0);
    for (int i = 0; i < 100; ++i) one();
    // Less than one trial's address, and than a tenth of what the hundred took.
    CHECK(process_bytes("VmSize") < address + kReserve);
    if (!kSanitized) CHECK(process_bytes("VmRSS") < memory + 10 * b->store().arena->used());
}

TEST_CASE("trial: time and memory of a fork") {
    for (const size_t strokes : kSanitized ? std::vector<size_t>{1000} : std::vector<size_t>{1000, 100000}) {
        Board b;
        draw(b, strokes);
        const size_t before = process_bytes("VmRSS");
        auto began = Clock::now();
        trial::Trial trial = trial::fork(*b);
        const double fork_ms = ms_since(began);
        const size_t after = process_bytes("VmRSS");
        CHECK(all_of(trial.world()).size() == all_of(*b).size());

        began = Clock::now();
        const trial::Trial branch = trial::fork(*b, b.box);
        const double branch_ms = ms_since(began);
        began = Clock::now();
        trial.world().step();
        const double step_ms = ms_since(began);
        trial.world().set(b.box, Pos{100, 2});
        began = Clock::now();
        CHECK(trial.keep(*b));
        const double keep_ms = ms_since(began);
        std::printf("trial of %zu strokes: fork %.2f ms, %.1f MB (the board's ECS has %.1f MB); fork of 4 entities %.2f ms; step %.3f ms; keep one change %.2f ms\n", strokes, fork_ms,
                    double(after > before ? after - before : 0) / 1e6, double(held_bytes(b->store())) / 1e6, branch_ms, step_ms, keep_ms);
    }
}
