#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>

#include "scratch_dir.hpp"
#include "slow_files.hpp"
#include "sync_rig.hpp"
#include "wires_rig.hpp"

// What machines read from their payload files to send it, or for an event that names it.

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

// Files that hold these bytes and no others.
SlowFiles::Reader only(const Bytes& kept) {
    return [kept, named = dv::content_hash(kept.data(), kept.size())](dv::Hash128 h, Bytes& out) {
        if (h == named) out = kept;
        return h == named;
    };
}

// Steps both machines until the main node heard so many events, timing them all.
void hears(Rig& r, size_t events, Longest& steps) {
    CHECK(wait_until(
        [&] {
            steps.of([&] { r.forest.step(); });
            return r.main.said.size() == events;
        },
        kJoinMs));
}

void check_no_step_waited(SlowFiles& files, const Longest& steps) {
    MESSAGE("longest step " << steps.ms << " ms, " << files.read().size() << " reads of " << kSlowRead.count() << " ms");
    CHECK(steps.ms < kLongStep);
    CHECK(files.by_the_steps == 0);
    CHECK(files.read().size() == 1);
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

TEST_CASE("sync: outlines that are read go to an iPad in the step that names them, however many the board asked for before them") {
    constexpr int kFiles = 3000, kMostSteps = 20;
    // Long, since only a step that sends nothing waits for all of it.
    const int answer_ms = int(2000 * kSlowdown);
    Two two;
    World& w = two.w();
    std::unordered_map<dv::Hash128, Bytes, dv::Hash128Hash> kept;
    std::vector<dv::Hash128> outlines;
    for (int i = 0; i < kFiles; ++i) {
        Bytes outline = bytes(400, 3);
        std::memcpy(outline.data(), &i, sizeof(i));
        outlines.push_back(dv::content_hash(outline.data(), outline.size()));
        kept.emplace(outlines.back(), std::move(outline));
    }
    SlowFiles files(
        [&kept](dv::Hash128 h, Bytes& out) {
            const auto found = kept.find(h);
            if (found != kept.end()) out = found->second;
            return found != kept.end();
        },
        std::chrono::milliseconds(0));
    w.payloads().backing = files.reader();
    // The board asks for all of them itself, those the iPad gets first last.
    for (size_t i = outlines.size(); i--;) w.payloads().held(outlines[i], w.step_number());
    w.step();
    REQUIRE(wait_until([&] { return files.read().size() == outlines.size(); }, kJoinMs));

    std::vector<Id> made;
    for (const dv::Hash128 outline : outlines) {
        made.push_back(w.create(two.xe));
        w.set(made.back(), Shape{outline});
    }
    const auto some_there = [&] { return std::any_of(outlines.begin(), outlines.end(), [&](dv::Hash128 h) { return two.xw().payloads().has(h); }); };
    int steps = 0;
    while (steps < kMostSteps && !some_there()) {
        w.step();
        ++steps;
        wait_until(
            [&] {
                two.xw().step();
                return some_there();
            },
            answer_ms);
    }
    CHECK(steps == 1);
    CHECK(two.forest.until([&] { return holds_all(two.xw(), made); }));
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

TEST_CASE("wire: an event brings words that are only in its machine's files, before the event after it, and no step waits for them") {
    Rig r;
    const Id entity = r.wired<Said>(kMainMachine);
    const Bytes words = bytes(5000, 1);
    SlowFiles files(only(words), kSlowRead);
    r.pw().payloads().backing = files.reader();
    r.pw().emit(entity, Said{1, dv::content_hash(words.data(), words.size())});
    r.pw().emit(entity, Said{2, {}});
    Longest steps;
    hears(r, 2, steps);
    CHECK(r.main.said == std::vector<uint64_t>{1, 2});
    CHECK((r.main.words == std::vector<Bytes>{words, {}}));
    check_no_step_waited(files, steps);
}

TEST_CASE("wire: an event finds the words it names in the files of the machine it comes to, and no step waits for them") {
    Rig r;
    const Id entity = r.wired<Said>(kMainMachine);
    const Bytes words = bytes(5000, 1);
    const dv::Hash128 named = r.pw().payloads().put(words.data(), words.size());
    r.pw().emit(entity, Said{1, named});
    r.settled([&] { return r.main.said.size() == 1; });
    // Both have had them, so they don't cross again, and neither has them in memory any more.
    for (World* w : {&r.w(), &r.pw()}) {
        w->payloads().sweep(w->step_number(), 0);
        REQUIRE_FALSE(w->payloads().has(named));
    }
    SlowFiles files(only(words), kSlowRead);
    r.w().payloads().backing = files.reader();
    r.pw().emit(entity, Said{2, named});
    Longest steps;
    hears(r, 2, steps);
    CHECK((r.main.words == std::vector<Bytes>{words, words}));
    check_no_step_waited(files, steps);
}

} // namespace quic_test
