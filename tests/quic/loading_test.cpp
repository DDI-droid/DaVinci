#include <doctest/doctest.h>

#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "scratch_dir.hpp"
#include "slow_files.hpp"
#include "sync_rig.hpp"

// Sync's own reads of payload files: what a machine sends that is only on its disk.

namespace quic_test {
namespace {

constexpr int kOutlines = 12;
constexpr std::chrono::milliseconds kSlowRead{200};
constexpr double kLongStep = 100;

std::vector<Id> shapes(World& w, Id parent) {
    std::vector<Id> out;
    for (int i = 0; i < kOutlines; ++i) {
        const std::vector<std::byte> outline = bytes(5000 + size_t(i), 3);
        out.push_back(w.create(parent));
        w.set(out.back(), Shape{w.payloads().put(outline.data(), outline.size(), w.step_number())});
    }
    return out;
}

bool holds_all(World& w, const std::vector<Id>& shapes) {
    for (const Id id : shapes) {
        const Shape* s = w.alive(id) ? w.get<Shape>(id) : nullptr;
        if (!s || !w.payloads().get(s->outline)) return false;
    }
    return true;
}

// Steps both sides until the shapes are whole at the one that lacks them, timing the steps of the one with the slow files.
bool until_there(Forest& forest, Machine& slow, World& lacks, const std::vector<Id>& shapes, Longest& steps) {
    return wait_until(
        [&] {
            steps.of([&] { slow.world->step(); });
            if (&slow != &forest.main) forest.main.world->step();
            for (Machine* m : forest.machines)
                if (m != &slow) m->world->step();
            return holds_all(lacks, shapes);
        },
        4 * kJoinMs);
}

} // namespace

TEST_CASE("sync: a main node that starts again sends an iPad what is only in its files, and none of its steps waits for them") {
    ScratchDir dir;
    const std::string saved = dir.path + "/main";
    App x("n4-x", dir.path + "/x");
    Start again;
    std::vector<Id> made;
    {
        Machine first = main_with_types();
        dv::save::Saver saver(*first.world, saved, 9);
        again.listen = address_of(*first.stack);
        x.endpoint = again.listen + "#" + first.stack->key();
        x.open();
        Id machine;
        {
            Forest forest{first, {&x.m}};
            machine = join(forest, x.m);
        }
        x.close();
        // The app is closed, so nothing of this reaches it before the main node ends too.
        made = shapes(*first.world, machine);
        for (int i = 0; i < 5; ++i) first.world->step();
        saver.flush();
    }
    dv::save::Loaded loaded = dv::save::load(saved);
    REQUIRE(loaded.world);
    SlowFiles files(dv::save::payload_reader(saved), kSlowRead);
    loaded.world->payloads().backing = files.reader();
    again.world = std::move(loaded.world);
    Machine main = main_node("n4-main", std::move(again));
    x.open();
    REQUIRE_FALSE(holds_all(*x.m.world, made));
    Forest forest{main, {&x.m}};
    Longest steps;
    CHECK(until_there(forest, main, *x.m.world, made, steps));
    MESSAGE("longest step " << steps.ms << " ms, " << files.read().size() << " reads of " << kSlowRead.count() << " ms");
    CHECK(steps.ms < kLongStep);
    CHECK(files.by_the_steps == 0);
}

TEST_CASE("sync: an iPad's app that opens again sends what it made while the main node was away, and none of its steps waits for its files") {
    ScratchDir dir;
    Machine main = main_with_types();
    App x("n4-x", dir.path + "/x");
    x.endpoint = address_of(*main.stack) + "#" + main.stack->key();
    x.open();
    std::vector<Id> made;
    {
        Forest forest{main, {&x.m}};
        const Id machine = join(forest, x.m);
        // The app alone goes on, so nothing of this reaches the main node before it closes.
        made = shapes(*x.m.world, machine);
        for (int i = 0; i < 3; ++i) x.m.world->step();
        x.saver->flush();
    }
    x.close();
    REQUIRE_FALSE(holds_all(*main.world, made));
    SlowFiles files(dv::save::payload_reader(x.world_dir()), kSlowRead);
    x.files = files.reader();
    x.open();
    Forest forest{main, {&x.m}};
    Longest steps;
    CHECK(until_there(forest, x.m, *main.world, made, steps));
    MESSAGE("longest step " << steps.ms << " ms, " << files.read().size() << " reads of " << kSlowRead.count() << " ms");
    CHECK(steps.ms < kLongStep);
    CHECK(files.by_the_steps == 0);
    x.close();
}

} // namespace quic_test
