// Each machine's tree and the main node's copy of it, on real stacks: both ways, conflicts, drops, absences, relaunches, the hash check, payloads, live values and speed.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/net/sources.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/description.hpp"
#include "davinci/render/shader.hpp"
#include "davinci/save.hpp"
#include "davinci/session.hpp"
#include "davinci/sync.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

dv::render::Shader quad_shader() {
    using namespace dv::render;
    Shader s;
    s.entries = {{"quad_vertex", Stage::Vertex, {1, 1, 1}, {5, 1}}, {"quad_fragment", Stage::Fragment, {1, 1, 1}, {5, 2}},
                 {"cull", Stage::Compute, {64, 1, 1}, {5, 3}}};
    s.params = {{"view", ParamKind::Uniform, 0, 0, 0}, {"element", ParamKind::Storage, 0, 1, 1}, {"image", ParamKind::Texture, 0, 2, 0}};
    s.spirv = {1, 2};
    s.compilers = "slang 2026.23.1; spirv-cross vulkan-sdk-1.4.363.0";
    return s;
}

dv::render::Resource world_resource(std::string name, dv::render::Kind kind, dv::render::Source source) {
    dv::render::Resource r;
    r.name = std::move(name);
    r.kind = kind;
    r.origin = dv::render::Origin::World;
    r.world.source = source;
    return r;
}

// One element drawn as a quad with the given shader.
dv::render::Description element_quad(dv::Hash128 shader) {
    using namespace dv::render;
    Description d;
    d.resources.push_back(world_resource("target", Kind::Texture, Source::Target));
    d.resources.push_back(world_resource("view", Kind::Buffer, Source::View));
    d.resources.push_back(world_resource("element", Kind::Buffer, Source::Element));
    Pipeline p;
    p.shader = shader;
    p.vertex = "quad_vertex";
    p.fragment = "quad_fragment";
    p.topology = Topology::TriangleStrip;
    d.pipelines.push_back(p);
    Command draw;
    draw.pipeline = 0;
    draw.binds = {{"view", 1}, {"element", 2}};
    draw.count[0] = Count::of(4);
    Pass pass;
    pass.name = "draw";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {draw};
    d.passes.push_back(pass);
    return d;
}

TEST_CASE("sync: each machine's tree and the main node's copy of it stay the same both ways; no machine holds another's tree or the main node's own") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    register_types(w);
    // The main node's element comes first, then the board library's root.
    dv::board::Library library(w);
    const Id root = library.open();
    REQUIRE(w.alive(kMainMachine));
    CHECK(kMainMachine == Id(0, 1));
    CHECK(root.counter() > kMainMachine.counter());
    Machine x = joining("n4-x", dv::MachineKind::IPad, main);
    Machine y = joining("n4-y", dv::MachineKind::IPad, main);
    Machine n = joining("n4-n", dv::MachineKind::Node, main);
    Forest forest{main, {&x, &y, &n}};
    const Id xe = join(forest, x);
    const Id ye = join(forest, y);
    const Id ne = join(forest, n);

    // What sync takes in is in place before the step's systems run: a system sees it in the step it arrived.
    Id watched;
    uint64_t seen_by_system = 0, seen_in_publish = 0;
    w.system("n4.watch", [&](World& world) {
        if (!seen_by_system && watched && note_of(world, watched) == 10) seen_by_system = world.step_number();
    });
    w.system(World::Phase::Publish, "n4.published", [&](World& world) {
        for (const dv::Change& c : world.step_changes())
            if (!seen_in_publish && c.id == watched && c.type == world.type<Note>()) seen_in_publish = world.step_number();
    });

    // A machine's change reaches the main node's copy; the main node's change to that tree reaches the machine.
    const Id a = make(*x.world, xe, 1);
    REQUIRE(forest.until([&] { return note_of(w, a) == 1; }));
    CHECK(w.parent(a) == xe);
    watched = a;
    x.world->set(a, Note{10});
    REQUIRE(forest.until([&] { return seen_in_publish != 0; }));
    CHECK(seen_by_system == seen_in_publish);
    w.set(a, Note{11});
    REQUIRE(forest.until([&] { return note_of(*x.world, a) == 11; }));
    const Id b = make(w, xe, 20);
    REQUIRE(forest.until([&] { return note_of(*x.world, b) == 20; }));
    CHECK(x.world->parent(b) == xe);

    // Deletes go both ways.
    REQUIRE(w.destroy(b));
    REQUIRE(forest.until([&] { return !x.world->alive(b); }));
    REQUIRE(x.world->destroy(a));
    REQUIRE(forest.until([&] { return !w.alive(a); }));

    // A node's tree goes the same way; each machine holds its own tree only.
    const Id c = make(*n.world, ne, 30);
    const Id d = make(w, ye, 40);
    const Id mine = make(w, kMainMachine, 50);
    const Id loose = make(w, root, 60);
    REQUIRE(forest.until([&] { return note_of(w, c) == 30 && note_of(*y.world, d) == 40; }));
    forest.run(30);
    CHECK(w.parent(c) == ne);
    CHECK(!x.world->alive(c));
    CHECK(!x.world->alive(d));
    CHECK(!y.world->alive(c));
    CHECK(!n.world->alive(d));
    for (Machine* m : forest.machines) {
        CHECK(!m->world->alive(mine));
        CHECK(!m->world->alive(loose));
        CHECK(!m->world->alive(root));
        CHECK(outside(*m->world, m->network->machine()) == 0);
    }

    // The main node may put its own system in sync's place.
    CHECK(w.has_system("dv.sync"));
    int replaced = 0;
    w.replace_system("dv.sync", [&](World&) { ++replaced; });
    const Id late = make(*x.world, xe, 70);
    REQUIRE(forest.until([&] { return replaced >= 60; }));
    CHECK(!w.alive(late));
}

TEST_CASE("sync: the main node wins ties: a machine's change to a value made before it had the main node's change to it is not taken, and the machine takes the main node's, whichever reaches the other side first") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id a = make(w, t.xe, 1), b = make(w, t.xe, 2);
    REQUIRE(t.forest.until([&] { return note_of(xw, a) == 1 && note_of(xw, b) == 2; }));

    // The machine's steps go seldom, so the main node's change reaches it first; it shows its own until the main node refused it.
    xw.set(t.xe, dv::SyncRate{0.01f});
    xw.set(a, Note{10});
    w.set(a, Note{20});
    t.forest.run(30);
    CHECK(note_of(xw, a) == 10);
    CHECK(note_of(w, a) == 20);
    xw.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return note_of(xw, a) == 20; }));

    // The main node's steps go seldom, so the machine's change reaches it first, and is not taken.
    w.set(t.xe, dv::SyncRate{0.01f});
    t.forest.run(5);
    w.set(b, Note{30});
    xw.set(b, Note{40});
    t.forest.run(30);
    CHECK(note_of(w, b) == 30);
    CHECK(note_of(xw, b) == 40);
    w.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return note_of(xw, b) == 30; }));
    t.forest.run(30);
    CHECK(note_of(w, a) == 20);
    CHECK(note_of(xw, a) == 20);
    CHECK(note_of(w, b) == 30);
    CHECK(note_of(xw, b) == 30);

    // Without a tie changes apply in the order they arrive: each side's change made once it had the other's is taken.
    xw.set(a, Note{50});
    REQUIRE(t.forest.until([&] { return note_of(w, a) == 50; }));
    w.set(a, Note{60});
    REQUIRE(t.forest.until([&] { return note_of(xw, a) == 60; }));
    t.forest.run(20);
    CHECK(note_of(w, a) == 60);
    CHECK(note_of(xw, a) == 60);
    // A refused step counts as handled: nothing waits to go again.
    REQUIRE(t.forest.until([&] { return t.x.sync->outbox() == 0; }));

    // A new change of the machine's own, made once it had the main node's, clears the main node's value it kept and is taken.
    xw.set(t.xe, dv::SyncRate{0.01f});
    t.forest.run(5);
    xw.set(b, Note{70});
    w.set(b, Note{80});
    const uint64_t main_wrote = w.step_number();
    REQUIRE(t.forest.until([&] { return t.x.sync->main_step() >= main_wrote; }));
    CHECK(note_of(xw, b) == 70);
    xw.set(b, Note{90});
    t.forest.run(5);
    xw.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return note_of(w, b) == 90; }));
    t.forest.run(30);
    CHECK(note_of(w, b) == 90);
    CHECK(note_of(xw, b) == 90);
}

TEST_CASE("sync: a machine's change that overlaps no main-node change is taken while the main node changes other things in the same tree, in the same step; the machine's own earlier changes never count") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id a = make(w, t.xe, 1), b = make(w, t.xe, 2), c = make(w, t.xe, 3), d = make(w, t.xe, 4), box = make(w, t.xe, 5);
    const std::vector<std::byte> outline = bytes(500, 3);
    REQUIRE(t.forest.until([&] { return note_of(xw, a) == 1 && note_of(xw, b) == 2 && note_of(xw, c) == 3 && note_of(xw, d) == 4 && note_of(xw, box) == 5; }));

    // The main node changes b every step, so each machine step it reads arrives in a step the main node changes the tree.
    int32_t busy = 100;
    w.system("n4.busy", [&](World& world) { world.set(b, Note{++busy}); });
    // The machine's steps go seldom; meanwhile the main node changes other parts of the same elements.
    xw.set(t.xe, dv::SyncRate{0.01f});
    xw.set(a, Note{10});
    REQUIRE(xw.set_parent(c, b));
    REQUIRE(xw.set_parent(d, box));
    t.forest.run(1);
    xw.set(d, Note{40});
    t.forest.run(1);
    REQUIRE(xw.destroy(d));
    REQUIRE(xw.destroy(box));
    t.forest.run(1);
    REQUIRE(w.set_parent(a, b));
    w.set(a, Shape{w.payloads().put(outline.data(), outline.size(), w.step_number())});
    w.set(c, Note{30});
    t.forest.run(30);
    xw.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return note_of(w, a) == 10 && !w.alive(box); }));
    w.remove_system("n4.busy");
    t.forest.run(30);
    // The machine's value of a and its move of c stand beside the main node's move of a, its shape and its value of c.
    for (World* side : {&w, &xw}) {
        CHECK(note_of(*side, a) == 10);
        CHECK(side->parent(a) == b);
        REQUIRE(side->get<Shape>(a));
        CHECK(side->parent(c) == b);
        CHECK(note_of(*side, c) == 30);
    }
    // Its delete of the box it moved d into and changed d in is taken: its own changes never count against it.
    for (World* side : {&w, &xw}) {
        CHECK(!side->alive(box));
        CHECK(!side->alive(d));
    }
}

TEST_CASE("sync: a machine's change carries the last main-node step its tree held whole when it was made, though deleting what waits for a payload lets later ones in") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id shaped = make(w, t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(xw, shaped) == 1; }));
    std::vector<dv::sync::Judged> judged;
    t.main.sync->on_judged = [&](const dv::sync::Judged& j) { judged.push_back(j); };

    // The main node names bytes the machine never gets, so its tree holds the main node's steps whole only up to the one before.
    const std::vector<std::byte> never = bytes(900, 6);
    w.set(shaped, Shape{dv::content_hash(never.data(), never.size())});
    REQUIRE(t.forest.until([&] { return t.x.sync->held() == 1; }));
    t.forest.run(5);
    const uint64_t made_with = t.x.sync->made_with();
    REQUIRE(made_with < t.x.sync->main_step());

    // Its delete ends that wait, and still goes with the step it was made with; the outline it never had doesn't keep the entity.
    REQUIRE(xw.destroy(shaped));
    REQUIRE(t.forest.until([&] { return std::any_of(judged.begin(), judged.end(), [&](const dv::sync::Judged& j) { return j.id == shaped; }); }));
    for (const dv::sync::Judged& j : judged) {
        if (j.id != shaped) continue;
        CHECK(j.kind == dv::sync::Msg::Destroy);
        CHECK(j.applied == made_with);
        CHECK(j.why == dv::sync::Judged::Why::Taken);
    }
}

TEST_CASE("sync: a machine's delete is taken although the main node changed, moved or gave components to what it deletes after the machine's step, and the machine never shows it again") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id shelf = make(w, t.xe, 1), box = make(w, t.xe, 2), inner = make(w, box, 3), leaf = make(w, inner, 4), out = make(w, box, 5);
    REQUIRE(t.forest.until([&] { return note_of(xw, leaf) == 4 && note_of(xw, out) == 5; }));
    xw.set(t.xe, dv::SyncRate{0.01f});
    const std::vector<Id> deleted{leaf, inner, out, box};
    for (Id id : deleted) REQUIRE(xw.destroy(id));
    t.forest.run(1);
    w.set(box, Note{20});
    w.set(inner, dv::Placement{});
    w.remove<Note>(leaf);
    REQUIRE(w.set_parent(leaf, box));
    REQUIRE(w.set_parent(out, shelf));
    REQUIRE(w.set_parent(box, shelf));
    bool shown = false;
    const auto gone = [&] {
        for (Id id : deleted) shown = shown || xw.alive(id);
        return std::none_of(deleted.begin(), deleted.end(), [&](Id id) { return w.alive(id); });
    };
    const auto steps = [&](int n) {
        for (; n > 0; --n) {
            t.forest.run(1);
            gone();
        }
    };
    steps(30);
    CHECK_FALSE(gone());
    xw.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until(gone));
    steps(60);
    CHECK_FALSE(shown);
    CHECK(gone());
    CHECK(t.x.sync->hidden() == 0);
    CHECK(xw.kids(shelf).size() == 0);
}

TEST_CASE("sync: a machine's delete is refused when the main node made something under the entity after the machine's step, and the machine gets the entity back whole, with what the main node changed in it") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id box = make(w, t.xe, 1);
    const Id inner = make(w, box, 2);
    const Id leaf = make(w, inner, 3), side_leaf = make(w, inner, 4);
    REQUIRE(t.forest.until([&] { return note_of(xw, leaf) == 3 && note_of(xw, side_leaf) == 4; }));
    xw.set(t.xe, dv::SyncRate{0.01f});
    for (Id id : {leaf, side_leaf, inner, box}) REQUIRE(xw.destroy(id));
    t.forest.run(1);
    w.set(leaf, Note{30});
    const Id fresh = make(w, inner, 5);
    t.forest.run(30);
    CHECK(!xw.alive(box));
    xw.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return xw.alive(box) && xw.alive(inner) && xw.alive(leaf) && xw.alive(side_leaf) && xw.alive(fresh); }));
    t.forest.run(30);
    for (World* side : {&w, &xw}) {
        CHECK(side->parent(box) == t.xe);
        CHECK(side->parent(inner) == box);
        CHECK(side->parent(leaf) == inner);
        CHECK(side->parent(side_leaf) == inner);
        CHECK(side->parent(fresh) == inner);
        CHECK(note_of(*side, leaf) == 30);
        CHECK(note_of(*side, side_leaf) == 4);
    }
}

TEST_CASE("sync: while a machine's delete of an element waits to go, what the main node puts under it is hidden with it, and comes back with it once the delete is refused") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id box = make(w, t.xe, 1), kept = make(w, box, 2), other = make(w, t.xe, 3);
    REQUIRE(t.forest.until([&] { return note_of(xw, kept) == 2 && note_of(xw, other) == 3; }));
    std::vector<dv::sync::Judged> judged;
    t.main.sync->on_judged = [&](const dv::sync::Judged& j) { judged.push_back(j); };
    xw.set(t.xe, dv::SyncRate{0.01f});
    REQUIRE(xw.destroy(kept));
    REQUIRE(xw.destroy(box));
    t.forest.run(1);

    // The main node puts an element under the box the machine deleted: the machine shows neither, and leaves nothing without a parent.
    Id put;
    SUBCASE("one it moves there") {
        REQUIRE(w.set_parent(other, box));
        put = other;
    }
    SUBCASE("one it makes there") { put = make(w, box, 4); }
    const uint64_t at = w.step_number();
    REQUIRE(t.forest.until([&] { return t.x.sync->main_step() >= at; }));
    t.forest.run(5);
    CHECK(!xw.alive(box));
    CHECK(!xw.alive(kept));
    CHECK(!xw.alive(put));

    // The delete goes, is refused over what the main node put there, and the box comes back whole with it.
    xw.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return xw.alive(box) && xw.alive(kept) && xw.alive(put); }));
    t.forest.run(30);
    CHECK(std::any_of(judged.begin(), judged.end(), [&](const dv::sync::Judged& j) {
        return j.id == box && j.kind == dv::sync::Msg::Destroy && j.why == dv::sync::Judged::Why::Tie;
    }));
    for (World* side : {&w, &xw}) {
        CHECK(side->parent(box) == t.xe);
        CHECK(side->parent(kept) == box);
        CHECK(side->parent(put) == box);
    }
    CHECK(note_of(xw, put) == note_of(w, put));
}

TEST_CASE("sync: a machine's change to an element its tree then hides goes to the main node as made, never as a delete") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id box = make(w, t.xe, 1), holder = make(w, t.xe, 2), inner = make(w, holder, 3);
    REQUIRE(t.forest.until([&] { return note_of(xw, inner) == 3; }));
    std::vector<dv::sync::Judged> judged;
    t.main.sync->on_judged = [&](const dv::sync::Judged& j) { judged.push_back(j); };
    xw.set(t.xe, dv::SyncRate{0.01f});
    REQUIRE(xw.destroy(box));
    t.forest.run(1);

    // The main node moves the holder into the box; in the step the machine takes that, its code changed what the holder holds.
    REQUIRE(w.set_parent(holder, box));
    const uint64_t at = w.step_number();
    w.step();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    xw.set(inner, Note{30});
    REQUIRE(t.forest.until([&] { return t.x.sync->main_step() >= at; }));
    CHECK(!xw.alive(holder));
    CHECK(!xw.alive(inner));

    xw.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return xw.alive(box) && xw.alive(holder) && xw.alive(inner); }));
    t.forest.run(30);
    for (const dv::sync::Judged& j : judged)
        if (j.id == holder || j.id == inner) CHECK(j.kind != dv::sync::Msg::Destroy);
    CHECK(std::any_of(judged.begin(), judged.end(), [&](const dv::sync::Judged& j) {
        return j.id == inner && j.kind == dv::sync::Msg::Set && j.why == dv::sync::Judged::Why::Taken;
    }));
    for (World* side : {&w, &xw}) {
        CHECK(side->parent(holder) == box);
        CHECK(side->parent(inner) == holder);
        CHECK(note_of(*side, inner) == 30);
    }
}

