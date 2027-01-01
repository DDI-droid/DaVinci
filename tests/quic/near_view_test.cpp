// The distances within which an iPad's scene holds things, set by code on the main node, over real stacks and the real sync.
#include <algorithm>
#include <cstdio>
#include <memory>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/share.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/save.hpp"
#include "agent/red_png.hpp"
#include "scratch_dir.hpp"
#include "sync_rig.hpp"

namespace quic_test {
namespace {

constexpr int kStrokes = 20;
constexpr double kApart = 300;
constexpr dv::Box2 kShown{{-200, -150}, {200, 150}};

void use_distances(dv::render::GpuScene& scene, Forest& forest, World& w, World& pw, Id board) {
    std::vector<dv::ink::Sample> line;
    for (int i = 0; i <= 40; ++i) line.push_back({float(i), 0, 0.5f, float(i) * 8});
    const Id stroke = dv::ink::create(w, line, {}, {}, {}, board);
    REQUIRE(forest.until([&] { return pw.alive(stroke) && pw.has<dv::Bounds>(stroke); }));
    dv::render::MakingTime view;
    view.shown = kShown;
    scene.update(~0u, view);
    REQUIRE(scene.atlas().end() > 0);
    scene.atlas().at_most(uint64_t(scene.atlas().end()) * sizeof(dv::render::Texel));
    REQUIRE(scene.atlas().ordinary_full());
    view.shown = dv::Box2{{10000, -150}, {10400, 150}};
    scene.update(~0u, view);
    scene.atlas().at_most(uint64_t(3) << 29);
}

TEST_CASE("sync: the distances that code on the main node sets on an iPad's machine entity are those of that iPad's scene") {
    Machine main = main_node("near-view-main");
    dv::board::Library library{*main.world};
    library.open();
    Machine pad = joining("near-view-pad", dv::MachineKind::IPad, main);
    dv::board::Library pad_library{*pad.world};
    pad_library.open();
    dv::render::GpuScene scene{*pad.world, pad_library.order(), &pad_library.picking()};
    dv::render::add_ready_made_makers(scene);
    Forest forest{main, {&pad}};
    World& w = *main.world;
    World& pw = *pad.world;
    const Id machine = join(forest, pad), board = dv::machines::board_of(w, machine);
    std::vector<dv::ink::Sample> line;
    for (int i = 0; i <= 40; ++i) line.push_back({float(i), 0, 0.5f, float(i) * 8});
    std::vector<Id> row;
    for (int i = 0; i < kStrokes; ++i) {
        dv::Placement at;
        at.pos = {50 + i * kApart, 0, 0};
        row.push_back(dv::ink::create(w, line, {}, {}, at, board));
    }
    REQUIRE(forest.until([&] { return std::all_of(row.begin(), row.end(), [&](Id id) { return pw.alive(id) && pw.has<dv::Bounds>(id); }); }));
    dv::render::MakingTime initial;
    initial.shown = kShown;
    scene.update(~0u, initial);
    REQUIRE(scene.atlas().end() > 0);
    scene.atlas().at_most(uint64_t(scene.atlas().end()) * sizeof(dv::render::Texel) * 7 / 5);
    initial.shown = dv::Box2{{-10000, -150}, {-9600, 150}};
    for (uint64_t i = 1; i <= 100 && scene.size(); ++i) {
        scene.update(~0u, initial);
        scene.atlas().sweep(i);
    }
    REQUIRE(scene.size() == 0);
    scene.atlas().at_most(uint64_t(3) << 29);
    const auto held = [&] {
        dv::render::MakingTime all_now;
        all_now.shown = kShown;
        scene.update(~0u, all_now);
        return scene.size();
    };
    CHECK(held() == 2);
    w.set(machine, dv::NearView{4, 5});
    REQUIRE(forest.until([&] { return pw.has<dv::NearView>(machine); }));
    CHECK(held() == 6);
    w.set(machine, dv::NearView{0, 0});
    REQUIRE(forest.until([&] { return pw.get<dv::NearView>(machine)->comes == 0; }));
    CHECK(held() == 6);
}

void unsaved_photo_survives_restart(bool with_second) {
    ScratchDir dir;
    const Tune short_idle = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    Machine maker, second;
    std::unique_ptr<dv::board::Library> maker_library, second_library;
    std::unique_ptr<dv::render::GpuScene> maker_scene, second_scene;
    Id maker_machine, second_machine, photo, copy;
    dv::Hash128 file;
    std::string address;
    {
        Machine main = main_node("near-save-main");
        World& w = *main.world;
        dv::board::Library main_library{w};
        main_library.open();
        auto saver = std::make_unique<dv::save::Saver>(w, dir.path, 9);
        address = address_of(*main.stack);
        Start start;
        start.tune = short_idle;
        maker = joining("near-save-maker", dv::MachineKind::IPad, main, std::move(start));
        maker_library = std::make_unique<dv::board::Library>(*maker.world);
        maker_library->open();
        maker_scene = std::make_unique<dv::render::GpuScene>(*maker.world, maker_library->order(), &maker_library->picking());
        dv::render::add_ready_made_makers(*maker_scene);
        Forest forest{main, {&maker}};
        maker_machine = join(forest, maker);
        use_distances(*maker_scene, forest, w, *maker.world, dv::machines::board_of(w, maker_machine));
        if (with_second) {
            Start other;
            other.tune = short_idle;
            second = joining("near-save-second", dv::MachineKind::IPad, main, std::move(other));
            second_library = std::make_unique<dv::board::Library>(*second.world);
            second_library->open();
            second_scene = std::make_unique<dv::render::GpuScene>(*second.world, second_library->order(), &second_library->picking());
            dv::render::add_ready_made_makers(*second_scene);
            forest.machines.push_back(&second);
            second_machine = join(forest, second);
            use_distances(*second_scene, forest, w, *second.world, dv::machines::board_of(w, second_machine));
        }
        forest.run(30);
        saver->flush();
        saver.reset();
        w.set_durable_step(w.step_number());
        photo = dv::image::create(*maker.world, kRedPng, sizeof(kRedPng), {}, dv::machines::own_board(*maker.world));
        REQUIRE(photo);
        file = maker.world->get<dv::image::Image>(photo)->encoded;
        REQUIRE(forest.until([&] { return w.alive(photo) && w.payloads().has(file) && maker.sync->outbox() > 0; }));
        if (with_second) {
            REQUIRE(forest.until([&] {
                copy = dv::share::in_tree(w, photo, second_machine);
                return copy && second.world->alive(copy) && second.world->has<dv::image::Image>(copy);
            }));
            second.world->payloads().fetch(file, second.world->step_number());
            REQUIRE(forest.until([&] { return second.world->payloads().has(file); }));
        }
        bool kept = true;
        for (int i = 0; i < 1300; ++i) {
            forest.run(1);
            kept &= maker.world->payloads().has(file) && maker.sync->outbox() > 0;
        }
        CHECK(kept);
        CHECK(w.alive(photo));
        if (with_second) {
            std::fprintf(stderr, "TRACE END durable=%llu main=%s maker=%s second=%s file=%llu/%llu second_step=%llu refs=%u has=%d discard=%d scene_distances=%d\n",
                (unsigned long long)w.durable_step(), main.sync->describe().c_str(), maker.sync->describe().c_str(), second.sync->describe().c_str(),
                (unsigned long long)file.hi, (unsigned long long)file.lo, (unsigned long long)second.world->step_number(), second.world->payloads().refs(file),
                second.world->payloads().has(file), bool(second.world->payloads().may_discard_image && second.world->payloads().may_discard_image(file)), second_scene->uses_distances());
            CHECK_FALSE(second.world->payloads().has(file));
        }
    }
    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    CHECK_FALSE(loaded.world->alive(photo));
    Start restart;
    restart.listen = address;
    restart.world = std::move(loaded.world);
    restart.world->payloads().backing = dv::save::payload_reader(dir.path);
    Machine main = main_node("near-save-main", std::move(restart));
    dv::board::Library main_library{*main.world};
    main_library.open();
    Forest forest{main, {&maker}};
    if (with_second) forest.machines.push_back(&second);
    REQUIRE(forest.until([&] { return main.sync->joined(maker_machine) && maker.sync->joined() && maker.sync->run() == main.sync->run(); }, 4 * kJoinMs));
    REQUIRE(forest.until([&] { return main.world->alive(photo) && main.world->payloads().has(file); }, 4 * kJoinMs));
    CHECK(maker.world->alive(photo));
    CHECK(maker.world->payloads().has(file));
    if (with_second) {
        REQUIRE(forest.until([&] {
            copy = dv::share::in_tree(*main.world, photo, second_machine);
            return copy && second.world->alive(copy);
        }, 4 * kJoinMs));
        second.world->payloads().fetch(file, second.world->step_number());
        CHECK(forest.until([&] { return second.world->payloads().has(file); }, 4 * kJoinMs));
    }
}

TEST_CASE("sync: a maker keeps an unsaved far photo across a main-node restart") { unsaved_photo_survives_restart(false); }
TEST_CASE("sync: an unsaved far photo survives a restart after another iPad releases it") { unsaved_photo_survives_restart(true); }

TEST_CASE("sync: the local machine entity identifies an iPad but not a node") {
    Machine main = main_node("near-kind-main");
    dv::board::Library library{*main.world};
    library.open();
    Machine pad = joining("near-kind-pad", dv::MachineKind::IPad, main);
    Machine node = joining("near-kind-node", dv::MachineKind::Node, main);
    Forest forest{main, {&pad, &node}};
    join(forest, pad);
    join(forest, node);
    REQUIRE(forest.until([&] { return bool(pad.network->machine()) && bool(node.network->machine()); }));
    CHECK(pad.world->has<dv::IPad>(pad.network->machine()));
    CHECK_FALSE(node.world->has<dv::IPad>(node.network->machine()));
}

TEST_CASE("sync: a missing near photo is not asked for again after it goes far") {
    Machine main = main_node("near-cancel-main");
    dv::board::Library library{*main.world};
    library.open();
    Machine pad = joining("near-cancel-pad", dv::MachineKind::IPad, main);
    dv::board::Library pad_library{*pad.world};
    pad_library.open();
    dv::render::GpuScene scene{*pad.world, pad_library.order(), &pad_library.picking()};
    dv::render::add_ready_made_makers(scene);
    Forest forest{main, {&pad}};
    World& w = *main.world;
    World& pw = *pad.world;
    const Id machine = join(forest, pad), board = dv::machines::board_of(w, machine);
    use_distances(scene, forest, w, pw, board);
    dv::Placement at;
    at.pos = {300, 0, 0};
    const Id photo = w.create(board, at, dv::image::Image{dv::Hash128{1234567, 7654321}, 10, 10, 4, 0});
    REQUIRE(forest.until([&] { return pw.alive(photo) && pw.has<dv::Bounds>(photo); }));
    forest.run(100);
    const uint64_t before = pad.sync->asks();
    scene.file_view(kShown);
    REQUIRE(forest.until([&] { return pad.sync->asks() > before; }));
    scene.file_view(dv::Box2{{10000, -150}, {10400, 150}});
    forest.run(100);
    const uint64_t after = pad.sync->asks();
    forest.run(1200);
    CHECK(pad.sync->asks() == after);
}

TEST_CASE("sync: a far photo can leave an iPad and returns after the main node is reachable") {
    Machine main = main_node("near-files-main");
    dv::board::Library library{*main.world};
    library.open();
    UdpRelay relay(address_of(*main.stack));
    Start start;
    start.main_address = relay.address();
    Machine pad = joining("near-files-pad", dv::MachineKind::IPad, main, std::move(start));
    dv::board::Library pad_library{*pad.world};
    pad_library.open();
    dv::render::GpuScene scene{*pad.world, pad_library.order(), &pad_library.picking()};
    dv::render::add_ready_made_makers(scene);
    Forest forest{main, {&pad}};
    World& w = *main.world;
    World& pw = *pad.world;
    const Id machine = join(forest, pad), board = dv::machines::board_of(w, machine);
    use_distances(scene, forest, w, pw, board);
    const Id photo = dv::image::create(w, kRedPng, sizeof(kRedPng), {}, board);
    const dv::Hash128 file = w.get<dv::image::Image>(photo)->encoded;
    REQUIRE(forest.until([&] { return pw.alive(photo) && pw.has<dv::Bounds>(photo); }));
    pw.payloads().fetch(file, pw.step_number());
    REQUIRE(forest.until([&] { return pw.payloads().has(file); }));
    dv::render::MakingTime view;
    view.shown = kShown;
    scene.update(~0u, view);
    forest.run(30);
    view.shown = dv::Box2{{10000, -150}, {10400, 150}};
    scene.update(~0u, view);
    forest.run(1300);
    REQUIRE_FALSE(pw.payloads().has(file));
    relay.block(true);
    view.shown = kShown;
    scene.update(~0u, view);
    scene.file_view(*view.shown);
    forest.run(120);
    CHECK_FALSE(pw.payloads().has(file));
    relay.block(false);
    CHECK(forest.until([&] { return pw.payloads().has(file); }));
}

TEST_CASE("sync: an unsaved photo made on an iPad stays until the main node has it") {
    Machine main = main_node("near-unsaved-main");
    dv::board::Library library{*main.world};
    library.open();
    UdpRelay relay(address_of(*main.stack));
    Start start;
    start.main_address = relay.address();
    Machine pad = joining("near-unsaved-pad", dv::MachineKind::IPad, main, std::move(start));
    dv::board::Library pad_library{*pad.world};
    pad_library.open();
    dv::render::GpuScene scene{*pad.world, pad_library.order(), &pad_library.picking()};
    dv::render::add_ready_made_makers(scene);
    Forest forest{main, {&pad}};
    const Id machine = join(forest, pad);
    World& pw = *pad.world;
    use_distances(scene, forest, *main.world, pw, dv::machines::board_of(*main.world, machine));
    dv::render::MakingTime view;
    view.shown = dv::Box2{{10000, -150}, {10400, 150}};
    scene.update(~0u, view);
    relay.block(true);
    const Id photo = dv::image::create(pw, kRedPng, sizeof(kRedPng), {}, dv::machines::own_board(pw));
    const dv::Hash128 file = pw.get<dv::image::Image>(photo)->encoded;
    forest.run(1300);
    CHECK(pad.sync->outbox() > 0);
    CHECK(pw.payloads().has(file));
    relay.block(false);
    REQUIRE(forest.until([&] { return main.world->payloads().has(file) && pad.sync->outbox() == 0; }));
    forest.run(1300);
    CHECK_FALSE(pw.payloads().has(file));
}

} // namespace
} // namespace quic_test