TEST_CASE("sync: what a machine hides under its pending delete goes once the main node takes that delete") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    const Id box = make(w, t.xe, 1), inside = make(w, box, 2);
    REQUIRE(t.forest.until([&] { return note_of(xw, inside) == 2; }));
    std::vector<dv::sync::Judged> judged;
    t.main.sync->on_judged = [&](const dv::sync::Judged& j) { judged.push_back(j); };
    auto judged_as = [&](Id id, dv::sync::Judged::Why why) {
        return std::any_of(judged.begin(), judged.end(), [&](const dv::sync::Judged& j) { return j.id == id && j.kind == dv::sync::Msg::Destroy && j.why == why; });
    };

    // The machine deletes what is in the box as the main node makes something in that, so the main node refuses that delete and answers with it.
    const Id fresh = make(w, inside, 3);
    w.step();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(xw.destroy(inside));
    xw.step();
    REQUIRE(wait_until([&] {
        w.step();
        return judged_as(inside, dv::sync::Judged::Why::Tie);
    }, kJoinMs));
    w.step();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // Before the machine takes the answer it deletes the box, having had the main node's step: the answer's entity is hidden with the box.
    REQUIRE(xw.destroy(box));
    xw.step();
    CHECK(!xw.alive(inside));
    // The main node takes that delete; what was hidden goes with it.
    REQUIRE(t.forest.until([&] { return judged_as(box, dv::sync::Judged::Why::Taken); }));
    REQUIRE(t.forest.until([&] { return t.x.sync->hidden() == 0; }));
    t.forest.run(10);
    for (World* side : {&w, &xw})
        for (Id id : {box, inside, fresh}) CHECK(!side->alive(id));
}

TEST_CASE("sync: an answer to a refused change is part of the main node's step, so a machine that starts again as it goes out gets it by catching up") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Start x_start;
    x_start.sync.session_file = session;
    Two t({}, std::move(x_start));
    World& w = t.w();
    const Id box = make(w, t.xe, 1), inside = make(w, box, 2);
    REQUIRE(t.forest.until([&] { return note_of(t.xw(), inside) == 2; }));
    std::vector<dv::sync::Judged> judged;
    t.main.sync->on_judged = [&](const dv::sync::Judged& j) { judged.push_back(j); };

    // The main node makes something in the box as the machine deletes the box, so it refuses the delete.
    w.set(inside, Note{20});
    const Id fresh = make(w, inside, 3);
    w.step();
    REQUIRE(t.xw().destroy(inside));
    REQUIRE(t.xw().destroy(box));
    t.xw().step();
    // What the machine's network wrote as it joined may still be on its way, and is then judged first.
    const auto delete_judged = [&] {
        return std::find_if(judged.begin(), judged.end(), [&](const dv::sync::Judged& j) { return j.kind == dv::sync::Msg::Destroy && j.id == box; });
    };
    // It sends its answer; the machine starts again on its world before it takes that.
    REQUIRE(wait_until([&] {
        w.step();
        return delete_judged() != judged.end();
    }, kJoinMs));
    for (int i = 0; i < 5; ++i) {
        w.step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(delete_judged()->why == dv::sync::Judged::Why::Tie);
    t.forest.machines.clear();
    Start again;
    again.sync.session_file = session;
    again.world = t.x.leave();
    t.x = joining("n4-x", dv::MachineKind::IPad, t.main, std::move(again));
    t.forest.machines.push_back(&t.x);
    REQUIRE(t.forest.until([&] { return t.x.sync->joined(); }));
    REQUIRE(t.forest.until([&] { return t.xw().alive(box) && t.xw().alive(inside) && t.xw().alive(fresh); }));
    t.forest.run(10);
    for (World* side : {&w, &t.xw()}) {
        CHECK(side->parent(box) == t.xe);
        CHECK(side->parent(inside) == box);
        CHECK(note_of(*side, inside) == 20);
    }
}

TEST_CASE("sync: the main node wins ties over a machine's live values too: values the machine sent live before it had the main node's change do not show there") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    const Id ball = w.create(t.xe);
    w.set(ball, dv::Placement{});
    dv::live_sync(w, ball, 60);
    REQUIRE(t.forest.until([&] { return xw.get<dv::LiveSync>(ball) != nullptr; }));
    // The main node's steps go seldom, so the machine drags without its change.
    w.set(t.xe, dv::SyncRate{0.01f});
    t.forest.run(5);
    dv::Placement mine;
    mine.pos = {-5, 0, 0};
    w.set(ball, mine);
    double main_saw = -5;
    for (int i = 1; i <= 60; ++i) {
        dv::Placement p;
        p.pos = {double(i), 0, 0};
        xw.set(ball, p);
        t.forest.run(1);
        if (w.get<dv::Placement>(ball)->pos.x != -5) main_saw = w.get<dv::Placement>(ball)->pos.x;
    }
    t.forest.run(30);
    CHECK(main_saw == -5);
    CHECK(w.get<dv::Placement>(ball)->pos.x == -5);
    w.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return xw.get<dv::Placement>(ball)->pos.x == -5; }));
    t.forest.run(30);
    CHECK(w.get<dv::Placement>(ball)->pos.x == -5);
    CHECK(xw.get<dv::Placement>(ball)->pos.x == -5);
}

TEST_CASE("sync: ties survive the main node's restart from its save: a machine's change made before it had the main node's saved change is refused after the restart") {
    ScratchDir dir;
    const Tune short_idle = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    std::string address;
    Machine x;
    Id xe, a, b;
    {
        Start main_start;
        main_start.sync.timing.summary_every = 1000000;
        Machine main = main_with_types(std::move(main_start));
        World& w = *main.world;
        dv::save::Saver saver(w, dir.path, 9);
        address = address_of(*main.stack);
        Start x_start;
        x_start.tune = short_idle;
        x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
        Forest forest{main, {&x}};
        xe = join(forest, x);
        a = make(w, xe, 1);
        b = make(w, xe, 2);
        REQUIRE(forest.until([&] { return note_of(*x.world, a) == 1 && note_of(*x.world, b) == 2; }));
        // The machine's steps go seldom; it changes a and b before it has the main node's change to a.
        x.world->set(xe, dv::SyncRate{0.01f});
        x.world->set(a, Note{10});
        x.world->set(b, Note{20});
        forest.run(2);
        w.set(a, Note{30});
        forest.run(10);
        saver.flush();
        forest.run(10);
        CHECK(note_of(w, a) == 30);
        CHECK(note_of(w, b) == 2);
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    restart.sync.timing.summary_every = 1000000;
    Machine main = main_node("n4-main", std::move(restart));
    World& w = *main.world;
    Forest forest{main, {&x}};
    REQUIRE(forest.until([&] { return main.sync->joined(xe) && x.sync->joined() && x.sync->run() == main.sync->run(); }, 4 * kJoinMs));
    x.world->remove<dv::SyncRate>(xe);
    REQUIRE(forest.until([&] { return note_of(w, b) == 20 && note_of(*x.world, a) == 30; }));
    forest.run(30);
    CHECK(note_of(w, a) == 30);
    CHECK(note_of(*x.world, a) == 30);
    CHECK(note_of(w, b) == 20);
    CHECK(note_of(*x.world, b) == 20);
}

TEST_CASE("sync: steps a machine merges while they wait keep a change made before a delete, so the change stands when the main node refuses the delete") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id valued = make(w, t.xe, 1), other = make(w, t.xe, 2), counted = make(w, t.xe, 0);
    REQUIRE(t.forest.until([&] { return note_of(xw, valued) == 1 && note_of(xw, other) == 2 && note_of(xw, counted) == 0; }));
    // Both sides' steps go seldom, so the machine's many steps wait together, made with the same main-node step applied.
    w.set(t.xe, dv::SyncRate{0.01f});
    t.forest.run(5);
    xw.set(t.xe, dv::SyncRate{0.01f});
    xw.set(valued, Note{70});
    t.forest.run(1);
    for (int32_t i = 1; i <= 80; ++i) {
        xw.set(counted, Note{i});
        t.forest.run(1);
    }
    REQUIRE(xw.destroy(valued));
    t.forest.run(1);
    REQUIRE(w.set_parent(valued, other));
    make(w, valued, 3);
    t.forest.run(5);
    CHECK(t.x.sync->outbox() < 64);
    w.remove<dv::SyncRate>(t.xe);
    xw.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return note_of(w, counted) == 80 && xw.alive(valued); }));
    t.forest.run(30);
    for (World* side : {&w, &xw}) {
        CHECK(note_of(*side, valued) == 70);
        CHECK(side->parent(valued) == other);
    }
}

TEST_CASE("sync: the main node wins ties over a machine's moves and deletes: its move stands, what it makes keeps what the machine deleted and what holds that, and the machine gets it back with its own changes made before, its delete stands") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id box = make(w, t.xe, 1), other = make(w, t.xe, 2);
    const Id moved = make(w, t.xe, 3), changed = make(w, t.xe, 4), deleted = make(w, t.xe, 5), out = make(w, t.xe, 6), plain = make(w, t.xe, 7);
    const Id elsewhere = make(w, kMainMachine, 8);
    const Id valued = make(w, t.xe, 9), holder = make(w, t.xe, 10), shell = make(w, t.xe, 11);
    const Id inner = make(w, holder, 12);
    const Id crate = make(w, t.xe, 14), gone_place = make(w, t.xe, 15), wanderer = make(w, t.xe, 16);
    const Id kid = make(w, crate, 17);
    const Id upper = make(w, t.xe, 18), lower = make(w, t.xe, 19);
    REQUIRE(t.forest.until([&] {
        return note_of(xw, box) == 1 && note_of(xw, other) == 2 && note_of(xw, plain) == 7 && note_of(xw, valued) == 9 && note_of(xw, inner) == 12 && note_of(xw, shell) == 11 &&
               note_of(xw, kid) == 17 && note_of(xw, gone_place) == 15 && note_of(xw, wanderer) == 16 && note_of(xw, upper) == 18 && note_of(xw, lower) == 19;
    }));

    // The machine's steps go seldom, so each of its changes is made before it has the main node's change to the same element.
    xw.set(t.xe, dv::SyncRate{0.01f});
    REQUIRE(xw.set_parent(moved, box));
    REQUIRE(xw.destroy(changed));
    xw.set(deleted, Note{50});
    REQUIRE(xw.destroy(out));
    REQUIRE(xw.destroy(plain));
    REQUIRE(xw.destroy(inner));
    REQUIRE(xw.destroy(holder));
    REQUIRE(xw.destroy(shell));
    // Moves into a place the main node deletes meanwhile are not taken; a box the machine moved an element out of so and deleted goes with it, as no main-node change is in it.
    REQUIRE(xw.set_parent(kid, gone_place));
    REQUIRE(xw.destroy(crate));
    REQUIRE(xw.set_parent(wanderer, gone_place));
    // Moves that together would close a loop: the main node's stands.
    REQUIRE(xw.set_parent(upper, lower));
    // A change with no tie, then in a later step a delete with one: the main node takes the change and keeps the element.
    t.forest.run(1);
    xw.set(valued, Note{70});
    t.forest.run(1);
    REQUIRE(xw.destroy(valued));
    t.forest.run(1);
    REQUIRE(w.set_parent(moved, other));
    w.set(changed, Note{40});
    REQUIRE(w.destroy(deleted));
    REQUIRE(w.set_parent(out, elsewhere));
    REQUIRE(w.set_parent(valued, other));
    const Id in_valued = make(w, valued, 20);
    // Something made below what the machine deleted keeps all of that, each in its place and as the main node has it.
    w.set(inner, Note{80});
    const Id in_inner = make(w, inner, 21);
    const Id fresh = make(w, shell, 13);
    REQUIRE(w.destroy(gone_place));
    REQUIRE(w.set_parent(lower, upper));
    t.forest.run(30);
    // Until the main node has taken or refused them, the machine shows its own.
    CHECK(xw.parent(moved) == box);
    CHECK(!xw.alive(changed));
    CHECK(!xw.alive(valued));
    CHECK(!xw.alive(holder));
    CHECK(!xw.alive(shell));
    xw.remove<dv::SyncRate>(t.xe);
    INFO("on the machine: moved under " << xw.parent(moved).v << ", changed " << xw.alive(changed) << ", valued " << xw.alive(valued) << ", holder "
                                        << xw.alive(holder) << ", shell " << xw.alive(shell) << ", kid " << xw.alive(kid) << ", wanderer under " << xw.parent(wanderer).v
                                        << ", upper under " << xw.parent(upper).v << ", lower under " << xw.parent(lower).v << "; crate on the main node "
                                        << w.alive(crate) << "; the machine's sync: " << t.x.sync->describe() << "; the main node's: " << t.main.sync->describe());
    REQUIRE(t.forest.until([&] {
        return xw.parent(moved) == other && !w.alive(changed) && xw.alive(in_valued) && xw.alive(in_inner) && xw.alive(shell) && !w.alive(crate) && !xw.alive(kid) &&
               xw.parent(wanderer) == t.xe && xw.parent(upper) == t.xe && xw.parent(lower) == upper;
    }));
    t.forest.run(30);
    CHECK(w.parent(moved) == other);
    CHECK(xw.parent(moved) == other);
    // A changed value alone keeps nothing.
    CHECK(!w.alive(changed));
    CHECK(!xw.alive(changed));
    CHECK(!w.alive(deleted));
    CHECK(!xw.alive(deleted));
    CHECK(w.alive(out));
    CHECK(w.parent(out) == elsewhere);
    CHECK(!xw.alive(out));
    CHECK(w.parent(valued) == other);
    CHECK(xw.parent(valued) == other);
    CHECK(note_of(w, valued) == 70);
    CHECK(note_of(xw, valued) == 70);
    CHECK(w.parent(holder) == t.xe);
    CHECK(xw.parent(holder) == t.xe);
    CHECK(w.parent(inner) == holder);
    CHECK(xw.parent(inner) == holder);
    CHECK(note_of(w, inner) == 80);
    CHECK(note_of(xw, inner) == 80);
    CHECK(xw.parent(in_valued) == valued);
    CHECK(xw.parent(in_inner) == inner);
    CHECK(w.parent(shell) == t.xe);
    CHECK(xw.parent(shell) == t.xe);
    CHECK(w.parent(fresh) == shell);
    CHECK(xw.parent(fresh) == shell);
    CHECK(note_of(xw, fresh) == 13);
    CHECK(!w.alive(crate));
    CHECK(!xw.alive(crate));
    CHECK(!w.alive(kid));
    CHECK(!xw.alive(kid));
    CHECK(w.parent(wanderer) == t.xe);
    CHECK(xw.parent(wanderer) == t.xe);
    CHECK(!w.alive(gone_place));
    CHECK(!xw.alive(gone_place));
    CHECK(w.parent(upper) == t.xe);
    CHECK(xw.parent(upper) == t.xe);
    CHECK(w.parent(lower) == upper);
    CHECK(xw.parent(lower) == upper);
    // A delete with no tie is taken.
    CHECK(!w.alive(plain));
    CHECK(!xw.alive(plain));
}

TEST_CASE("sync: an element moved out from under another that is deleted in the same step keeps its new place on the other side, both ways") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    // Each side moves an element out of a box and deletes the box, in one step.
    auto move_out_and_delete = [&](World& from, World& to) {
        const Id box = make(from, t.xe, 1);
        const Id kept = make(from, box, 2);
        REQUIRE(t.forest.until([&] { return note_of(to, kept) == 2 && to.parent(kept) == box; }));
        REQUIRE(from.set_parent(kept, t.xe));
        REQUIRE(from.destroy(box));
        REQUIRE(t.forest.until([&] { return !to.alive(box); }));
        t.forest.run(10);
        CHECK(to.alive(kept));
        CHECK(to.parent(kept) == t.xe);
        CHECK(note_of(to, kept) == 2);
        CHECK(from.parent(kept) == t.xe);
    };
    move_out_and_delete(xw, w);
    move_out_and_delete(w, xw);
}

TEST_CASE("sync: a subtree deleted in one step, in either order, is deleted whole on the other side, both ways") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    auto delete_subtree = [&](World& from, World& to, bool kids_first) {
        const Id box = make(from, t.xe, 1);
        const Id inner = make(from, box, 2);
        const Id leaf = make(from, inner, 3);
        REQUIRE(t.forest.until([&] { return note_of(to, leaf) == 3 && to.parent(leaf) == inner; }));
        if (kids_first) {
            REQUIRE(from.destroy(leaf));
            REQUIRE(from.destroy(inner));
            REQUIRE(from.destroy(box));
        } else {
            REQUIRE(from.destroy(box));
            REQUIRE(from.destroy(inner));
            REQUIRE(from.destroy(leaf));
        }
        REQUIRE(t.forest.until([&] { return !to.alive(box); }));
        t.forest.run(10);
        CHECK(!to.alive(inner));
        CHECK(!to.alive(leaf));
    };
    for (bool kids_first : {true, false}) {
        delete_subtree(xw, w, kids_first);
        delete_subtree(w, xw, kids_first);
    }
}

TEST_CASE("sync: an element deleted while the receiver holds it for a payload is deleted at once, with the box it is in, both ways") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    auto delete_waiting = [&](World& from, World& to, dv::sync::TreeSync& receiver) {
        const Id box = make(from, t.xe, 1);
        const Id waiting = make(from, box, 2);
        REQUIRE(t.forest.until([&] { return note_of(to, waiting) == 2; }));
        const std::vector<std::byte> never = bytes(100, 7);
        from.set(waiting, Shape{dv::content_hash(never.data(), never.size())});
        REQUIRE(t.forest.until([&] { return receiver.held() == 1; }));
        REQUIRE(from.destroy(waiting));
        REQUIRE(from.destroy(box));
        REQUIRE(t.forest.until([&] { return !to.alive(box); }));
        t.forest.run(10);
        CHECK(!to.alive(waiting));
        CHECK(receiver.held() == 0);
    };
    delete_waiting(xw, w, *t.main.sync);
    delete_waiting(w, xw, *t.x.sync);
}

TEST_CASE("sync: after a short drop the stack resumes and sync carries on without joining again; changes made meanwhile arrive") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    register_types(w);
    Machine x = joining("n4-x", dv::MachineKind::IPad, main);
    int joins = 0;
    x.world->on<dv::BoardJoined>([&](World&, Id, const dv::BoardJoined&) { ++joins; });
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    REQUIRE(forest.until([&] { return joins == 1; }));
    const Id a = make(*x.world, xe, 1);
    const Id b = make(w, xe, 2);
    REQUIRE(forest.until([&] { return note_of(w, a) == 1 && note_of(*x.world, b) == 2; }));

    const LinkId link = x.network->main_link();
    const auto before = x.stack->link_stats(link);
    REQUIRE(before);
    REQUIRE(QuicStackTesting::break_connection(*main.stack, main.network->link_of(machines::end_to(w, kMainMachine, xe))));
    for (int i = 0; i < 20; ++i) {
        x.world->set(a, Note{10 + i});
        w.set(b, Note{40 + i});
        forest.run(1);
    }
    REQUIRE(forest.until([&] {
        const auto now = x.stack->link_stats(link);
        return now && now->connections > before->connections && note_of(w, a) == 29 && note_of(*x.world, b) == 59;
    }));
    forest.run(30);
    CHECK(joins == 1);
    CHECK(x.sync->joined());
    CHECK(main.sync->joined(xe));
    CHECK(note_of(w, a) == 29);
    CHECK(note_of(*x.world, b) == 59);
}

// The machine loses the main node and keeps working, and so does the main node; then the machine's app starts again on the world it kept.
void away_then_back(uint64_t catch_up_steps) {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Start main_start;
    main_start.sync.timing.catch_up_steps = catch_up_steps;
    Machine main = main_node("n4-main", std::move(main_start));
    World& w = *main.world;
    register_types(w);
    auto relay = std::make_unique<UdpRelay>(address_of(*main.stack));
    Start x_start;
    x_start.sync.session_file = session;
    x_start.main_address = relay->address();
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id kept = make(*x.world, xe, 1);
    const Id gone = make(*x.world, xe, 2);
    const Id theirs = make(w, xe, 3);
    const Id dropped = make(w, xe, 4);
    REQUIRE(forest.until([&] { return note_of(w, kept) == 1 && note_of(w, gone) == 2 && note_of(*x.world, theirs) == 3 && note_of(*x.world, dropped) == 4; }));

    relay.reset();
    x.world->set(kept, Note{10});
    REQUIRE(x.world->destroy(gone));
    const Id made = make(*x.world, xe, 11);
    w.set(theirs, Note{30});
    REQUIRE(w.destroy(dropped));
    const Id added = make(w, xe, 31);
    forest.run(100);
    CHECK(x.sync->outbox() > 0);
    CHECK(note_of(w, kept) == 1);
    CHECK(note_of(*x.world, theirs) == 3);

    // The app starts again on its kept world and session file, dialing the main node directly.
    forest.machines.clear();
    std::unique_ptr<World> world = x.leave();
    Start again;
    again.sync.session_file = session;
    again.world = std::move(world);
    x = joining("n4-x", dv::MachineKind::IPad, main, std::move(again));
    forest.machines.push_back(&x);
    REQUIRE(forest.until([&] {
        return x.sync->joined() && note_of(w, kept) == 10 && !w.alive(gone) && note_of(w, made) == 11 && note_of(*x.world, theirs) == 30 &&
               !x.world->alive(dropped) && note_of(*x.world, added) == 31;
    }));
    CHECK(x.sync->caught_up() == (catch_up_steps > 100));
    CHECK(main.sync->joined(xe));
    // Its new steps go once its session file, with their numbers reserved, is on disk.
    CHECK(forest.until([&] { return x.sync->outbox() == 0; }));
    forest.run(30);
    CHECK(note_of(*x.world, kept) == 10);
    CHECK(!x.world->alive(gone));
    CHECK(note_of(*x.world, made) == 11);
}

TEST_CASE("sync: a machine back from a long absence gets what changed meanwhile and sends what it did; its saved outbox goes once") {
    away_then_back(216000);
}

TEST_CASE("sync: a machine away longer than the main node remembers deletes takes a snapshot that keeps what it did meanwhile") {
    away_then_back(10);
}

TEST_CASE("sync: an app opened from its save with no main node there keeps what it makes and changes, opened once more too, and syncs it whole and once when the main node is back") {
    ScratchDir dir;
    const std::string saved = dir.path + "/main";
    App x("n4-x", dir.path + "/x");
    std::string address;
    Id xe, kept, theirs;
    {
        Machine main = main_with_types();
        World& w = *main.world;
        dv::save::Saver saver(w, saved, 9);
        address = address_of(*main.stack);
        x.endpoint = address + "#" + main.stack->key();
        x.open();
        Forest forest{main, {&x.m}};
        xe = join(forest, x.m);
        kept = make(*x.m.world, xe, 1);
        theirs = make(w, xe, 2);
        REQUIRE(forest.until([&] { return note_of(w, kept) == 1 && note_of(*x.m.world, theirs) == 2 && x.m.sync->outbox() == 0; }));
        x.close();
    }

    // The main node is off: the app opens, makes an element with one below it, and changes one of its own and one of the main node's.
    auto alone = [&] {
        for (int i = 0; i < 20; ++i) x.m.world->step();
        CHECK_FALSE(x.m.sync->joined());
        CHECK(x.m.sync->outbox() > 0);
    };
    x.open();
    const std::vector<std::byte> outline = bytes(5000, 3);
    const Id drawn = make(*x.m.world, xe, 10);
    const dv::Hash128 h = x.m.world->payloads().put(outline.data(), outline.size(), x.m.world->step_number());
    x.m.world->set(drawn, Shape{h});
    const Id below = make(*x.m.world, drawn, 11);
    x.m.world->set(kept, Note{12});
    x.m.world->set(theirs, Note{13});
    alone();
    x.close();
    x.open();
    alone();
    CHECK(note_of(*x.m.world, drawn) == 10);
    CHECK(note_of(*x.m.world, kept) == 12);

    dv::save::Loaded loaded = dv::save::load(saved);
    REQUIRE(loaded.world);
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    restart.world->payloads().backing = dv::save::payload_reader(saved);
    Machine main = main_node("n4-main", std::move(restart));
    World& w = *main.world;
    dv::save::Saver saver(w, saved, 9);
    std::map<uint64_t, int> took, refused;
    main.sync->on_judged = [&](const dv::sync::Judged& j) {
        ++(j.why == dv::sync::Judged::Why::Taken ? took : refused)[j.id.v];
    };
    Forest forest{main, {&x.m}};
    CHECK(forest.until([&] { return x.m.sync->joined() && x.m.sync->outbox() == 0; }, 4 * kJoinMs));
    // Several hash checks later both sides still hold it all.
    forest.run(int(4 * dv::sync::Timing{}.summary_every));
    for (World* side : {&w, x.m.world.get()}) {
        CAPTURE(side == &w);
        CHECK(note_of(*side, drawn) == 10);
        const Shape* s = side->alive(drawn) ? side->get<Shape>(drawn) : nullptr;
        CHECK((s && s->outline == h && side->payloads().held(h, side->step_number())));
        CHECK(note_of(*side, below) == 11);
        CHECK((side->alive(below) && side->parent(below) == drawn));
        CHECK(note_of(*side, kept) == 12);
        CHECK(note_of(*side, theirs) == 13);
    }
    for (Id id : {drawn, below, kept, theirs}) {
        CHECK(took[id.v] == 1);
        CHECK(refused[id.v] == 0);
    }
    CHECK(x.m.sync->repairs() == 0);
    CHECK(main.sync->repairs() == 0);
}

TEST_CASE("sync: a component whose type the main node does not have is reported once and stays on the machine; the rest of its element goes") {
    std::vector<std::string> reports;
    Start x_start;
    x_start.world = test_world(900);
    x_start.world->type<Gadget>();
    x_start.world->on_error = [&](const std::string& m) { reports.push_back(m); };
    Two t({}, std::move(x_start));
    const Id a = make(t.xw(), t.xe, 1);
    t.xw().set(a, Gadget{5});
    const Id b = make(t.xw(), t.xe, 2);
    REQUIRE(t.forest.until([&] { return note_of(t.w(), a) == 1 && note_of(t.w(), b) == 2; }));
    t.xw().set(b, Gadget{6});
    t.forest.run(int(4 * dv::sync::Timing{}.summary_every));
    CHECK(std::count_if(reports.begin(), reports.end(), [](const std::string& m) { return m.find("synctest::Gadget") != std::string::npos; }) == 1);
    for (Id id : {a, b}) CHECK(t.xw().has<Gadget>(id));
    CHECK(t.x.sync->repairs() == 0);
}

TEST_CASE("sync: what a machine makes or deletes before its first step on the world it kept reaches the main node, with what it makes below it later") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Start x_start;
    x_start.sync.session_file = session;
    Two t({}, std::move(x_start));
    World& w = t.w();
    const Id kept = make(t.xw(), t.xe, 1);
    const Id gone = make(t.xw(), t.xe, 4);
    REQUIRE(t.forest.until([&] { return note_of(w, kept) == 1 && note_of(w, gone) == 4; }));

    // The app starts again on its world and is drawn on before its first step.
    t.forest.machines.clear();
    Start again;
    again.sync.session_file = session;
    again.world = t.x.leave();
    t.x = joining("n4-x", dv::MachineKind::IPad, t.main, std::move(again));
    t.forest.machines.push_back(&t.x);
    World& xw = t.xw();
    const Id first = make(xw, t.xe, 2);
    REQUIRE(xw.destroy(gone));
    t.forest.run(1);
    const Id below = make(xw, first, 3);
    REQUIRE(t.forest.until([&] { return t.x.sync->joined() && note_of(w, first) == 2 && note_of(w, below) == 3 && !w.alive(gone); }));
    CHECK(w.parent(below) == first);
    CHECK(note_of(w, kept) == 1);
    t.forest.run(150);
    CHECK(!xw.alive(gone));
    CHECK(!w.alive(gone));
}

TEST_CASE("sync: a machine that starts again on its world sends only what the main node has not applied, so the main node's later deletes and values stay") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Start x_start;
    x_start.sync.session_file = session;
    Two t({}, std::move(x_start));
    World& w = t.w();
    // The main node applies the machine's steps but has saved none, so the machine's session file keeps them all.
    w.set_durable_step(0);
    const Id gone = make(t.xw(), t.xe, 1);
    const Id counted = make(t.xw(), t.xe, 0);
    for (int32_t i = 1; i <= 80; ++i) {
        t.xw().set(counted, Note{i});
        t.forest.run(1);
    }
    REQUIRE(t.forest.until([&] { return note_of(w, counted) == 80 && w.alive(gone); }));
    REQUIRE(w.destroy(gone));
    w.set(counted, Note{1000});
    REQUIRE(t.forest.until([&] { return !t.xw().alive(gone) && note_of(t.xw(), counted) == 1000; }));
    REQUIRE(t.x.sync->outbox() >= 64);

    t.forest.machines.clear();
    Start again;
    again.sync.session_file = session;
    again.world = t.x.leave();
    t.x = joining("n4-x", dv::MachineKind::IPad, t.main, std::move(again));
    t.forest.machines.push_back(&t.x);
    World& xw = t.xw();
    const Id fresh = make(xw, t.xe, 7);
    REQUIRE(t.forest.until([&] { return t.x.sync->joined() && note_of(w, fresh) == 7; }));
    t.forest.run(100);
    CHECK(!w.alive(gone));
    CHECK(!xw.alive(gone));
    CHECK(note_of(w, counted) == 1000);
    CHECK(note_of(xw, counted) == 1000);
}


TEST_CASE("sync: what a machine changes in the step it joins again in stays, over its own steps the main node had not applied") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Machine main = main_with_types();
    World& w = *main.world;
    auto relay = std::make_unique<UdpRelay>(address_of(*main.stack));
    Start x_start;
    x_start.sync.session_file = session;
    x_start.main_address = relay->address();
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id kept = make(*x.world, xe, 1);
    REQUIRE(forest.until([&] { return note_of(w, kept) == 1; }));

    // Steps the main node never gets: elements made and a value written.
    relay->block(true);
    std::vector<Id> made;
    for (int32_t i = 0; i < 200; ++i) made.push_back(make(*x.world, xe, 1000 + i));
    x.world->set(kept, Note{2});
    forest.run(5);
    REQUIRE(x.sync->outbox() > 0);

    // It starts again on its world; until it has joined, each step deletes one of those elements and writes a value before sync takes what arrived.
    forest.machines.clear();
    Start again;
    again.sync.session_file = session;
    again.main_address = relay->address();
    again.world = x.leave();
    x = joining("n4-x", dv::MachineKind::IPad, main, std::move(again));
    forest.machines.push_back(&x);
    World& xw = *x.world;
    size_t deleted = 0;
    int32_t last = 2;
    xw.system_before("dv.sync", "n4.edit", [&](World& world) {
        if (x.sync->joined() || deleted == made.size()) return;
        world.destroy(made[deleted++]);
        world.set(kept, Note{++last});
    });
    relay->block(false);
    REQUIRE(forest.until([&] { return x.sync->joined(); }));
    REQUIRE(deleted < made.size());
    REQUIRE(forest.until([&] { return w.alive(made.back()); }));
    CHECK(forest.until([&] {
        for (size_t i = 0; i < made.size(); ++i)
            if (xw.alive(made[i]) != (i >= deleted) || w.alive(made[i]) != (i >= deleted)) return false;
        return note_of(xw, kept) == last && note_of(w, kept) == last;
    }));
    // What comes back late still fails.
    forest.run(50);
    xw.remove_system("n4.edit");
    CHECK(note_of(xw, kept) == last);
    CHECK(note_of(w, kept) == last);
    size_t back = 0;
    for (size_t i = 0; i < made.size(); ++i) {
        CHECK(xw.alive(made[i]) == (i >= deleted));
        CHECK(w.alive(made[i]) == (i >= deleted));
        back += i < deleted && (xw.alive(made[i]) || w.alive(made[i]));
    }
    CHECK(back == 0);
}

TEST_CASE("sync: a machine that starts again without its world takes the main node's copy; its changes the main node never got go back on it and to the main node") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Machine main = main_node("n4-main");
    World& w = *main.world;
    register_types(w);
    auto relay = std::make_unique<UdpRelay>(address_of(*main.stack));
    Start x_start;
    x_start.sync.session_file = session;
    x_start.main_address = relay->address();
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id a = make(*x.world, xe, 1);
    const Id b = make(w, xe, 2);
    REQUIRE(forest.until([&] { return note_of(w, a) == 1 && note_of(*x.world, b) == 2; }));

    relay.reset();
    x.world->set(a, Note{10});
    const Id made = make(*x.world, xe, 11);
    const Id kid = make(*x.world, made, 12);
    forest.run(20);
    REQUIRE(x.sync->outbox() > 0);
    x.sync->flush_storage();

    // The app starts again with its session file and no world.
    forest.machines.clear();
    x.stop();
    Start again;
    again.sync.session_file = session;
    x = joining("n4-x", dv::MachineKind::IPad, main, std::move(again));
    forest.machines.push_back(&x);
    REQUIRE(forest.until([&] { return x.sync->joined() && note_of(w, a) == 10 && note_of(w, made) == 11 && note_of(w, kid) == 12; }));
    CHECK(!x.sync->caught_up());
    CHECK(w.parent(kid) == made);
    CHECK(note_of(*x.world, a) == 10);
    CHECK(note_of(*x.world, b) == 2);
    CHECK(note_of(*x.world, made) == 11);
    CHECK(x.world->parent(kid) == made);
    // What it makes now is numbered after everything its tree holds.
    const Id next = make(*x.world, xe, 13);
    CHECK(next.counter() > kid.counter());
    REQUIRE(forest.until([&] { return note_of(w, next) == 13; }));
}

TEST_CASE("sync: a machine that starts again without its world numbers past every id its saved steps make, though their place is gone and they wait hidden") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Machine main = main_node("n4-main");
    World& w = *main.world;
    register_types(w);
    auto relay = std::make_unique<UdpRelay>(address_of(*main.stack));
    Start x_start;
    x_start.sync.session_file = session;
    x_start.main_address = relay->address();
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id place = make(w, xe, 1);
    REQUIRE(forest.until([&] { return note_of(*x.world, place) == 1; }));

    // Cut off, the machine makes an element in a place the main node deletes meanwhile.
    relay.reset();
    const Id made = make(*x.world, place, 2);
    forest.run(20);
    x.sync->flush_storage();
    REQUIRE(w.destroy(place));
    w.step();

    // It starts again with its session file and no world: the element waits hidden, its place gone, until the main node refuses it.
    forest.machines.clear();
    x.stop();
    Start again;
    again.sync.session_file = session;
    x = joining("n4-x", dv::MachineKind::IPad, main, std::move(again));
    forest.machines.push_back(&x);
    REQUIRE(forest.until([&] { return x.sync->joined(); }));
    const Id next = make(*x.world, xe, 3);
    CHECK(next.counter() > made.counter());
    REQUIRE(forest.until([&] { return note_of(w, next) == 3 && x.sync->hidden() == 0; }));
    forest.run(10);
    CHECK(!w.alive(made));
    CHECK(!x.world->alive(made));
    CHECK(note_of(*x.world, next) == 3);
}

TEST_CASE("sync: a machine that starts again without its world numbers past every id its saved steps name, one made and deleted while its steps merged included") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Start main_start, x_start;
    main_start.sync.timing.summary_every = 1000000;
    x_start.sync.session_file = session;
    Two t(std::move(main_start), std::move(x_start));
    World& w = t.w();
    const Id counted = make(t.xw(), t.xe, 0);
    REQUIRE(t.forest.until([&] { return note_of(w, counted) == 0; }));

    // Both sides' steps go seldom, so the machine's steps wait together and merge: the element made and deleted among them leaves only its delete.
    w.set(t.xe, dv::SyncRate{0.01f});
    t.forest.run(5);
    t.xw().set(t.xe, dv::SyncRate{0.01f});
    t.forest.run(1);
    const Id made = make(t.xw(), t.xe, 1);
    t.forest.run(1);
    REQUIRE(t.xw().destroy(made));
    for (int32_t i = 1; i <= 80; ++i) {
        t.xw().set(counted, Note{i});
        t.forest.run(1);
    }
    CHECK(t.x.sync->outbox() < 64);
    t.x.sync->flush_storage();
    w.remove<dv::SyncRate>(t.xe);

    // The app starts again with its session file and no world.
    t.forest.machines.clear();
    t.x.stop();
    Start again;
    again.sync.session_file = session;
    t.x = joining("n4-x", dv::MachineKind::IPad, t.main, std::move(again));
    t.forest.machines.push_back(&t.x);
    REQUIRE(t.forest.until([&] { return t.x.sync->joined(); }));
    if (t.xw().alive(t.xe) && t.xw().get<dv::SyncRate>(t.xe)) t.xw().remove<dv::SyncRate>(t.xe);
    const Id next = make(t.xw(), t.xe, 2);
    CHECK(next.counter() > made.counter());
    REQUIRE(t.forest.until([&] { return note_of(w, next) == 2 && note_of(w, counted) == 80; }));
    CHECK(!w.alive(made));
    CHECK(!t.xw().alive(made));
}

TEST_CASE("sync: a machine that starts again with no world and no session file numbers past an id the main node refused and so never made") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    register_types(w);
    auto relay = std::make_unique<UdpRelay>(address_of(*main.stack));
    Start x_start;
    x_start.main_address = relay->address();
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id place = make(w, xe, 1);
    REQUIRE(forest.until([&] { return note_of(*x.world, place) == 1; }));

    // The machine makes an element in a place the main node deletes before it reads that, so the main node refuses the element.
    relay->block(true);
    const Id made = make(*x.world, place, 2);
    forest.run(5);
    REQUIRE(w.destroy(place));
    forest.run(5);
    relay->block(false);
    REQUIRE(forest.until([&] { return !x.world->alive(made) && !x.world->alive(place); }));
    forest.run(10);
    CHECK(!w.alive(made));

    // It starts again with neither: what it makes now is numbered past the refused one, so the main node takes it.
    forest.machines.clear();
    x.stop();
    x = joining("n4-x", dv::MachineKind::IPad, main);
    forest.machines.push_back(&x);
    REQUIRE(join(forest, x) == xe);
    const Id next = make(*x.world, xe, 3);
    CHECK(next.counter() > made.counter());
    REQUIRE(forest.until([&] { return note_of(w, next) == 3; }));
}

TEST_CASE("sync: a machine that starts again with no world and no session file numbers after every id it ever made, deleted ones included") {
    Two t;
    World& w = t.w();
    const Id kept = make(t.xw(), t.xe, 1);
    const Id gone = make(t.xw(), t.xe, 2);
    REQUIRE(t.forest.until([&] { return note_of(w, kept) == 1 && note_of(w, gone) == 2; }));
    t.xw().destroy(gone);
    REQUIRE(t.forest.until([&] { return !w.alive(gone); }));

    t.forest.machines.clear();
    t.x.stop();
    t.x = joining("n4-x", dv::MachineKind::IPad, t.main);
    t.forest.machines.push_back(&t.x);
    REQUIRE(join(t.forest, t.x) == t.xe);
    REQUIRE(note_of(t.xw(), kept) == 1);
    const Id next = make(t.xw(), t.xe, 3);
    CHECK(next.device() == gone.device());
    CHECK(next.counter() > gone.counter());
    REQUIRE(t.forest.until([&] { return note_of(w, next) == 3; }));
    t.forest.run(20);
    CHECK(note_of(w, kept) == 1);
    CHECK_FALSE(w.alive(gone));
    CHECK_FALSE(t.xw().alive(gone));
}

TEST_CASE("sync: a machine's step numbers are reserved in blocks, so one that starts again from an older session file without its world never reuses a number the main node has read") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session", older = dir.path + "/older.session";
    Start x_start;
    x_start.sync.session_file = session;
    Two t({}, std::move(x_start));
    World& w = t.w();
    t.x.sync->flush_storage();
    std::filesystem::copy_file(session, older);
    const Id a = make(t.xw(), t.xe, 1);
    for (int32_t i = 2; i <= 40; ++i) {
        t.xw().set(a, Note{i});
        t.forest.run(1);
    }
    REQUIRE(t.forest.until([&] { return note_of(w, a) == 40 && t.x.sync->outbox() == 0; }));

    // The app starts again from the older file and no world, as a crash between its sends and its next file write leaves it.
    t.forest.machines.clear();
    t.x.stop();
    std::filesystem::copy_file(older, session, std::filesystem::copy_options::overwrite_existing);
    Start again;
    again.sync.session_file = session;
    t.x = joining("n4-x", dv::MachineKind::IPad, t.main, std::move(again));
    t.forest.machines.push_back(&t.x);
    REQUIRE(t.forest.until([&] { return t.x.sync->joined() && note_of(t.xw(), a) == 40; }));
    t.xw().set(a, Note{50});
    const Id b = make(t.xw(), t.xe, 60);
    REQUIRE(t.forest.until([&] { return note_of(w, a) == 50 && note_of(w, b) == 60; }));
}

TEST_CASE("sync: a main node back from its save welcomes each machine with the steps it had saved as done, so the machine's steps it had applied after its save arrive again") {
    ScratchDir dir;
    const Tune short_idle = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    std::string address;
    Machine x;
    Id xe, saved, unsaved;
    {
        Machine main = main_with_types();
        World& w = *main.world;
        auto saver = std::make_unique<dv::save::Saver>(w, dir.path, 9);
        address = address_of(*main.stack);
        Start x_start;
        x_start.tune = short_idle;
        x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
        Forest forest{main, {&x}};
        xe = join(forest, x);
        saved = make(*x.world, xe, 1);
        REQUIRE(forest.until([&] { return note_of(w, saved) == 1; }));
        forest.run(10);
        saver->flush();
        // The main node stops saving, then applies more of the machine's steps, which its save never gets.
        saver.reset();
        w.set_durable_step(w.step_number());
        unsaved = make(*x.world, xe, 2);
        x.world->set(saved, Note{3});
        REQUIRE(forest.until([&] { return note_of(w, unsaved) == 2 && note_of(w, saved) == 3; }));
        forest.run(10);
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    CHECK(!loaded.world->alive(unsaved));
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    Machine main = main_node("n4-main", std::move(restart));
    World& w = *main.world;
    Forest forest{main, {&x}};
    REQUIRE(forest.until([&] { return main.sync->joined(xe) && x.sync->joined() && x.sync->run() == main.sync->run(); }, 4 * kJoinMs));
    REQUIRE(forest.until([&] { return note_of(w, unsaved) == 2 && note_of(w, saved) == 3; }));
    forest.run(20);
    CHECK(note_of(*x.world, unsaved) == 2);
    CHECK(note_of(*x.world, saved) == 3);
}

TEST_CASE("sync: the hash check makes a machine's tree match the main node's copy and keeps the machine's own changes the main node has not applied") {
    Start main_start;
    main_start.sync.timing.summary_every = 5;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id drifted = make(w, t.xe, 1), behind = make(w, t.xe, 2), own = make(w, t.xe, 3), pulse = make(w, t.xe, 0);
    REQUIRE(t.forest.until([&] { return note_of(xw, drifted) == 1 && note_of(xw, behind) == 2 && note_of(xw, own) == 3 && note_of(xw, pulse) == 0; }));

    // Each side sends a step at most every 240 steps; the pulse marks one the machine sent.
    w.set(t.xe, dv::SyncRate{0.25f});
    REQUIRE(t.forest.until([&] { return xw.get<dv::SyncRate>(t.xe) != nullptr; }));
    xw.set(pulse, Note{1});
    REQUIRE(t.forest.until([&] { return note_of(w, pulse) == 1; }));

    // A value only the machine holds and one only the main node holds both end as the main node's; the machine's own change waits to go and is kept.
    const uint64_t repairs = t.x.sync->repairs();
    write_unsent(xw, {dv::kNodeDevice, dv::sync::kSyncAgent}, drifted, 50);
    write_unsent(w, {t.xe.device(), dv::sync::kSyncAgent}, behind, 60);
    xw.set(own, Note{70});
    REQUIRE(t.forest.until([&] { return note_of(xw, drifted) == 1 && note_of(xw, behind) == 60; }));
    CHECK(t.x.sync->repairs() >= repairs + 2);
    CHECK(note_of(xw, own) == 70);
    CHECK(note_of(w, own) == 3);
    REQUIRE(t.forest.until([&] { return note_of(w, own) == 70; }));
    t.forest.run(20);
    CHECK(note_of(xw, own) == 70);
    CHECK(note_of(xw, drifted) == 1);
    CHECK(note_of(w, drifted) == 1);
    CHECK(note_of(w, behind) == 60);
}

TEST_CASE("sync: while the main node hasn't read a machine's delete, the hash check repairs nothing, but finds what is wrong in what the machine keeps hidden") {
    Start main_start;
    main_start.sync.timing.summary_every = 5;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id box = make(w, t.xe, 1), other = make(w, t.xe, 2), pulse = make(w, t.xe, 0);
    REQUIRE(t.forest.until([&] { return note_of(xw, box) == 1 && note_of(xw, other) == 2 && note_of(xw, pulse) == 0; }));

    // Each side sends a step at most every 240 steps, the machine some 60 after the main node.
    w.set(t.xe, dv::SyncRate{0.25f});
    REQUIRE(t.forest.until([&] { return xw.get<dv::SyncRate>(t.xe) != nullptr; }));
    t.forest.run(250);
    const uint64_t told = xw.board_step();
    REQUIRE(t.forest.until([&] { return xw.board_step() != told; }));
    t.forest.run(60);
    xw.set(pulse, Note{1});
    REQUIRE(t.forest.until([&] { return note_of(w, pulse) == 1; }));

    const uint64_t repairs = t.x.sync->repairs();
    xw.destroy(box);
    REQUIRE(w.set_parent(other, box));
    REQUIRE(t.forest.until([&] { return t.x.sync->hidden() == 1; }));
    t.forest.run(20);
    CHECK(t.x.sync->hidden() == 1);
    CHECK(w.alive(box));
    CHECK(t.x.sync->repairs() == repairs);

    write_unsent(w, {t.xe.device(), dv::sync::kSyncAgent}, other, 20);
    CHECK(t.forest.until([&] { return t.x.sync->repairs() > repairs; }));
    CHECK(t.x.sync->hidden() == 1);
    CHECK(t.x.sync->repairs() == repairs + 1);
    // The delete is refused over what the main node moved in, and both come back.
    CHECK(t.forest.until([&] { return xw.alive(box) && xw.parent(other) == box && note_of(xw, other) == 20; }));
    CHECK(t.x.sync->hidden() == 0);
}

TEST_CASE("sync: an answer to the hash check never holds a change the machine hasn't been told") {
    Start main_start;
    main_start.sync.timing.summary_every = 5;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id shape = make(w, t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(xw, shape) == 1; }));
    // The main node sends a step every 60 steps.
    w.set(t.xe, dv::SyncRate{1.f});
    REQUIRE(t.forest.until([&] { return xw.get<dv::SyncRate>(t.xe) != nullptr; }));
    // The change comes at another point of the check each time.
    for (int later = 0; later < 20; ++later) {
        CAPTURE(later);
        const uint64_t told = xw.board_step();
        REQUIRE(t.forest.until([&] { return xw.board_step() != told; }));
        write_unsent(w, {t.xe.device(), dv::sync::kSyncAgent}, shape, 1000 + later);
        t.forest.run(later);
        const uint64_t at = w.step_number();
        w.set(shape, Note{later});
        REQUIRE(t.forest.until([&] { return note_of(xw, shape) == later; }));
        CHECK(xw.board_step() >= at);
    }
}

TEST_CASE("sync: what LiveSync carries is no repair while it changes, but what is wrong in the rest of the entity is") {
    Start main_start;
    main_start.sync.timing.summary_every = 5;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id ball = make(w, t.xe, 1);
    w.set(ball, dv::Placement{});
    // Its place goes ten times a second, and rounded.
    const dv::TypeId place = w.type<dv::Placement>();
    dv::live_sync(w, ball, 10, 0.5f, std::span<const dv::TypeId>(&place, 1));
    REQUIRE(t.forest.until([&] { return note_of(xw, ball) == 1 && xw.get<dv::LiveSync>(ball); }));
    dv::Placement at;
    const auto roll = [&](int steps) {
        for (int i = 0; i < steps; ++i) {
            at.pos.x += 0.3;
            w.set(ball, at);
            t.forest.run(1);
        }
    };
    roll(120);
    CHECK(xw.get<dv::Placement>(ball)->pos.x > 0);
    CHECK(t.x.sync->repairs() == 0);

    write_unsent(w, {t.xe.device(), dv::sync::kSyncAgent}, ball, 2);
    roll(120);
    CHECK(note_of(xw, ball) == 2);
    CHECK(t.x.sync->repairs() == 1);
}

TEST_CASE("sync: while the hash check mends a thousand things, changes go on arriving with every step, both ways") {
    constexpr int kThings = 1000, kMostBehind = 8;
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    const Id down = make(w, t.xe, 0), up = make(w, t.xe, 0);
    std::vector<Id> drifted;
    for (int i = 0; i < kThings; ++i) drifted.push_back(make(w, t.xe, 1));
    const auto all_right = [&] { return std::all_of(drifted.begin(), drifted.end(), [&](Id id) { return note_of(xw, id) == 1; }); };
    REQUIRE(t.forest.until([&] { return all_right() && note_of(xw, down) == 0 && note_of(xw, up) == 0; }));
    t.forest.run(5);
    for (Id id : drifted) write_unsent(xw, {dv::kNodeDevice, dv::sync::kSyncAgent}, id, 50);

    int step = 0, down_behind = 0, up_behind = 0;
    while (!all_right() && step < 600) {
        ++step;
        w.set(down, Note{step});
        xw.set(up, Note{step});
        t.forest.step();
        std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(5 * kSlowdown));
        down_behind = std::max(down_behind, step - note_of(xw, down));
        up_behind = std::max(up_behind, step - note_of(w, up));
    }
    MESSAGE("all mended after " << step << " steps; the iPad was " << down_behind << " steps behind at most, the main node " << up_behind);
    CHECK(all_right());
    CHECK(down_behind <= kMostBehind);
    CHECK(up_behind <= kMostBehind);
}

TEST_CASE("sync: the hash check finds an element that came into the machine's tree below one sync moved there") {
    Start main_start;
    main_start.sync.timing.summary_every = 30;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id box = make(xw, t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(w, box) == 1; }));
    // Hash checks have run, so every bucket's sum is cached.
    t.forest.run(70);
    auto move_as_sync = [&](Id id, Id parent) {
        const dv::Author as{dv::kNodeDevice, dv::sync::kSyncAgent}, was = xw.author();
        xw.set_author(as);
        xw.set_parent(id, parent);
        xw.collect(as);
        xw.set_author(was);
    };
    // Between two hash checks, the box leaves the tree and comes back as sync's own change does; an element made below it meanwhile comes in with it, never sent.
    move_as_sync(box, Id{});
    const Id stray = xw.create(box);
    xw.set(stray, Note{2});
    t.forest.run(1);
    move_as_sync(box, t.xe);
    t.forest.run(1);
    REQUIRE(machines::machine_of(xw, stray) == t.xe);
    const std::string seen = t.x.sync->describe(stray);
    INFO(seen);
    CHECK(seen.find("clean, sum stale") == std::string::npos);
    REQUIRE(t.forest.until([&] { return !xw.alive(stray) || w.alive(stray); }));
    CHECK(!xw.alive(stray));
    CHECK(note_of(xw, box) == 1);
    CHECK(note_of(w, box) == 1);
}

TEST_CASE("sync: a change naming a payload the receiver lacks waits for it with the element's later changes; the receiver asks again until it comes; nothing goes in without it") {
    Start main_start;
    main_start.sync.timing.pull_wait = 10;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();

    // The main node pushes an outline with the step naming it; the machine never shows the shape without it.
    const std::vector<std::byte> outline = bytes(3000, 1);
    const Id shaped = w.create(t.xe);
    w.set(shaped, Shape{w.payloads().put(outline.data(), outline.size(), w.step_number())});
    bool bare = false;
    xw.system("n4.check", [&](World& world) {
        const Shape* s = world.alive(shaped) ? world.get<Shape>(shaped) : nullptr;
        if (s && !world.payloads().get(s->outline)) bare = true;
    });
    REQUIRE(t.forest.until([&] { return xw.alive(shaped) && xw.get<Shape>(shaped); }));
    CHECK(!bare);

    // The machine names a payload it does not hold yet: the main node holds that element's changes and asks until it comes.
    const Id held = make(xw, t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(w, held) == 1; }));
    const std::vector<std::byte> late = bytes(5000, 2);
    const dv::Hash128 h = dv::content_hash(late.data(), late.size());
    xw.set(held, Shape{h});
    xw.set(held, Note{2});
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 1; }));
    t.forest.run(30);
    CHECK(note_of(w, held) == 1);
    CHECK(!w.get<Shape>(held));
    xw.payloads().put(late.data(), late.size(), xw.step_number());
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 0; }));
    CHECK(note_of(w, held) == 2);
    REQUIRE(w.get<Shape>(held));
    CHECK(w.get<Shape>(held)->outline == h);
    REQUIRE(w.payloads().get(h));
    CHECK(*w.payloads().get(h) == late);

    // A payload that never comes: the main node keeps asking and never takes the change on a timeout; deleting the element ends the hold.
    const std::vector<std::byte> never = bytes(100, 3);
    const dv::Hash128 lost = dv::content_hash(never.data(), never.size());
    xw.set(held, Shape{lost});
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 1; }));
    t.forest.run(400);
    CHECK(t.main.sync->held() == 1);
    CHECK(w.get<Shape>(held)->outline == h);
    REQUIRE(xw.destroy(held));
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 0 && !w.alive(held); }));
}

TEST_CASE("sync: a change whose bytes its machine no longer has, once started again without its world, is refused, and the machine takes the main node's") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Start main_start;
    main_start.sync.timing.pull_wait = 10;
    main_start.sync.timing.summary_every = 1000000;
    Start x_start;
    x_start.sync.session_file = session;
    Two t(std::move(main_start), std::move(x_start));
    World& w = t.w();
    const std::vector<std::byte> outline = bytes(800, 4);
    const Id shaped = make(t.xw(), t.xe, 1);
    t.xw().set(shaped, Shape{t.xw().payloads().put(outline.data(), outline.size(), t.xw().step_number())});
    REQUIRE(t.forest.until([&] { return note_of(w, shaped) == 1 && w.get<Shape>(shaped); }));
    const dv::Hash128 first = w.get<Shape>(shaped)->outline;

    std::vector<dv::sync::Judged> judged;
    t.main.sync->on_judged = [&](const dv::sync::Judged& j) { judged.push_back(j); };

    // The machine names bytes it never puts, then starts again from its session file without its world: it no longer has them.
    const std::vector<std::byte> never = bytes(900, 5);
    t.xw().set(shaped, Shape{dv::content_hash(never.data(), never.size())});
    t.xw().set(shaped, Note{2});
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 1; }));
    t.x.sync->flush_storage();
    t.forest.machines.clear();
    t.x.stop();
    Start again;
    again.sync.session_file = session;
    t.x = joining("n4-x", dv::MachineKind::IPad, t.main, std::move(again));
    t.forest.machines.push_back(&t.x);
    REQUIRE(t.forest.until([&] { return t.x.sync->joined() && t.main.sync->held() == 0; }));
    t.forest.run(30);
    REQUIRE(w.get<Shape>(shaped));
    CHECK(w.get<Shape>(shaped)->outline == first);
    REQUIRE(t.xw().get<Shape>(shaped));
    CHECK(t.xw().get<Shape>(shaped)->outline == first);
    CHECK(t.xw().payloads().get(first));
    // Its change in the same step that names no such bytes is taken.
    CHECK(note_of(w, shaped) == 2);
    CHECK(note_of(t.xw(), shaped) == 2);
    // The refusal names the outline's component, as every decision on a value does.
    CHECK(std::any_of(judged.begin(), judged.end(), [&](const dv::sync::Judged& j) {
        return j.id == shaped && j.why == dv::sync::Judged::Why::BytesGone && j.kind == dv::sync::Msg::Set && j.type == w.type<Shape>();
    }));
    // Nothing names those bytes any more, so neither side goes on asking for them.
    CHECK(t.forest.until([&] { return t.main.sync->wanted() == 0 && t.x.sync->wanted() == 0; }));
    t.forest.run(60);
    CHECK(t.main.sync->wanted() == 0);
    CHECK(t.x.sync->wanted() == 0);
}


TEST_CASE("sync: a machine back without its world asks for the bytes its own saved change names, though the main node has them and takes the change at once") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Machine main = main_with_types();
    World& w = *main.world;
    UdpRelay relay(address_of(*main.stack));
    auto start_x = [&] {
        Start s;
        s.sync.session_file = session;
        s.main_address = relay.address();
        return joining("n4-x", dv::MachineKind::IPad, main, std::move(s));
    };
    Machine x = start_x();
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id shaped = make(*x.world, xe, 1);
    REQUIRE(forest.until([&] { return note_of(w, shaped) == 1; }));
    // The main node has these bytes already, named in its own tree, so it holds nothing for the machine's change.
    const std::vector<std::byte> outline = bytes(900, 5);
    const Id page = make(w, kMainMachine, 2);
    const dv::Hash128 h = w.payloads().put(outline.data(), outline.size(), w.step_number());
    w.set(page, Shape{h});

    // The change waits in the session file as the app starts again without its world, its bytes gone with that.
    relay.block(true);
    x.world->set(shaped, Shape{x.world->payloads().put(outline.data(), outline.size(), x.world->step_number())});
    x.world->step();
    x.sync->flush_storage();
    forest.machines.clear();
    x.stop();
    relay.block(false);
    x = start_x();
    forest.machines.push_back(&x);
    auto shows = [&](World& on) {
        const Shape* s = on.alive(shaped) ? on.get<Shape>(shaped) : nullptr;
        return s && s->outline == h;
    };
    REQUIRE(forest.until([&] { return shows(w) && shows(*x.world); }));
    CHECK(forest.until([&] { return x.world->payloads().get(h) != nullptr; }));
}

TEST_CASE("sync: an element made under one that waits for its payload waits with it and arrives in its place, both ways") {
    Start main_start, x_start;
    for (Start* s : {&main_start, &x_start}) {
        s->sync.timing.pull_wait = 10;
    }
    Two t(std::move(main_start), std::move(x_start));
    // The parent names a payload its maker puts only later, so the receiver holds the parent's create until the bytes come.
    auto check = [&](World& from, World& to, dv::sync::TreeSync& receiver, uint8_t seed) {
        const std::vector<std::byte> outline = bytes(4000, seed);
        const dv::Hash128 h = dv::content_hash(outline.data(), outline.size());
        const Id parent = from.create(t.xe);
        REQUIRE(parent);
        from.set(parent, Shape{h});
        const Id kid = make(from, parent, seed);
        REQUIRE(t.forest.until([&] { return receiver.held() > 0; }));
        t.forest.run(20);
        CHECK(!to.alive(parent));
        CHECK(!to.alive(kid));
        from.payloads().put(outline.data(), outline.size(), from.step_number());
        REQUIRE(t.forest.until([&] { return to.alive(parent); }));
        REQUIRE(to.alive(kid));
        CHECK(to.parent(kid) == parent);
        CHECK(note_of(to, kid) == seed);
    };
    check(t.xw(), t.w(), *t.main.sync, 5);
    check(t.w(), t.xw(), *t.x.sync, 50);
}

TEST_CASE("sync: a held change placing an element under one a hold will make waits for it, so an element moved out from under one still held for its bytes, which then moves under it, arrives, both ways") {
    Start main_start, x_start;
    for (Start* s : {&main_start, &x_start}) {
        s->sync.timing.pull_wait = 10;
    }
    Two t(std::move(main_start), std::move(x_start));
    // Both name bytes their maker puts only later, the kid's first: its create must wait for the box's, the box's move for the kid's create.
    auto check = [&](World& from, World& to, dv::sync::TreeSync& receiver, uint8_t seed) {
        const std::vector<std::byte> outer = bytes(4000, seed), inner = bytes(4000, uint8_t(seed + 1));
        const Id box = from.create(t.xe);
        REQUIRE(box);
        from.set(box, Shape{dv::content_hash(outer.data(), outer.size())});
        const Id kid = make(from, box, seed);
        from.set(kid, Shape{dv::content_hash(inner.data(), inner.size())});
        REQUIRE(t.forest.until([&] { return receiver.held() == 2; }));
        REQUIRE(from.set_parent(kid, t.xe));
        t.forest.run(5);
        REQUIRE(from.set_parent(box, kid));
        t.forest.run(5);
        from.payloads().put(inner.data(), inner.size(), from.step_number());
        t.forest.run(30);
        CHECK(receiver.held() == 2);
        CHECK(!to.alive(kid));
        from.payloads().put(outer.data(), outer.size(), from.step_number());
        REQUIRE(t.forest.until([&] { return receiver.held() == 0; }));
        REQUIRE(to.alive(kid));
        REQUIRE(to.alive(box));
        CHECK(to.parent(kid) == t.xe);
        CHECK(to.parent(box) == kid);
        CHECK(note_of(to, kid) == seed);
    };
    check(t.xw(), t.w(), *t.main.sync, 11);
    check(t.w(), t.xw(), *t.x.sync, 110);
}

TEST_CASE("sync: an element moved out from under a held element, which is then held again to move under it, arrives once its bytes do, both ways") {
    Start main_start, x_start;
    for (Start* s : {&main_start, &x_start}) {
        s->sync.timing.pull_wait = 10;
    }
    Two t(std::move(main_start), std::move(x_start));
    // Both name bytes their maker puts only later: the box's come first, the kid's once the box is moved under the kid.
    auto check = [&](World& from, World& to, dv::sync::TreeSync& receiver, uint8_t seed) {
        const std::vector<std::byte> outer = bytes(4000, seed), inner = bytes(4000, uint8_t(seed + 1));
        const Id box = from.create(t.xe);
        REQUIRE(box);
        from.set(box, Shape{dv::content_hash(outer.data(), outer.size())});
        const Id kid = make(from, box, seed);
        from.set(kid, Shape{dv::content_hash(inner.data(), inner.size())});
        REQUIRE(t.forest.until([&] { return receiver.held() == 2; }));
        from.payloads().put(outer.data(), outer.size(), from.step_number());
        REQUIRE(t.forest.until([&] { return to.alive(box) && receiver.held() == 1; }));
        CHECK(!to.alive(kid));
        REQUIRE(from.set_parent(kid, t.xe));
        t.forest.run(5);
        REQUIRE(from.set_parent(box, kid));
        REQUIRE(t.forest.until([&] { return receiver.held() == 2; }));
        from.payloads().put(inner.data(), inner.size(), from.step_number());
        REQUIRE(t.forest.until([&] { return receiver.held() == 0; }));
        REQUIRE(to.alive(kid));
        CHECK(to.parent(kid) == t.xe);
        CHECK(to.parent(box) == kid);
        CHECK(note_of(to, kid) == seed);
    };
    check(t.xw(), t.w(), *t.main.sync, 7);
    check(t.w(), t.xw(), *t.x.sync, 70);
}

TEST_CASE("sync: a held element waits only for the bytes its latest values name, so bytes no side has for a value since replaced do not keep it, both ways") {
    Start main_start, x_start;
    for (Start* s : {&main_start, &x_start}) {
        s->sync.timing.pull_wait = 10;
    }
    Two t(std::move(main_start), std::move(x_start));
    // The element is made naming bytes its maker never puts, then its outline is replaced by one whose bytes come.
    auto check = [&](World& from, World& to, dv::sync::TreeSync& receiver, uint8_t seed) {
        const std::vector<std::byte> never = bytes(3000, seed), kept = bytes(3000, uint8_t(seed + 1));
        const Id shape = make(from, t.xe, seed);
        from.set(shape, Shape{dv::content_hash(never.data(), never.size())});
        REQUIRE(t.forest.until([&] { return receiver.held() == 1; }));
        const dv::Hash128 h = dv::content_hash(kept.data(), kept.size());
        from.set(shape, Shape{h});
        t.forest.run(5);
        from.payloads().put(kept.data(), kept.size(), from.step_number());
        REQUIRE(t.forest.until([&] { return receiver.held() == 0; }));
        REQUIRE(to.get<Shape>(shape));
        CHECK(to.get<Shape>(shape)->outline == h);
        CHECK(note_of(to, shape) == seed);
    };
    check(t.xw(), t.w(), *t.main.sync, 9);
    check(t.w(), t.xw(), *t.x.sync, 90);
}

TEST_CASE("sync: while a machine's change waits for its bytes, the main node's deletes, moves and values on what the machine made after it show there at once; what waits stays until it is decided") {
    // With the hash check every few steps, then with none in the test's time, so what shows came with the main node's step.
    for (const uint32_t every : {5u, 1000000u}) {
        CAPTURE(every);
        Start main_start;
        main_start.sync.timing.summary_every = every;
        main_start.sync.timing.pull_wait = 10;
        Two t(std::move(main_start));
        World& w = t.w();
        World& xw = t.xw();
        const Id group = make(xw, t.xe, 1), box = make(xw, t.xe, 2);
        REQUIRE(t.forest.until([&] { return note_of(w, group) == 1 && note_of(w, box) == 2; }));

        // The machine makes two entities naming bytes it puts only later, one in the box, so the main node holds both.
        const std::vector<std::byte> first = bytes(3000, 1), second = bytes(3000, 2);
        const Id upload = xw.create(t.xe), boxed = xw.create(box);
        REQUIRE(upload);
        REQUIRE(boxed);
        xw.set(upload, Shape{dv::content_hash(first.data(), first.size())});
        xw.set(boxed, Shape{dv::content_hash(second.data(), second.size())});
        REQUIRE(t.forest.until([&] { return t.main.sync->held() == 2; }));

        // What the machine makes after that the main node takes, then deletes, alone and with the group it is in, moves and changes.
        const Id alone = make(xw, t.xe, 3), inside = make(xw, group, 4), moved = make(xw, t.xe, 5);
        REQUIRE(t.forest.until([&] { return note_of(w, alone) == 3 && note_of(w, inside) == 4 && note_of(w, moved) == 5; }));
        REQUIRE(w.destroy(alone));
        CHECK(t.forest.until([&] { return !xw.alive(alone); }));
        REQUIRE(w.destroy(inside));
        REQUIRE(w.destroy(group));
        CHECK(t.forest.until([&] { return !xw.alive(group) && !xw.alive(inside); }));
        REQUIRE(w.set_parent(moved, box));
        w.set(moved, Note{50});
        CHECK(t.forest.until([&] { return xw.parent(moved) == box && note_of(xw, moved) == 50; }));
        CHECK(t.main.sync->held() == 2);
        CHECK(t.x.sync->outbox() > 0);
        CHECK(xw.alive(upload));

        // The main node deletes the box: it stays on the machine with what waits in it until that is decided.
        REQUIRE(w.destroy(moved));
        REQUIRE(w.destroy(box));
        CHECK(t.forest.until([&] { return !xw.alive(moved); }));
        t.forest.run(30);
        REQUIRE(xw.alive(boxed));
        CHECK(xw.parent(boxed) == box);
        CHECK(xw.alive(upload));

        // The bytes come: one entity goes in, the other's place is gone.
        xw.payloads().put(first.data(), first.size(), xw.step_number());
        xw.payloads().put(second.data(), second.size(), xw.step_number());
        REQUIRE(t.forest.until([&] { return t.main.sync->held() == 0 && w.alive(upload) && !xw.alive(box) && !xw.alive(boxed); }));
        t.forest.run(20);
        CHECK(!w.alive(boxed));
        CHECK(xw.alive(upload));
        for (Id id : {alone, inside, group, moved, box}) {
            CHECK(!w.alive(id));
            CHECK(!xw.alive(id));
        }
    }
}

TEST_CASE("sync: while a machine's change waits for its bytes, what the main node moves out of a group it deletes in the same step stays on the machine, in its new place") {
    // The main node ungroups after it took what the machine made in the group, then in the very step in which it takes it.
    for (const bool same_step : {false, true}) {
        CAPTURE(same_step);
        Start main_start;
        main_start.sync.timing.summary_every = 1000000;
        Two t(std::move(main_start));
        World& w = t.w();
        World& xw = t.xw();
        const Id group = make(xw, t.xe, 1), box = make(xw, t.xe, 2);
        REQUIRE(t.forest.until([&] { return note_of(w, group) == 1 && note_of(w, box) == 2; }));
        const std::vector<std::byte> data = bytes(3000, 1);
        const Id upload = xw.create(t.xe);
        REQUIRE(upload);
        xw.set(upload, Shape{dv::content_hash(data.data(), data.size())});
        REQUIRE(t.forest.until([&] { return t.main.sync->held() == 1; }));

        // The outer one ends under the inner one, which was under it.
        std::vector<Id> kids;
        Id child, outer, inner;
        bool ungrouped = false;
        const auto ungroup = [&](World& world) {
            for (Id kid : kids) world.set_parent(kid, box);
            world.set_parent(inner, box);
            world.set_parent(outer, inner);
            ungrouped = world.destroy(group);
        };
        w.system("n4.ungroup", [&](World& world) {
            if (same_step && !ungrouped && inner && note_of(world, inner) == 20) ungroup(world);
        });
        for (int i = 0; i < 4; ++i) kids.push_back(make(xw, group, 10 + i));
        child = make(xw, kids.back(), 18);
        outer = make(xw, group, 19);
        inner = make(xw, outer, 20);
        REQUIRE(t.forest.until([&] { return note_of(w, inner) == 20; }));
        if (!same_step) ungroup(w);
        REQUIRE(ungrouped);
        REQUIRE(t.forest.until([&] { return !xw.alive(group); }));
        for (Id kid : kids) CHECK((xw.alive(kid) && xw.parent(kid) == box));
        CHECK((xw.alive(child) && xw.parent(child) == kids.back()));
        CHECK((xw.alive(inner) && xw.parent(inner) == box));
        CHECK((xw.alive(outer) && xw.parent(outer) == inner));
        CHECK(xw.alive(upload));
        CHECK(t.main.sync->held() == 1);
    }
}

TEST_CASE("sync: while a machine's change waits for its bytes, an entity the main node moves live goes on moving on the machine that changed it too") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id ball = w.create(t.xe);
    w.set(ball, dv::Placement{});
    dv::live_sync(w, ball, 60);
    REQUIRE(t.forest.until([&] { return xw.get<dv::LiveSync>(ball) && xw.get<dv::Placement>(ball); }));
    const std::vector<std::byte> data = bytes(3000, 1);
    const Id upload = xw.create(t.xe);
    REQUIRE(upload);
    xw.set(upload, Shape{dv::content_hash(data.data(), data.size())});
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 1; }));

    dv::Placement p;
    p.pos = {-5, 0, 0};
    xw.set(ball, p);
    REQUIRE(t.forest.until([&] { return w.get<dv::Placement>(ball)->pos.x == -5; }));
    t.forest.run(10);
    double x_saw = -5;
    for (int i = 1; i <= 60; ++i) {
        p.pos = {100.0 + i, 0, 0};
        w.set(ball, p);
        t.forest.run(1);
        x_saw = std::max(x_saw, xw.get<dv::Placement>(ball)->pos.x);
    }
    CHECK(x_saw >= 130);
    CHECK(t.main.sync->held() == 1);
}

TEST_CASE("sync: a payload over the size limit does not cross and is reported once; the change naming it waits") {
    std::vector<std::string> reports;
    Start main_start, x_start;
    main_start.sync.timing.pull_wait = 10;
    x_start.sync.timing.max_payload = 1000;
    Two t(std::move(main_start), std::move(x_start));
    World& xw = t.xw();
    xw.on_error = [&](const std::string& m) { reports.push_back(m); };
    const std::vector<std::byte> big = bytes(3000, 1);
    const Id shape = xw.create(t.xe);
    REQUIRE(shape);
    xw.set(shape, Shape{xw.payloads().put(big.data(), big.size(), xw.step_number())});
    const auto over = [&] { return std::count_if(reports.begin(), reports.end(), [](const std::string& m) { return m.find("over the limit") != std::string::npos; }); };
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 1 && over() > 0; }));
    // The main node asks again, first after 10 steps.
    t.forest.run(60);
    CHECK(over() == 1);
    CHECK(t.main.sync->held() == 1);
}

TEST_CASE("sync: a payload that grows sends only its new bytes each time, both ways") {
    Two t;
    // Each direction grows bytes of its own, so neither side holds the other's already.
    auto grow = [&](World& from, World& to, dv::sync::TreeSync& receiver, uint8_t seed) {
        const Id stroke = make(from, t.xe, 0);
        REQUIRE(t.forest.until([&] { return note_of(to, stroke) == 0; }));
        std::vector<std::byte> outline = bytes(64 * kKiB, seed);
        std::vector<uint64_t> grew;
        for (int i = 0; i < 4; ++i) {
            if (i) {
                const std::vector<std::byte> more = bytes(kKiB, uint8_t(seed + i));
                outline.insert(outline.end(), more.begin(), more.end());
            }
            const uint64_t before = receiver.payload_bytes();
            const dv::Hash128 h = from.payloads().put(outline.data(), outline.size(), from.step_number());
            from.set(stroke, Shape{h});
            REQUIRE(t.forest.until([&] { return to.payloads().get(h) && to.get<Shape>(stroke) && to.get<Shape>(stroke)->outline == h; }));
            grew.push_back(receiver.payload_bytes() - before);
            CHECK(*to.payloads().get(h) == outline);
        }
        CHECK(grew == std::vector<uint64_t>{64 * kKiB, kKiB, kKiB, kKiB});
    };
    grow(t.xw(), t.w(), *t.main.sync, 4);
    grow(t.w(), t.xw(), *t.x.sync, 40);
}

TEST_CASE("sync: live values follow an element while it moves and its exact last value settles in a step once it stops, both ways") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    const Id ball = w.create(t.xe);
    w.set(ball, dv::Placement{});
    dv::live_sync(w, ball, 60);
    const Id puck = w.create(t.xe);
    w.set(puck, dv::Placement{});
    dv::live_sync(w, puck, 60);
    REQUIRE(t.forest.until([&] { return xw.get<dv::LiveSync>(ball) && xw.get<dv::LiveSync>(puck); }));
    const LinkId link = t.x.network->main_link();
    const uint64_t datagrams = t.x.stack->link_stats(link)->datagrams_sent;
    double main_saw = 0, x_saw = 0;
    for (int i = 1; i <= 120; ++i) {
        dv::Placement p;
        p.pos = {double(i), 0, 0};
        xw.set(ball, p);
        w.set(puck, p);
        t.forest.run(1);
        if (i < 120) {
            main_saw = std::max(main_saw, w.get<dv::Placement>(ball)->pos.x);
            x_saw = std::max(x_saw, xw.get<dv::Placement>(puck)->pos.x);
        }
    }
    CHECK(main_saw >= 60);
    CHECK(x_saw >= 60);
    CHECK(t.x.stack->link_stats(link)->datagrams_sent > datagrams);
    REQUIRE(t.forest.until([&] { return w.get<dv::Placement>(ball)->pos.x == 120 && xw.get<dv::Placement>(puck)->pos.x == 120; }));
    t.forest.run(10);
    CHECK(w.get<dv::Placement>(ball)->pos.x == 120);
    CHECK(xw.get<dv::Placement>(puck)->pos.x == 120);
}

TEST_CASE("sync: shaders and code travel as components that name payloads: a render description, the shader it names, and a script") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    const dv::Hash128 shader = dv::render::put(w, quad_shader());
    const dv::Hash128 description = dv::render::put(w, element_quad(shader));
    const Id drawn = w.create(t.xe);
    w.set(drawn, dv::RenderDescription{description});
    // The description goes with the step; the shader it names comes when the machine first reads it.
    REQUIRE(t.forest.until([&] { return xw.alive(drawn) && xw.get<dv::RenderDescription>(drawn); }));
    REQUIRE(xw.payloads().get(description));
    const std::optional<dv::render::Description> got = dv::render::get(xw, xw.get<dv::RenderDescription>(drawn)->description);
    REQUIRE(got);
    REQUIRE(got->pipelines.size() == 1);
    CHECK(got->pipelines[0].shader == shader);
    std::optional<dv::render::Shader> fetched;
    REQUIRE(t.forest.until([&] {
        fetched = dv::render::get_shader(xw, got->pipelines[0].shader);
        return fetched.has_value();
    }));
    CHECK(dv::render::encode(*fetched) == dv::render::encode(quad_shader()));

    // Code the machine wrote reaches the main node the same way.
    const std::string source = "void step(dv::World& w) { w.step_number(); }";
    const dv::Hash128 code = xw.payloads().put(source.data(), source.size(), xw.step_number());
    const Id script = xw.create(t.xe);
    xw.set(script, Script{code});
    REQUIRE(t.forest.until([&] { return w.alive(script) && w.get<Script>(script); }));
    const auto* there = w.payloads().get(w.get<Script>(script)->code);
    REQUIRE(there);
    CHECK(std::string(reinterpret_cast<const char*>(there->data()), there->size()) == source);
}

TEST_CASE("sync: the rate the main node sets on a machine's element spaces both sides' steps and each carries the latest values; without one every step goes") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    const Id mine = make(xw, t.xe, 0), theirs = make(w, t.xe, 0);
    REQUIRE(t.forest.until([&] { return note_of(w, mine) == 0 && note_of(xw, theirs) == 0; }));
    // How many values each side showed while the other changed its value every step.
    auto shown = [&](int steps) {
        std::set<int32_t> at_main, at_x;
        const int32_t base = note_of(xw, mine) + 1;
        for (int i = 0; i < steps; ++i) {
            xw.set(mine, Note{base + i});
            w.set(theirs, Note{base + i});
            t.forest.run(1);
            at_main.insert(note_of(w, mine));
            at_x.insert(note_of(xw, theirs));
        }
        const int32_t last = base + steps - 1;
        REQUIRE(t.forest.until([&] { return note_of(w, mine) == last && note_of(xw, theirs) == last; }));
        return std::pair<size_t, size_t>(at_main.size(), at_x.size());
    };
    const auto every = shown(120);
    w.set(t.xe, dv::SyncRate{6});
    REQUIRE(t.forest.until([&] {
        const dv::SyncRate* rate = xw.get<dv::SyncRate>(t.xe);
        return rate && rate->hz == 6;
    }));
    const auto spaced = shown(120);
    CHECK(spaced.first <= 120 / 10 + 3);
    CHECK(spaced.second <= 120 / 10 + 3);
    CHECK(every.first > 3 * spaced.first);
    CHECK(every.second > 3 * spaced.second);
    w.remove<dv::SyncRate>(t.xe);
    REQUIRE(t.forest.until([&] { return !xw.get<dv::SyncRate>(t.xe); }));
    const auto again = shown(120);
    CHECK(again.first > 3 * spaced.first);
}

TEST_CASE("sync: the network's one receiver per link hands each record whole and in its channel's order to its kind's handler, those before the handler first") {
    Two t;
    const LinkId link = t.x.network->main_link();
    std::vector<std::pair<ChannelId, std::uint64_t>> sent;
    auto send = [&](int from) {
        for (int i = from; i < from + 6; ++i) {
            const ChannelId channel = 10 + ChannelId(i % 2);
            const std::uint64_t size = 1000 + std::uint64_t(i % 6) * 50000;
            Record record = data_record(channel, 1, size);
            REQUIRE(wait_until(
                [&] {
                    t.forest.step();
                    return t.x.stack->send(link, std::span<const Record>(&record, 1)).code == SendCode::Accepted;
                },
                kJoinMs));
            sent.push_back({channel, size});
        }
    };
    send(0);
    REQUIRE(t.forest.until([&] {
        const auto stats = t.x.stack->link_stats(link);
        return stats && stats->held_data_records == 0;
    }));
    t.forest.run(10);
    std::vector<dv::net::Arrival> got;
    t.main.network->handle(TrafficKind::Stream, [&](dv::net::Arrival&& a) { got.push_back(std::move(a)); });
    CHECK(got.size() == sent.size());
    send(6);
    REQUIRE(t.forest.until([&] { return got.size() == sent.size(); }));
    for (ChannelId channel : {ChannelId(10), ChannelId(11)}) {
        std::vector<std::uint64_t> want, came;
        for (const auto& [c, size] : sent)
            if (c == channel) want.push_back(size);
        for (const dv::net::Arrival& a : got) {
            if (a.channel != channel) continue;
            came.push_back(a.bytes.size());
            bool same = true;
            for (size_t k = 0; k < a.bytes.size() && same; ++k) same = a.bytes[k] == pattern_byte(channel, k);
            CHECK(same);
            CHECK(a.link == t.main.network->link_of(machines::end_to(t.w(), kMainMachine, t.xe)));
        }
        CHECK(came == want);
    }
}

// A number past every step the machine has sent and below its next, once it has gone a step without changes: the main node reads a step so numbered.
uint64_t unread_step(dv::sync::TreeSync& sync) {
    const std::string seen = sync.describe();
    const size_t at = seen.find("next step ");
    REQUIRE(at != std::string::npos);
    return std::strtoull(seen.c_str() + at + 10, nullptr, 10) - 1;
}

std::vector<std::byte> frames_of(dv::sync::FrameWriter& f) { return std::move(f.w.buf()); }

TEST_CASE("sync: a machine's malformed or out-of-place records are refused and reported; the main node keeps running and keeps serving the others") {
    using dv::sync::FrameWriter;
    using dv::sync::Msg;
    Two t;
    Machine y = joining("n4-y", dv::MachineKind::IPad, t.main);
    t.forest.machines.push_back(&y);
    const Id ye = join(t.forest, y);
    World& w = t.w();
    std::vector<std::string> reports;
    w.on_error = [&](const std::string& m) { reports.push_back(m); };
    const Id xa = make(t.xw(), t.xe, 1);
    const Id ya = make(*y.world, ye, 2);
    REQUIRE(t.forest.until([&] { return note_of(w, xa) == 1 && note_of(w, ya) == 2; }));
    const uint16_t xd = t.xe.device(), yd = ye.device();
    const uint32_t note_wire = w.store().to_wire(w.type<Note>());
    auto reported = [&](const char* text) {
        return std::any_of(reports.begin(), reports.end(), [&](const std::string& m) { return m.find(text) != std::string::npos; });
    };
    auto frame = [](FrameWriter& f, Msg kind, std::initializer_list<uint64_t> words) {
        f.begin(kind);
        for (uint64_t v : words) f.w.u64(v);
        f.end();
    };

    // A frame whose length runs past the record.
    {
        dv::Writer bad;
        bad.u32(1000);
        bad.u8(uint8_t(Msg::Begin));
        bad.u64(0);
        send_raw(t.forest, t.x, dv::sync::kStepChannel, std::move(bad.buf()));
    }
    // Kinds only the main node sends, and a kind no one sends.
    {
        FrameWriter f;
        frame(f, Msg::Welcome, {1, 2, 3, 4, t.xe.v});
        frame(f, Msg::TypeDef, {1});
        frame(f, Msg::Joined, {1});
        frame(f, Msg::Summary, {1});
        frame(f, Msg::GroupHashes, {1});
        frame(f, Msg::BucketData, {1});
        frame(f, Msg(200), {1});
        send_raw(t.forest, t.x, dv::sync::kStepChannel, frames_of(f));
    }
    // A change outside a step.
    const Id loose(xd, 50000);
    {
        FrameWriter f;
        f.begin(Msg::Create);
        f.w.id(loose);
        f.w.id(t.xe);
        f.w.u32(0);
        f.end();
        send_raw(t.forest, t.x, dv::sync::kStepChannel, frames_of(f));
    }
    // A step of changes to another machine's tree and the main node's, and changes that do not read.
    const Id theirs(yd, 50001), unnumbered(xd, 0), endless(xd, 50002);
    {
        t.forest.run(5);
        FrameWriter f;
        frame(f, Msg::Begin, {unread_step(*t.x.sync), 0, 0});
        f.begin(Msg::Create);
        f.w.id(theirs);
        f.w.id(ye);
        f.w.u32(0);
        f.end();
        frame(f, Msg::Destroy, {ye.v});
        frame(f, Msg::Destroy, {ya.v});
        frame(f, Msg::Destroy, {kMainMachine.v});
        frame(f, Msg::Parent, {xa.v, ye.v});
        f.begin(Msg::Create);
        f.w.id(unnumbered);
        f.w.id(t.xe);
        f.w.u32(0);
        f.end();
        f.begin(Msg::Create);
        f.w.id(endless);
        f.w.id(t.xe);
        f.w.u32(0xFFFFFFFFu);
        f.end();
        f.begin(Msg::Set);
        f.w.id(xa);
        f.w.u32(60000);
        f.w.bytes(nullptr, 0);
        f.end();
        f.begin(Msg::Set);
        f.w.id(xa);
        f.w.u32(note_wire);
        f.w.bytes(nullptr, 0);
        f.end();
        const Note other{9};
        dv::sync::write_set_frame(f, ya, note_wire, &other, sizeof(other), 8);
        frame(f, Msg::End, {});
        send_raw(t.forest, t.x, dv::sync::kStepChannel, frames_of(f));
    }
    // A payload whose bytes are not the ones its hash names.
    {
        const std::vector<std::byte> claimed = bytes(64, 5), sent = bytes(64, 6);
        const dv::Hash128 h = dv::content_hash(claimed.data(), claimed.size());
        dv::Writer pw;
        for (uint64_t v : {h.lo, h.hi, uint64_t(0), uint64_t(0), uint64_t(0)}) pw.u64(v);
        pw.raw(sent.data(), sent.size());
        send_raw(t.forest, t.x, dv::sync::kPayloadChannels | 7, std::move(pw.buf()));
    }

    REQUIRE(t.forest.until([&] { return reported("arrived damaged"); }));
    t.forest.run(20);
    CHECK(reported("damaged record"));
    CHECK(reported("never sends"));
    CHECK(reported("outside a step"));
    CHECK(reported("outside its own tree"));
    CHECK(reported("no number"));
    CHECK(reported("does not read whole"));
    CHECK(reported("not on this board"));
    CHECK(reported("does not unpack"));
    CHECK_FALSE(w.alive(loose));
    CHECK_FALSE(w.alive(theirs));
    CHECK_FALSE(w.alive(endless));
    CHECK(w.alive(ye));
    CHECK(note_of(w, ya) == 2);
    CHECK(w.parent(xa) == t.xe);
    CHECK(note_of(w, xa) == 1);
    CHECK(w.alive(kMainMachine));

    // The main node still serves both machines, both ways.
    const Id yb = make(*y.world, ye, 3);
    w.set(ya, Note{4});
    t.xw().set(xa, Note{5});
    const Id xb = make(w, t.xe, 6);
    REQUIRE(t.forest.until([&] { return note_of(w, yb) == 3 && note_of(*y.world, ya) == 4 && note_of(w, xa) == 5 && note_of(t.xw(), xb) == 6; }));
}

// The changes of a step the machine sent before, as a copy of it arriving again carries them: each element made whole, as it is now.
std::vector<std::byte> creates_of(World& from, std::initializer_list<Id> made) {
    dv::sync::FrameWriter f;
    for (Id id : made) {
        f.begin(dv::sync::Msg::Create);
        dv::sync::encode_element(from, id, f.w, 8);
        f.end();
    }
    return frames_of(f);
}

// Those changes as one machine step with this number.
std::vector<std::byte> as_step(uint64_t step, const std::vector<std::byte>& changes) {
    using dv::sync::Msg;
    dv::sync::FrameWriter f;
    f.begin(Msg::Begin);
    f.w.u64(step);
    f.w.u64(0);
    f.w.u64(0);
    f.end();
    f.w.raw(changes.data(), changes.size());
    f.begin(Msg::End);
    f.end();
    return frames_of(f);
}

// A delete the world does not send, made as its sync's author, as if it had arrived.
void destroy_unsent(World& w, dv::Author as, Id id) {
    const dv::Author was = w.author();
    w.set_author(as);
    REQUIRE(w.destroy(id));
    w.collect(as);
    w.set_author(was);
}

bool reported(const std::vector<std::string>& reports, const char* text) {
    return std::any_of(reports.begin(), reports.end(), [&](const std::string& m) { return m.find(text) != std::string::npos; });
}

TEST_CASE("sync: deletes stick: a copy of a machine's step at or below its done mark is not read; one past it does not make again what either side deleted since, and the machine is told it is deleted") {
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    std::vector<std::string> reports;
    w.on_error = [&](const std::string& m) { reports.push_back(m); };
    const Id mine = make(xw, t.xe, 1), theirs = make(xw, t.xe, 2), kept = make(xw, t.xe, 3);
    REQUIRE(t.forest.until([&] { return note_of(w, mine) == 1 && note_of(w, theirs) == 2 && note_of(w, kept) == 3; }));
    const std::vector<std::byte> copy = creates_of(xw, {mine, theirs, kept});
    REQUIRE(xw.destroy(mine));
    REQUIRE(t.forest.until([&] { return !w.alive(mine); }));
    REQUIRE(w.destroy(theirs));
    REQUIRE(t.forest.until([&] { return !xw.alive(theirs); }));
    // One the main node deleted while the machine still holds it, as a delete that never reached it.
    destroy_unsent(w, dv::Author{t.xe.device(), dv::sync::kSyncAgent}, kept);
    t.forest.run(20);
    REQUIRE(xw.alive(kept));
    // A copy numbered at or below the machine's steps the main node has done is not read at all.
    send_raw(t.forest, t.x, dv::sync::kStepChannel, as_step(0, copy));
    t.forest.run(30);
    CHECK(!reported(reports, "made again"));
    CHECK(xw.alive(kept));
    // One numbered past them is read: what was deleted is not made again, and the machine is told.
    send_raw(t.forest, t.x, dv::sync::kStepChannel, as_step(unread_step(*t.x.sync), copy));
    REQUIRE(t.forest.until([&] { return !xw.alive(kept); }));
    t.forest.run(20);
    for (Id id : {mine, theirs, kept}) {
        CHECK(!w.alive(id));
        CHECK(!xw.alive(id));
    }
    CHECK(reported(reports, "made again"));
}

TEST_CASE("sync: deletes stick across the main node's restart from its save: a copy of a step from before it does not make again what was deleted") {
    ScratchDir dir;
    const Tune short_idle = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    std::string address;
    Machine x;
    Id xe, mine, theirs;
    std::vector<std::byte> copy;
    {
        Machine main = main_with_types();
        World& w = *main.world;
        dv::save::Saver saver(w, dir.path, 9);
        address = address_of(*main.stack);
        Start x_start;
        x_start.tune = short_idle;
        x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
        Forest forest{main, {&x}};
        xe = join(forest, x);
        mine = make(*x.world, xe, 1);
        theirs = make(*x.world, xe, 2);
        REQUIRE(forest.until([&] { return note_of(w, mine) == 1 && note_of(w, theirs) == 2; }));
        copy = creates_of(*x.world, {mine, theirs});
        REQUIRE(x.world->destroy(mine));
        REQUIRE(w.destroy(theirs));
        REQUIRE(forest.until([&] { return !w.alive(mine) && !x.world->alive(theirs); }));
        forest.run(10);
        saver.flush();
        forest.run(10);
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    Machine main = main_node("n4-main", std::move(restart));
    World& w = *main.world;
    Forest forest{main, {&x}};
    REQUIRE(forest.until([&] { return main.sync->joined(xe) && x.sync->joined() && x.sync->run() == main.sync->run(); }, 4 * kJoinMs));
    forest.run(5);
    send_raw(forest, x, dv::sync::kStepChannel, as_step(unread_step(*x.sync), copy));
    forest.run(40);
    for (Id id : {mine, theirs}) {
        CHECK(!w.alive(id));
        CHECK(!x.world->alive(id));
    }
}

TEST_CASE("sync: the main node says it saved a machine's step only once every change in it is in its world, so an element held for its payload as the main node restarts still arrives") {
    ScratchDir dir;
    const Tune short_idle = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    const std::vector<std::byte> outline = bytes(2000, 9);
    std::string address;
    Machine x;
    Id xe, late, later;
    {
        Start main_start;
        main_start.sync.timing.pull_wait = 10;
        Machine main = main_with_types(std::move(main_start));
        World& w = *main.world;
        dv::save::Saver saver(w, dir.path, 9);
        address = address_of(*main.stack);
        Start x_start;
        x_start.tune = short_idle;
        x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
        Forest forest{main, {&x}};
        xe = join(forest, x);
        // The machine names bytes it puts only after the main node started again, so the main node holds the create while it saves the machine's later steps.
        late = x.world->create(xe);
        REQUIRE(late);
        x.world->set(late, Shape{dv::content_hash(outline.data(), outline.size())});
        REQUIRE(forest.until([&] { return main.sync->held() == 1; }));
        later = make(*x.world, xe, 1);
        REQUIRE(forest.until([&] { return note_of(w, later) == 1; }));
        forest.run(10);
        saver.flush();
        forest.run(20);
        CHECK(main.sync->held() == 1);
        CHECK(!w.alive(late));
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    restart.sync.timing.pull_wait = 10;
    Machine main = main_node("n4-main", std::move(restart));
    World& w = *main.world;
    std::string said;
    w.on_error = [&](const std::string& m) { said += m + "; "; };
    INFO("the main node reported: " << said);
    Forest forest{main, {&x}};
    REQUIRE(forest.until([&] { return main.sync->joined(xe) && x.sync->joined() && x.sync->run() == main.sync->run(); }, 4 * kJoinMs));
    x.world->payloads().put(outline.data(), outline.size(), x.world->step_number());
    REQUIRE(forest.until([&] { return w.alive(late); }));
    CHECK(w.parent(late) == xe);
    CHECK(note_of(w, later) == 1);
    forest.run(20);
    CHECK(x.world->alive(late));
    CHECK(x.world->parent(late) == xe);
}

TEST_CASE("sync: deletes stick across the main node's restart from its save while it holds an upload: what it deleted meanwhile does not come back, whether or not the machine had heard, and the upload arrives") {
    ScratchDir dir;
    const Tune short_idle = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    const std::vector<std::byte> outline = bytes(2000, 9);
    bool heard = false;
    SUBCASE("the machine heard of the delete") { heard = true; }
    SUBCASE("the machine was cut off before the delete") {}
    std::string address;
    std::unique_ptr<UdpRelay> relay;
    Machine x;
    Id xe, before, late, kept, gone;
    {
        Start main_start;
        main_start.sync.timing.pull_wait = 10;
        Machine main = main_with_types(std::move(main_start));
        World& w = *main.world;
        dv::save::Saver saver(w, dir.path, 9);
        address = address_of(*main.stack);
        relay = std::make_unique<UdpRelay>(address);
        Start x_start;
        x_start.tune = short_idle;
        x_start.main_address = relay->address();
        x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
        Forest forest{main, {&x}};
        xe = join(forest, x);
        before = make(*x.world, xe, 1);
        REQUIRE(forest.until([&] { return note_of(w, before) == 1; }));
        // The machine names bytes it puts only after the main node started again, so the main node holds the create while it takes the machine's later ones.
        late = x.world->create(xe);
        REQUIRE(late);
        x.world->set(late, Shape{dv::content_hash(outline.data(), outline.size())});
        REQUIRE(forest.until([&] { return main.sync->held() == 1; }));
        kept = make(*x.world, xe, 2);
        gone = make(*x.world, xe, 3);
        REQUIRE(forest.until([&] { return note_of(w, kept) == 2 && note_of(w, gone) == 3; }));
        if (!heard) relay->block(true);
        REQUIRE(w.destroy(gone));
        if (heard) REQUIRE(forest.until([&] { return !x.world->alive(gone); }));
        forest.run(10);
        saver.flush();
        forest.run(20);
        CHECK(x.world->alive(gone) == !heard);
        CHECK(main.sync->held() == 1);
        CHECK(!w.alive(late));
    }
    relay->block(false);
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    CHECK(!loaded.world->alive(gone));
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    restart.sync.timing.pull_wait = 10;
    Machine main = main_node("n4-main", std::move(restart));
    World& w = *main.world;
    Forest forest{main, {&x}};
    bool made_again = false;
    auto until = [&](auto&& done, int timeout_ms) {
        return forest.until([&] {
            made_again = made_again || w.alive(gone);
            return done();
        }, timeout_ms);
    };
    REQUIRE(until([&] { return main.sync->joined(xe) && x.sync->joined() && x.sync->run() == main.sync->run(); }, 4 * kJoinMs));
    x.world->payloads().put(outline.data(), outline.size(), x.world->step_number());
    REQUIRE(until([&] { return w.alive(late) && x.sync->outbox() == 0; }, kJoinMs));
    forest.run(20);
    CHECK(!made_again);
    for (World* side : {&w, x.world.get()}) {
        CHECK(!side->alive(gone));
        CHECK(note_of(*side, before) == 1);
        CHECK(note_of(*side, kept) == 2);
        REQUIRE(side->alive(late));
        CHECK(side->parent(late) == xe);
    }
}

TEST_CASE("sync: a cursor says which ids the main node holds back, exactly in up to 8 ranges; beyond that the closest join, so none held back ever counts as deleted") {
    auto held = [](const std::vector<uint64_t>& counters) {
        dv::SyncCursor cursor;
        dv::sync::set_held(cursor, counters);
        for (uint64_t n : counters) {
            INFO("held back: " << n);
            CHECK(dv::sync::is_held(cursor, n));
        }
        return [cursor](uint64_t n) { return dv::sync::is_held(cursor, n); };
    };
    CHECK(!held({})(1));

    const auto uploads = held({12, 31, 10, 30, 11});
    for (uint64_t n : {1u, 9u, 13u, 29u, 32u}) CHECK(!uploads(n));

    const auto eight = held({10, 20, 30, 40, 50, 60, 70, 80});
    for (uint64_t n : {9u, 11u, 15u, 45u, 79u, 81u}) CHECK(!eight(n));

    // Of these ten, 200 and 202 lie closest, then 400 and 405.
    const auto ten = held({800, 100, 200, 202, 300, 400, 405, 500, 600, 700});
    for (uint64_t n : {201u, 401u, 404u}) CHECK(ten(n));
    for (uint64_t n : {99u, 101u, 199u, 203u, 299u, 301u, 399u, 406u, 499u, 501u, 799u, 801u}) CHECK(!ten(n));

    std::vector<uint64_t> every_other;
    for (uint64_t n = 1; n < 400; n += 2) every_other.push_back(n);
    CHECK(!held(every_other)(400));
}

TEST_CASE("sync: deletes stick through a hold: a create held for its payload never shows once its maker deleted it, even arriving again; one held while later ones went in shows") {
    Start main_start;
    main_start.sync.timing.pull_wait = 10;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    // The machine names bytes it puts only later, so the main node holds the create while the machine's later ones go in.
    const std::vector<std::byte> outline = bytes(2000, 9);
    const Id late = xw.create(t.xe);
    REQUIRE(late);
    xw.set(late, Shape{dv::content_hash(outline.data(), outline.size())});
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 1; }));
    const Id later = make(xw, t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(w, later) == 1; }));
    xw.payloads().put(outline.data(), outline.size(), xw.step_number());
    REQUIRE(t.forest.until([&] { return w.alive(late); }));
    CHECK(w.parent(late) == t.xe);

    const std::vector<std::byte> other = bytes(2000, 10);
    const Id gone = xw.create(t.xe);
    REQUIRE(gone);
    xw.set(gone, Shape{dv::content_hash(other.data(), other.size())});
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 1; }));
    const std::vector<std::byte> copy = creates_of(xw, {gone});
    REQUIRE(xw.destroy(gone));
    REQUIRE(t.forest.until([&] { return t.main.sync->held() == 0; }));
    xw.payloads().put(other.data(), other.size(), xw.step_number());
    t.forest.run(5);
    send_raw(t.forest, t.x, dv::sync::kStepChannel, as_step(unread_step(*t.x.sync), copy));
    t.forest.run(100);
    CHECK(!w.alive(gone));
    CHECK(!xw.alive(gone));
}

// While the machine is away, the main node deletes an entity the machine changes, the machine deletes some that the main node changes and makes something in, and both change one value; the main node names bytes it puts only once the machine is back on one the machine deleted and on one it deletes once back; the machine names bytes on one it then deletes.
void deleted_while_away(uint64_t catch_up_steps) {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Start main_start;
    main_start.sync.timing.catch_up_steps = catch_up_steps;
    main_start.sync.timing.summary_every = 1000000;
    Machine main = main_with_types(std::move(main_start));
    World& w = *main.world;
    auto relay = std::make_unique<UdpRelay>(address_of(*main.stack));
    Start x_start;
    x_start.sync.session_file = session;
    x_start.main_address = relay->address();
    // The machine frees a payload 10 steps after nothing names it, well inside its time away.
    x_start.sync.timing.payload_grace = 10;
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id mine = make(*x.world, xe, 1), theirs = make(w, xe, 2), held = make(*x.world, xe, 3), later = make(w, xe, 4);
    const Id box = make(w, xe, 5), valued = make(*x.world, xe, 6), traveler = make(w, xe, 7), stop = make(w, xe, 8), far_end = make(w, xe, 9), tied = make(w, xe, 11);
    REQUIRE(forest.until([&] { return note_of(w, mine) == 1 && note_of(*x.world, theirs) == 2 && note_of(w, held) == 3 && note_of(*x.world, later) == 4 && note_of(*x.world, box) == 5 && note_of(w, valued) == 6 &&
               note_of(*x.world, traveler) == 7 && note_of(*x.world, stop) == 8 && note_of(*x.world, far_end) == 9 && note_of(*x.world, tied) == 11; }));

    relay.reset();
    REQUIRE(x.world->destroy(mine));
    w.set(mine, Note{10});
    const Id in_mine = make(w, mine, 12);
    REQUIRE(w.destroy(theirs));
    x.world->set(theirs, Note{20});
    REQUIRE(x.world->destroy(held));
    const std::vector<std::byte> never = bytes(500, 11);
    const dv::Hash128 lost = dv::content_hash(never.data(), never.size());
    w.set(held, Shape{lost});
    make(w, held, 13);
    w.set(later, Shape{lost});
    // A change with no tie, then in a later step a delete of what the main node moved and made something in meanwhile: the change stands and the entity comes back.
    REQUIRE(w.set_parent(valued, box));
    make(w, valued, 14);
    x.world->set(valued, Note{70});
    const std::vector<std::byte> drawn = bytes(700, 12);
    const dv::Hash128 drawn_hash = x.world->payloads().put(drawn.data(), drawn.size(), x.world->step_number());
    x.world->set(valued, Shape{drawn_hash});
    // A move, then in a later step a move into a place the main node deletes meanwhile: the first stands, the second is not taken.
    REQUIRE(x.world->set_parent(traveler, stop));
    REQUIRE(w.destroy(far_end));
    // Both change one value, neither having the other's: the main node's stands on both.
    x.world->set(tied, Note{30});
    w.set(tied, Note{40});
    forest.run(1);
    REQUIRE(x.world->destroy(valued));
    REQUIRE(x.world->set_parent(traveler, far_end));
    forest.run(100);

    // The app starts again on its kept world and session file, dialing the main node directly.
    forest.machines.clear();
    Start again;
    again.sync.session_file = session;
    again.sync.timing.payload_grace = 10;
    again.world = x.leave();
    x = joining("n4-x", dv::MachineKind::IPad, main, std::move(again));
    forest.machines.push_back(&x);
    REQUIRE(forest.until([&] { return x.sync->joined(); }));
    // The bytes the main node named come only now: nothing it named goes in on the machine without them.
    CHECK(!x.world->alive(held));
    w.payloads().put(never.data(), never.size(), w.step_number());
    REQUIRE(x.world->destroy(later));
    // The main node's delete stands; the machine's deletes of what the main node made something in meanwhile do not, and it gets them back whole.
    REQUIRE(forest.until([&] { return main.sync->joined(xe) && !w.alive(later) && note_of(*x.world, mine) == 10 && x.world->alive(held); }));
    CHECK(x.sync->caught_up() == (catch_up_steps > 100));
    forest.run(150);
    INFO("the machine's sync: " << x.sync->describe() << "; of valued: " << x.sync->describe(valued) << "; the main node's of valued: " << main.sync->describe(valued)
                                << "; its bytes on the machine: " << (x.world->payloads().get(drawn_hash) != nullptr)
                                << ", on the main node: " << (w.payloads().get(drawn_hash) != nullptr));
    const std::pair<const char*, Id> deleted[] = {{"theirs", theirs}, {"later", later}};
    for (const auto& e : deleted) {
        INFO(std::string(e.first));
        CHECK(!w.alive(e.second));
        CHECK(!x.world->alive(e.second));
    }
    CHECK(note_of(w, mine) == 10);
    CHECK(note_of(*x.world, mine) == 10);
    CHECK(x.world->parent(in_mine) == mine);
    REQUIRE(w.get<Shape>(held));
    REQUIRE(x.world->get<Shape>(held));
    CHECK(w.get<Shape>(held)->outline == lost);
    CHECK(x.world->get<Shape>(held)->outline == lost);
    CHECK(x.world->parent(held) == xe);
    CHECK(x.sync->held() == 0);
    REQUIRE(x.world->alive(valued));
    CHECK(w.parent(valued) == box);
    CHECK(x.world->parent(valued) == box);
    CHECK(note_of(w, valued) == 70);
    CHECK(note_of(*x.world, valued) == 70);
    CHECK(w.parent(traveler) == stop);
    CHECK(x.world->parent(traveler) == stop);
    CHECK(note_of(w, tied) == 40);
    CHECK(note_of(*x.world, tied) == 40);
    // The machine keeps the bytes its unsaved steps name, though it deleted what held them, so they reach the main node.
    REQUIRE(w.get<Shape>(valued));
    REQUIRE(x.world->get<Shape>(valued));
    CHECK(w.get<Shape>(valued)->outline == drawn_hash);
    CHECK(x.world->get<Shape>(valued)->outline == drawn_hash);
    CHECK(w.payloads().get(drawn_hash));
    CHECK(x.world->payloads().get(drawn_hash));
    CHECK(main.sync->held() == 0);
}

TEST_CASE("sync: through catch-up, what the main node deleted while the machine was away stays deleted though the machine changed it; what the machine deleted that the main node made something in meanwhile comes back") {
    deleted_while_away(216000);
}

TEST_CASE("sync: through a snapshot, what the main node deleted while the machine was away stays deleted though the machine changed it; what the machine deleted that the main node made something in meanwhile comes back") {
    deleted_while_away(10);
}

TEST_CASE("sync: deletes stick through the hash check: a machine does not make again, as the parent of what the main node holds below it, an element it deleted, until the main node refuses the delete for what it made in it") {
    Start main_start;
    main_start.sync.timing.summary_every = 5;
    Two t(std::move(main_start));
    World& w = t.w();
    World& xw = t.xw();
    const Id box = make(xw, t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(w, box) == 1; }));
    // The machine's steps go seldom, so its delete waits in its outbox while the main node makes an element in the box and the hash check runs.
    xw.set(t.xe, dv::SyncRate{0.01f});
    REQUIRE(xw.destroy(box));
    const Id inside = make(w, box, 2);
    t.forest.run(100);
    CHECK(w.alive(inside));
    CHECK(w.alive(box));
    CHECK(!xw.alive(box));
    // The main node made an element in the box after the machine's step, so it keeps the box and the machine gets both back (user 12-20: the main node wins ties).
    xw.remove<dv::SyncRate>(t.xe);
    INFO("the machine's sync: " << t.x.sync->describe() << "; of the box: " << t.x.sync->describe(box) << "; of what is in it: " << t.x.sync->describe(inside)
                                << "; the main node's: " << t.main.sync->describe() << "; of the box: " << t.main.sync->describe(box));
    REQUIRE(t.forest.until([&] { return xw.alive(box) && xw.alive(inside); }));
    t.forest.run(20);
    CHECK(w.parent(box) == t.xe);
    CHECK(xw.parent(box) == t.xe);
    CHECK(w.parent(inside) == box);
    CHECK(xw.parent(inside) == box);
}

TEST_CASE("sync: a later change to an element that waits for a payload gets the payloads it names too, both ways, though they were put after it went") {
    Start main_start, x_start;
    for (Start* s : {&main_start, &x_start}) {
        s->sync.timing.pull_wait = 10;
    }
    main_start.sync.timing.summary_every = 1000000;
    Two t(std::move(main_start), std::move(x_start));
    // Each change names bytes its maker puts only after the step naming them went, so they come only if the receiver asks for them.
    auto check = [&](World& from, World& to, dv::sync::TreeSync& receiver, uint8_t seed) {
        const char* direction = &from == &t.xw() ? "from the machine" : "from the main node";
        INFO(std::string(direction));
        const std::vector<std::byte> first = bytes(3000, seed), second = bytes(3000, uint8_t(seed + 1));
        const dv::Hash128 h2 = dv::content_hash(second.data(), second.size());
        const Id shape = make(from, t.xe, seed);
        REQUIRE(t.forest.until([&] { return note_of(to, shape) == seed; }));
        from.set(shape, Shape{dv::content_hash(first.data(), first.size())});
        REQUIRE(t.forest.until([&] { return receiver.held() == 1; }));
        from.set(shape, Shape{h2});
        t.forest.run(5);
        from.payloads().put(second.data(), second.size(), from.step_number());
        REQUIRE(t.forest.until([&] { return to.payloads().get(h2) != nullptr; }));
        from.payloads().put(first.data(), first.size(), from.step_number());
        REQUIRE(t.forest.until([&] { return receiver.held() == 0; }));
        REQUIRE(to.get<Shape>(shape));
        CHECK(to.get<Shape>(shape)->outline == h2);
    };
    check(t.xw(), t.w(), *t.main.sync, 1);
    check(t.w(), t.xw(), *t.x.sync, 5);
}

TEST_CASE("sync: a machine that starts again without its world takes no hash-check answer meant for its earlier run, so what it makes once welcomed stays") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    register_types(w);
    UdpRelay relay(address_of(*main.stack));
    Start x_start;
    x_start.main_address = relay.address();
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id kept = make(*x.world, xe, 1);
    REQUIRE(forest.until([&] { return note_of(w, kept) == 1; }));

    // The main node answers a bucket request of the machine's earlier run as that run goes; the answer waits on the link for its next run.
    relay.block(true);
    forest.machines.clear();
    dv::sync::FrameWriter f;
    f.begin(dv::sync::Msg::BucketData);
    f.w.u32(dv::sync::bucket_of(kept));
    f.w.u32(1);
    dv::sync::encode_element(w, kept, f.w, 8);
    f.end();
    send_raw(forest, main, main.network->link_of(machines::end_to(w, kMainMachine, xe)), dv::sync::kStepChannel, frames_of(f));
    x.stop();
    relay.block(false);
    Start again;
    again.main_address = relay.address();
    x = joining("n4-x", dv::MachineKind::IPad, main, std::move(again));
    forest.machines.push_back(&x);
    // As an app does, it draws under what it sees the moment it sees it.
    Id made;
    REQUIRE(forest.until([&] {
        if (!made && x.world->alive(kept)) made = make(*x.world, kept, 2);
        return made && note_of(w, made) == 2;
    }));
    CHECK(made.device() == xe.device());
    forest.run(20);
    CHECK(note_of(*x.world, made) == 2);
    CHECK(note_of(*x.world, kept) == 1);
}

TEST_CASE("sync: a machine takes only the answer to its own join, so one that starts again twice as the main node answers has each of its changes read once") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    Start main_start;
    main_start.sync.timing.summary_every = 1000000;
    Machine main = main_with_types(std::move(main_start));
    World& w = *main.world;
    UdpRelay relay(address_of(*main.stack));
    auto start_x = [&] {
        Start s;
        s.sync.session_file = session;
        s.main_address = relay.address();
        return joining("n4-x", dv::MachineKind::IPad, main, std::move(s));
    };
    Machine x = start_x();
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id once = make(*x.world, xe, 1), often = make(*x.world, xe, 100);
    REQUIRE(forest.until([&] { return note_of(w, once) == 1 && note_of(w, often) == 100; }));
    const LinkId link = main.network->link_of(machines::end_to(w, kMainMachine, xe));
    const dv::net::LinkEpoch before = main.network->epoch(link);

    // A change the main node never got waits in the session file as the app starts again without its world.
    relay.block(true);
    x.world->set(once, Note{2});
    x.world->step();
    x.sync->flush_storage();
    forest.machines.clear();
    x.stop();
    relay.block(false);
    // That run asks to join and goes before the answer reaches it; the answer waits on the link for the next run.
    x = start_x();
    REQUIRE(wait_until(
        [&] {
            x.world->step();
            return x.network->epoch(x.network->main_link()) != 0;
        },
        kJoinMs));
    std::this_thread::sleep_for(std::chrono::milliseconds(int(200 * kSlowdown)));
    relay.block(true);
    REQUIRE(wait_until(
        [&] {
            w.step();
            const dv::net::LinkEpoch now = main.network->epoch(link);
            return now && now != before && main.sync->joined(xe);
        },
        kJoinMs));
    x.stop();
    relay.block(false);
    x = start_x();
    // The main node has not read the next run's own join, so an answer it hears now is the earlier run's.
    CHECK_FALSE(wait_until(
        [&] {
            x.world->step();
            return x.sync->joined();
        },
        int(500 * kSlowdown)));

    int read = 0;
    main.sync->on_judged = [&](const dv::sync::Judged& j) { read += j.id == once; };
    forest.machines.push_back(&x);
    int32_t value = 100;
    auto draw = [&] {
        if (x.sync->joined() && x.world->alive(often)) x.world->set(often, Note{++value});
    };
    REQUIRE(forest.until([&] {
        draw();
        return x.sync->joined() && note_of(w, once) == 2;
    }));
    for (int i = 0; i < 60; ++i) {
        draw();
        forest.run(1);
    }
    CHECK(read == 1);
    CHECK(note_of(*x.world, once) == 2);
    CHECK(forest.until([&] { return note_of(w, often) == value; }));
}

TEST_CASE("sync: a machine whose session file is damaged starts as if it had none, joins, and what it does then reaches the main node") {
    ScratchDir dir;
    const std::string session = dir.path + "/x.session";
    const std::string damaged = "this is not a session file, only some bytes where one should be";
    std::ofstream(session, std::ios::binary) << damaged;
    Start x_start;
    x_start.sync.session_file = session;
    Two t({}, std::move(x_start));
    const Id made = make(t.xw(), t.xe, 7);
    REQUIRE(t.forest.until([&] { return note_of(t.w(), made) == 7; }));
    t.x.sync->flush_storage();
    std::ifstream in(session, std::ios::binary);
    const std::string now((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(now != damaged);
}

TEST_CASE("sync: a session file that cannot be written is reported once, and writing resumes once it can") {
    ScratchDir dir;
    const std::string folder = dir.path + "/later";
    std::vector<std::string> reports;
    Start x_start;
    x_start.sync.session_file = folder + "/x.session";
    x_start.world = test_world(900);
    x_start.world->on_error = [&](const std::string& m) { reports.push_back(m); };
    Two t({}, std::move(x_start));
    auto failures = [&] {
        return std::count_if(reports.begin(), reports.end(), [](const std::string& m) { return m.find("cannot write the session file") != std::string::npos; });
    };
    Id last;
    for (int i = 0; i < 30; ++i) {
        last = make(t.xw(), t.xe, i);
        t.forest.run(1);
    }
    t.x.sync->flush_storage();
    t.forest.run(5);
    CHECK(failures() == 1);
    REQUIRE(t.forest.until([&] { return note_of(t.w(), last) == 29; }));

    std::filesystem::create_directories(folder);
    make(t.xw(), t.xe, 99);
    t.forest.run(1);
    t.x.sync->flush_storage();
    CHECK(std::filesystem::exists(folder + "/x.session"));
    t.forest.run(5);
    CHECK(failures() == 1);
}

TEST_CASE("sync: bulk column writes reach the other side, both ways") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    std::vector<Id> theirs, mine;
    for (int i = 0; i < 200; ++i) {
        theirs.push_back(make(w, t.xe, i));
        mine.push_back(make(xw, t.xe, i));
    }
    REQUIRE(t.forest.until([&] { return note_of(xw, theirs.back()) == 199 && note_of(w, mine.back()) == 199; }));
    auto add_all = [](World& in, int32_t by) {
        in.query<Note>().each_chunk([&](size_t n, const Id*, Note* v) {
            for (size_t i = 0; i < n; ++i) v[i].value += by;
        });
    };
    add_all(w, 1000);
    REQUIRE(t.forest.until([&] { return note_of(xw, theirs[150]) == 1150 && note_of(xw, mine[150]) == 1150; }));
    add_all(xw, 1000);
    REQUIRE(t.forest.until([&] { return note_of(w, theirs[150]) == 2150 && note_of(w, mine[150]) == 2150; }));
    for (size_t i = 0; i < theirs.size(); ++i) {
        CHECK(note_of(xw, theirs[i]) == int32_t(i) + 2000);
        CHECK(note_of(w, mine[i]) == int32_t(i) + 2000);
    }
}

TEST_CASE("sync: a type the main node reshapes is converted on both sides, and every copy of the machine's tree ends on the new layout") {
    Two t;
    World& w = t.w();
    World& xw = t.xw();
    dv::TypeDesc v1;
    v1.name = "n4::Gauge";
    v1.size = 4;
    v1.align = 4;
    v1.fields = {{"x", 0, 4, 1, dv::Scalar::F32}};
    const dv::TypeId n1 = w.component(v1);
    REQUIRE(n1 != dv::kNoType);
    dv::TypeId i1 = dv::kNoType;
    REQUIRE(t.forest.until([&] { return (i1 = xw.store().find_type("n4::Gauge")) != dv::kNoType; }));
    const float a = 3, b = 5;
    const Id theirs = xw.create(t.xe);
    xw.store().add(theirs, i1, &a);
    const Id ours = w.create(t.xe);
    w.store().add(ours, n1, &b);
    REQUIRE(t.forest.until([&] { return w.alive(theirs) && w.store().has(theirs, n1) && xw.alive(ours) && xw.store().has(ours, i1); }));

    dv::TypeDesc v2;
    v2.name = "n4::Gauge";
    v2.size = 16;
    v2.align = 8;
    v2.fields = {{"x", 0, 8, 1, dv::Scalar::F64}, {"z", 8, 4, 1, dv::Scalar::F32}};
    const dv::TypeId n2 = w.component(v2);
    REQUIRE(n2 != n1);
    // Both elements on the newest layout alone, with their values.
    auto converted = [&](World& in, dv::TypeId old) {
        const dv::TypeId now = in.store().find_type("n4::Gauge");
        if (now == old) return false;
        for (Id e : {theirs, ours})
            if (!in.store().has(e, now) || in.store().has(e, old)) return false;
        double x = 0, y = 0;
        std::memcpy(&x, in.store().get(theirs, now), sizeof(x));
        std::memcpy(&y, in.store().get(ours, now), sizeof(y));
        return x == 3 && y == 5;
    };
    CHECK(t.forest.until([&] { return converted(w, n1) && converted(xw, i1); }));
    t.forest.run(10);
    CHECK(converted(w, n1));
    CHECK(converted(xw, i1));
}

TEST_CASE("sync: with dv.sync.send replaced by code that does nothing nothing goes out, and with dv.sync off nothing is taken in; once the real one is back later changes arrive, both ways") {
    Two t;
    const Id e = make(t.w(), t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(t.xw(), e) == 1; }));
    REQUIRE(t.w().has_system("dv.sync.send"));
    REQUIRE(t.xw().has_system("dv.sync.send"));
    constexpr int kQuiet = 100;
    const auto one_way = [&](Machine& from, Machine& to, int32_t before) {
        from.world->replace_system("dv.sync.send", [](World&) {});
        from.world->set(e, Note{before + 1});
        t.forest.run(kQuiet);
        CHECK(note_of(*to.world, e) == before);
        from.world->replace_system("dv.sync.send", [&from](World&) { from.sync->publish(); });
        from.world->set(e, Note{before + 2});
        REQUIRE(t.forest.until([&] { return note_of(*to.world, e) == before + 2; }));

        to.world->enable_system("dv.sync", false);
        from.world->set(e, Note{before + 3});
        t.forest.run(kQuiet);
        CHECK(note_of(*to.world, e) == before + 2);
        to.world->enable_system("dv.sync", true);
        from.world->set(e, Note{before + 4});
        REQUIRE(t.forest.until([&] { return note_of(*to.world, e) == before + 4; }));
    };
    one_way(t.main, t.x, 1);
    one_way(t.x, t.main, 5);
}

TEST_CASE("sync: what an iPad changes in every step while its dv.sync.send is off doesn't hide its next change once sending is back") {
    Two t;
    const Id e = make(t.w(), t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(t.xw(), e) == 1; }));
    int32_t last = 1;
    const auto change_and_step = [&] {
        t.xw().set(e, Note{++last});
        t.forest.step();
    };
    t.xw().enable_system("dv.sync.send", false);
    for (int i = 0; i < 10; ++i) change_and_step();
    t.xw().enable_system("dv.sync.send", true);
    change_and_step();
    CHECK(t.forest.until([&] { return note_of(t.w(), e) == last; }));
}

TEST_CASE("sync: a change the main node makes while its dv.sync.send is off still wins over an iPad's that hadn't seen it") {
    Two t;
    std::vector<Id> many;
    for (int i = 0; i < 20; ++i) many.push_back(make(t.w(), t.xe, 1));
    const Id e = make(t.w(), t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(t.xw(), e) == 1; }));
    t.w().enable_system("dv.sync.send", false);
    for (Id id : many) t.w().set(id, Note{2});
    t.forest.step();
    t.w().set(e, Note{2});
    t.forest.step();
    t.xw().set(e, Note{3});
    t.w().enable_system("dv.sync.send", true);
    CHECK(t.forest.until([&] { return note_of(t.xw(), e) == 2; }));
    CHECK(note_of(t.w(), e) == 2);
}

TEST_CASE("sync: a change the main node makes while dv.sync and dv.sync.send are both off still wins over an iPad's that hadn't seen it") {
    Two t;
    std::vector<Id> many;
    for (int i = 0; i < 20; ++i) many.push_back(make(t.w(), t.xe, 1));
    const Id e = make(t.w(), t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(t.xw(), e) == 1; }));
    const auto both = [&](bool on) {
        for (const char* name : {"dv.sync", "dv.sync.send"}) t.w().enable_system(name, on);
    };
    both(false);
    for (Id id : many) t.w().set(id, Note{2});
    t.forest.step();
    t.w().set(e, Note{2});
    t.forest.step();
    t.xw().set(e, Note{3});
    t.forest.step();
    both(true);
    CHECK(t.forest.until([&] { return note_of(t.xw(), e) == 2; }));
    CHECK(note_of(t.w(), e) == 2);
}

TEST_CASE("sync: what the main node changed, made and deleted while its dv.sync.send was off reaches the iPad once it is back on, and what it made goes on from there") {
    Two t;
    const Id kept = make(t.w(), t.xe, 1), gone = make(t.w(), t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(t.xw(), kept) == 1 && note_of(t.xw(), gone) == 1; }));
    Id made, below;
    const auto change = [&] {
        t.w().set(kept, Note{2});
        t.w().destroy(gone);
        made = make(t.w(), t.xe, 3);
        below = make(t.w(), made, 4);
        t.forest.run(100);
        CHECK(note_of(t.xw(), kept) == 1);
        CHECK_FALSE(t.xw().alive(made));
    };
    SUBCASE("switched off") {
        t.w().enable_system("dv.sync.send", false);
        change();
        t.w().enable_system("dv.sync.send", true);
    }
    SUBCASE("replaced by code that does nothing") {
        t.w().replace_system("dv.sync.send", [](World&) {});
        change();
        t.w().replace_system("dv.sync.send", [&](World&) { t.main.sync->publish(); });
    }
    CHECK(t.forest.until([&] {
        return note_of(t.xw(), kept) == 2 && !t.xw().alive(gone) && note_of(t.xw(), made) == 3 && note_of(t.xw(), below) == 4;
    }));
    CHECK(t.xw().parent(below) == made);

    // The main node knows the iPad has them now: a later change goes with its step and not with the next comparison.
    t.forest.run(100);
    const uint64_t repairs = t.x.sync->repairs();
    for (Id id : {made, below}) t.w().set(id, Note{5});
    CHECK(t.forest.until([&] { return note_of(t.xw(), made) == 5 && note_of(t.xw(), below) == 5; }));
    CHECK(t.x.sync->repairs() == repairs);
}

TEST_CASE("sync: an iPad that comes back catches up on what the main node changed while its dv.sync.send was off") {
    ScratchDir dir;
    Start x_start;
    x_start.sync.session_file = dir.path + "/x.session";
    Two t({}, std::move(x_start));
    World& w = t.w();
    const Id kept = make(w, t.xe, 1), gone = make(w, t.xe, 1);
    REQUIRE(t.forest.until([&] { return note_of(t.xw(), kept) == 1 && note_of(t.xw(), gone) == 1; }));
    t.forest.run(10);
    t.forest.machines.clear();
    Start again;
    again.sync.session_file = dir.path + "/x.session";
    again.world = t.x.leave();

    w.enable_system("dv.sync.send", false);
    w.set(kept, Note{2});
    w.destroy(gone);
    const Id made = make(w, t.xe, 3);
    t.forest.run(10);
    w.enable_system("dv.sync.send", true);
    t.forest.run(10);

    t.x = joining("n4-x", dv::MachineKind::IPad, t.main, std::move(again));
    t.forest.machines.push_back(&t.x);
    REQUIRE(t.forest.until([&] { return t.x.sync->joined() && note_of(t.xw(), kept) == 2 && note_of(t.xw(), made) == 3 && !t.xw().alive(gone); }));
    CHECK(t.x.sync->caught_up());
    CHECK(t.x.sync->repairs() == 0);
}

TEST_CASE("sync speed: a change reaches the other side within one sender step and the network and one receiver step") {
    constexpr int kSamples = 300;
    constexpr double kStepMs = 1000.0 / 60;
    Machine main;
    {
        ServerNamespace in_server;
        Start server;
        server.listen = profile().server_host + ":0";
        main = main_with_types(std::move(server));
    }
    World& w = *main.world;
    Start x_start;
    x_start.listen = profile().client_host + ":0";
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const Id up = make(*x.world, xe, 0), down = make(w, xe, 0);
    REQUIRE(forest.until([&] { return note_of(w, up) == 0 && note_of(*x.world, down) == 0; }));

    // Each side records when a value it waits for is first in place as its step's systems run.
    std::vector<std::uint64_t> made_up(kSamples + 1), made_down(kSamples + 1);
    std::vector<std::uint32_t> up_us, down_us;
    int32_t up_seen = 0, down_seen = 0;
    w.system("n4.arrivals", [&](World& world) {
        const int32_t v = note_of(world, up);
        if (v > up_seen && v <= kSamples) {
            up_seen = v;
            up_us.push_back(std::uint32_t((now_ns() - made_up[size_t(v)]) / 1000));
        }
    });
    x.world->system("n4.arrivals", [&](World& world) {
        const int32_t v = note_of(world, down);
        if (v > down_seen && v <= kSamples) {
            down_seen = v;
            down_us.push_back(std::uint32_t((now_ns() - made_down[size_t(v)]) / 1000));
        }
    });

    // Both step 60 times a second, the machine half a step after the main node, as two clocks that do not agree would.
    const auto period = std::chrono::nanoseconds(16666667);
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::seconds(kSamples / 60 + 20);
    int32_t up_next = 1, down_next = 1;
    for (long k_main = 0, k_x = 0; (up_seen < kSamples || down_seen < kSamples) && std::chrono::steady_clock::now() < deadline;) {
        const auto main_at = start + k_main * period;
        const auto x_at = start + k_x * period + period / 2;
        if (main_at <= x_at) {
            std::this_thread::sleep_until(main_at);
            if (down_next <= kSamples) {
                made_down[size_t(down_next)] = now_ns();
                w.set(down, Note{down_next++});
            }
            w.step();
            ++k_main;
        } else {
            std::this_thread::sleep_until(x_at);
            if (up_next <= kSamples) {
                made_up[size_t(up_next)] = now_ns();
                x.world->set(up, Note{up_next++});
            }
            x.world->step();
            ++k_x;
        }
    }
    REQUIRE(up_seen == kSamples);
    REQUIRE(down_seen == kSamples);
    const double budget_ms = 2 * kStepMs + profile().rtt_ms / 2.0 + 5;
    const double up_p50 = quantile(up_us, 0.5) / 1000, up_p95 = quantile(up_us, 0.95) / 1000;
    const double down_p50 = quantile(down_us, 0.5) / 1000, down_p95 = quantile(down_us, 0.95) / 1000;
    std::printf("SYNC speed [%s] machine_to_main_p50_ms=%.1f machine_to_main_p95_ms=%.1f main_to_machine_p50_ms=%.1f main_to_machine_p95_ms=%.1f budget_ms=%.1f "
                "rtt_ms=%d samples=%zu/%zu\n",
                profile().tag.c_str(), up_p50, up_p95, down_p50, down_p95, budget_ms, profile().rtt_ms, up_us.size(), down_us.size());
    CHECK(up_p50 <= budget_ms);
    CHECK(down_p50 <= budget_ms);
}

} // namespace
} // namespace quic_test
